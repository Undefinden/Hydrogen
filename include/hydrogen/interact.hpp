#pragma once

// How `hydrogen repair` shows repairs and talks with the person running it,
// in clang-tidy's style.
//
// A repair is shown as clang shows a diagnostic and its fix-it:
//
//   src/main.cpp:14:14: error: request for member 'x' in 'p', ... [repair 5]
//      14 |     return p.x + helper(p->y);
//         |              ^
//   src/main.cpp:14:13: note: [1] token: '.' made '->', as quoted; errors 2 -> 1, warnings +0 [hydrogen-repair-token]
//      14 |     return p.x + helper(p->y);
//         |             ^
//         |             ->
//
// The line with its number in a gutter, ^~~~ under what is replaced (^ alone
// where text goes in), and the new text below it. Tabs are shown as spaces
// to the next multiple of 8, so the marks stay under their bytes; a byte that
// does not print is shown as <XX>.
//
// The commands, one per line, spaces round them and case aside:
//
//   yes, y        take the repair shown (refused when the repair is ambiguous)
//   no, n         leave this error
//   pick N        take candidate N
//   undo          take back the last repair taken; again for the one before
//   accept all    take every unambiguous repair from here; ambiguous ones are
//                 still asked
//   diff          every candidate as a unified diff
//   why           what was tried and why each refused candidate was refused
//   list          the decisions so far
//   finish        stop asking; check the tree, then ask before writing
//   quit          write nothing (asked twice when repairs were taken)
//   help, ?       the commands
//
// Nothing is guessed: no prefixes, a bare number does nothing, an empty line
// does nothing. The end of input is quit. Files are written only after the
// word `write`, typed on its own when the loop ends.

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/build.hpp"
#include "hydrogen/engine.hpp"
#include "hydrogen/repair.hpp"

namespace hydrogen {

// The line of src at a place, with ^ under the column, in clang's layout.
std::string render_place(std::string_view src, std::uint32_t line, std::uint32_t column);

// Edits of src in clang's fix-it layout, at most max_lines lines (0: all);
// when cut, a last line says how many more there are.
std::string render_fixit(std::string_view src, std::span<const Edit> edits, std::size_t max_lines = 0);

// A record as clang-tidy would show it: its error, what was tried, and every
// candidate that held with its fix-it. details: why each refused candidate
// was refused, and fix-its uncut.
std::string render_record(const RepairRecord& record, std::size_t number, bool details);

enum class Command { yes, no, pick, undo, accept_all, diff, why, list, finish, quit, help, empty, unknown };

struct ParsedCommand {
    Command command = Command::unknown;
    std::size_t pick = 0;  // pick N
    std::string hint;      // for unknown: what was meant, when it can be told
};

ParsedCommand parse_command(std::string_view line);

// The answer to "write the files?": only the word write writes.
enum class WriteAnswer { write, quit, empty, unknown };
WriteAnswer parse_write_answer(std::string_view line);

// ---------------------------------------------------------------- clang-tidy's export

// A diagnostic of an --export-fixes document. Paths are absolute.
struct ExportedFix {
    std::string name;
    std::string message;
    std::string file;
    std::uint64_t offset = 0;
    std::vector<TidyReplacement> replacements;
};

// The document clang-tidy --export-fixes writes and clang-apply-replacements
// reads; or why it cannot be written (a replacement that is not UTF-8).
std::expected<std::string, std::string> export_fixes_yaml(const std::vector<ExportedFix>& fixes);

// Edits made one set after another (each set of the text the ones before it
// left) as one set of the original: apply_edits(original, result) is the
// text the last set leaves. Edits that touch or overlap an earlier one are
// joined with it.
std::vector<Edit> compose_edits(std::string_view original, const std::vector<std::vector<Edit>>& steps);

}  // namespace hydrogen
