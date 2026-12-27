#include "hydrogen/updater.hpp"

#include <charconv>

#include "hydrogen/json.hpp"
#include "hydrogen/platform.hpp"
#include "hydrogen/sha256.hpp"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

namespace hydrogen {

std::expected<Version, std::string> parse_version(std::string_view text) {
    std::string_view v = text;
    if (!v.empty() && v.front() == 'v') {
        v.remove_prefix(1);
    }
    Version out;
    unsigned* parts[3] = {&out.major, &out.minor, &out.patch};
    for (int i = 0; i < 3; ++i) {
        const std::size_t dot = v.find('.');
        const std::string_view part = (i < 2) ? v.substr(0, dot) : v;
        if (i < 2 && dot == std::string_view::npos) {
            return std::unexpected("not a version: " + std::string(text));
        }
        if (part.empty() || (part.size() > 1 && part.front() == '0')) {
            return std::unexpected("not a version: " + std::string(text));
        }
        for (const char c : part) {
            if (c < '0' || c > '9') {
                return std::unexpected("not a version: " + std::string(text));
            }
        }
        const auto [p, ec] = std::from_chars(part.data(), part.data() + part.size(), *parts[i]);
        if (ec != std::errc() || p != part.data() + part.size()) {
            return std::unexpected("not a version: " + std::string(text));
        }
        if (i < 2) {
            v.remove_prefix(dot + 1);
        }
    }
    return out;
}

std::string_view platform_asset() {
#if defined(_WIN32) && (defined(__aarch64__) || defined(_M_ARM64))
    return "hydrogen-windows-arm64.exe";
#elif defined(_WIN32)
    return "hydrogen-windows-x86_64.exe";
#elif defined(__APPLE__)
    return "hydrogen-macos";
#else
    return "hydrogen-linux-x86_64";
#endif
}

namespace {

// Used by the Windows build alone, the only one with an update channel.
[[maybe_unused]] std::string version_text(const Version& v) {
    return std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
}

bool valid_repo(std::string_view repo) {
    const std::size_t slash = repo.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repo.size() ||
        repo.find('/', slash + 1) != std::string_view::npos) {
        return false;
    }
    for (const char c : repo) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                        c == '_' || c == '.' || c == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

#ifdef _WIN32

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h != nullptr) {
            WinHttpCloseHandle(h);
        }
    }
};

std::wstring widen(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    }
    return w;
}

// GET an https:// URL; its body, at most limit bytes. Redirects (GitHub's
// downloads are one) are followed by WinHTTP, never from HTTPS to HTTP.
std::expected<std::string, Error> https_get(std::string_view url, std::size_t limit, const wchar_t* accept) {
    constexpr std::string_view scheme = "https://";
    if (url.substr(0, scheme.size()) != scheme) {
        return std::unexpected(refusal("not an https URL: " + std::string(url)));
    }
    const std::string_view rest = url.substr(scheme.size());
    const std::size_t slash = rest.find('/');
    const std::wstring host = widen(rest.substr(0, slash));
    const std::wstring path = slash == std::string_view::npos ? L"/" : widen(rest.substr(slash));
    if (host.empty() || host.find(L':') != std::wstring::npos) {
        return std::unexpected(refusal("an URL whose host Hydrogen does not take: " + std::string(url)));
    }
    const std::wstring agent = widen(std::string("hydrogen/") + HYDROGEN_VERSION);
    Handle session{WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0)};
    if (session.h == nullptr) {
        return std::unexpected(io_error("WinHTTP could not start"));
    }
    Handle connection{WinHttpConnect(session.h, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (connection.h == nullptr) {
        return std::unexpected(io_error("cannot reach " + std::string(rest.substr(0, slash))));
    }
    Handle request{WinHttpOpenRequest(connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    if (request.h == nullptr) {
        return std::unexpected(io_error("cannot make a request to " + std::string(url)));
    }
    if (!WinHttpSendRequest(request.h, accept, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        return std::unexpected(io_error("the request to " + std::string(url) + " failed (Windows error " +
                                        std::to_string(GetLastError()) + ")"));
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        return std::unexpected(io_error("no status from " + std::string(url)));
    }
    if (status != 200) {
        return std::unexpected(io_error(std::string(url) + " answered HTTP " + std::to_string(status)));
    }
    std::string body;
    while (true) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available)) {
            return std::unexpected(io_error("reading " + std::string(url) + " failed"));
        }
        if (available == 0) {
            break;
        }
        if (body.size() + available > limit) {
            return std::unexpected(refusal(std::string(url) + " is larger than " + std::to_string(limit) + " bytes"));
        }
        const std::size_t at = body.size();
        body.resize(at + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, body.data() + at, available, &read)) {
            return std::unexpected(io_error("reading " + std::string(url) + " failed"));
        }
        body.resize(at + read);
    }
    return body;
}

#endif

}  // namespace

std::string release_downloads(std::string_view repo) {
    return "https://github.com/" + std::string(repo) + "/releases/download/";
}

std::expected<std::optional<Release>, Error> choose_release(std::string_view release_json, const Version& current,
                                                            std::string_view asset, std::string_view downloads) {
    auto doc = parse_json(release_json);
    if (!doc) {
        return std::unexpected(refusal("the release document is not JSON: " + doc.error()));
    }
    if (doc->kind != Json::Kind::object) {
        return std::unexpected(refusal("the release document is not an object"));
    }
    const std::string* tag = doc->get_string("tag_name");
    if (tag == nullptr) {
        return std::unexpected(refusal("the latest release has no tag"));
    }
    const auto latest = parse_version(*tag);
    if (!latest) {
        return std::unexpected(refusal("the latest release's tag is not a version: " + *tag));
    }
    if (*latest <= current) {
        return std::optional<Release>{};
    }
    const Json* assets = doc->get("assets");
    if (assets == nullptr || assets->kind != Json::Kind::array) {
        return std::unexpected(refusal("the latest release lists no assets"));
    }
    const std::string sum_name = std::string(asset) + ".sha256";
    const std::string* asset_url = nullptr;
    const std::string* sum_url = nullptr;
    for (const Json& a : assets->items) {
        const std::string* name = a.get_string("name");
        const std::string* url = a.get_string("browser_download_url");
        if (name == nullptr || url == nullptr) {
            continue;
        }
        if (*name == asset) {
            asset_url = url;
        } else if (*name == sum_name) {
            sum_url = url;
        }
    }
    if (asset_url == nullptr || sum_url == nullptr) {
        return std::unexpected(
            refusal("release " + *tag + " does not have both " + std::string(asset) + " and " + sum_name));
    }
    // The exact address, not a prefix: nothing after the tag can lead elsewhere.
    const std::string base = std::string(downloads) + *tag + "/";
    if (*asset_url != base + std::string(asset) || *sum_url != base + sum_name) {
        return std::unexpected(refusal("release " + *tag + " names a download outside " + base + ": " +
                                       (*asset_url != base + std::string(asset) ? *asset_url : *sum_url)));
    }
    return std::optional<Release>{Release{*tag, *latest, *asset_url, *sum_url}};
}

std::expected<std::string, Error> parse_checksum(std::string_view text) {
    std::string want(text.substr(0, 64));
    for (char& c : want) {
        if (c >= 'A' && c <= 'F') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    if (want.size() != 64 || want.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return std::unexpected(refusal("the checksum file does not begin with a SHA-256 in hex"));
    }
    // What follows the digest, if anything, must not be more hex: 65 hex
    // digits are no SHA-256.
    if (text.size() > 64 && std::string_view("0123456789abcdefABCDEF").find(text[64]) != std::string_view::npos) {
        return std::unexpected(refusal("the checksum file's digest is longer than a SHA-256"));
    }
    return want;
}

std::expected<void, Error> check_download(std::string_view binary, std::string_view want_sha256) {
    if (sha256_hex(binary) != want_sha256) {
        return std::unexpected(refusal("the download does not have the SHA-256 its release names"));
    }
#if defined(_WIN32)
    const bool kind_ok = binary.size() >= 64 && binary.substr(0, 2) == "MZ";
#elif defined(__APPLE__)
    const bool kind_ok = binary.size() >= 4 && (binary.substr(0, 4) == "\xCF\xFA\xED\xFE" || binary.substr(0, 4) == "\xCA\xFE\xBA\xBE");
#else
    const bool kind_ok = binary.size() >= 4 && binary.substr(0, 4) == "\x7F" "ELF";
#endif
    if (!kind_ok) {
        return std::unexpected(refusal("the download is not an executable of this platform's kind"));
    }
    return {};
}

std::expected<std::filesystem::path, Error> install_binary(const std::filesystem::path& self, std::string_view binary) {
    std::filesystem::path fresh = self;
    fresh += ".new";
    std::filesystem::path old = self;
    old += ".old";
    if (auto r = write_file_atomic(fresh, binary); !r) {
        return std::unexpected(r.error());
    }
    // A running executable can be renamed on Windows, not overwritten: the
    // old one steps aside, the new one takes its name, and if that fails the
    // old one is put back.
    if (auto r = replace_file(self, old); !r) {
        std::error_code ec;
        std::filesystem::remove(fresh, ec);
        return std::unexpected(r.error());
    }
    if (auto r = replace_file(fresh, self); !r) {
        (void)replace_file(old, self);
        return std::unexpected(r.error());
    }
    return old;
}

std::expected<std::string, Error> run_update(bool check_only) {
    const std::string_view source = HYDROGEN_UPDATE_URL;
    const std::string_view repo = HYDROGEN_UPDATE_REPO;
    if (source.empty() || repo.empty()) {
        return std::unexpected(refusal("this build has no update channel: it was configured without "
                                       "HYDROGEN_UPDATE_URL and HYDROGEN_UPDATE_REPO"));
    }
    if (!valid_repo(repo)) {
        return std::unexpected(refusal("the configured update repository is not owner/name: " + std::string(repo)));
    }
    const auto current = parse_version(HYDROGEN_VERSION);
    if (!current) {
        return std::unexpected(refusal("this build's own version is not X.Y.Z: " + current.error()));
    }
#ifndef _WIN32
    (void)check_only;
    return std::unexpected(refusal("hydrogen update needs HTTPS, which only the Windows build has from its "
                                   "operating system (WinHTTP); update this build from its release page"));
#else
    auto doc = https_get(source, std::size_t{8} << 20, L"Accept: application/json");
    if (!doc) {
        return std::unexpected(doc.error());
    }
    auto release = choose_release(*doc, *current, platform_asset(), release_downloads(repo));
    if (!release) {
        return std::unexpected(release.error());
    }
    if (!*release) {
        return "hydrogen " + version_text(*current) + " is up to date";
    }
    const Release& r = **release;
    if (check_only) {
        return "hydrogen " + version_text(r.version) + " is available; this is " + version_text(*current);
    }
    auto sum_text = https_get(r.checksum_url, 4096, L"Accept: application/octet-stream");
    if (!sum_text) {
        return std::unexpected(sum_text.error());
    }
    auto want = parse_checksum(*sum_text);
    if (!want) {
        return std::unexpected(want.error());
    }
    auto binary = https_get(r.asset_url, std::size_t{64} << 20, L"Accept: application/octet-stream");
    if (!binary) {
        return std::unexpected(binary.error());
    }
    if (auto ok = check_download(*binary, *want); !ok) {
        return std::unexpected(ok.error());
    }
    auto self = self_executable();
    if (!self) {
        return std::unexpected(self.error());
    }
    auto old = install_binary(*self, *binary);
    if (!old) {
        return std::unexpected(old.error());
    }
    return "updated hydrogen " + version_text(*current) + " to " + version_text(r.version) +
           "; the previous executable is " + display_path(*old);
#endif
}

}  // namespace hydrogen
