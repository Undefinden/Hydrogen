#include "hydrogen/engine.hpp"
#include "hydrogen/platform.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <optional>

namespace hydrogen {
namespace {

// Every rule, the engine's and the ones other layers apply (tree.hpp,
// build.hpp): a marker or --disable may name any of them.
constexpr std::array<std::string_view, 27> rule_ids = {
    "HG001", "HG002", "HM001", "HM002", "HM003", "HP001", "HP002", "HP003", "HP004",
    "HP005", "HP006", "HP007", "HP008", "HP009", "HL001", "HL002", "HL003", "HL004",
    "HL005", "HL006", "HL007", "HT001", "HT002", "HT003", "HC001", "HC002", "HX001"};

constexpr std::size_t max_tokens = std::size_t{1} << 22;
constexpr std::size_t max_directives = std::size_t{1} << 20;
constexpr std::size_t max_allows = std::size_t{1} << 16;
constexpr std::size_t max_regions = std::size_t{1} << 22;

constexpr std::array<std::string_view, 93> keywords = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch",
    "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept", "const", "consteval", "constexpr",
    "constinit", "const_cast", "continue", "co_await", "co_return", "co_yield", "decltype", "default", "delete",
    "do", "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for",
    "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
    "nullptr", "operator", "or", "or_eq", "private", "protected", "public", "register", "reinterpret_cast",
    "requires", "return", "short", "signed", "sizeof", "static", "static_assert", "static_cast", "struct",
    "switch", "template", "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
    "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq", "_Pragma",
};

bool one_of(std::string_view w, std::initializer_list<std::string_view> set) {
    return std::find(set.begin(), set.end(), w) != set.end();
}

bool is_keyword(std::string_view w) { return std::find(keywords.begin(), keywords.end(), w) != keywords.end(); }

// The operators that can only be an expression's: beside one, a parameter is
// an operand.
bool expr_op(std::string_view t) {
    return one_of(t, {"+", "-", "/", "%", "<<", "<=", ">=", "==", "!=", "^", "|", "||", "!", "?", "<=>",
                      "or", "xor", "bitor", "not_eq", "not"});
}

// Alternative spellings that are operators, and keywords an expression may hold.
bool alt_op(std::string_view w) {
    return one_of(w, {"and", "or", "not", "xor", "bitand", "bitor", "compl", "not_eq"});
}
bool binary_alt_op(std::string_view w) { return one_of(w, {"and", "or", "xor", "bitand", "bitor", "not_eq"}); }
bool expr_keyword(std::string_view w) { return one_of(w, {"sizeof", "alignof", "true", "false", "nullptr"}); }

bool expression_punct(std::string_view t) {
    return one_of(t, {"(", ")", "[", "]", ",", ".", "->", "::", "+", "-", "*", "/", "%", "<<", ">>", ">", "<=",
                      ">=", "==", "!=", "&", "^", "|", "&&", "||", "!", "~", "?", ":", "<=>", "++", "--"});
}

// Newlines, as the lexer counts lines: LF, CR LF, or a lone CR.
enum class Nl : std::uint8_t { lf, crlf, cr };

struct NewlineScan {
    std::vector<std::uint32_t> line_starts{0};          // where each line begins
    std::vector<std::pair<std::uint32_t, Nl>> ends;     // each newline: where, which
    std::array<std::size_t, 3> count{};
};

NewlineScan scan_newlines(std::string_view s) {
    NewlineScan n;
    for (std::size_t k = 0; k < s.size(); ++k) {
        Nl kind;
        if (s[k] == '\n') {
            kind = Nl::lf;
        } else if (s[k] == '\r') {
            kind = (k + 1 < s.size() && s[k + 1] == '\n') ? Nl::crlf : Nl::cr;
        } else {
            continue;
        }
        n.ends.emplace_back(static_cast<std::uint32_t>(k), kind);
        ++n.count[static_cast<std::size_t>(kind)];
        if (kind == Nl::crlf) {
            ++k;
        }
        n.line_starts.push_back(static_cast<std::uint32_t>(k + 1));
    }
    return n;
}

std::string_view nl_text(Nl k) { return k == Nl::lf ? "\n" : k == Nl::crlf ? "\r\n" : "\r"; }

// The kind most newlines are; on a tie, the first of the tied kinds in the
// file; LF in a file with none.
Nl majority(const NewlineScan& n) {
    const std::size_t most = *std::max_element(n.count.begin(), n.count.end());
    for (const auto& [off, kind] : n.ends) {
        if (n.count[static_cast<std::size_t>(kind)] == most) {
            return kind;
        }
    }
    return Nl::lf;
}

// The line, from 1, of the byte at off.
std::uint32_t line_at(const NewlineScan& n, std::uint32_t off) {
    return static_cast<std::uint32_t>(std::upper_bound(n.line_starts.begin(), n.line_starts.end(), off) -
                                      n.line_starts.begin());
}

struct Macro {
    std::string_view name;
    bool function_like = false;
    std::vector<std::string_view> params;
    std::string_view variadic;     // "__VA_ARGS__", a GNU named one, or empty
    std::uint32_t body_begin = 0;  // token indexes
    std::uint32_t body_end = 0;
};

class Checker {
public:
    Checker(FileKind kind, std::string_view src, const Options& options, std::span<const Token> toks,
            std::span<const Directive> dirs, std::span<const Allow> allows, std::span<const LexRegion> regions,
            const LexResult& lr)
        : kind_(kind), s_(src), opt_(options), toks_(toks), dirs_(dirs), allows_(allows), lexregions_(regions),
          lr_(lr) {}

    std::expected<Analysis, LexRefusal> run() {
        nl_ = scan_newlines(s_);
        // A suppression marker must name a rule Hydrogen has: a misspelt one
        // would suppress nothing while looking as if it did.
        for (const Allow& a : allows_) {
            const std::string_view id = s_.substr(a.off, a.len);
            if (std::find(rule_ids.begin(), rule_ids.end(), id) == rule_ids.end()) {
                return std::unexpected(
                    LexRefusal{a.line, "a hydrogen: allow marker names no rule Hydrogen has: " + std::string(id)});
            }
        }
        macros_.resize(dirs_.size());
        std::vector<std::string_view> duplicate(dirs_.size());
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            if (dirs_[j].kind == DirKind::define) {
                macros_[j] = parse_define(dirs_[j], duplicate[j]);
                if (macros_[j]) {
                    ++definitions_[macros_[j]->name];
                }
            }
        }
        find_regions();
        find_dead_groups();
        // A #define that does not parse is refused where it always takes
        // effect, and left to no rule under a condition. One whose only fault
        // is a parameter named twice is read, and is HP006.
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            if (dirs_[j].kind != DirKind::define || macros_[j]) {
                continue;
            }
            if (eff_[j] != 0) {
                if (judged(j) && !duplicate[j].empty() && on("HP006")) {
                    duplicate_parameter(j, duplicate[j]);
                }
                continue;
            }
            if (duplicate[j].empty()) {
                return std::unexpected(LexRefusal{dirs_[j].line, "a #define that does not parse"});
            }
            if (on("HP006")) {
                duplicate_parameter(j, duplicate[j]);
            }
        }
        if (kind_ == FileKind::header) {
            guard_rules();
        }
        hygiene_rules();
        redefinition_rule();
        directive_rules();
        final_newline_rule();
        lexical_rules();
        facts();
        const auto by_line = [](const Finding& a, const Finding& b) { return a.line < b.line; };
        std::stable_sort(out_.findings.begin(), out_.findings.end(), by_line);
        std::stable_sort(out_.suppressed.begin(), out_.suppressed.end(), by_line);
        return std::move(out_);
    }

private:
    bool on(std::string_view rule) const { return !opt_.disabled.contains(std::string(rule)); }

    // Whether a marker on the finding's line, or on the line just above it,
    // allows the rule.
    bool allowed(std::string_view rule, std::uint32_t line) const {
        for (const Allow& a : allows_) {
            if ((a.line == line || a.line + 1 == line) && s_.substr(a.off, a.len) == rule) {
                return true;
            }
        }
        return false;
    }

    void emit(Finding f) {
        if (!f.fix.empty() && changes_trigraphs(s_, f.fix)) {
            f.fix.clear();
            f.no_fix = "the fix would make or break a trigraph, ?? and one of = / ' ( ) ! < > -, which C before C23 replaces";
        }
        if (allowed(f.rule, f.line)) {
            f.fix.clear();
            f.no_fix.clear();
            out_.suppressed.push_back(std::move(f));
        } else {
            out_.findings.push_back(std::move(f));
        }
    }
    std::string_view tx(std::uint32_t i) const { return text(s_, toks_[i]); }

    // A conditional and what is known of it.
    struct Region {
        std::size_t open = 0;
        std::string_view name;   // X of `#ifndef X`, `#if !defined(X)`, `#if !defined X`; or empty
        bool has_else = false;   // an #else or #elif of its own
        bool defines_name = false;  // a #define X anywhere inside it
        bool strict_guard = false;  // its first directive is `#define X` with nothing or 1 after it
        std::size_t close = 0;      // its #endif
    };

    bool transparent(const Region& r) const { return r.strict_guard && !r.has_else; }

    std::string_view guard_name(const Directive& d) const {
        const std::uint32_t b = d.tok_begin;
        const std::uint32_t n = d.tok_count;
        // Tokens after the name (HP001) are ignored by compilers, so the
        // name alone says what is tested.
        if (d.kind == DirKind::ifndef && n >= 1 && toks_[b].kind == TokKind::identifier) {
            return tx(b);
        }
        if (d.kind == DirKind::if_ && n >= 3 && (tx(b) == "!" || tx(b) == "not") && tx(b + 1) == "defined") {
            if (n == 3 && toks_[b + 2].kind == TokKind::identifier) {
                return tx(b + 2);
            }
            if (n == 5 && tx(b + 2) == "(" && toks_[b + 3].kind == TokKind::identifier && tx(b + 4) == ")") {
                return tx(b + 3);
            }
        }
        return {};
    }

    // Every conditional, and each directive's effective depth: the
    // conditionals open around it that are not include guards. Inside a
    // guard everything takes effect the first time the header is read, so a
    // guard does not count.
    void find_regions() {
        eff_.assign(dirs_.size(), 0);
        std::vector<std::size_t> open;  // indexes into regions_
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            const Directive& d = dirs_[j];
            switch (d.kind) {
                case DirKind::if_:
                case DirKind::ifdef:
                case DirKind::ifndef: {
                    Region r;
                    r.open = j;
                    r.name = guard_name(d);
                    regions_.push_back(r);
                    open.push_back(regions_.size() - 1);
                    break;
                }
                case DirKind::elif:
                case DirKind::elifdef:
                case DirKind::elifndef:
                case DirKind::else_:
                    if (!open.empty()) {
                        regions_[open.back()].has_else = true;
                    }
                    break;
                case DirKind::endif:
                    if (!open.empty()) {
                        regions_[open.back()].close = j;
                        open.pop_back();
                    }
                    break;
                case DirKind::define:
                    if (macros_[j]) {
                        for (const std::size_t r : open) {
                            if (!regions_[r].name.empty() && regions_[r].name == macros_[j]->name) {
                                regions_[r].defines_name = true;
                            }
                        }
                        if (!open.empty()) {
                            Region& top = regions_[open.back()];
                            const Macro& m = *macros_[j];
                            const std::uint32_t body = m.body_end - m.body_begin;
                            if (!top.name.empty() && top.name == m.name && top.open + 1 == j && !m.function_like &&
                                (body == 0 || (body == 1 && tx(m.body_begin) == "1"))) {
                                top.strict_guard = true;
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        // The depths, now that each region is known.
        std::vector<std::size_t> stack;
        std::size_t next = 0;
        std::uint32_t counted = 0;
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            const DirKind k = dirs_[j].kind;
            if (k == DirKind::endif && !stack.empty()) {
                if (!transparent(regions_[stack.back()])) {
                    --counted;
                }
                stack.pop_back();
            }
            eff_[j] = counted;
            if (k == DirKind::if_ || k == DirKind::ifdef || k == DirKind::ifndef) {
                stack.push_back(next);
                if (!transparent(regions_[next])) {
                    ++counted;
                }
                ++next;
            }
        }
    }

    std::uint32_t eff_depth(std::size_t j) const { return eff_[j]; }

    // Whether a condition is the literal `0` or `1`, alone.
    bool literal(const Directive& d, std::string_view digit) const {
        return d.tok_count == 1 && toks_[d.tok_begin].kind == TokKind::number && tx(d.tok_begin) == digit;
    }

    // Each directive's group, and whether it is never taken by its own words:
    // under `#if 0` or `#elif 0`, or after a group whose condition is `1`. No
    // macro is expanded and no other condition is judged: they may be taken.
    void find_dead_groups() {
        dead_.assign(dirs_.size(), false);
        struct Frame {
            bool parent_dead;
            bool one_taken;   // an earlier group of this #if is `1`
            bool dead;        // the group open now
        };
        std::vector<Frame> stack;
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            const Directive& d = dirs_[j];
            switch (d.kind) {
                case DirKind::if_:
                case DirKind::ifdef:
                case DirKind::ifndef: {
                    const bool parent = !stack.empty() && stack.back().dead;
                    dead_[j] = parent;
                    const bool zero = d.kind == DirKind::if_ && literal(d, "0");
                    const bool one = d.kind == DirKind::if_ && literal(d, "1");
                    stack.push_back(Frame{parent, one, parent || zero});
                    break;
                }
                case DirKind::elif:
                case DirKind::elifdef:
                case DirKind::elifndef:
                case DirKind::else_:
                    if (stack.empty()) {
                        break;  // the lexer refuses this
                    }
                    {
                        Frame& f = stack.back();
                        dead_[j] = f.parent_dead;
                        const bool zero = d.kind == DirKind::elif && literal(d, "0");
                        f.dead = f.parent_dead || f.one_taken || zero;
                        if (d.kind == DirKind::elif && literal(d, "1")) {
                            f.one_taken = true;
                        }
                    }
                    break;
                case DirKind::endif:
                    if (!stack.empty()) {
                        dead_[j] = stack.back().parent_dead;
                        stack.pop_back();
                    }
                    break;
                default:
                    dead_[j] = !stack.empty() && stack.back().dead;
                    break;
            }
        }
    }

    // Whether HP003 to HP009 judge directive j: where it always takes effect,
    // and with --all-branches in any group that may be taken.
    bool judged(std::size_t j) const { return eff_[j] == 0 || (opt_.all_branches && !dead_[j]); }

    // What a finding under a condition says it is.
    std::string where(std::size_t j) const { return eff_[j] == 0 ? "" : " (in a conditional group)"; }

    void duplicate_parameter(std::size_t j, std::string_view p) {
        const std::string name(tx(dirs_[j].tok_begin));
        emit(Finding{"HP006", name, dirs_[j].line,
                     "macro " + name + ": the parameter " + std::string(p) + " is named twice" + where(j), {},
                     "which parameter was meant is the writer's choice"});
    }

    // The macro a #define defines, or nothing when it does not parse; then
    // duplicate names a parameter given twice, if that is why.
    std::optional<Macro> parse_define(const Directive& d, std::string_view& duplicate) const {
        const std::uint32_t b = d.tok_begin;
        const std::uint32_t e = d.tok_begin + d.tok_count;
        if (b == e || toks_[b].kind != TokKind::identifier) {
            return std::nullopt;
        }
        Macro m;
        m.name = tx(b);
        std::uint32_t i = b + 1;
        if (i < e && tx(i) == "(" && !toks_[i].space_before) {
            m.function_like = true;
            ++i;
            if (i < e && tx(i) == ")") {
                ++i;
            } else {
                while (true) {
                    if (i >= e) {
                        return std::nullopt;
                    }
                    if (tx(i) == "...") {
                        m.variadic = "__VA_ARGS__";
                        ++i;
                        if (i >= e || tx(i) != ")") {
                            return std::nullopt;
                        }
                        ++i;
                        break;
                    }
                    if (toks_[i].kind != TokKind::identifier || tx(i) == "__VA_ARGS__") {
                        return std::nullopt;
                    }
                    const std::string_view p = tx(i);
                    ++i;
                    if (i < e && tx(i) == "...") {  // GNU's named variadic parameter
                        m.variadic = p;
                        ++i;
                        if (i >= e || tx(i) != ")") {
                            return std::nullopt;
                        }
                        ++i;
                        break;
                    }
                    if (std::find(m.params.begin(), m.params.end(), p) != m.params.end()) {
                        duplicate = p;
                        return std::nullopt;
                    }
                    m.params.push_back(p);
                    if (i < e && tx(i) == ",") {
                        ++i;
                        continue;
                    }
                    if (i < e && tx(i) == ")") {
                        ++i;
                        break;
                    }
                    return std::nullopt;
                }
            }
        }
        m.body_begin = i;
        m.body_end = e;
        return m;
    }


    static bool reserved(std::string_view name) {
        if (name.find("__") != std::string_view::npos) {
            return true;
        }
        return name.size() >= 2 && name[0] == '_' && name[1] >= 'A' && name[1] <= 'Z';
    }

    // HG001 claims only what the bytes show: no #pragma once anywhere, and no
    // `#ifndef X` (or `#if !defined X`) with a `#define X` anywhere inside it
    // -- so no include guard of either kind, at any depth. A header that has
    // either, however it is arranged, gets no HG001.
    void guard_rules() {
        bool pragma_once = false;
        for (const Directive& d : dirs_) {
            if (d.kind == DirKind::pragma && d.tok_count == 1 && tx(d.tok_begin) == "once") {
                pragma_once = true;
            }
        }
        bool any_guard = false;
        for (const Region& r : regions_) {
            any_guard = any_guard || r.defines_name;
        }
        if (!pragma_once && !any_guard && !lr_.no_guard_marker && on("HG001")) {
            // No fix. `#pragma once` was one until a corpus showed it breaking
            // correct code: libstdc++'s bits/stdexcept_throw.h is included more
            // than once on purpose, and guarding it stops C++26 compiling.
            // Whether a header may be read twice is its writer's to say.
            emit(Finding{"HG001", "(file)", 1,
                         "neither #pragma once nor an #ifndef X / #define X include guard anywhere in this header",
                         {},
                         "whether it may be included more than once is the writer's to say: add #pragma once, "
                         "or mark it with a comment saying hydrogen: no-guard"});
        }
        if (on("HG002")) {
            // An include guard is the file's own, outside every conditional; the
            // same idiom nested inside is something else (MIDL's
            // __X_FWD_DEFINED__ declaration guards), and not called one.
            for (const Region& r : regions_) {
                if (r.strict_guard && dirs_[r.open].depth == 0 && reserved(r.name)) {
                    const std::string name(r.name);
                    emit(Finding{"HG002", name, dirs_[r.open].line,
                                                    "the include guard " + name +
                                                        " is a name reserved to the implementation ([lex.name])",
                                                    {}, "other files may test or define this name"});
                }
            }
        }
    }

    // Counted once, in run(): asked per finding, a count by scanning would
    // make a file of many macros quadratic.
    std::size_t definitions_of(std::string_view name) const {
        const auto it = definitions_.find(name);
        return it == definitions_.end() ? 0 : it->second;
    }

    bool is_param(const Macro& m, std::string_view w) const {
        return std::find(m.params.begin(), m.params.end(), w) != m.params.end();
    }

    // The body as a whole expression that is safe to put in parentheses.
    bool parenthesizable(const Macro& m) const {
        const std::uint32_t b = m.body_begin;
        const std::uint32_t e = m.body_end;
        if (b == e) {
            return false;
        }
        int depth = 0;
        bool op0 = false, question0 = false, colon0 = false;
        std::vector<char> stack;
        for (std::uint32_t i = b; i < e; ++i) {
            const std::string_view t = tx(i);
            switch (toks_[i].kind) {
                case TokKind::number:
                case TokKind::char_lit:
                case TokKind::string_lit:
                    break;
                case TokKind::identifier:
                    if (is_keyword(t) && !expr_keyword(t) && !alt_op(t)) {
                        return false;
                    }
                    break;
                case TokKind::punct:
                    if (!expression_punct(t)) {
                        return false;  // ; { } = # ## < and the rest
                    }
                    break;
                case TokKind::other:
                    return false;
            }
            if (t == "(" || t == "[") {
                stack.push_back(t[0]);
                ++depth;
            } else if (t == ")" || t == "]") {
                if (stack.empty() || stack.back() != (t == ")" ? '(' : '[')) {
                    return false;
                }
                stack.pop_back();
                --depth;
            } else if (depth == 0) {
                if (expr_op(t)) {
                    op0 = true;
                }
                if (t == "?") {
                    question0 = true;
                }
                if (t == ":") {
                    colon0 = true;
                }
                if (t == ",") {
                    return false;  // a list, which parentheses would make a comma expression
                }
            }
        }
        if (!stack.empty() || !op0 || (colon0 && !question0)) {
            return false;
        }
        const std::string_view first = tx(b);
        const TokKind fk = toks_[b].kind;
        const bool first_ok = fk == TokKind::number || fk == TokKind::char_lit || fk == TokKind::string_lit ||
                              (fk == TokKind::identifier && !binary_alt_op(first)) ||
                              one_of(first, {"(", "!", "~", "::"});
        const std::string_view last = tx(e - 1);
        const TokKind lk = toks_[e - 1].kind;
        const bool last_ok = lk == TokKind::number || lk == TokKind::char_lit || lk == TokKind::string_lit ||
                             (lk == TokKind::identifier && !alt_op(last)) || one_of(last, {")", "]", "++", "--"});
        return first_ok && last_ok;
    }

    void hygiene_rules() {
        const bool h1 = on("HM001");
        const bool h2 = on("HM002");
        if (!h1 && !h2) {
            return;
        }
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            if (!macros_[j]) {
                continue;
            }
            const Macro& m = *macros_[j];
            std::vector<std::uint32_t> loose;  // parameters beside an expression operator
            if (h1 && m.function_like) {
                for (std::uint32_t i = m.body_begin; i < m.body_end; ++i) {
                    if (toks_[i].kind != TokKind::identifier || !is_param(m, tx(i))) {
                        continue;
                    }
                    const bool has_prev = i > m.body_begin;
                    const bool has_next = i + 1 < m.body_end;
                    if (has_prev && (tx(i - 1) == "#" || tx(i - 1) == "##")) {
                        continue;
                    }
                    if (has_next && tx(i + 1) == "##") {
                        continue;
                    }
                    if ((has_prev && expr_op(tx(i - 1))) || (has_next && expr_op(tx(i + 1)))) {
                        loose.push_back(i);
                    }
                }
            }
            bool whole = h2 && parenthesizable(m);
            const std::uint32_t line = dirs_[j].line;
            const std::string prefix = "macro " + std::string(m.name) + ": ";
            std::string loose_msg;
            if (!loose.empty()) {
                loose_msg = loose.size() == 1 ? "parameter " : "parameters ";
                for (std::size_t k = 0; k < loose.size(); ++k) {
                    loose_msg += (k == 0 ? "" : ", ") + std::string(tx(loose[k]));
                }
                loose_msg += " beside an operator, not in parentheses";
            }
            const std::string whole_msg = "the replacement list is an expression not in parentheses";
            // A marker may allow one half of the finding and not the other: the
            // half allowed is recorded as suppressed, and the other stands, with
            // a fix of its own.
            if (!loose.empty() && allowed("HM001", line)) {
                out_.suppressed.push_back(Finding{"HM001", std::string(m.name), line, prefix + loose_msg, {}, {}});
                loose.clear();
            }
            if (whole && allowed("HM002", line)) {
                out_.suppressed.push_back(Finding{"HM002", std::string(m.name), line, prefix + whole_msg, {}, {}});
                whole = false;
            }
            if (loose.empty() && !whole) {
                continue;
            }
            Finding f;
            f.key = std::string(m.name);
            f.line = line;
            std::string msg = prefix;
            if (!loose.empty()) {
                f.rule = "HM001";
                msg += loose_msg;
            }
            if (whole) {
                f.rule += f.rule.empty() ? "HM002" : ",HM002";
                msg += loose.empty() ? "" : "; ";
                msg += whole_msg;
            }
            f.message = std::move(msg);
            // Found by the fuzzer: a macro defined more than once must keep its
            // definitions identical ([cpp.replace]/2), and a fix to one alone
            // would change whether they are. No fix is certain then.
            if (definitions_of(m.name) > 1) {
                f.no_fix = std::string(m.name) +
                           " is defined more than once here, and changing one definition alone would change "
                           "whether they match";
                emit(std::move(f));
                continue;
            }
            // Opening parentheses come before the parameters' at one offset, and
            // closing ones after them, so the whole list's pair is outermost.
            if (whole) {
                // `#define S"a"+b`: a parenthesis right after an object-like
                // macro's name would make it function-like, `S(`. A space
                // before it keeps the macro what it is.
                const bool against_name = !m.function_like && !toks_[m.body_begin].space_before;
                f.fix.push_back(Edit{toks_[m.body_begin].off, 0, against_name ? " (" : "("});
            }
            for (const std::uint32_t i : loose) {
                f.fix.push_back(Edit{toks_[i].off, 0, "("});
                f.fix.push_back(Edit{toks_[i].off + toks_[i].len, 0, ")"});
            }
            if (whole) {
                const Token& last = toks_[m.body_end - 1];
                f.fix.push_back(Edit{last.off + last.len, 0, ")"});
            }
            // Its allowed parts were taken out above; emit() drops the fix
            // if it would make or break a trigraph.
            emit(std::move(f));
        }
    }

    // [cpp.replace]/2: the same kind, the same parameters, and the same tokens
    // with white space between the same ones.
    bool identical(const Macro& a, const Macro& b) const {
        if (a.function_like != b.function_like || a.params != b.params || a.variadic != b.variadic) {
            return false;
        }
        if (a.body_end - a.body_begin != b.body_end - b.body_begin) {
            return false;
        }
        for (std::uint32_t k = 0; k < a.body_end - a.body_begin; ++k) {
            const Token& x = toks_[a.body_begin + k];
            const Token& y = toks_[b.body_begin + k];
            if (text(s_, x) != text(s_, y)) {
                return false;
            }
            if (k > 0 && x.space_before != y.space_before) {
                return false;
            }
        }
        return true;
    }

    void redefinition_rule() {
        if (!on("HM003")) {
            return;
        }
        std::map<std::string_view, std::size_t> last;
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            const Directive& d = dirs_[j];
            if (d.kind == DirKind::undef) {
                if (d.tok_count >= 1) {
                    last.erase(tx(d.tok_begin));
                }
                continue;
            }
            if (d.kind != DirKind::define || !macros_[j]) {
                continue;
            }
            const Macro& m = *macros_[j];
            if (eff_depth(j) != 0) {
                last.erase(m.name);  // under a condition: whether it ran is unknown
                continue;
            }
            if (auto it = last.find(m.name); it != last.end()) {
                if (!identical(*macros_[it->second], m)) {
                    emit(Finding{
                        "HM003", std::string(m.name), d.line,
                        "macro " + std::string(m.name) + " is defined again, differently, after line " +
                            std::to_string(dirs_[it->second].line) + ", with no #undef between",
                        {}, "which definition is meant is the writer's choice"});
                }
            }
            last[m.name] = j;
        }
    }

    // ---------------------------------------------------------- HP rules

    static std::string_view directive_name(DirKind k) {
        switch (k) {
            case DirKind::else_: return "#else";
            case DirKind::endif: return "#endif";
            case DirKind::ifdef: return "#ifdef";
            case DirKind::ifndef: return "#ifndef";
            case DirKind::undef: return "#undef";
            case DirKind::if_: return "#if";
            default: return "#";
        }
    }

    // HP001: tokens after #else or #endif, or after the name of #ifdef,
    // #ifndef or #undef. GCC, Clang and MSVC warn and ignore them; a comment
    // round them keeps what each compiler did, and keeps the words.
    void extra_tokens(std::size_t j) {
        const Directive& d = dirs_[j];
        std::uint32_t keep = 0;
        if (d.kind == DirKind::ifdef || d.kind == DirKind::ifndef || d.kind == DirKind::undef) {
            if (d.tok_count == 0 || toks_[d.tok_begin].kind != TokKind::identifier) {
                return;  // no name: HP007, where it always takes effect
            }
            keep = 1;
        } else if (d.kind != DirKind::else_ && d.kind != DirKind::endif) {
            return;
        }
        if (d.tok_count <= keep) {
            return;
        }
        const Token& first = toks_[d.tok_begin + keep];
        const Token& last = toks_[d.tok_begin + d.tok_count - 1];
        const std::uint32_t from = first.off;
        const std::uint32_t to = last.off + last.len;
        const std::string_view span = s_.substr(from, to - from);
        const std::string name(directive_name(d.kind));
        Finding f{"HP001", name, d.line,
                  name + " has tokens after it, which compilers ignore: " + std::string(span), {}, {}};
        if (span.find("*/") != std::string_view::npos) {
            f.no_fix = "they hold */, which would end a comment put round them";
        } else if (span.find("/*") != std::string_view::npos) {
            f.no_fix = "they hold /*, which would be a comment inside the comment put round them";
        } else if (span.find_first_of("\r\n") != std::string_view::npos) {
            f.no_fix = "they run onto another line";
        } else if (span.find("hydrogen:") != std::string_view::npos) {
            f.no_fix = "in a comment they would become a hydrogen marker";
        } else {
            f.fix.push_back(Edit{from, 0, "/* "});
            f.fix.push_back(Edit{to, 0, " */"});
        }
        emit(std::move(f));
    }

    bool known_directive(std::string_view name) const {
        // Beyond the ones the lexer names: the standard's #line, #error,
        // #warning and #embed, and the extensions GCC, Clang and MSVC take.
        return one_of(name, {"line", "error", "warning", "embed", "include_next", "import", "ident", "sccs", "assert",
                             "unassert", "using"});
    }

    static bool reserved_macro(std::string_view name) {
        return one_of(name, {"defined", "__has_include", "__has_include_next", "__has_cpp_attribute",
                             "__has_c_attribute", "__has_embed", "__FILE__", "__LINE__", "__DATE__", "__TIME__",
                             "__cplusplus", "__STDC__", "__STDC_HOSTED__", "__STDC_VERSION__"});
    }

    // HP003, HP004 and HP005 on one #define that always takes effect.
    void replacement_rules(const Macro& m, std::size_t j) {
        const std::uint32_t line = dirs_[j].line;
        const std::string at = where(j);
        const std::string name(m.name);
        const std::uint32_t b = m.body_begin;
        const std::uint32_t e = m.body_end;
        // GNU's named variadic parameter is outside the standard: say nothing.
        const bool gnu_variadic = !m.variadic.empty() && m.variadic != "__VA_ARGS__";
        if (on("HP003") && m.function_like && !gnu_variadic) {
            for (std::uint32_t i = b; i < e; ++i) {
                if (tx(i) != "#") {
                    continue;
                }
                const bool named = i + 1 < e && toks_[i + 1].kind == TokKind::identifier &&
                                   (is_param(m, tx(i + 1)) ||
                                    (!m.variadic.empty() && (tx(i + 1) == "__VA_ARGS__" || tx(i + 1) == "__VA_OPT__")));
                if (!named) {
                    emit(Finding{"HP003", name, line,
                                 "macro " + name + ": # is not followed by a parameter ([cpp.stringize])" + at, {},
                                 "whether a parameter is missing or the # is a mistake is the writer's to say"});
                    break;
                }
            }
        }
        if (on("HP004") && b < e && (tx(b) == "##" || tx(e - 1) == "##")) {
            emit(Finding{"HP004", name, line,
                         "macro " + name + ": ## " + (tx(b) == "##" ? "begins" : "ends") +
                             " the replacement list, with nothing to join there ([cpp.concat])" + at,
                         {}, "what was to be joined is the writer's to say"});
        }
        // __VA_OPT__ is left out: an identifier like any other in C before C23.
        if (on("HP005") && m.variadic.empty()) {
            for (std::uint32_t i = b; i < e; ++i) {
                if (tx(i) == "__VA_ARGS__") {
                    emit(Finding{"HP005", name, line,
                                 "macro " + name + ": __VA_ARGS__ in a macro that takes no ... ([cpp.replace])" + at, {},
                                 "whether the macro should take ... or the name is a mistake is the writer's to say"});
                    break;
                }
            }
        }
    }

    void directive_rules() {
        for (std::size_t j = 0; j < dirs_.size(); ++j) {
            const Directive& d = dirs_[j];
            // HP001 at any depth: #else and #endif are read even in a skipped
            // group, and the fix keeps every compiler's reading wherever it is.
            if (on("HP001")) {
                extra_tokens(j);
            }
            // The rest only where the directive always takes effect, or with
            // --all-branches in a group that may be taken.
            if (!judged(j)) {
                continue;
            }
            const bool named = d.tok_count > 0 && toks_[d.tok_begin].kind == TokKind::identifier;
            switch (d.kind) {
                case DirKind::define:
                    if (macros_[j]) {
                        replacement_rules(*macros_[j], j);
                    }
                    break;
                case DirKind::if_:
                case DirKind::ifdef:
                case DirKind::ifndef:
                case DirKind::undef:
                    if (on("HP007") && (d.kind == DirKind::if_ ? d.tok_count == 0 : !named)) {
                        const std::string name(directive_name(d.kind));
                        emit(Finding{"HP007", name, d.line,
                                     (d.kind == DirKind::if_ ? name + " with no condition"
                                                              : name + " with no macro name after it") + where(j),
                                     {}, "what was to be tested is the writer's to say"});
                    }
                    break;
                case DirKind::other:
                    if (on("HP008") && d.name_len > 0 && !known_directive(s_.substr(d.name_off, d.name_len))) {
                        const std::string name = "#" + std::string(s_.substr(d.name_off, d.name_len));
                        emit(Finding{"HP008", name, d.line,
                                     name + " is no directive of the standard, nor of GCC, Clang or MSVC" + where(j), {},
                                     "what was meant is the writer's to say: Hydrogen does not guess spellings"});
                    }
                    break;
                default:
                    break;
            }
            if (on("HP009") && (d.kind == DirKind::define || d.kind == DirKind::undef) && named &&
                reserved_macro(tx(d.tok_begin))) {
                const std::string name(tx(d.tok_begin));
                emit(Finding{"HP009", name, d.line,
                             (d.kind == DirKind::define ? "#define of " : "#undef of ") + name +
                                 ", a name the standard forbids defining or undefining ([cpp.predefined])" + where(j),
                             {}, "what the writer meant to change is theirs to say"});
            }
        }
    }

    // HP002: a file that is not empty must end in a newline, and not in a
    // backslash before it (C, [lex.phases] in C++ adds one).
    void final_newline_rule() {
        if (!on("HP002")) {
            return;
        }
        const std::size_t start = s_.starts_with("\xEF\xBB\xBF") ? 3 : 0;
        if (s_.size() <= start || s_.back() == '\n' || s_.back() == '\r') {
            return;
        }
        const auto line = static_cast<std::uint32_t>(nl_.line_starts.size());
        // The kind HL004 would make every newline, so the two never disagree.
        const std::string_view newline = nl_text(majority(nl_));
        Finding f{"HP002", "(file)", line, "the file does not end in a newline", {}, {}};
        // A backslash, then only spaces or tabs, then a newline is a line
        // splice (C++23, P2223): the newline would join the last line to
        // nothing and change it. Found by the fuzzer, through the structure
        // check.
        const std::size_t last = s_.find_last_not_of(" \t");
        if (last != std::string_view::npos && s_[last] == '\\') {
            f.no_fix = "it ends in a backslash, and a newline after it would be a line splice at the end of the file";
        } else {
            f.fix.push_back(Edit{static_cast<std::uint32_t>(s_.size()), 0, std::string(newline)});
        }
        emit(std::move(f));
    }

    // ---------------------------------------------------------- HL rules

    // The region of the lexer's holding off, or nullptr.
    const LexRegion* region_at(std::uint32_t off) const {
        const auto it = std::upper_bound(lexregions_.begin(), lexregions_.end(), off,
                                         [](std::uint32_t o, const LexRegion& r) { return o < r.off; });
        if (it == lexregions_.begin()) {
            return nullptr;
        }
        const LexRegion& r = *(it - 1);
        return off < r.off + r.len ? &r : nullptr;
    }

    bool in_raw(std::uint32_t off) const {
        const LexRegion* r = region_at(off);
        return r && r->kind == RegionKind::raw_string;
    }

    static bool newline_at(std::string_view s, std::size_t k) { return k < s.size() && (s[k] == '\n' || s[k] == '\r'); }

    void lexical_rules() {
        // HL001: a backslash, spaces or tabs, a newline -- outside comments
        // (a // comment's is HL002's; in a block comment a splice changes
        // nothing) and raw strings (whose bytes are their value).
        if (on("HL001")) {
            for (std::size_t k = 0; k < s_.size(); ++k) {
                if (s_[k] != '\\') {
                    continue;
                }
                std::size_t q = k + 1;
                while (q < s_.size() && (s_[q] == ' ' || s_[q] == '\t')) {
                    ++q;
                }
                if (q == k + 1 || !newline_at(s_, q) || region_at(static_cast<std::uint32_t>(k))) {
                    continue;
                }
                emit(Finding{"HL001", "\\", line_at(nl_, static_cast<std::uint32_t>(k)),
                             "a backslash, then white space, then a newline: a line splice in C++23, GCC and Clang, "
                             "but not in every compiler",
                             {Edit{static_cast<std::uint32_t>(k + 1), static_cast<std::uint32_t>(q - k - 1), ""}},
                             {}});
                k = q;
            }
        }
        for (const LexRegion& r : lexregions_) {
            const std::string_view body = s_.substr(r.off, r.len);
            // HL002: a // comment that runs onto the next line.
            if (r.kind == RegionKind::line_comment && on("HL002") && body.find_first_of("\r\n") != std::string_view::npos) {
                emit(Finding{"HL002", "//", line_at(nl_, r.off),
                             "this // comment ends in a line splice, so the next line is part of the comment", {},
                             "whether the next line was meant to be code is the writer's to say"});
            }
            // HL003: `/*` inside a block comment.
            if (r.kind == RegionKind::block_comment && on("HL003") && r.len > 4) {
                const std::size_t inner = body.substr(2, body.size() - 4).find("/*");
                if (inner != std::string_view::npos) {
                    emit(Finding{"HL003", "/*", line_at(nl_, static_cast<std::uint32_t>(r.off + 2 + inner)),
                                 "/* inside a block comment: the comment ends at the first */, not a matching one", {},
                                 "whether code was commented out here, and how much, is the writer's to say"});
                }
            }
        }
        // HL004: more than one kind of newline.
        const int kinds = (nl_.count[0] > 0) + (nl_.count[1] > 0) + (nl_.count[2] > 0);
        if (kinds > 1 && on("HL004")) {
            const Nl want = majority(nl_);
            Finding f{"HL004", "(file)", 0,
                      "mixed newlines: " + std::to_string(nl_.count[0]) + " LF, " + std::to_string(nl_.count[1]) +
                          " CR LF, " + std::to_string(nl_.count[2]) + " lone CR",
                      {}, {}};
            bool raw = false;
            for (std::size_t i = 0; i < nl_.ends.size(); ++i) {
                const auto [off, kind] = nl_.ends[i];
                if (kind == want) {
                    continue;
                }
                if (f.line == 0) {
                    f.line = static_cast<std::uint32_t>(i + 1);
                }
                raw = raw || in_raw(off);
                f.fix.push_back(Edit{off, kind == Nl::crlf ? 2u : 1u, std::string(nl_text(want))});
            }
            if (raw) {
                f.fix.clear();
                f.no_fix = "a newline to change is inside a raw string literal, whose bytes are its value";
            }
            emit(std::move(f));
        }
        // HL005: trigraphs, outside raw strings.
        if (on("HL005")) {
            std::size_t n = 0;
            std::uint32_t first = 0;
            for (std::size_t k = 0; k + 2 < s_.size(); ++k) {
                if (s_[k] == '?' && s_[k + 1] == '?' && std::string_view("=/'()!<>-").find(s_[k + 2]) != std::string_view::npos &&
                    !in_raw(static_cast<std::uint32_t>(k))) {
                    if (n++ == 0) {
                        first = static_cast<std::uint32_t>(k);
                    }
                    k += 2;
                }
            }
            if (n > 0) {
                emit(Finding{"HL005", "??", line_at(nl_, first),
                             std::to_string(n) + " trigraph" + (n == 1 ? "" : "s") + ", first " +
                                 std::string(s_.substr(first, 3)) +
                                 ": C before C23 replaces them, C++17 and later do not",
                             {}, "whether the characters or the replacement were meant is the writer's to say"});
            }
        }
        // HL006: bytes that are not UTF-8.
        if (on("HL006")) {
            if (const auto bad = hydrogen::first_invalid_utf8(s_)) {
                emit(Finding{"HL006", "(file)", line_at(nl_, static_cast<std::uint32_t>(*bad)),
                             "bytes that are not UTF-8, first at byte " + std::to_string(*bad), {},
                             "which encoding the file was written in is not in its bytes"});
            }
        }
        // HL007: a byte order mark after the first byte.
        if (on("HL007")) {
            const std::size_t bom = s_.find("\xEF\xBB\xBF", 1);
            if (bom != std::string_view::npos) {
                emit(Finding{"HL007", "(file)", line_at(nl_, static_cast<std::uint32_t>(bom)),
                             "a UTF-8 byte order mark at byte " + std::to_string(bom) + ", not at the start", {},
                             "whether it is a stray from joined files or meant as a character is the writer's to say"});
            }
        }
    }

    // What the tree rules read: the include guard, the quoted #includes, the
    // markers.
    void facts() {
        for (const Allow& a : allows_) {
            out_.allows.push_back(AllowMark{a.line, std::string(s_.substr(a.off, a.len))});
        }
        // The file's include guard: a strict guard round everything in it --
        // every code token and every directive but #pragma lines -- not the
        // same idiom round a few lines, which is a default definition
        // (libstdc++'s `#ifndef _GLIBCXX_MOF_CV`) or a block of shared types.
        if (kind_ == FileKind::header) {
            for (const Region& r : regions_) {
                if (!r.strict_guard || dirs_[r.open].depth != 0 || r.has_else) {
                    continue;
                }
                bool whole = lr_.code_tokens == 0 ||
                             (lr_.first_code >= dirs_[r.open].end && lr_.last_code_end <= dirs_[r.close].begin);
                for (std::size_t j = 0; whole && j < dirs_.size(); ++j) {
                    whole = (j >= r.open && j <= r.close) || dirs_[j].kind == DirKind::pragma;
                }
                if (whole) {
                    out_.guard = std::string(r.name);
                    out_.guard_line = dirs_[r.open].line;
                    break;
                }
            }
        }
        for (const Directive& d : dirs_) {
            if (d.kind != DirKind::include || d.tok_count == 0) {
                continue;
            }
            const Token& t = toks_[d.tok_begin];
            const std::string_view w = text(s_, t);
            if (t.kind == TokKind::string_lit && w.size() >= 2 && w.front() == '"' && w.back() == '"') {
                out_.includes.push_back(IncludeFact{d.line, t.off + 1, t.len - 2, std::string(w.substr(1, w.size() - 2))});
            }
        }
    }

    FileKind kind_;
    std::string_view s_;
    const Options& opt_;
    std::span<const Token> toks_;
    std::span<const Directive> dirs_;
    std::span<const Allow> allows_;
    std::span<const LexRegion> lexregions_;
    NewlineScan nl_;
    std::vector<bool> dead_;
    const LexResult& lr_;
    std::vector<std::optional<Macro>> macros_;
    std::vector<Region> regions_;
    std::vector<std::uint32_t> eff_;
    std::map<std::string_view, std::size_t> definitions_;
    Analysis out_;
};

}  // namespace

std::span<const std::string_view> all_rules() { return rule_ids; }

FileKind file_kind(std::string_view filename) {
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos) {
        return FileKind::other;
    }
    std::string ext(filename.substr(dot + 1));
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (one_of(ext, {"h", "hh", "hpp", "hxx", "h++"})) {
        return FileKind::header;
    }
    // Pieces meant to be included inside a guarded header get the macro rules
    // and not the guard rules.
    if (one_of(ext, {"c", "cc", "cpp", "cxx", "c++", "ixx", "cppm", "inl", "ipp", "tpp", "tcc"})) {
        return FileKind::source;
    }
    return FileKind::other;
}

std::expected<Analysis, LexRefusal> analyze(FileKind kind, std::string_view src, const Options& options) {
    if (kind == FileKind::other) {
        return Analysis{};
    }
    std::vector<Token> toks(std::min(src.size() + 1, max_tokens));
    std::vector<Directive> dirs(std::min(src.size() / 2 + 1, max_directives));
    std::vector<Allow> allows(std::min(src.size() / 2 + 1, max_allows));
    std::vector<LexRegion> regions(std::min(src.size() / 2 + 1, max_regions));
    auto lr = lex(src, toks, dirs, allows, regions);
    if (!lr) {
        return std::unexpected(lr.error());
    }
    return Checker(kind, src, options, std::span<const Token>(toks.data(), lr->tokens),
                   std::span<const Directive>(dirs.data(), lr->directives),
                   std::span<const Allow>(allows.data(), lr->allows),
                   std::span<const LexRegion>(regions.data(), lr->regions), *lr)
        .run();
}

bool allowed_by_marker(const Analysis& a, std::string_view rule, std::uint32_t line) {
    for (const AllowMark& m : a.allows) {
        if ((m.line == line || m.line + 1 == line) && m.rule == rule) {
            return true;
        }
    }
    return false;
}

void add_finding(Analysis& a, Finding f) {
    // A combined rule ("HT002,HT003") is allowed when a marker names each.
    bool allowed = true;
    std::string_view rules = f.rule;
    while (!rules.empty()) {
        const std::size_t comma = rules.find(',');
        allowed = allowed && allowed_by_marker(a, rules.substr(0, comma), f.line);
        rules = comma == std::string_view::npos ? std::string_view{} : rules.substr(comma + 1);
    }
    std::vector<Finding>& into = allowed ? a.suppressed : a.findings;
    if (allowed) {
        f.fix.clear();
        f.no_fix.clear();
    }
    const auto at = std::upper_bound(into.begin(), into.end(), f.line,
                                     [](std::uint32_t line, const Finding& g) { return line < g.line; });
    into.insert(at, std::move(f));
}

bool changes_trigraphs(std::string_view src, std::span<const Edit> edits) {
    const auto count = [](std::string_view s) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 2 < s.size(); ++i) {
            n += s[i] == '?' && s[i + 1] == '?' && std::string_view("=/'()!<>-").find(s[i + 2]) != std::string_view::npos;
        }
        return n;
    };
    for (const Edit& e : edits) {
        if (e.off > src.size() || e.len > src.size() - e.off) {
            return true;
        }
        const std::size_t from = e.off < 2 ? 0 : e.off - 2;
        const std::size_t to = std::min(src.size(), std::size_t{e.off} + e.len + 2);
        const std::string before(src.substr(from, to - from));
        const std::string after = std::string(src.substr(from, e.off - from)) + e.text +
                                  std::string(src.substr(e.off + e.len, to - e.off - e.len));
        if (count(before) != count(after)) {
            return true;
        }
    }
    return false;
}

std::string apply_edits(std::string_view src, std::span<const Edit> edits) {
    std::vector<const Edit*> order;
    order.reserve(edits.size());
    for (const Edit& e : edits) {
        order.push_back(&e);
    }
    // By offset, and at one offset an insertion before a replacement that
    // starts there: an insertion at X goes before byte X, which the
    // replacement then replaces (a `)` at the end of a line stays on it
    // when HL004 changes that line's newline).
    std::stable_sort(order.begin(), order.end(), [](const Edit* a, const Edit* b) {
        return a->off != b->off ? a->off < b->off : (a->len == 0 && b->len > 0);
    });
    std::string out;
    out.reserve(src.size() + 64);
    std::size_t at = 0;
    for (const Edit* e : order) {
        if (e->off >= at) {
            out.append(src.substr(at, e->off - at));
            at = e->off;
        }
        out.append(e->text);
        at = std::max<std::size_t>(at, std::size_t{e->off} + e->len);
    }
    out.append(src.substr(std::min(at, src.size())));
    return out;
}

namespace {

std::size_t count_lines(std::string_view s) { return static_cast<std::size_t>(std::count(s.begin(), s.end(), '\n')); }

void put_lines(std::string& out, char sign, std::string_view region, bool empty_region) {
    if (empty_region) {
        return;
    }
    std::size_t start = 0;
    while (true) {
        const std::size_t nl = region.find('\n', start);
        std::string_view line = region.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        out.push_back(sign);
        out.append(line);
        out.push_back('\n');
        if (nl == std::string_view::npos) {
            break;
        }
        start = nl + 1;
    }
}

}  // namespace

std::string render_diff(std::string_view path, std::string_view src, std::span<const Edit> edits) {
    if (edits.empty()) {
        return {};
    }
    std::size_t lo = src.size(), hi = 0;
    long long delta = 0;
    for (const Edit& e : edits) {
        lo = std::min<std::size_t>(lo, e.off);
        hi = std::max<std::size_t>(hi, std::size_t{e.off} + e.len);
        delta += static_cast<long long>(e.text.size()) - static_cast<long long>(e.len);
    }
    const std::string after = apply_edits(src, edits);
    std::size_t start = lo;
    while (start > 0 && src[start - 1] != '\n') {
        --start;
    }
    std::size_t old_end = std::max(hi, lo);
    while (old_end < src.size() && src[old_end] != '\n') {
        ++old_end;
    }
    const std::size_t new_end = static_cast<std::size_t>(static_cast<long long>(old_end) + delta);
    const std::string_view old_region = src.substr(start, old_end - start);
    const std::string_view new_region = std::string_view(after).substr(start, new_end - start);
    // A region at the very end of a file that ends with a newline holds no line.
    const bool old_empty = old_region.empty() && start == src.size() && (start == 0 || src[start - 1] == '\n');
    const std::size_t first = count_lines(src.substr(0, start)) + 1;
    const std::size_t old_n = old_empty ? 0 : count_lines(old_region) + 1;
    const std::size_t new_n = count_lines(new_region) + 1;
    std::string out;
    out += "--- a/" + std::string(path) + "\n";
    out += "+++ b/" + std::string(path) + "\n";
    out += "@@ -" + std::to_string(first) + "," + std::to_string(old_n) + " +" + std::to_string(first) + "," +
           std::to_string(new_n) + " @@\n";
    put_lines(out, '-', old_region, old_empty);
    put_lines(out, '+', new_region, false);
    return out;
}

namespace {

bool is_newline_seq(std::string_view src, std::size_t off, std::size_t len) {
    if (len == 2) {
        return src.substr(off, 2) == "\r\n";
    }
    if (len != 1) {
        return false;
    }
    if (src[off] == '\n') {
        return off == 0 || src[off - 1] != '\r';
    }
    return src[off] == '\r' && (off + 1 >= src.size() || src[off + 1] != '\n');
}

bool ascii_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

// The headers of the C and C++ standard libraries: the only ones a repair
// may add.
constexpr std::string_view standard_headers[] = {
    "algorithm", "any", "array", "atomic", "barrier", "bit", "bitset", "cassert", "cctype", "cerrno", "cfenv",
    "cfloat", "charconv", "chrono", "cinttypes", "climits", "clocale", "cmath", "codecvt", "compare", "complex",
    "concepts", "condition_variable", "coroutine", "csetjmp", "csignal", "cstdarg", "cstddef", "cstdint",
    "cstdio", "cstdlib", "cstring", "ctime", "cuchar", "cwchar", "cwctype", "deque", "exception", "execution",
    "expected", "filesystem", "flat_map", "flat_set", "format", "forward_list", "fstream", "functional",
    "future", "generator", "initializer_list", "iomanip", "ios", "iosfwd", "iostream", "istream", "iterator",
    "latch", "limits", "list", "locale", "map", "mdspan", "memory", "memory_resource", "mutex", "new",
    "numbers", "numeric", "optional", "ostream", "print", "queue", "random", "ranges", "ratio", "regex",
    "scoped_allocator", "semaphore", "set", "shared_mutex", "source_location", "span", "spanstream", "sstream",
    "stack", "stacktrace", "stdexcept", "stdfloat", "stop_token", "streambuf", "string", "string_view",
    "syncstream", "system_error", "thread", "tuple", "type_traits", "typeindex", "typeinfo", "unordered_map",
    "unordered_set", "utility", "valarray", "variant", "vector", "version", "assert.h", "complex.h", "ctype.h",
    "errno.h", "fenv.h", "float.h", "inttypes.h", "iso646.h", "limits.h", "locale.h", "math.h", "setjmp.h",
    "signal.h", "stdalign.h", "stdarg.h", "stdatomic.h", "stdbit.h", "stdbool.h", "stdckdint.h", "stddef.h",
    "stdint.h", "stdio.h", "stdlib.h", "stdnoreturn.h", "string.h", "tgmath.h", "threads.h", "time.h",
    "uchar.h", "wchar.h", "wctype.h"};

}  // namespace

bool is_standard_header(std::string_view name) {
    return std::find(std::begin(standard_headers), std::end(standard_headers), name) != std::end(standard_headers);
}

std::expected<void, std::string> check_fix_shape(const Finding& f, std::string_view src) {
    if (f.fix.empty()) {
        return std::unexpected("a finding with no fix has nothing to apply");
    }
    for (const Edit& e : f.fix) {
        if (e.off > src.size() || e.len > src.size() - e.off) {
            return std::unexpected(f.rule + ": a fix past the end of the file");
        }
    }
    if (changes_trigraphs(src, f.fix)) {
        return std::unexpected(f.rule + ": a fix that makes or breaks a trigraph");
    }
    const auto insertions_only = [&] {
        return std::all_of(f.fix.begin(), f.fix.end(), [](const Edit& e) { return e.len == 0; });
    };
    const auto all_of_text = [&](std::initializer_list<std::string_view> allowed) {
        return std::all_of(f.fix.begin(), f.fix.end(), [&](const Edit& e) { return one_of(e.text, allowed); });
    };
    const auto one = [&](std::uint32_t len, std::string_view was, std::string_view text) {
        return f.fix.size() == 1 && f.fix[0].len == len && src.substr(f.fix[0].off, len) == was && f.fix[0].text == text;
    };
    if (f.rule == "HM001" || f.rule == "HM002" || f.rule == "HM001,HM002") {
        if (!insertions_only()) {
            return std::unexpected(f.rule + ": a fix that removes or replaces bytes; this rule only inserts");
        }
        if (!all_of_text({"(", " (", ")"})) {
            return std::unexpected(f.rule + ": a fix that inserts more than parentheses");
        }
        const auto opens = std::count_if(f.fix.begin(), f.fix.end(), [](const Edit& e) { return e.text != ")"; });
        if (static_cast<std::size_t>(opens) * 2 != f.fix.size()) {
            return std::unexpected(f.rule + ": a fix whose parentheses do not pair");
        }
        return {};
    }
    if (f.rule == "HP001") {
        if (!insertions_only() || f.fix.size() != 2 || f.fix[0].text != "/* " || f.fix[1].text != " */" ||
            f.fix[0].off >= f.fix[1].off) {
            return std::unexpected("HP001: a fix that is not one comment round tokens");
        }
        const std::string_view inside = src.substr(f.fix[0].off, f.fix[1].off - f.fix[0].off);
        if (inside.find("*/") != std::string_view::npos || inside.find("/*") != std::string_view::npos ||
            inside.find_first_of("\r\n") != std::string_view::npos) {
            return std::unexpected("HP001: a comment that would end early, hold a comment or cross a line");
        }
        return {};
    }
    if (f.rule == "HP002") {
        if (!insertions_only() || f.fix.size() != 1 || f.fix[0].off != src.size() || !all_of_text({"\n", "\r\n", "\r"})) {
            return std::unexpected("HP002: a fix that is not one newline at the end");
        }
        return {};
    }
    if (f.rule == "HL001") {
        for (const Edit& e : f.fix) {
            const std::string_view gone = src.substr(e.off, e.len);
            if (e.len == 0 || !e.text.empty() || gone.find_first_not_of(" \t") != std::string_view::npos ||
                e.off == 0 || src[e.off - 1] != '\\' || e.off + e.len >= src.size() ||
                (src[e.off + e.len] != '\n' && src[e.off + e.len] != '\r')) {
                return std::unexpected("HL001: a fix that is not white space taken from between a backslash and a newline");
            }
        }
        return {};
    }
    if (f.rule == "HL004") {
        for (const Edit& e : f.fix) {
            if (!is_newline_seq(src, e.off, e.len) || !one_of(e.text, {"\n", "\r\n", "\r"}) || e.text != f.fix[0].text ||
                src.substr(e.off, e.len) == e.text) {
                return std::unexpected("HL004: a fix that is not newlines made one kind");
            }
        }
        return {};
    }
    if (f.rule == "HT002" || f.rule == "HT003" || f.rule == "HT002,HT003") {
        const bool cases = f.rule != "HT003";
        const bool slashes = f.rule != "HT002";
        if (f.fix.size() != 1 || f.fix[0].len == 0 || f.fix[0].len != f.fix[0].text.size()) {
            return std::unexpected(f.rule + ": a fix that is not one path replaced by one as long");
        }
        const std::string_view was = src.substr(f.fix[0].off, f.fix[0].len);
        const std::string_view now = f.fix[0].text;
        if (was == now) {
            return std::unexpected(f.rule + ": a fix that changes nothing");
        }
        for (std::size_t i = 0; i < was.size(); ++i) {
            const char a = was[i];
            const char b = now[i];
            const bool same = a == b || (cases && ascii_alpha(a) && ascii_lower(a) == ascii_lower(b)) ||
                              (slashes && a == '\\' && b == '/');
            if (!same) {
                return std::unexpected(f.rule + ": a fix that changes a path by more than " +
                                       (cases && slashes ? "case and backslashes" : cases ? "case" : "backslashes"));
            }
        }
        return {};
    }
    if (f.rule == "HC001") {
        // A repair: its entry in the repair list, and nothing else.
        const std::string& r = f.repair;
        bool ok = false;
        if (r == "semicolon") {
            ok = one(0, "", ";");
        } else if (r == "typename") {
            ok = one(0, "", "typename ");
        } else if (r == "template") {
            ok = one(0, "", "template ");
        } else if (r == "arrow") {
            ok = one(1, ".", "->");
        } else if (r == "dot") {
            ok = one(2, "->", ".");
        } else if (r == "include") {
            const Edit& e = f.fix[0];
            std::string_view t = e.text;
            ok = f.fix.size() == 1 && e.len == 0 && (e.off == 0 || src[e.off - 1] == '\n' || src[e.off - 1] == '\r') &&
                 t.starts_with("#include <");
            if (ok) {
                t.remove_prefix(10);
                std::size_t nl = t.size();
                for (const std::string_view end : {">\r\n", ">\n", ">\r"}) {
                    if (t.ends_with(end)) {
                        nl = t.size() - end.size();
                        break;
                    }
                }
                ok = nl < t.size() && is_standard_header(t.substr(0, nl));
            }
        } else {
            return std::unexpected("HC001: no repair named " + (r.empty() ? std::string("(none)") : r));
        }
        if (!ok) {
            return std::unexpected("HC001: a fix that is not the " + r + " repair");
        }
        return {};
    }
    if (f.rule == "HC002" || f.rule == "HX001") {
        // As the tool gave them: inside the file, none overlapping, and two
        // insertions never at one place, where their order would be a guess.
        std::vector<Edit> sorted(f.fix.begin(), f.fix.end());
        std::stable_sort(sorted.begin(), sorted.end(), [](const Edit& a, const Edit& b) { return a.off < b.off; });
        bool changes = false;
        for (std::size_t i = 0; i < sorted.size(); ++i) {
            changes = changes || src.substr(sorted[i].off, sorted[i].len) != sorted[i].text;
            if (i > 0) {
                const Edit& p = sorted[i - 1];
                if (p.off + p.len > sorted[i].off || (p.off == sorted[i].off && p.len == 0 && sorted[i].len == 0)) {
                    return std::unexpected(f.rule + ": the tool's edits overlap or meet at one place");
                }
            }
        }
        if (!changes) {
            return std::unexpected(f.rule + ": a fix that changes nothing");
        }
        return {};
    }
    return std::unexpected(f.rule + ": Hydrogen makes no fix for this rule");
}

namespace {

struct Lexed {
    std::vector<Token> toks;
    std::vector<Directive> dirs;
    std::vector<Allow> allows;
    std::expected<LexResult, LexRefusal> r;

    explicit Lexed(std::string_view src)
        : toks(std::min(src.size() + 1, max_tokens)),
          dirs(std::min(src.size() / 2 + 1, max_directives)),
          allows(std::min(src.size() / 2 + 1, max_allows)),
          r(lex(src, toks, dirs, allows)) {}
};

// A token as phase 2 leaves it: its line splices taken out, so that white
// space in a splice and the kind of its newline are not differences.
std::string phase2(std::string_view t) {
    std::string out;
    out.reserve(t.size());
    for (std::size_t k = 0; k < t.size(); ++k) {
        if (t[k] == '\\') {
            std::size_t q = k + 1;
            while (q < t.size() && (t[q] == ' ' || t[q] == '\t')) {
                ++q;
            }
            if (q < t.size() && (t[q] == '\n' || t[q] == '\r')) {
                k = q + ((t[q] == '\r' && q + 1 < t.size() && t[q + 1] == '\n') ? 1 : 0);
                continue;
            }
        }
        out.push_back(t[k]);
    }
    return out;
}

// Whether an #include's path token changed only in the case of letters or
// in backslashes made slashes.
bool path_variant(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i] && !(ascii_alpha(a[i]) && ascii_lower(a[i]) == ascii_lower(b[i])) &&
            !(a[i] == '\\' && b[i] == '/')) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::expected<void, std::string> check_same_structure(std::string_view before, std::string_view after) {
    const Lexed a(before);
    const Lexed b(after);
    if (!a.r || !b.r) {
        return std::unexpected(std::string("the file before or after the fix cannot be read"));
    }
    if (a.r->directives != b.r->directives) {
        return std::unexpected("the fix changed the number of directives");
    }
    if (a.r->code_tokens != b.r->code_tokens) {
        return std::unexpected("the fix changed the code outside directives");
    }
    if (a.r->allows != b.r->allows || a.r->no_guard_marker != b.r->no_guard_marker) {
        return std::unexpected("the fix changed the hydrogen markers");
    }
    for (std::uint32_t j = 0; j < a.r->directives; ++j) {
        const Directive& x = a.dirs[j];
        const Directive& y = b.dirs[j];
        if (x.kind != y.kind || x.line != y.line) {
            return std::unexpected("the fix changed the directive on line " + std::to_string(x.line));
        }
        const auto tok = [](const Lexed& l, std::string_view s, const Directive& d, std::uint32_t k) {
            return phase2(text(s, l.toks[d.tok_begin + k]));
        };
        bool same = x.tok_count == y.tok_count;
        for (std::uint32_t k = 0; same && k < x.tok_count; ++k) {
            same = tok(a, before, x, k) == tok(b, after, y, k);
        }
        if (same) {
            continue;
        }
        bool fits = false;
        if (x.kind == DirKind::define) {
            // The same tokens, with parentheses added and nothing else.
            std::uint32_t i = 0, k = 0;
            fits = true;
            while (fits && k < y.tok_count) {
                const std::string t = tok(b, after, y, k);
                if (i < x.tok_count && tok(a, before, x, i) == t) {
                    ++i;
                    ++k;
                } else if (t == "(" || t == ")") {
                    ++k;
                } else {
                    fits = false;
                }
            }
            fits = fits && i == x.tok_count;
        } else if (x.kind == DirKind::include) {
            // The path alone changed, in case or backslashes.
            fits = x.tok_count == y.tok_count;
            for (std::uint32_t k = 0; fits && k < x.tok_count; ++k) {
                const std::string p = tok(a, before, x, k);
                const std::string q = tok(b, after, y, k);
                fits = p == q || (a.toks[x.tok_begin + k].kind == TokKind::string_lit && path_variant(p, q));
            }
        } else if (x.kind == DirKind::else_ || x.kind == DirKind::endif || x.kind == DirKind::ifdef ||
                   x.kind == DirKind::ifndef || x.kind == DirKind::undef) {
            // Trailing tokens taken out, the rest as it was.
            fits = y.tok_count < x.tok_count;
            for (std::uint32_t k = 0; fits && k < y.tok_count; ++k) {
                fits = tok(a, before, x, k) == tok(b, after, y, k);
            }
        }
        if (!fits) {
            return std::unexpected("the fix changed the tokens of the directive on line " + std::to_string(x.line));
        }
    }
    return {};
}

}  // namespace hydrogen
