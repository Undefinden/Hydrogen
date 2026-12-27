#include "hydrogen/lexer.hpp"

#include <array>
#include <cstddef>
#include <optional>

namespace hydrogen {
namespace {

constexpr std::size_t max_depth = 256;            // conditionals open at once
constexpr std::size_t max_raw_delimiter = 16;     // [lex.string]
constexpr std::string_view no_guard_marker = "hydrogen: no-guard";
constexpr std::string_view allow_marker = "hydrogen: allow";

bool is_newline(char c) { return c == '\n' || c == '\r'; }

bool is_ident_start(char ch) {
    const auto c = static_cast<unsigned char>(ch);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
}

bool is_ident_char(char ch) {
    const auto c = static_cast<unsigned char>(ch);
    return is_ident_start(ch) || (c >= '0' && c <= '9');
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

// Punctuators, longest first within each first character, so the first match
// is the longest ([lex.pptoken]: maximal munch).
constexpr std::array<std::string_view, 49> punctuators = {
    "%:%:", "<=>", "<<=", ">>=", "...", "->*",
    "##", "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "<:", ":>", "<%", "%>", "%:",
    "{", "}", "[", "]", "(", ")", "<", ">", ";", ":", ".", ",", "?", "#", "=", "!",
};
constexpr std::string_view single_punct = "+-*/%^&|~";

bool is_digraph(std::string_view p) {
    return p == "<:" || p == ":>" || p == "<%" || p == "%>" || p == "%:" || p == "%:%:";
}

struct Scanned {
    std::size_t end;     // one past its last byte
    TokKind kind;
    bool spliced;        // a line splice between two of its characters
    bool digraph;
};

struct Open {
    std::uint32_t line;
    bool else_seen;
};

class Lexer {
public:
    Lexer(std::string_view s, std::span<Token> toks, std::span<Directive> dirs, std::span<Allow> allows,
          std::span<LexRegion> regions, bool record)
        : s_(s), n_(s.size()), toks_(toks), dirs_(dirs), allows_(allows), regions_(regions), record_(record) {}

    std::expected<LexResult, LexRefusal> run() {
        std::size_t p = 0;
        if (s_.substr(0, 3) == "\xEF\xBB\xBF") {
            p = 3;
        }
        bool line_start = true;
        bool space = false;
        bool in_dir = false;
        bool name_pending = false;
        while (true) {
            p = skip_splices(p);
            if (p >= n_) {
                break;
            }
            const char c = s_[p];
            if (is_newline(c)) {
                if (in_dir) {
                    if (auto r = finish(p, name_pending); !r) {
                        return std::unexpected(r.error());
                    }
                    in_dir = false;
                    name_pending = false;
                }
                p += (c == '\r' && p + 1 < n_ && s_[p + 1] == '\n') ? 2 : 1;
                line_start = true;
                space = false;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
                ++p;
                space = true;
                continue;
            }
            if (c == '/') {
                const std::size_t q = skip_splices(p + 1);
                if (q < n_ && s_[q] == '/') {
                    const std::size_t start = p;
                    p = line_comment(p, q + 1);
                    if (auto r = region(start, p, RegionKind::line_comment); !r) {
                        return std::unexpected(r.error());
                    }
                    if (marker_error_) {
                        return std::unexpected(*marker_error_);
                    }
                    space = true;
                    continue;
                }
                if (q < n_ && s_[q] == '*') {
                    auto r = block_comment(p, q + 1);
                    if (!r) {
                        return std::unexpected(r.error());
                    }
                    if (marker_error_) {
                        return std::unexpected(*marker_error_);
                    }
                    if (auto g = region(p, *r, RegionKind::block_comment); !g) {
                        return std::unexpected(g.error());
                    }
                    p = *r;
                    space = true;
                    continue;
                }
            }
            if (line_start && !in_dir && c == '%') {
                const std::size_t q = skip_splices(p + 1);
                if (q < n_ && s_[q] == ':') {
                    return refuse(p, "a directive begun with the digraph %:, which Hydrogen does not read");
                }
            }
            auto t = scan(p);
            if (!t) {
                return std::unexpected(t.error());
            }
            // Only `#` itself begins a directive; `##` at a line's start does not.
            const bool starts_directive = line_start && !in_dir && c == '#' && t->end == p + 1;
            line_start = false;
            if (starts_directive) {
                in_dir = true;
                name_pending = true;
                cur_ = Directive{};
                cur_.line = line_of(p);
                cur_.begin = static_cast<std::uint32_t>(line_begin(p));
                cur_.tok_begin = result_.tokens;
                p = t->end;
                space = false;
                continue;
            }
            if (in_dir) {
                if (t->spliced && (t->kind == TokKind::identifier || t->kind == TokKind::number ||
                                   t->kind == TokKind::punct)) {
                    return refuse(p, "a line splice inside a token of a directive");
                }
                if (t->digraph) {
                    return refuse(p, "a digraph in a directive, which Hydrogen does not read");
                }
                if (name_pending) {
                    name_pending = false;
                    if (t->kind == TokKind::identifier) {
                        cur_.kind = classify(s_.substr(p, t->end - p));
                        cur_.name_off = static_cast<std::uint32_t>(p);
                        cur_.name_len = static_cast<std::uint32_t>(t->end - p);
                        cur_.tok_begin = result_.tokens;
                        p = t->end;
                        space = false;
                        continue;
                    }
                    cur_.kind = DirKind::other;  // `# 12 "file"`, and the like
                }
                if (result_.tokens >= toks_.size()) {
                    return refuse(p, "more directive tokens than Hydrogen holds for one file");
                }
                toks_[result_.tokens++] = Token{static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(t->end - p),
                                                t->kind, space};
            } else {
                if (result_.code_tokens == 0) {
                    result_.first_code = static_cast<std::uint32_t>(p);
                }
                ++result_.code_tokens;
                result_.last_code_end = static_cast<std::uint32_t>(t->end);
            }
            space = false;
            p = t->end;
        }
        if (in_dir) {
            if (auto r = finish(n_, name_pending); !r) {
                return std::unexpected(r.error());
            }
        }
        if (depth_ > 0) {
            return std::unexpected(
                LexRefusal{open_[depth_ - 1].line, "an #if, #ifdef or #ifndef that is never closed by #endif"});
        }
        return result_;
    }

private:
    // A comment or raw string from start to end, when regions are recorded.
    std::expected<void, LexRefusal> region(std::size_t start, std::size_t end, RegionKind kind) {
        if (!record_) {
            return {};
        }
        if (result_.regions >= regions_.size()) {
            return refuse(start, "more comments and raw strings than Hydrogen holds for one file");
        }
        regions_[result_.regions++] =
            LexRegion{static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(end - start), kind};
        return {};
    }

    // Past any line splices at p: a backslash, then spaces or tabs, then a
    // newline (C++23, P2223).
    std::size_t skip_splices(std::size_t p) const {
        while (p < n_ && s_[p] == '\\') {
            std::size_t q = p + 1;
            while (q < n_ && (s_[q] == ' ' || s_[q] == '\t')) {
                ++q;
            }
            if (q >= n_ || !is_newline(s_[q])) {
                break;
            }
            q += (s_[q] == '\r' && q + 1 < n_ && s_[q + 1] == '\n') ? 2 : 1;
            p = q;
        }
        return p;
    }

    // The next character after the one at p, past splices.
    std::size_t next(std::size_t p) const { return skip_splices(p + 1); }

    std::uint32_t line_of(std::size_t off) {
        if (off < line_off_) {
            line_off_ = 0;
            line_ = 1;
        }
        for (std::size_t k = line_off_; k < off && k < n_; ++k) {
            if (s_[k] == '\r' || (s_[k] == '\n' && (k == 0 || s_[k - 1] != '\r'))) {
                ++line_;
            }
        }
        line_off_ = off;
        return line_;
    }

    std::size_t line_begin(std::size_t p) const {
        while (p > 0 && !is_newline(s_[p - 1])) {
            --p;
        }
        return p;
    }

    std::unexpected<LexRefusal> refuse(std::size_t at, std::string reason) {
        return std::unexpected(LexRefusal{line_of(at), std::move(reason)});
    }

    // A comment's markers: `hydrogen:` `no-guard`, and `hydrogen:` `allow` with
    // the rules it names after it -- letters and digits, apart by spaces,
    // tabs or commas. A marker that names none is a mistake made on purpose
    // to look like a suppression: it is refused, never read as nothing.
    void marker(std::size_t from, std::size_t to) {
        const std::string_view c = s_.substr(from, to - from);
        if (c.find(no_guard_marker) != std::string_view::npos) {
            result_.no_guard_marker = true;
        }
        std::size_t at = 0;
        while ((at = c.find(allow_marker, at)) != std::string_view::npos) {
            std::size_t k = at + allow_marker.size();
            at = k;
            if (k < c.size() && is_ident_char(c[k])) {
                continue;  // `hydrogen: allowed`, `allowance`: no marker
            }
            std::size_t named = 0;
            while (true) {
                while (k < c.size() && (c[k] == ' ' || c[k] == '\t' || c[k] == ',')) {
                    ++k;
                }
                const std::size_t b = k;
                while (k < c.size() && ((c[k] >= 'A' && c[k] <= 'Z') || (c[k] >= 'a' && c[k] <= 'z') ||
                                        (c[k] >= '0' && c[k] <= '9'))) {
                    ++k;
                }
                if (k == b) {
                    break;
                }
                if (result_.allows >= allows_.size()) {
                    if (!marker_error_) {
                        marker_error_ = LexRefusal{line_of(from + b), "more suppression markers than Hydrogen holds for one file"};
                    }
                    return;
                }
                allows_[result_.allows++] = Allow{line_of(from + b), static_cast<std::uint32_t>(from + b),
                                                  static_cast<std::uint32_t>(k - b)};
                ++named;
            }
            if (named == 0 && !marker_error_) {
                marker_error_ = LexRefusal{line_of(from + at), "a hydrogen: allow marker that names no rule"};
            }
        }
    }

    // A // comment from its start; where its line ends. A splice continues
    // it onto the next line, as phase 2 says.
    std::size_t line_comment(std::size_t start, std::size_t p) {
        while (true) {
            p = skip_splices(p);
            if (p >= n_ || is_newline(s_[p])) {
                marker(start, p);
                return p;
            }
            ++p;
        }
    }

    std::expected<std::size_t, LexRefusal> block_comment(std::size_t start, std::size_t p) {
        while (true) {
            p = skip_splices(p);
            if (p >= n_) {
                return refuse(start, "a block comment that never ends");
            }
            if (s_[p] == '*') {
                const std::size_t q = skip_splices(p + 1);
                if (q < n_ && s_[q] == '/') {
                    marker(start, q + 1);
                    return q + 1;
                }
            }
            ++p;
        }
    }

    static DirKind classify(std::string_view name) {
        if (name == "define") return DirKind::define;
        if (name == "undef") return DirKind::undef;
        if (name == "include") return DirKind::include;
        if (name == "if") return DirKind::if_;
        if (name == "ifdef") return DirKind::ifdef;
        if (name == "ifndef") return DirKind::ifndef;
        if (name == "elif") return DirKind::elif;
        if (name == "elifdef") return DirKind::elifdef;
        if (name == "elifndef") return DirKind::elifndef;
        if (name == "else") return DirKind::else_;
        if (name == "endif") return DirKind::endif;
        if (name == "pragma") return DirKind::pragma;
        return DirKind::other;
    }

    std::expected<void, LexRefusal> finish(std::size_t end, bool name_pending) {
        if (name_pending) {
            cur_.kind = DirKind::null;
        }
        cur_.end = static_cast<std::uint32_t>(end);
        cur_.tok_count = result_.tokens - cur_.tok_begin;
        switch (cur_.kind) {
            case DirKind::if_:
            case DirKind::ifdef:
            case DirKind::ifndef:
                if (depth_ >= max_depth) {
                    return std::unexpected(LexRefusal{cur_.line, "conditionals nested deeper than 256"});
                }
                cur_.depth = static_cast<std::uint32_t>(depth_);
                open_[depth_++] = Open{cur_.line, false};
                break;
            case DirKind::elif:
            case DirKind::elifdef:
            case DirKind::elifndef:
                if (depth_ == 0) {
                    return std::unexpected(LexRefusal{cur_.line, "an #elif with no #if"});
                }
                if (open_[depth_ - 1].else_seen) {
                    return std::unexpected(LexRefusal{cur_.line, "an #elif after #else"});
                }
                cur_.depth = static_cast<std::uint32_t>(depth_ - 1);
                break;
            case DirKind::else_:
                if (depth_ == 0) {
                    return std::unexpected(LexRefusal{cur_.line, "an #else with no #if"});
                }
                if (open_[depth_ - 1].else_seen) {
                    return std::unexpected(LexRefusal{cur_.line, "a second #else for one #if"});
                }
                open_[depth_ - 1].else_seen = true;
                cur_.depth = static_cast<std::uint32_t>(depth_ - 1);
                break;
            case DirKind::endif:
                if (depth_ == 0) {
                    return std::unexpected(LexRefusal{cur_.line, "an #endif with no #if"});
                }
                --depth_;
                cur_.depth = static_cast<std::uint32_t>(depth_);
                break;
            default:
                cur_.depth = static_cast<std::uint32_t>(depth_);
                break;
        }
        if (result_.directives >= dirs_.size()) {
            return std::unexpected(LexRefusal{cur_.line, "more directives than Hydrogen holds for one file"});
        }
        dirs_[result_.directives++] = cur_;
        return {};
    }

    // One preprocessing token from p, which is not white space or a comment.
    std::expected<Scanned, LexRefusal> scan(std::size_t p) {
        const char c = s_[p];
        if (is_ident_start(c)) {
            return identifier_or_literal(p);
        }
        if (is_digit(c)) {
            return number(p);
        }
        if (c == '.') {
            const std::size_t q = next(p);
            if (q < n_ && is_digit(s_[q])) {
                return number(p);
            }
        }
        if (c == '"' || c == '\'') {
            return quoted(p, p);
        }
        return punct(p);
    }

    std::expected<Scanned, LexRefusal> identifier_or_literal(std::size_t p) {
        std::size_t last = p;
        bool spliced = false;
        while (true) {
            const std::size_t q = next(last);
            if (q < n_ && is_ident_char(s_[q])) {
                spliced = spliced || q != last + 1;
                last = q;
            } else {
                break;
            }
        }
        const std::size_t after = next(last);
        const std::string_view word = s_.substr(p, last + 1 - p);
        if (!spliced && after < n_) {
            if (s_[after] == '"' && (word == "R" || word == "LR" || word == "uR" || word == "UR" || word == "u8R")) {
                return raw_string(p, after);
            }
            if ((s_[after] == '"' || s_[after] == '\'') &&
                (word == "L" || word == "u" || word == "U" || word == "u8")) {
                return quoted(p, after);
            }
        }
        return Scanned{last + 1, TokKind::identifier, spliced, false};
    }

    // A pp-number: a digit or `.digit`, then digits, identifier characters,
    // `.`, a sign after e, E, p or P, and `'` before a digit or letter.
    std::expected<Scanned, LexRefusal> number(std::size_t p) {
        std::size_t last = p;
        bool spliced = false;
        while (true) {
            const std::size_t q = next(last);
            if (q >= n_) {
                break;
            }
            const char ch = s_[q];
            const char prev = s_[last];
            if (is_ident_char(ch) || ch == '.') {
                spliced = spliced || q != last + 1;
                last = q;
                continue;
            }
            if ((ch == '+' || ch == '-') && (prev == 'e' || prev == 'E' || prev == 'p' || prev == 'P')) {
                spliced = spliced || q != last + 1;
                last = q;
                continue;
            }
            if (ch == '\'') {
                const std::size_t r = next(q);
                if (r < n_ && is_ident_char(s_[r])) {
                    spliced = spliced || q != last + 1 || r != q + 1;
                    last = r;
                    continue;
                }
            }
            break;
        }
        return Scanned{last + 1, TokKind::number, spliced, false};
    }

    // A string or character literal whose quote is at q (its prefix, if any,
    // starts at p). A literal with no closing quote on its line is the quote
    // alone, one stray character, as compilers read it.
    std::expected<Scanned, LexRefusal> quoted(std::size_t p, std::size_t q) {
        const char quote = s_[q];
        std::size_t k = next(q);
        while (k < n_ && !is_newline(s_[k])) {
            if (s_[k] == quote) {
                return Scanned{k + 1, quote == '"' ? TokKind::string_lit : TokKind::char_lit, false, false};
            }
            if (s_[k] == '\\') {
                k = next(k);
                if (k >= n_ || is_newline(s_[k])) {
                    break;
                }
            }
            k = next(k);
        }
        if (p != q) {
            // A prefix with an unterminated literal: the prefix is a name.
            return Scanned{q, TokKind::identifier, false, false};
        }
        return Scanned{q + 1, TokKind::other, false, false};
    }

    // R"delim( ... )delim", read on the raw bytes: splices are not removed
    // inside a raw string.
    std::expected<Scanned, LexRefusal> raw_string(std::size_t p, std::size_t quote) {
        std::size_t k = quote + 1;
        while (k < n_ && s_[k] != '(') {
            const char ch = s_[k];
            if (ch == ')' || ch == '\\' || ch == ' ' || ch == '\t' || ch == '\v' || ch == '\f' || is_newline(ch)) {
                return refuse(p, "a raw string delimiter with a character it may not have");
            }
            if (k - quote - 1 >= max_raw_delimiter) {
                return refuse(p, "a raw string delimiter longer than 16 characters");
            }
            ++k;
        }
        if (k >= n_) {
            return refuse(p, "a raw string literal that never ends");
        }
        std::string close = ")";
        close += s_.substr(quote + 1, k - quote - 1);
        close += '"';
        const std::size_t e = s_.find(close, k + 1);
        if (e == std::string_view::npos) {
            return refuse(p, "a raw string literal that never ends");
        }
        if (auto r = region(p, e + close.size(), RegionKind::raw_string); !r) {
            return std::unexpected(r.error());
        }
        return Scanned{e + close.size(), TokKind::string_lit, false, false};
    }

    // Whether the characters from p spell want, past splices; one past its
    // last character if so.
    std::size_t spells(std::size_t p, std::string_view want, bool& spliced) const {
        std::size_t k = p;
        for (std::size_t i = 0; i < want.size(); ++i) {
            if (k >= n_ || s_[k] != want[i]) {
                return 0;
            }
            if (i + 1 < want.size()) {
                const std::size_t q = next(k);
                spliced = spliced || q != k + 1;
                k = q;
            }
        }
        return k + 1;
    }

    std::expected<Scanned, LexRefusal> punct(std::size_t p) {
        for (const std::string_view cand : punctuators) {
            bool spliced = false;
            const std::size_t end = spells(p, cand, spliced);
            if (end == 0) {
                continue;
            }
            // [lex.pptoken]/3.2: `<::` not followed by `:` or `>` is `<` then
            // `::`, so that std::vector<::T> means what it says.
            if (cand == "<:") {
                const std::size_t a = next(p);          // the ':'
                const std::size_t b = a < n_ ? next(a) : n_;
                if (b < n_ && s_[b] == ':') {
                    const std::size_t c = next(b);
                    if (c >= n_ || (s_[c] != ':' && s_[c] != '>')) {
                        return Scanned{p + 1, TokKind::punct, false, false};
                    }
                }
            }
            return Scanned{end, TokKind::punct, spliced, is_digraph(cand)};
        }
        if (single_punct.find(s_[p]) != std::string_view::npos) {
            return Scanned{p + 1, TokKind::punct, false, false};
        }
        return Scanned{p + 1, TokKind::other, false, false};
    }

    std::string_view s_;
    std::size_t n_;
    std::span<Token> toks_;
    std::span<Directive> dirs_;
    std::span<Allow> allows_;
    std::span<LexRegion> regions_;
    bool record_;
    std::optional<LexRefusal> marker_error_;
    LexResult result_{};
    Directive cur_{};
    std::array<Open, max_depth> open_{};
    std::size_t depth_ = 0;
    std::size_t line_off_ = 0;
    std::uint32_t line_ = 1;
};

}  // namespace

std::expected<LexResult, LexRefusal> lex(std::string_view src, std::span<Token> tokens,
                                         std::span<Directive> directives, std::span<Allow> allows) {
    if (src.size() >= 0xFFFFFFFFu) {
        return std::unexpected(LexRefusal{0, "a file of 4 GiB or more"});
    }
    return Lexer(src, tokens, directives, allows, {}, false).run();
}

std::expected<LexResult, LexRefusal> lex(std::string_view src, std::span<Token> tokens,
                                         std::span<Directive> directives, std::span<Allow> allows,
                                         std::span<LexRegion> regions) {
    if (src.size() >= 0xFFFFFFFFu) {
        return std::unexpected(LexRefusal{0, "a file of 4 GiB or more"});
    }
    return Lexer(src, tokens, directives, allows, regions, true).run();
}

}  // namespace hydrogen
