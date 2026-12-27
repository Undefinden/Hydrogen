#pragma once

// The few things the standard library cannot do portably, done with the
// operating system's own calls: flushing a file to the disk, replacing a file
// in one step, asking whether a person is at the keyboard, and finding this
// program's own executable.

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/error.hpp"

namespace hydrogen {

// Every byte of the file. A file past limit bytes is refused (exit 2): it is
// past what Hydrogen promises to read, not an I/O failure.
std::expected<std::string, Error> read_file(const std::filesystem::path& path, std::size_t limit);

// The bytes written to a temporary file beside path, flushed to the disk,
// and renamed over path in one step: a reader sees the old file or the new
// one, never part of either. The temporary file is removed on any failure.
std::expected<void, Error> write_file_atomic(const std::filesystem::path& path, std::string_view bytes);

// from renamed over to in one step, replacing it if it exists.
std::expected<void, Error> replace_file(const std::filesystem::path& from, const std::filesystem::path& to);

// Whether standard input is a terminal, where a person can answer.
bool stdin_is_terminal();

// Whether path is a link of any kind, itself: a symbolic link, or on Windows
// any reparse point -- a junction too, which the standard library may not
// call a link. A walk does not follow one, so a link back to a parent
// cannot make it endless.
bool is_link(const std::filesystem::path& path);

// This program's executable.
std::expected<std::filesystem::path, Error> self_executable();

// A path as UTF-8 with forward slashes: how every path is shown and recorded.
std::string display_path(const std::filesystem::path& path);

// The command line's arguments as UTF-8, the program's name left out. On
// Windows they are read as Windows keeps them, in UTF-16, since argv there is
// in the ANSI code page and loses any character outside it.
std::vector<std::string> utf8_arguments(int argc, char** argv);

// Where s stops being UTF-8 (an overlong form, a surrogate, past U+10FFFF,
// a sequence cut short), or nothing.
std::optional<std::size_t> first_invalid_utf8(std::string_view s);

// A UTF-8 string as a path; bytes that are not UTF-8 become U+FFFD.
std::filesystem::path utf8_path(std::string_view utf8);

}  // namespace hydrogen
