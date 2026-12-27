#pragma once

// The rule engine. Every rule has an exact condition under which it applies
// and, inside it, a verdict that is a fact about the bytes, never a guess. A
// construct a rule cannot judge exactly is outside that rule, not a finding.
// What no rule can read at all is a refusal (exit 2).
//
// Header guards, for headers (.h .hh .hpp .hxx .h++):
//   HG001 missing-guard        no #pragma once anywhere, and no `#ifndef X`
//                              (or `#if !defined X`) with a `#define X`
//                              anywhere inside it: no include guard of either
//                              kind, at any depth. No fix: some headers are
//                              meant to be included more than once (libstdc++'s
//                              bits/stdexcept_throw.h is), and only the writer
//                              knows. A comment saying `hydrogen:` `no-guard`
//                              marks such a header.
//   HG002 reserved-guard-name  an include guard -- `#ifndef X` outside every
//                              conditional, whose first directive inside is
//                              `#define X` with nothing or 1 after it -- named
//                              with `_` and an uppercase letter, or with `__`:
//                              reserved to the implementation ([lex.name]).
//                              No fix: other files may name it.
//   Whether code outside a guard, or a guard that defines nothing, is a
//   mistake depends on what the header is for, which the bytes do not say:
//   neither is a finding.
//
// Suppression: a comment with `hydrogen:` `allow` and rules after it allows them
// on its own line and the next. A suppressed finding is recorded, never
// asked about, and no part of the outcome. A marker naming no rule, or one
// Hydrogen does not have, is refused.
//
// Macro hygiene, for every C and C++ file:
//   HM001 unparenthesized-parameter  a parameter beside an operator that can
//                              only be an expression's: + - / % << <= >= == !=
//                              ^ | || ! ? <=> and their alternative spellings.
//                              (* & && < > >> ~ = :: . -> are left out: each
//                              has a meaning in types or declarations.)
//                              Not after # or ##, not before ##, not
//                              __VA_ARGS__. Fix: parentheses round each.
//   HM002 unparenthesized-expression  a replacement list that is a whole
//                              expression -- balanced, of identifiers that are
//                              not keywords (sizeof, alignof, true, false and
//                              nullptr allowed), literals, and operators, with
//                              no ; { } = # ## and no < (a template's or a
//                              comparison's: the bytes do not say), and no
//                              comma outside parentheses -- with one of
//                              HM001's operators outside every parenthesis,
//                              starting with a name, a literal, ( ! ~ or ::,
//                              and ending with a name, a literal, ) ] ++ or --.
//                              Fix: parentheses round the list (after a space
//                              when the list touches an object-like macro's
//                              name, which `(` would make function-like).
//   HM001 and HM002 get no fix when the macro is defined more than once in
//   the file: the definitions must stay identical, and a fix to one alone
//   would change whether they are.
//   HM003 incompatible-redefinition  a macro defined twice, both outside every
//                              conditional (an include guard, as HG002
//                              defines one, does not count), with no #undef
//                              between, and the definitions not identical as
//                              [cpp.replace] defines it. No fix.
//   HM001 and HM002 on one macro are one finding, with one fix.
//
// Preprocessor conformance, for every C and C++ file: what translation
// phases 1 to 4 decide alone, without expanding a macro, evaluating an #if,
// reading an #include, or knowing whether the file is C or C++.
//   HP001 extra-directive-tokens  tokens after #else, #endif, or the name of
//                              #ifdef, #ifndef, #undef. Compilers that accept
//                              them ignore them. Fix: put them in a comment,
//                              `/* ... */` -- none when they hold `*/`, a
//                              newline, or `hydrogen:` (a comment would make
//                              them a marker).
//   HP002 missing-final-newline  a file that is not empty and does not end in
//                              a newline (C requires one; C++ adds one). Fix:
//                              the file's own newline -- none after a final
//                              backslash, which C forbids there.
//   The rest are certain errors with more than one way to mend them, so no
//   fix, and judged only where a directive always takes effect (outside every
//   conditional but an include guard): a group that may be skipped may hold
//   anything.
//   HP003 stringize-without-parameter  `#` in a function-like macro not
//                              followed by a parameter (__VA_ARGS__ and
//                              __VA_OPT__ in a variadic one).
//   HP004 concat-at-edge       `##` first or last in a replacement list.
//   HP005 va-args-outside-variadic  __VA_ARGS__ in a macro without `...`.
//   HP006 duplicate-parameter  one parameter name twice.
//   HP007 empty-condition      #if with nothing after it; #ifdef, #ifndef or
//                              #undef without a name.
//   HP008 unknown-directive    `#name` that is no directive of the standard,
//                              nor of GCC, Clang or MSVC. Never a spelling
//                              guess.
//   HP009 reserved-macro-name  #define or #undef of `defined`, a __has_
//                              operator, or a macro the standard predefines.
//   GNU named variadic macros (`args...`) are outside the standard: HP003 and
//   HP005 say nothing about them.
//   With --all-branches, HP003 to HP009 are judged in conditional groups too,
//   but for groups that are never taken by their own words: `#if 0`, `#elif
//   0`, and what follows a group opened by a literal 1.
//
// Lexical, for every C and C++ file: what the bytes are, before any token.
//   HL001 splice-with-white-space  a backslash, then spaces or tabs, then a
//                              newline: a line splice in C++23 (P2223), and in
//                              GCC and Clang, but not in every compiler. Fix:
//                              take the white space out, which keeps what
//                              the standard says -- none where the splice ends
//                              a // comment, which would then take the next
//                              line on every compiler (HL002 says so).
//   HL002 continued-line-comment  a // comment ending in a line splice: the
//                              next line is part of the comment.
//   HL003 nested-comment-opener  `/*` inside a block comment.
//   HL004 mixed-newlines       more than one kind of newline (LF, CR LF, a lone
//                              CR). Fix: each to the kind most of them are (the
//                              first kind, on a tie) -- none when one to change
//                              is inside a raw string, whose bytes are its value.
//   HL005 trigraph             two question marks and one of = ( / ) ' < ! > -
//                              (written here apart, as in `? ?=`), outside raw strings:
//                              C before C23 replaces them, C++17 does not.
//   HL006 invalid-utf8         bytes that are not UTF-8.
//   HL007 misplaced-bom        a UTF-8 byte order mark after the first byte.
//   No rule reads inside a raw string but HL004, which only declines there.
//
// Tree, over every file a check reads (see tree.hpp):
//   HT001 shared-guard         two headers, not byte-identical copies, with
//                              one include guard round all of each.
//   HT002 include-case         `#include "x.h"` naming a file beside the
//                              includer in another case than it has.
//   HT003 include-backslash    `#include "a\b.h"`.
//
// Build, with --build (see build.hpp): the compiler as an oracle.
//   HC001 compiler-error       an error from GCC or Clang in a checked file;
//                              repaired only from the repair list.
//   HC002 compiler-warning     a warning with a fix-it of its own, fixed only
//                              when every object stays byte-identical.
//   HX001 tidy                 with --tidy as well: a clang-tidy check's own
//                              replacements, held to the objects likewise.

#include <cstdint>
#include <expected>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/lexer.hpp"

namespace hydrogen {

// Replace [off, off + len) with text.
struct Edit {
    std::uint32_t off;
    std::uint32_t len;
    std::string text;
};

struct Finding {
    std::string rule;          // "HG001", or "HM001,HM002" when both are one finding
    std::string key;           // what it is about: the guard, or the macro's name
    std::uint32_t line;
    std::string message;
    std::vector<Edit> fix;     // empty when no fix is certain
    std::string no_fix;        // why there is none, when there is none
    std::string repair = {};   // a compiler's repair of code that does not compile: its
                               // entry in the repair list (build.hpp); empty for a fix
};

struct Options {
    std::set<std::string> disabled;   // rule ids not to run
    bool all_branches = false;        // HP003 to HP009 in conditional groups too
};

// A quoted #include, `#include "path"`: what the tree rules read.
struct IncludeFact {
    std::uint32_t line;
    std::uint32_t off;      // the path's first byte, inside the quotes
    std::uint32_t len;
    std::string path;       // as written
};

// A rule a suppression marker names, and the line the marker is on.
struct AllowMark {
    std::uint32_t line;
    std::string rule;
};

struct Analysis {
    std::vector<Finding> findings;    // in source order
    std::vector<Finding> suppressed;  // allowed by a suppression marker, no fix
    // Facts about the file, for the rules that read many files at once.
    std::string guard;                // its include guard, as HG002 defines one, or empty
    std::uint32_t guard_line = 0;
    std::vector<IncludeFact> includes;
    std::vector<AllowMark> allows;
};

// Whether a marker in the file allows rule on line: one on that line, or on
// the line just above it, as for the file's own findings.
bool allowed_by_marker(const Analysis& a, std::string_view rule, std::uint32_t line);

// f added to a: to its suppressed findings, without its fix, when a marker
// allows it; to its findings otherwise, in line order.
void add_finding(Analysis& a, Finding f);

enum class FileKind { header, source, other };

// What a path is, by its extension.
FileKind file_kind(std::string_view filename);

// The findings in src, or why it cannot be read.
std::expected<Analysis, LexRefusal> analyze(FileKind kind, std::string_view src, const Options& options);

// src with the edits made. Edits must not overlap; insertions at one offset
// keep the order given, and go before a replacement that starts there.
std::string apply_edits(std::string_view src, std::span<const Edit> edits);

// Whether the edits make or break a trigraph ("??" and one of = / ' ( ) ! < > -
// ): an insertion after "??", a deletion that joins "??" to one of those
// characters, a backslash made a slash after "??". C before C23 replaces
// trigraphs, so such a fix would change what the file means there.
bool changes_trigraphs(std::string_view src, std::span<const Edit> edits);

// The edits as a unified diff of the lines they touch, labelled with path.
std::string render_diff(std::string_view path, std::string_view src, std::span<const Edit> edits);

// A fix's shape, checked before it is written: each rule's edits, of the
// kind it makes and nothing else --
//   HM001, HM002: insertions of parentheses, paired;
//   HP001: two insertions, a comment's two ends, on one line;
//   HP002: one insertion of a newline at the end;
//   HL001: deletions of spaces and tabs between a backslash and a newline;
//   HL004: newlines replaced, all by one kind;
//   HT002, HT003: one replacement of an #include's path by one as long,
//   differing only in the case of letters (HT002) or in `\` made `/` (HT003);
//   a compiler's or clang-tidy's fix (HC002, HX001): edits as the tool gave
//   them, none overlapping, none past the end; a compiler's repair (HC001):
//   the shape of its entry in the repair list (see build.hpp).
// Why not, when it is not.
std::expected<void, std::string> check_fix_shape(const Finding& f, std::string_view src);

// Whether a fixed file keeps the original's structure: the same directives,
// of the same kinds, on the same lines, the same number of code tokens and
// markers, and in each directive the same tokens -- compared as phase 2
// leaves them, splices out and newlines alike -- but for parentheses added
// to a #define, trailing tokens taken out of #else, #endif, #ifdef, #ifndef
// and #undef, and an #include's path changed only in case or `\` to `/`.
// Why not, when it does not. Fixes made by a compiler or clang-tidy change
// code, so they are held to the build instead (build.hpp).
std::expected<void, std::string> check_same_structure(std::string_view before, std::string_view after);

// Whether name is a header of the C or C++ standard library, as an #include
// names it: `vector`, `stdio.h`. The only headers a repair may add.
bool is_standard_header(std::string_view name);

// Every rule id, in order.
std::span<const std::string_view> all_rules();

}  // namespace hydrogen
