#pragma once

// `hydrogen repair <dir> --build <compile_commands>`: every compile error the
// project's own compiler reports in the tree, found, and repaired where a
// repair can be shown to work.
//
// No list of errors is fixed in advance. Each error the compiler reports is
// classified by its message with what varies taken out (diagnostic_class),
// and every class is treated alike:
//
//   1. Candidates. Every source of a possible repair is asked, best first:
//        fixit           the error's own fix-it
//        note-fixit      a fix-it on one of its notes (each an alternative)
//        suggestion      a name the message or a note quotes, put in place of
//                        the name at the error ("did you mean", "suggested
//                        alternative" -- read from the quoting, not the words)
//        named-header    `#include` of a header a note or the message quotes
//        project-header  `#include` of a header in the tree that declares the
//                        name at the error (a lexical index of the tree)
//        system-header   `#include <h>` of a toolchain header that declares it:
//                        its include directories, from the compiler's -E -v
//        typo            a name of the file or the tree within a small edit
//                        distance of the name at the error, or a file of the
//                        tree for a header path that is not found
//        token           one token inserted, deleted or swapped where the
//                        error is, or at the end of the token before it
//      A source may be wrong: none is trusted, every candidate is checked.
//   2. Verification. Each candidate is put in the shadow tree and every unit
//      that reads the file is compiled again. It holds only if:
//        - the error it was made for is gone;
//        - no error is new before it (positions carried through its edits);
//        - every new error is after it in its file (a fix lets the compiler
//          read on), or, for a header, in a file that includes it
//          (judge_candidate);
//        - every unit that compiled before the run still compiles, to an object
//          byte-identical to its object before the run.
//      The file is put back; the next candidate is tried.
//   3. Choice (choose_candidate). Held candidates are ranked by errors left,
//      warnings added, source (in the order above), bytes changed, and the
//      order they were made; but a token Hydrogen guessed that shows new
//      errors comes last where the compiler has a fix of its own that shows
//      none and adds no warning, as a wrong token can end the compiler's
//      reading early and leave fewer errors. The best is unambiguous when every other
//      candidate as good in errors and warnings gives the same tokens (white
//      space aside where it parts no tokens), or the best is the compiler's
//      own (fixit, note-fixit, suggestion) and every different one is a
//      lesser source. Otherwise the repair is ambiguous: --fix leaves it,
//      --fix=best takes the best and says so, and asking shows every held
//      candidate to choose from (see interact.hpp for the loop and its
//      commands).
//   4. The loop. A taken repair stays in the shadow tree and the next error is
//      taken, until none is left, none left can be repaired, or the rounds
//      run out. Then every unit is compiled once more, the same object rule
//      checked, and only then are the files written, each atomically, the
//      originals kept for `hydrogen undo`. Taken without asking (--fix, accept
//      all), a token edit must also leave fewer errors.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/build.hpp"
#include "hydrogen/engine.hpp"
#include "hydrogen/error.hpp"

namespace hydrogen {

// A message with what varies between occurrences taken out: each quoted part
// becomes '_' and each run of digits N. "'x' was not declared in this scope"
// and "'y' was not declared in this scope" are one class.
std::string diagnostic_class(std::string_view message);

// The quoted parts of a message, in order: 'x' and "x".
std::vector<std::string> quoted_parts(std::string_view message);

// The byte offset of a 1-based line and byte column, or nothing when it is
// not in src (or src has a lone CR, which compilers count as a newline).
std::optional<std::size_t> offset_of(std::string_view src, std::uint32_t line, std::uint32_t column);

// The edit distance of a and b (insertions, deletions, substitutions and
// swaps of neighbours), or cap + 1 when it is more than cap.
std::size_t edit_distance(std::string_view a, std::string_view b, std::size_t cap);

// Whether a and b are the same bytes once white space is taken out: two
// repairs that differ only in where a space goes are one repair.
bool same_tokens(std::string_view a, std::string_view b);

// What the tree declares and names, read lexically (comments and literals
// passed by). An index for making candidates, never for judging them.
class ProjectIndex {
public:
    void add(const std::string& rel, std::string_view src);
    // The headers that declare name, sorted.
    std::vector<std::string> declaring(std::string_view name) const;
    // Every identifier of a file, and every name the tree declares.
    std::vector<std::string> names_for(const std::string& rel) const;
    std::vector<std::string> files() const;

private:
    std::map<std::string, std::set<std::string>> declared_in_;  // name -> headers
    std::map<std::string, std::set<std::string>> idents_;       // file -> identifiers
};

// The toolchain's headers: the top-level ones of its include directories
// (<vector>, <stdio.h>), every file they reach through #include, and what each
// file declares. Read lexically; for making candidates, never for judging.
class SystemHeaders {
public:
    // Every top-level header of dirs and what it reaches, read from disk.
    void load(const std::vector<std::filesystem::path>& dirs);
    // A file by its name under an include directory ("vector",
    // "bits/stl_vector.h"); top: directly in one. Then finish().
    void add(const std::string& name, std::string_view text, bool top);
    void finish();
    // The top-level headers that declare name: the one named for it (vector,
    // stdio.h) alone when there is one; else each minimal one (no other that
    // declares it is among the files it reaches), fewest #include steps to
    // the declaration first, then fewest files reached.
    std::vector<std::string> declaring(std::string_view name) const;
    std::size_t files() const { return includes_.size(); }

private:
    std::map<std::string, std::vector<std::string>> includes_;  // file -> files it includes
    std::map<std::string, std::set<std::string>> declared_in_;  // name -> files
    std::set<std::string> top_;
    std::map<std::string, std::set<std::string>> reach_;  // top-level header -> files it reaches, itself too
};

// An error to repair, its places relative to the root.
struct RepairTarget {
    std::string file;
    std::uint32_t line = 0, column = 0;
    std::string severity;
    std::string message;
    std::vector<FixIt> fixits;       // file: relative to the root
    std::vector<Diagnostic> notes;   // file and fix-its' files: relative to the root
};

enum class Origin { fixit = 0, note_fixit, suggestion, named_header, project_header, system_header, typo, token };
std::string_view origin_name(Origin o);

struct RepairCandidate {
    std::string file;  // relative to the root
    std::vector<Edit> edits;
    Origin origin = Origin::token;
    std::string description;
};

// Every candidate for t, best source first, at most limit. Each is inside a
// file of sources, its edits apart, changing something, with the file's own
// newline, making or breaking no trigraph.
std::vector<RepairCandidate> generate_candidates(const RepairTarget& t,
                                                 const std::map<std::string, std::string>& sources,
                                                 const ProjectIndex& index, std::size_t limit,
                                                 const SystemHeaders* system = nullptr);

// An error where the compiler put it: file relative to the root, or "(unit)"
// for a unit that failed with no error in a file.
struct PlacedError {
    std::string file;
    std::uint32_t line = 0, column = 0;
    std::string message;
};

// Whether a candidate holds, judged from the errors before it (was) and with
// it (now). Positions in the candidate's file are carried through its edits.
// It holds when the target error is gone, no error is new before the target,
// and every new error is after the target in its file (a fix lets a compiler
// read on, and what it reads may be wrong too) or, for a candidate in a
// header, in a file that includes it. unmasked: the new errors.
struct Judgement {
    bool holds = false;
    std::size_t unmasked = 0;
    std::string why;  // when it does not hold
};
Judgement judge_candidate(const RepairTarget& target, const RepairCandidate& candidate, std::string_view before,
                          const std::vector<PlacedError>& was, const std::vector<PlacedError>& now);

struct VerifiedCandidate {
    RepairCandidate candidate;
    std::size_t errors_after = 0;    // errors in the tree with it
    std::size_t warnings_added = 0;  // warnings more frequent than before
    std::string bytes_before;        // its file without it
    std::string bytes_after;         // its file with it
    std::size_t unmasked = 0;        // new errors after the target
};

struct CandidateChoice {
    std::vector<std::size_t> order;  // the verified candidates, best first
    bool ambiguous = false;
    std::string why;
};

CandidateChoice choose_candidate(const std::vector<VerifiedCandidate>& verified);

// ---------------------------------------------------------------- the loop

enum class RepairMode {
    ask,       // each repair asked about (see interact.hpp)
    fix,       // --fix: unambiguous repairs taken
    fix_best,  // --fix=best: the best taken, ambiguous or not
    report,    // --no-input, or no terminal: found, tried and shown; nothing taken
};

struct RepairOptions {
    RepairMode mode = RepairMode::ask;
    std::size_t candidates = 16;  // tried per error
    std::size_t max_rounds = 64;  // errors taken up in all
};

struct RepairRecord {
    RepairTarget target;
    std::string cls;
    std::size_t generated = 0;
    std::vector<VerifiedCandidate> verified;
    CandidateChoice choice;
    std::optional<std::size_t> taken;  // index into verified
    // auto        taken by --fix, or by accept all
    // best        ambiguous, taken by --fix=best
    // accepted    taken by yes or pick N
    // denied      left by no
    // undone      taken, then taken back by undo
    // no-fix      no candidate held
    // not-asked   --no-input, or the loop was finished before it
    // ambiguous   left by --fix: candidates that differ hold equally well
    // no-progress left by --fix: its best is a token edit that leaves as many errors
    std::string decision;
    std::string source_before;      // its file when it was taken up
    std::size_t errors_before = 0;  // in the tree when it was taken up
    std::map<std::string, std::size_t> rejected;  // why candidates did not hold, and how many
};

struct RepairOutcome {
    std::map<std::string, std::string> sources;  // the tree after
    std::vector<RepairRecord> records;
    std::vector<UnitResult> baseline;  // every unit before the run
    std::vector<UnitResult> final;     // every unit after, compiled once more
    std::size_t errors_before = 0, errors_after = 0;
    std::set<std::string> files_with_errors;  // checked files with an error after
    std::map<std::string, std::pair<std::size_t, std::size_t>> classes;  // class -> repairs taken, errors left
    bool quit = false;  // the person quit: nothing is to be written
};

// What the person asked for at a repair.
struct RepairReply {
    enum class Kind { take, leave, undo, accept_all, finish, quit };
    Kind kind = Kind::leave;
    std::size_t index = 0;  // take: into record.choice.order
};

// Asked at every repair with a candidate when the mode is ask. so_far: the
// records before this one; can_undo: whether a repair taken can be taken
// back. A reply of undo is given only when can_undo.
using RepairAsk = std::function<RepairReply(const RepairRecord& record, const std::vector<RepairRecord>& so_far,
                                            bool can_undo)>;

// The errors of results in the checked files, one per place and message.
std::vector<RepairTarget> repair_targets(const Build& build, const std::vector<UnitResult>& results,
                                         const std::map<std::string, std::string>& sources);

std::expected<RepairOutcome, Error> run_repair(Build& build, std::map<std::string, std::string> sources,
                                               const RepairOptions& options, const RepairAsk& ask);

}  // namespace hydrogen
