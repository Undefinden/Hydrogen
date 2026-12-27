#pragma once

// The preprocessing lexer: translation phases 1 to 4 of C++23, as far as
// finding directives needs them, over raw bytes.
//
// - A UTF-8 byte order mark at the start is passed over.
// - Line splices (a backslash, optional spaces or tabs, then a newline, as
//   C++23 allows) are removed wherever they are, except inside a raw string,
//   where the standard undoes them.
// - Comments are white space. A block comment's newlines do not end a line:
//   `/* ... */ #define` after a line's start is still a directive.
// - String, character and raw string literals are passed over whole, so a `#`
//   inside one never starts a directive. A quote with no closing quote on its
//   line is one stray character, as compilers read it in `#error don't` and in
//   skipped blocks. Digit separators (1'000) are part of their number.
// - Newlines are LF, CR LF, or a lone CR.
//
// The lexer allocates nothing: tokens and directives go into spans the caller
// owns, and running out of either is a refusal, never a reallocation.
//
// What it refuses, each a deterministic boundary rather than a guess:
// - a block comment or raw string literal that never ends;
// - a raw string delimiter longer than 16 characters or with a forbidden byte;
// - a digraph (`%:`, `<:` and the rest) in a directive;
// - a line splice inside an identifier, number or punctuator of a directive;
// - conditionals that do not balance: `#endif` or `#else` with no `#if`, a
//   second `#else`, `#elif` after `#else`, or an `#if` never closed;
// - more conditional nesting, tokens or directives than the spans hold.

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace hydrogen {

enum class TokKind : std::uint8_t { identifier, number, char_lit, string_lit, punct, other };

struct Token {
    std::uint32_t off;       // where it starts in the source
    std::uint32_t len;       // its bytes in the source
    TokKind kind;
    bool space_before;       // white space or a comment before it, on its line
};

enum class DirKind : std::uint8_t {
    null,       // `#` alone
    define,
    undef,
    include,
    if_,
    ifdef,
    ifndef,
    elif,
    elifdef,
    elifndef,
    else_,
    endif,
    pragma,
    other,      // #error, #warning, #line, # 12 "file", and the rest
};

struct Directive {
    DirKind kind;
    std::uint32_t line;       // the physical line of its `#`, from 1
    std::uint32_t begin;      // the start of that physical line
    std::uint32_t end;        // where its ending newline starts, or the source's end
    std::uint32_t tok_begin;  // its tokens after the directive's name
    std::uint32_t tok_count;
    std::uint32_t depth;      // conditionals open around it; for #if, #else,
                              // #endif and the rest, the depth of the #if
    std::uint32_t name_off;   // its name after `#`, when that is an identifier
    std::uint32_t name_len;   // 0 for `#` alone and `# 12 "file"`
};

struct LexRefusal {
    std::uint32_t line;
    std::string reason;
};

// One rule named by a suppression marker in a comment,
// `hydrogen:` `allow HM003` or `hydrogen:` `allow HM001, HM002`: the physical
// line the marker is on, and where the rule's name is in the source.
struct Allow {
    std::uint32_t line;
    std::uint32_t off;
    std::uint32_t len;
};

// A comment or a raw string literal: where Hydrogen's lexical rules look, and
// where they must not.
enum class RegionKind : std::uint8_t { line_comment, block_comment, raw_string };

struct LexRegion {
    std::uint32_t off;   // its first byte: the `/` of a comment, a raw string's prefix
    std::uint32_t len;   // to its end: a // comment stops before its newline
    RegionKind kind;
};

struct LexResult {
    std::uint32_t tokens = 0;          // used from the token span
    std::uint32_t directives = 0;      // used from the directive span
    std::uint32_t allows = 0;          // used from the allow span
    std::uint32_t regions = 0;         // used from the region span, when one is given
    std::uint32_t code_tokens = 0;     // tokens outside every directive
    std::uint32_t first_code = 0;      // offset of the first of them
    std::uint32_t last_code_end = 0;   // the end of the last of them
    bool no_guard_marker = false;      // `hydrogen:` `no-guard` in a comment
};

// Directives and their tokens, and the rules suppression markers name, into
// the spans given. A marker that names no rule is refused. src must be
// smaller than 4 GiB; offsets are 32-bit.
std::expected<LexResult, LexRefusal> lex(std::string_view src, std::span<Token> tokens,
                                         std::span<Directive> directives, std::span<Allow> allows);

// The same, and every comment and raw string literal into regions, in source
// order; running out of it is a refusal, as for the other spans.
std::expected<LexResult, LexRefusal> lex(std::string_view src, std::span<Token> tokens,
                                         std::span<Directive> directives, std::span<Allow> allows,
                                         std::span<LexRegion> regions);

// The text of token t in src.
inline std::string_view text(std::string_view src, const Token& t) { return src.substr(t.off, t.len); }

}  // namespace hydrogen
