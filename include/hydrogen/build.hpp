#pragma once

// The compiler as an oracle: `hydrogen check <dir> --build <compile_commands>`.
//
// Hydrogen has no C or C++ front end, and does not guess at one. With a
// build, it asks the project's own compiler -- GCC or Clang, as the
// compilation database names them -- and holds every fix to what the
// compiler says, before and after:
//
//   1. The checked directory is copied to a shadow tree in the temporary
//      directory (not .git, not links, not the build directory when it is
//      inside), and every unit of the database whose source is inside the
//      directory is compiled there, as the database says, but with paths
//      into the directory moved to the copy, the object and dependency files
//      Hydrogen's own, -g0 (so line and column tables do not count), the
//      compiler's machine-readable fix-its, no colour, and on Windows with
//      Clang -mno-incremental-linker-compatible (else the object carries a
//      time stamp). SOURCE_DATE_EPOCH is fixed. Units are compiled in
//      parallel; results are kept in database order.
//   2. Each compiler diagnostic in a checked file becomes a finding:
//        HC001 compiler-error    an error. Reported, or repaired when its
//                                fix-it is on the repair list below.
//        HC002 compiler-warning  a warning carrying a fix-it of its own (not
//                                on a note, where a compiler puts
//                                alternatives). Fixed only when every unit
//                                compiles before.
//      A warning with no fix-it is the compiler's opinion, not something
//      Hydrogen can decide: it is counted, not judged. Diagnostics in files
//      outside the check are shown, and are no part of the outcome. One
//      diagnostic seen from many units is one finding; when those units
//      disagree about its fix-it, it has none.
//   3. Before anything is written, the fixed files are put in the shadow
//      tree and the units that read them are compiled again:
//        - every unit that compiled before must compile to an object
//          byte-identical to its object before: the fix changed no code;
//        - every file's findings, analysed again with the build's, must be
//          the ones it had less the ones fixed: a repair's error is gone and
//          no new one has appeared.
//      Any of these failing refuses the run and changes no file.
//
// The repair list (HC001, code that does not compile, so there is no object
// before to compare; each is labelled a repair and asked about alone):
//   semicolon  `;` inserted where the compiler says one is missing, only
//              before `}` or after a class, struct, union or enum definition;
//   typename   `typename ` before a dependent type name;
//   template   `template ` before a dependent template name (Clang: GCC's
//              fix-it leaves out the space);
//   arrow      `.` made `->` on a pointer;
//   dot        `->` made `.` on an object;
//   include    `#include <header>` for a standard header, from GCC's note,
//              at the start of a line, in the file's own newline.
//
// Refused, with the reason: a database that cannot be read, a response file
// (`@file`), an MSVC-style driver (cl, clang-cl), a unit that is not a
// compile to an object (no -c), a compiler that is neither GCC nor Clang, a
// unit that fails with no diagnostic Hydrogen can place, a unit past its
// time, a unit that reads a checked file from the real tree rather than the
// copy, and a tree larger than 2 GiB.
//
// `hydrogen verify` does not build again: it checks a receipt's files and
// digest, and records the build only as the receipt has it.

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/engine.hpp"
#include "hydrogen/error.hpp"

namespace hydrogen {

// ---------------------------------------------------------------- the database

struct CompileCommand {
    std::filesystem::path directory;  // absolute
    std::filesystem::path file;       // absolute, normalized
    std::vector<std::string> args;    // argv, the compiler first
};

// Every entry of a compile_commands.json: `arguments` when it has them, else
// `command` split as the platform's own shell would (Windows rules on
// Windows, POSIX shell quoting elsewhere).
std::expected<std::vector<CompileCommand>, std::string> parse_compile_commands(std::string_view text);

// A command line split into arguments: as CommandLineToArgvW does, and as a
// POSIX shell does for quotes and backslashes (no expansion of any kind:
// `$`, a backquote or a glob refuses, since what they mean is the shell's).
std::vector<std::string> split_windows_command(std::string_view command);
std::expected<std::vector<std::string>, std::string> split_posix_command(std::string_view command);

// ---------------------------------------------------------------- the compiler

enum class CompilerKind { gcc, clang };

struct Toolchain {
    CompilerKind kind = CompilerKind::gcc;
    std::string version;  // the first line of --version
    std::string target;   // -dumpmachine
};

// Which compiler `--version` names, or nothing when it is neither.
std::optional<CompilerKind> compiler_kind(std::string_view version_output);

// ---------------------------------------------------------------- diagnostics

struct FixIt {
    std::string file;  // as the compiler printed it
    std::uint32_t l1 = 0, c1 = 0, l2 = 0, c2 = 0;  // half-open, 1-based, byte columns
    std::string text;
};

struct Diagnostic {
    std::string file;               // empty when the compiler gave no place
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::string severity;           // error, fatal error, warning, note
    std::string message;            // without the trailing [-Wflag]
    std::string option;             // the flag in brackets, if any
    std::vector<FixIt> fixits;      // the fix-it lines after this one
    std::size_t parent = SIZE_MAX;  // a note's error or warning
};

// GCC's and Clang's diagnostics, in the forms -fdiagnostics-parseable-fixits
// gives: `file:line:col: severity: message [-Wflag]`, then `fix-it:` lines.
// Snippets, "In file included from", "In function" and the totals are passed
// by. Line ends may be CR LF.
std::vector<Diagnostic> parse_diagnostics(std::string_view text);

// A fix-it's place as an edit of src, or nothing when it is not inside src
// (past a line's end, or src has a lone CR, which compilers count as a
// newline and Hydrogen would count differently).
std::optional<Edit> fixit_edit(std::string_view src, const FixIt& fixit);

// The files a make-style dependency file names (as -MD writes them).
std::vector<std::string> parse_depfile(std::string_view text);

// ---------------------------------------------------------------- repairs

// The repair HC001 makes from an error and its fix-it, or why there is none.
// next_token_brace: whether the first token after the insertion is `}`.
struct RepairChoice {
    std::string id;     // empty: no repair
    std::vector<Edit> edits;
    std::string why_not;
};
RepairChoice choose_repair(std::string_view src, const Diagnostic& error, std::span<const Diagnostic* const> notes,
                           CompilerKind kind);

// ---------------------------------------------------------------- the build

// ---------------------------------------------------------------- clang-tidy
//
// With --tidy as well: clang-tidy run over every unit in the shadow tree,
// through a compilation database of the shadow commands (Hydrogen's own
// additions taken off), with the project's .clang-tidy (the one above the
// tree, if any, put above the copy), `--header-filter=.*` and
// `--warnings-as-errors=-*`. Its exported fixes are read (yaml.hpp):
//   HX001 tidy  a diagnostic of a check that carries replacements of its own
//               (a note's are alternatives, and are not taken). Fixed only
//               when every unit compiles and clang-tidy read every unit
//               without an error, and held, as every fix is, to the objects.
// clang-diagnostic-* are the compiler's, left to HC001 and HC002; a
// diagnostic with no replacement is counted, not judged.

struct TidyReplacement {
    std::string file;
    std::uint64_t offset = 0, length = 0;  // bytes
    std::string text;
};

struct TidyDiagnostic {
    std::string name;     // the check, e.g. modernize-use-nullptr
    std::string message;
    std::string file;     // empty when it has no place
    std::uint64_t offset = 0;
    std::string level;    // Warning, Error, Remark
    std::vector<TidyReplacement> replacements;  // the diagnostic's own, not its notes'
};

// A --export-fixes document, or why it is not one Hydrogen reads.
std::expected<std::vector<TidyDiagnostic>, std::string> parse_tidy_export(std::string_view yaml);

// A replacement as an edit of src: nothing when it is past the end, splits a
// CR LF or a UTF-8 sequence, or its text is not UTF-8.
std::optional<Edit> tidy_edit(std::string_view src, const TidyReplacement& r);

// clang-tidy's version line ("LLVM version 23.1.3"), or nothing when
// --version does not show clang-tidy's.
std::optional<std::string> tidy_version(std::string_view version_output);

struct TidyResult {
    std::string file;  // the unit's source, relative to the root
    bool ran = false;
    bool timed_out = false;
    int exit_code = 0;
    std::vector<TidyDiagnostic> diagnostics;
    std::string output;
};

struct UnitResult {
    std::string file;            // the unit's source: relative to the root, forward slashes
    bool ran = false;            // compiled in this pass (or carried over)
    bool compiled = false;       // exit 0 and an object
    bool timed_out = false;
    std::string object_sha256;   // when compiled
    std::vector<Diagnostic> diagnostics;
    std::vector<std::string> deps;  // as the dependency file names them
    std::string output;          // what the compiler printed
};

struct BuildFinding {
    std::string file;  // relative to the root
    Finding finding;
};

struct BuildSummary {
    std::vector<BuildFinding> findings;    // in checked files, in order of file, line
    std::vector<std::string> outside;      // diagnostics in other files, as lines to show
    std::size_t unjudged_warnings = 0;     // warnings with no fix-it
    std::vector<std::string> refusals;     // units that failed with nothing to place, or ran past their time
    std::size_t compiled = 0, failed = 0;
    std::size_t left_to_compiler = 0;      // clang-tidy: clang-diagnostic-*, the compiler's
    std::size_t tidy_errors = 0;           // clang-tidy: units it could not read without an error
};

class Build {
public:
    // The database read, the compilers asked who they are, the shadow tree
    // made. targets: the checked files, relative to root.
    static std::expected<std::unique_ptr<Build>, Error> open(const std::filesystem::path& root,
                                                             const std::filesystem::path& compile_commands);
    ~Build();
    Build(const Build&) = delete;
    Build& operator=(const Build&) = delete;

    // Every unit compiled (when only is empty), or the units given.
    std::expected<std::vector<UnitResult>, Error> compile(const std::vector<bool>& only = {});

    // A file of the shadow tree given new bytes.
    std::expected<void, Error> put(const std::string& rel, std::string_view bytes);

    // The units that must be compiled again after the files changed: those
    // that read one, and those that did not compile.
    std::vector<bool> affected(const std::vector<UnitResult>& before, const std::set<std::string>& changed) const;

    // The findings in the checked files, from units' results.
    BuildSummary summarize(const std::vector<UnitResult>& results, const std::map<std::string, std::string>& sources,
                           const std::set<std::string>& disabled) const;

    const Toolchain& toolchain() const { return tool_; }
    const std::filesystem::path& build_dir() const { return build_dir_; }
    bool build_dir_inside() const { return build_dir_inside_; }
    std::size_t units() const { return units_.size(); }
    std::string compile_commands_path() const;

    // clang-tidy made ready: asked who it is, its database written, the
    // project's configuration found. Its version line.
    std::expected<std::string, Error> open_tidy(const std::string& program);

    // clang-tidy run over every unit (when only is empty), or the units given.
    std::expected<std::vector<TidyResult>, Error> tidy(const std::vector<bool>& only = {});

    // The HX001 findings in the checked files. units: the compile results
    // the tidy results go with (a fix needs every unit compiled).
    BuildSummary summarize_tidy(const std::vector<TidyResult>& results, const std::vector<UnitResult>& units,
                                const std::map<std::string, std::string>& sources,
                                const std::set<std::string>& disabled) const;

    // The directories the first unit's compiler searches for <headers>, in
    // its order, as its -E -v lists them.
    std::expected<std::vector<std::filesystem::path>, Error> system_include_dirs() const;

    // A path the compiler printed, relative to the root, or empty when it is
    // not in the tree.
    std::string rel_of(std::string_view path) const { return relative_in_shadow(path); }

    // A unit's file, for messages and the receipt.
    const std::string& unit_file(std::size_t i) const { return units_[i].rel; }

    struct Unit {
        std::string rel;                  // its source, relative to the root
        std::vector<std::string> argv;    // as run in the shadow tree
        std::vector<std::string> tidy_argv;  // as clang-tidy reads it: Hydrogen's additions taken off
        std::filesystem::path cwd;
        std::filesystem::path object;
        std::filesystem::path depfile;
    };

private:
    Build() = default;
    std::string relative_in_shadow(std::string_view path) const;

    std::filesystem::path root_;
    std::filesystem::path shadow_base_;  // removed with the Build
    std::filesystem::path shadow_;       // the copy of root
    std::filesystem::path build_dir_;
    std::filesystem::path compdb_;
    bool build_dir_inside_ = false;
    Toolchain tool_;
    std::vector<Unit> units_;
    std::string tidy_program_;
};

// Moving a unit's command to the shadow tree: exposed for the tests.
// Returns argv to run, or why the command is refused.
std::expected<std::vector<std::string>, std::string> shadow_command(
    const CompileCommand& cmd, const std::filesystem::path& root, const std::filesystem::path& shadow,
    const std::filesystem::path& build_dir, const Toolchain& tool, const std::filesystem::path& object,
    const std::filesystem::path& depfile);

// Whether p is inside dir (or is dir), comparing as the platform does (case
// ignored on Windows), after both are made absolute and normal.
bool path_inside(const std::filesystem::path& p, const std::filesystem::path& dir);

}  // namespace hydrogen
