#pragma once

// Exit codes and the error every fallible operation returns. Nothing in
// Hydrogen throws across a module boundary: failures travel as
// std::expected<T, Error>, and main turns the code into the process's exit.

#include <string>
#include <utility>

namespace hydrogen {

enum class Exit : int {
    clean = 0,     // every check passed
    resolved = 1,  // there were findings, and every one was fixed by an accepted change
    refused = 2,   // unproven, refused, ambiguous, or a finding left unresolved
    io = 3,        // I/O, file system, or command-line usage
};

struct Error {
    Exit code;
    std::string message;
};

inline Error io_error(std::string message) { return Error{Exit::io, std::move(message)}; }
inline Error refusal(std::string message) { return Error{Exit::refused, std::move(message)}; }

}  // namespace hydrogen
