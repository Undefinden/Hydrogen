#pragma once

// Running another program -- a compiler, clang-tidy -- and collecting what
// it says. No shell is involved: the program and its arguments are passed
// as they are, so nothing in a path or an option is ever read as shell
// syntax. Its output goes to files, not pipes, so a program that writes a
// great deal to both streams cannot stall waiting for a reader.
//
// On Windows: CreateProcessW, in a job object that ends the program and
// anything it started when it runs past its time. Elsewhere: posix_spawnp
// (untested: Hydrogen is built and tested on Windows).

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "hydrogen/error.hpp"

namespace hydrogen {

struct ProcessResult {
    int exit_code = -1;
    bool timed_out = false;
    std::string out;  // standard output, every byte
    std::string err;  // standard error, every byte
};

struct ProcessSpec {
    std::vector<std::string> argv;  // argv[0] is the program: a path, or a name looked up on PATH
    std::filesystem::path cwd;      // empty: Hydrogen's own
    std::vector<std::pair<std::string, std::string>> env;  // set in the child, over its inherited environment
    std::chrono::milliseconds timeout{std::chrono::minutes(10)};
    std::filesystem::path scratch;  // where the output files go; empty: the system's temporary directory
};

// The program run to its end, or ended at its time. An error only when it
// could not be started or its output could not be read.
std::expected<ProcessResult, Error> run_process(const ProcessSpec& spec);

// argv as one Windows command line, quoted as CommandLineToArgvW and the C
// runtime read it back: exposed for the tests.
std::string windows_command_line(const std::vector<std::string>& argv);

}  // namespace hydrogen
