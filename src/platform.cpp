#include "hydrogen/platform.hpp"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace hydrogen {

namespace fs = std::filesystem;

std::string display_path(const fs::path& path) {
    const std::u8string u = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

std::optional<std::size_t> first_invalid_utf8(std::string_view s) {
    std::size_t k = 0;
    while (k < s.size()) {
        const auto b = static_cast<unsigned char>(s[k]);
        if (b < 0x80) {
            ++k;
            continue;
        }
        std::size_t n;
        unsigned char lo = 0x80, hi = 0xBF;
        if (b >= 0xC2 && b <= 0xDF) {
            n = 1;
        } else if (b >= 0xE0 && b <= 0xEF) {
            n = 2;
            lo = b == 0xE0 ? 0xA0 : 0x80;
            hi = b == 0xED ? 0x9F : 0xBF;
        } else if (b >= 0xF0 && b <= 0xF4) {
            n = 3;
            lo = b == 0xF0 ? 0x90 : 0x80;
            hi = b == 0xF4 ? 0x8F : 0xBF;
        } else {
            return k;
        }
        for (std::size_t i = 1; i <= n; ++i) {
            if (k + i >= s.size()) {
                return k;
            }
            const auto c = static_cast<unsigned char>(s[k + i]);
            const unsigned char l = i == 1 ? lo : 0x80;
            const unsigned char h = i == 1 ? hi : 0xBF;
            if (c < l || c > h) {
                return k;
            }
        }
        k += n + 1;
    }
    return std::nullopt;
}

fs::path utf8_path(std::string_view utf8) {
    // Never throws: bytes that are not UTF-8 (from a compiler's output, a
    // database, a receipt) become U+FFFD, a path that names no file, so the
    // caller fails to open it rather than the program ending.
    std::string clean;
    std::string_view rest = utf8;
    while (const auto bad = first_invalid_utf8(rest)) {
        clean.append(rest.substr(0, *bad));
        clean += "\xEF\xBF\xBD";
        rest.remove_prefix(*bad + 1);
    }
    clean.append(rest);
    try {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(clean.data()), clean.size()));
    } catch (const std::exception&) {
        return fs::path("\xEF\xBF\xBD");
    }
}

std::vector<std::string> utf8_arguments(int argc, char** argv) {
    std::vector<std::string> out;
#ifdef _WIN32
    (void)argv;
    int n = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &n);
    if (wide != nullptr) {
        for (int i = 1; i < n; ++i) {
            const std::wstring_view w(wide[i]);
            const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
                                                nullptr);
            std::string s(static_cast<std::size_t>(len > 0 ? len : 0), '\0');
            if (len > 0) {
                WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
            }
            out.push_back(std::move(s));
        }
        LocalFree(wide);
        return out;
    }
#endif
    for (int i = 1; i < argc; ++i) {
        out.emplace_back(argv[i]);
    }
    return out;
}

std::expected<std::string, Error> read_file(const fs::path& path, std::size_t limit) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return std::unexpected(io_error("cannot read " + display_path(path) + ": " + ec.message()));
    }
    if (size > limit) {
        return std::unexpected(refusal(display_path(path) + " is larger than " + std::to_string(limit) +
                                       " bytes, past what Hydrogen reads"));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::unexpected(io_error("cannot open " + display_path(path)));
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (size > 0 && !in.read(bytes.data(), static_cast<std::streamsize>(size))) {
        return std::unexpected(io_error("cannot read all of " + display_path(path)));
    }
    // A file that grew while it was read is read again by no one: what was
    // asked for is what its size said, and more is a change under our feet.
    if (in.peek() != std::char_traits<char>::eof()) {
        return std::unexpected(io_error(display_path(path) + " changed while it was read"));
    }
    return bytes;
}

namespace {

std::atomic<unsigned> temp_counter{0};

unsigned process_id() {
#ifdef _WIN32
    return static_cast<unsigned>(GetCurrentProcessId());
#else
    return static_cast<unsigned>(getpid());
#endif
}

// Flush a C stream's bytes all the way to the disk.
bool flush_to_disk(std::FILE* f) {
    if (std::fflush(f) != 0) {
        return false;
    }
#ifdef _WIN32
    return _commit(_fileno(f)) == 0;
#else
    return fsync(fileno(f)) == 0;
#endif
}

std::FILE* open_for_write(const fs::path& path) {
#ifdef _WIN32
    return _wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

#ifndef _WIN32
// The directory's own entry flushed, so the rename survives a power loss.
void sync_directory(const fs::path& dir) {
    const int fd = open(dir.empty() ? "." : dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)fsync(fd);
        (void)close(fd);
    }
}
#endif

}  // namespace

std::expected<void, Error> replace_file(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    // A virus scanner, an indexer or an editor may hold either file for a
    // moment after it is written. Those three errors are waited out, eight
    // tries 25 ms to 3.2 s apart; any other error, or the same one after
    // that, is an I/O error.
    DWORD wait = 25;
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
            break;
        }
        const DWORD error = GetLastError();
        const bool transient =
            error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
        if (!transient || attempt >= 7) {
            return std::unexpected(io_error("cannot replace " + display_path(to) + " (Windows error " +
                                            std::to_string(error) + ")"));
        }
        Sleep(wait);
        wait *= 2;
    }
#else
    if (std::rename(from.c_str(), to.c_str()) != 0) {
        return std::unexpected(io_error("cannot replace " + display_path(to)));
    }
    sync_directory(to.parent_path());
#endif
    return {};
}

std::expected<void, Error> write_file_atomic(const fs::path& path, std::string_view bytes) {
    fs::path temp = path;
    temp += ".hydrogen-tmp-" + std::to_string(process_id()) + "-" + std::to_string(temp_counter.fetch_add(1));
    std::FILE* f = open_for_write(temp);
    if (f == nullptr) {
        return std::unexpected(io_error("cannot create " + display_path(temp)));
    }
    const bool written = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    const bool flushed = written && flush_to_disk(f);
    const bool closed = std::fclose(f) == 0;
    std::error_code ec;
    if (!written || !flushed || !closed) {
        fs::remove(temp, ec);
        return std::unexpected(io_error("cannot write " + display_path(temp) + " to the disk"));
    }
    if (auto r = replace_file(temp, path); !r) {
        fs::remove(temp, ec);
        return r;
    }
    return {};
}

bool is_link(const fs::path& path) {
#ifdef _WIN32
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    std::error_code ec;
    return fs::is_symlink(fs::symlink_status(path, ec));
#endif
}

bool stdin_is_terminal() {
#ifdef _WIN32
    const HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    return GetFileType(h) == FILE_TYPE_CHAR;
#else
    return isatty(STDIN_FILENO) == 1;
#endif
}

std::expected<fs::path, Error> self_executable() {
#ifdef _WIN32
    std::wstring buf(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) {
        return std::unexpected(io_error("cannot find this program's executable"));
    }
    buf.resize(n);
    return fs::path(buf);
#else
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return std::unexpected(io_error("cannot find this program's executable"));
    }
    return p;
#endif
}

}  // namespace hydrogen
