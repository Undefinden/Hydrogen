#pragma once

// The receipt: one canonical JSON document per run, `.hydrogen-receipt.json`,
// in the directory checked (or the checked file's directory).
//
// Canonical means the same run gives the same bytes: fixed key order, two
// spaces of indentation, LF line ends, files in byte order of their paths,
// no time and no host in it. Its last member, "digest", is the SHA-256 of
// every byte before that member's line, so any change to the receipt is
// seen. A digest is integrity, not authorship: it shows the receipt is the
// one written, not who wrote it.
//
// Each file's "sha256" is of its bytes as the run left them, after any
// change it applied.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "hydrogen/error.hpp"

namespace hydrogen {

struct ReceiptFinding {
    std::string rule;
    std::string key;
    std::uint32_t line = 0;
    std::string message;
    std::string decision;   // accepted, accepted-everytime, denied, changes-requested,
                            // no-answer, not-asked, no-fix, suppressed
    std::string kind;       // fix, repair (a compiler's mend of code that does not
                            // compile, see build.hpp), or report (no change offered)
};

struct ReceiptFile {
    std::string path;       // relative to the receipt's directory, forward slashes
    std::string sha256;
    std::string status;     // clean, resolved, unresolved
    std::vector<ReceiptFinding> findings;
};

// A unit of a --build run: its object before and after, each a SHA-256, or
// "failed" (it did not compile), or "not-built" (after: nothing it reads
// changed, so it was not compiled again).
struct ReceiptUnit {
    std::string file;
    std::string before;
    std::string after;
};

// What --build ran: the database, the compiler, and every unit.
struct ReceiptBuild {
    std::string compile_commands;
    std::string compiler;  // gcc or clang
    std::string version;   // the first line of its --version
    std::string target;    // its -dumpmachine
    std::string tidy;      // clang-tidy's version line ("LLVM version 23.1.3"), or empty without --tidy
    std::vector<ReceiptUnit> units;
};

struct Receipt {
    std::string version;            // Hydrogen's
    std::string target;             // as given on the command line
    std::set<std::string> disabled; // rules not run
    bool all_branches = false;      // --all-branches
    std::optional<ReceiptBuild> build; // --build
    std::string outcome;            // clean, resolved, unresolved, refused
    int exit_code = 0;
    std::string refusal_file;       // when refused
    std::uint32_t refusal_line = 0;
    std::string refusal_reason;
    std::vector<ReceiptFile> files; // sorted by path
};

inline constexpr const char* receipt_name = ".hydrogen-receipt.json";

// The receipt's canonical text, digest included.
std::string serialize(const Receipt& receipt);

// The receipt in text, its digest checked; or why it is not one (exit 2).
std::expected<Receipt, Error> parse_receipt(std::string_view text);

// The receipt written atomically to path.
std::expected<void, Error> write_receipt(const std::filesystem::path& path, const Receipt& receipt);

}  // namespace hydrogen
