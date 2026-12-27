#pragma once

// `hydrogen update`: the newest release named by the document the build was
// configured with (HYDROGEN_UPDATE_URL), checked and installed in place.
//
// 1. GET that document. It has the form of GitHub's "latest release": a
//    tag_name, and assets with a name and a browser_download_url.
// 2. Its tag must be a version, vX.Y.Z or X.Y.Z; not newer than this build
//    means nothing to do.
// 3. The release must have the asset for this platform and, beside it, the
//    same name with `.sha256`: a file whose first 64 characters are the
//    asset's SHA-256 in hex. Both must be release downloads of the GitHub
//    repository the build was configured with (HYDROGEN_UPDATE_REPO), so
//    whoever holds only the document's host cannot name another download.
// 4. Both are downloaded; the asset's digest must be the one the checksum
//    file names, and it must be an executable of this platform's kind.
// 5. The executable is replaced in one step, the old one kept beside it as
//    `.old`, and put back if the replacement fails.
//
// The checksum comes from the same release as the asset, so it shows the
// download arrived as published, not that the publisher is who they say.
// HTTPS is the operating system's: WinHTTP on Windows. Elsewhere the C++
// standard library has no HTTPS, and update refuses (exit 2).

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "hydrogen/error.hpp"

namespace hydrogen {

struct Version {
    unsigned major = 0, minor = 0, patch = 0;
    auto operator<=>(const Version&) const = default;
};

// vX.Y.Z or X.Y.Z, each part decimal with no leading zero; or nothing.
std::expected<Version, std::string> parse_version(std::string_view text);

// The asset this platform installs: `hydrogen-windows-x86_64.exe` and the
// like.
std::string_view platform_asset();

// The update, in steps that take bytes and do no I/O but the last, so each
// can be tested without a network. run_update fetches what they need.

struct Release {
    std::string tag;
    Version version;
    std::string asset_url;      // under release_downloads(repo)
    std::string checksum_url;   // the same
};

// Where a GitHub repository's release downloads are, for owner/name:
// https://github.com/<repo>/releases/download/
std::string release_downloads(std::string_view repo);

// The release a "latest release" document describes, when it is newer than
// current; nothing when it is not; a refusal when the document is not one,
// its tag is no version, it lacks the asset or its checksum, or either is not
// that tag's own download under downloads.
std::expected<std::optional<Release>, Error> choose_release(std::string_view release_json, const Version& current,
                                                            std::string_view asset, std::string_view downloads);

// The SHA-256 a checksum file names: its first 64 characters, in hex,
// lowercased; or a refusal.
std::expected<std::string, Error> parse_checksum(std::string_view text);

// Whether downloaded bytes are the asset: the SHA-256 the checksum named, and
// an executable of this platform's kind.
std::expected<void, Error> check_download(std::string_view binary, std::string_view want_sha256);

// binary installed over self in one step, the old executable kept as
// `<self>.old` and put back if the step fails. The path of the old one.
std::expected<std::filesystem::path, Error> install_binary(const std::filesystem::path& self,
                                                           std::string_view binary);

// Run the update; check_only reports without installing. The message says
// what was done.
std::expected<std::string, Error> run_update(bool check_only);

}  // namespace hydrogen
