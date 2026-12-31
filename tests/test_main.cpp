// Hydrogen's unit tests: no framework, one executable, exit 0 when every
// check holds.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <print>
#include <source_location>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/build.hpp"
#include "hydrogen/decision.hpp"
#include "hydrogen/engine.hpp"
#include "hydrogen/json.hpp"
#include "hydrogen/lexer.hpp"
#include "hydrogen/platform.hpp"
#include "hydrogen/process.hpp"
#include "hydrogen/receipt.hpp"
#include "hydrogen/repair.hpp"
#include "hydrogen/interact.hpp"
#include "hydrogen/sha256.hpp"
#include "hydrogen/yaml.hpp"
#include "hydrogen/tree.hpp"
#include "hydrogen/updater.hpp"

#include <chrono>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace hydrogen;
namespace fs = std::filesystem;

namespace {

int checks = 0;
int failures = 0;

void check(bool ok, std::string_view what, std::source_location at = std::source_location::current()) {
    ++checks;
    if (!ok) {
        ++failures;
        std::print(stderr, "{}:{}: FAILED: {}\n", at.file_name(), at.line(), what);
    }
}

// ---------------------------------------------------------------- SHA-256

void test_sha256() {
    check(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 of nothing");
    check(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 of abc");
    check(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "sha256 of the 448-bit message");
    check(sha256_hex(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
          "sha256 of a million a");
    // Pieces of every size give the digest of the whole, across every padding
    // boundary (55, 56, 63, 64 and 65 bytes among them).
    for (std::size_t len = 0; len < 200; ++len) {
        std::string msg;
        for (std::size_t i = 0; i < len; ++i) {
            msg.push_back(static_cast<char>((i * 131 + len) & 0xFF));
        }
        const std::string whole = sha256_hex(msg);
        for (std::size_t piece = 1; piece <= 70; piece += 23) {
            Sha256 h;
            for (std::size_t at = 0; at < msg.size(); at += piece) {
                h.update(std::string_view(msg).substr(at, piece));
            }
            const auto d = h.finish();
            check(to_hex(d) == whole, "sha256 in pieces of " + std::to_string(piece) + " at length " +
                                          std::to_string(len));
        }
    }
}

// ---------------------------------------------------------------- JSON

void test_json() {
    auto j = parse_json(R"({"a": [1, -2.5e3, true, false, null], "s": "x\"\\\/\b\f\n\r\té😀"})");
    check(j.has_value(), "a JSON document parses");
    if (j) {
        const Json* a = j->get("a");
        check(a != nullptr && a->items.size() == 5 && a->items[1].text == "-2.5e3", "array and number text");
        const std::string* s = j->get_string("s");
        check(s != nullptr && *s == "x\"\\/\b\f\n\r\t\xC3\xA9\xF0\x9F\x98\x80", "string escapes and surrogates");
    }
    for (const std::string_view bad : {R"({"a":1,})", R"({"a":1,"a":2})", "[1,]", "01", "1.", "\"\x01\"",
                                       R"("\ud800")", R"("\udc00")", "{} x", R"({"a" 1})", "-", "tru"}) {
        check(!parse_json(bad).has_value(), "refuses " + std::string(bad));
    }
    std::string deep(65, '[');
    deep += std::string(65, ']');
    check(!parse_json(deep).has_value(), "refuses nesting past 64");
    std::string out;
    append_json_string(out, std::string_view("q\"b\\n\n\x01\x7F\xC3\xA9", 10));
    auto back = parse_json(out);
    check(back && back->text == std::string_view("q\"b\\n\n\x01\x7F\xC3\xA9", 10), "a string escaped and read back");
}

// ---------------------------------------------------------------- lexer

struct Lexed {
    std::vector<Token> toks = std::vector<Token>(4096);
    std::vector<Directive> dirs = std::vector<Directive>(1024);
    std::vector<Allow> allows = std::vector<Allow>(64);
    std::expected<LexResult, LexRefusal> r;
};

Lexed lexed(std::string_view src) {
    Lexed l;
    l.r = lex(src, l.toks, l.dirs, l.allows);
    return l;
}

std::vector<DirKind> kinds(const Lexed& l) {
    std::vector<DirKind> k;
    for (std::uint32_t i = 0; l.r && i < l.r->directives; ++i) {
        k.push_back(l.dirs[i].kind);
    }
    return k;
}

std::vector<std::string> dir_tokens(std::string_view src, const Lexed& l, std::size_t d) {
    std::vector<std::string> out;
    const Directive& dir = l.dirs[d];
    for (std::uint32_t i = 0; i < dir.tok_count; ++i) {
        out.emplace_back(text(src, l.toks[dir.tok_begin + i]));
    }
    return out;
}

void test_lexer() {
    {
        const std::string_view s = "#define A 1\n#if A\n#endif\n";
        auto l = lexed(s);
        check(kinds(l) == std::vector<DirKind>{DirKind::define, DirKind::if_, DirKind::endif}, "three directives");
        check(dir_tokens(s, l, 0) == std::vector<std::string>{"A", "1"}, "define's tokens");
        check(l.dirs[2].line == 3, "lines counted");
    }
    check(kinds(lexed("const char* s = \"#define X\";\n")).empty(), "a # in a string starts nothing");
    {
        const std::string_view s = "auto r = R\"x(\n#define Y\n)x\";\n#define Z\n";
        auto l = lexed(s);
        check(kinds(l) == std::vector<DirKind>{DirKind::define} && dir_tokens(s, l, 0)[0] == "Z",
              "a raw string's lines are not directives");
    }
    {
        auto l = lexed("/* a\n b */ #define X\nint a; /* c */ #define Y\n");
        check(kinds(l) == std::vector<DirKind>{DirKind::define} && l.dirs[0].line == 2,
              "a # after a comment that began the line is a directive, after code it is not");
    }
    check(!lexed("#def\\\nine X\n").r.has_value(), "a splice inside a directive's name is refused");
    {
        const std::string_view s = "#define X \\\n 1\n#define Y \\  \t\n 2\n";
        auto l = lexed(s);
        check(kinds(l).size() == 2 && dir_tokens(s, l, 0) == std::vector<std::string>{"X", "1"} &&
                  dir_tokens(s, l, 1) == std::vector<std::string>{"Y", "2"},
              "splices between tokens, with C++23's trailing white space");
    }
    {
        const std::string_view s = "int x = 1'000'000;\nchar c = 'a';\n#define Y\n";
        check(kinds(lexed(s)) == std::vector<DirKind>{DirKind::define}, "digit separators are not quotes");
    }
    check(kinds(lexed("#error don't\n#define Q\n")) == std::vector<DirKind>{DirKind::other, DirKind::define},
          "an unterminated quote ends with its line");
    {
        auto l = lexed("#define A\r\n#define B\r#define C\n");
        check(l.r && l.r->directives == 3 && l.dirs[1].line == 2 && l.dirs[2].line == 3, "CR LF and lone CR");
    }
    {
        auto l = lexed("\xEF\xBB\xBF#pragma once\n");
        check(kinds(l) == std::vector<DirKind>{DirKind::pragma}, "a byte order mark is passed over");
    }
    check(!lexed("#if 1\n").r.has_value(), "an unclosed #if is refused");
    check(!lexed("#endif\n").r.has_value(), "a stray #endif is refused");
    check(!lexed("#if 1\n#else\n#else\n#endif\n").r.has_value(), "a second #else is refused");
    check(!lexed("#if 1\n#else\n#elif 2\n#endif\n").r.has_value(), "#elif after #else is refused");
    check(!lexed("/* never").r.has_value(), "an endless comment is refused");
    check(!lexed("auto s = R\"(never\n").r.has_value(), "an endless raw string is refused");
    check(!lexed("%:define X\n").r.has_value(), "a digraph directive is refused");
    check(!lexed("#define X <%\n").r.has_value(), "a digraph in a directive is refused");
    {
        const std::string_view s = "#define T a<::b>\n";
        auto l = lexed(s);
        check(dir_tokens(s, l, 0) == std::vector<std::string>{"T", "a", "<", "::", "b", ">"}, "<:: is < then ::");
    }
    {
        const std::string_view s = "auto a = u8R\"d(#x)d\"; auto b = LR\"(#)\";\n#define W\n";
        check(kinds(lexed(s)) == std::vector<DirKind>{DirKind::define}, "prefixed raw strings");
    }
    {
        const std::string_view s = "#define S \"a\" 'b' 1.5e+3 0x1p-2 ...\n";
        auto l = lexed(s);
        check(dir_tokens(s, l, 0) == std::vector<std::string>{"S", "\"a\"", "'b'", "1.5e+3", "0x1p-2", "..."},
              "literals, pp-numbers and punctuators");
    }
    check(kinds(lexed("## x\n#define Y\n")) == std::vector<DirKind>{DirKind::define}, "## at a line's start is not a directive");
    {
        std::vector<Token> toks(2);
        std::vector<Directive> dirs(8);
        std::vector<Allow> allows(8);
        check(!lex("#define A b c d\n", toks, dirs, allows).has_value(), "running out of token room is a refusal");
    }
    {
        auto l = lexed("// hydrogen: no-guard\nint x;\n");
        check(l.r && l.r->no_guard_marker, "the no-guard marker in a comment");
        auto m = lexed("const char* s = \"hydrogen: no-guard\";\n");
        check(m.r && !m.r->no_guard_marker, "the marker in a string does not count");
    }
}

// ---------------------------------------------------------------- rules

std::vector<std::string> rules_of(FileKind k, std::string_view src, Options o = {}) {
    std::vector<std::string> out;
    auto a = analyze(k, src, o);
    if (!a) {
        out.push_back("refused: " + a.error().reason);
        return out;
    }
    for (const Finding& f : a->findings) {
        out.push_back(f.rule);
    }
    return out;
}

using V = std::vector<std::string>;

// Apply every fix; the result must have none of the findings fixed, and
// running it again must change nothing.
void fixes_hold(FileKind k, std::string_view src, std::string_view want, std::string_view what) {
    auto a = analyze(k, src, {});
    check(a.has_value(), std::string(what) + ": analyses");
    if (!a) {
        return;
    }
    std::vector<Edit> edits;
    for (const Finding& f : a->findings) {
        if (!f.fix.empty()) {
            check(check_fix_shape(f, src).has_value(), std::string(what) + ": the fix has its rule's shape");
        }
        edits.insert(edits.end(), f.fix.begin(), f.fix.end());
    }
    const std::string fixed = apply_edits(src, edits);
    check(fixed == want, std::string(what) + ": the fix gives\n" + fixed);
    check(check_same_structure(src, fixed).has_value(), std::string(what) + ": the fix keeps the structure");
    auto again = analyze(k, fixed, {});
    std::size_t left = 0;
    if (again) {
        for (const Finding& f : again->findings) {
            left += f.fix.empty() ? 0 : 1;
        }
    }
    check(again.has_value() && left == 0, std::string(what) + ": nothing left to fix");
}

const Finding* first_finding(const std::expected<Analysis, LexRefusal>& a) {
    return a && !a->findings.empty() ? &a->findings.front() : nullptr;
}

// HP001 to HP009: what translation phases 1 to 4 decide alone.
void test_preprocessor_rules() {
    const auto H = FileKind::header;
    const auto S = FileKind::source;

    // HP001: tokens after #else, #endif, and the name of #ifdef, #ifndef, #undef.
    check(rules_of(S, "#ifdef A\n#endif A\n") == V{"HP001"}, "HP001 after #endif");
    check(rules_of(S, "#ifdef A\n#else not A\n#endif\n") == V{"HP001"}, "HP001 after #else");
    check(rules_of(S, "#ifdef A B\n#endif\n") == V{"HP001"}, "HP001 after #ifdef's name");
    check(rules_of(S, "#undef A B\n") == V{"HP001"}, "HP001 after #undef's name");
    check(rules_of(S, "#if 0\n#ifdef A B\n#endif\n#endif\n") == V{"HP001"}, "HP001 in a skipped group too");
    check(rules_of(S, "#ifdef A\n#endif // A\n#ifdef B\n#endif /* B */\n").empty(), "a comment after #endif is fine");
    check(rules_of(H, "#ifndef A_H X\n#define A_H\n#endif\n") == V{"HP001"},
          "an include guard with tokens after its name is still the guard: no HG001");
    fixes_hold(S, "#ifdef A\n#endif A\n", "#ifdef A\n#endif /* A */\n", "HP001 after #endif");
    fixes_hold(S, "#ifdef A\n#else not A\n#endif\n", "#ifdef A\n#else /* not A */\n#endif\n", "HP001 after #else");
    fixes_hold(S, "#ifdef A B C\n#endif\n", "#ifdef A /* B C */\n#endif\n", "HP001 after #ifdef's name");
    fixes_hold(S, "#undef A B\n", "#undef A /* B */\n", "HP001 after #undef's name");
    fixes_hold(H, "#ifndef A_H X\n#define A_H\n#endif\n", "#ifndef A_H /* X */\n#define A_H\n#endif\n",
               "HP001 on an include guard");
    fixes_hold(S, "#ifdef A\r\n#endif A\r\n", "#ifdef A\r\n#endif /* A */\r\n", "HP001 in CR LF");
    fixes_hold(S, "#ifdef A\n#endif\"x\"\n", "#ifdef A\n#endif/* \"x\" */\n", "HP001 against the directive's name");
    fixes_hold(S, "#ifdef A\n#endif A /* c */\n", "#ifdef A\n#endif /* A */ /* c */\n", "HP001 before a comment");
    {
        auto star = analyze(S, "#ifdef A\n#endif \"*/\"\n", {});
        check(first_finding(star) && first_finding(star)->rule == "HP001" && first_finding(star)->fix.empty() &&
                  first_finding(star)->no_fix.find("*/") != std::string::npos,
              "HP001 with */ in its tokens: no fix");
        auto lines = analyze(S, "#ifdef A\n#endif R\"(x\ny)\"\n", {});
        check(first_finding(lines) && first_finding(lines)->fix.empty(), "HP001 across lines: no fix");
        auto marker = analyze(H, "#pragma once\n#ifdef A\n#endif hydrogen: no-guard\n", {});
        check(first_finding(marker) && first_finding(marker)->fix.empty() &&
                  first_finding(marker)->no_fix.find("marker") != std::string::npos,
              "HP001 whose comment would be a hydrogen marker: no fix");
    }

    // HP002: a file not ending in a newline.
    check(rules_of(S, "int x;") == V{"HP002"}, "HP002");
    check(rules_of(S, "").empty() && rules_of(S, "\xEF\xBB\xBF").empty(), "an empty file needs no newline");
    check(rules_of(H, "#pragma once") == V{"HP002"}, "HP002 on a directive line");
    fixes_hold(S, "int x;", "int x;\n", "HP002 with LF");
    fixes_hold(S, "int x;\r\nint y;", "int x;\r\nint y;\r\n", "HP002 keeps CR LF");
    fixes_hold(S, "a;\rb;", "a;\rb;\r", "HP002 keeps a lone CR");
    fixes_hold(S, "#define NEG(x) -x", "#define NEG(x) -(x)\n", "HP002 and HM001 together");
    {
        auto a = analyze(S, "a;\nb;", {});
        check(first_finding(a) && first_finding(a)->line == 2, "HP002 on the last line");
        auto bs = analyze(S, "int x; \\", {});
        check(first_finding(bs) && first_finding(bs)->rule == "HP002" && first_finding(bs)->fix.empty(),
              "HP002 after a final backslash: no fix");
        // Found by the fuzzer: a backslash, spaces, then the newline is a splice.
        auto bss = analyze(S, "#define Y \\  \t", {});
        check(first_finding(bss) && first_finding(bss)->rule == "HP002" && first_finding(bss)->fix.empty(),
              "HP002 after a backslash and spaces: no fix");
        check(!check_same_structure("\\ ", "\\ \n").has_value(), "the splice that fix would have made is caught");
    }

    // HP003 to HP009: certain errors, no fix, only where the directive always
    // takes effect.
    check(rules_of(S, "#define S(x) #y\n") == V{"HP003"}, "HP003: # before a name that is no parameter");
    check(rules_of(S, "#define S(x) x #\n") == V{"HP003"}, "HP003: # last");
    for (const std::string_view ok : {
             "#define S(x) #x\n",
             "#define V(...) #__VA_ARGS__\n",
             "#define V(...) f(#__VA_OPT__(x))\n",
             "#define H # x\n",                      // object-like: # is a token like any
             "#define G(a...) #b\n",                 // GNU named variadic: outside the standard
             "#if 0\n#define S(x) #y\n#endif\n",
             "#define C(a, b) a ## b\n",
             "#define G(...) f(__VA_ARGS__)\n",
             "#define O __VA_OPT__\n",                // an identifier in C before C23
             "#define F(a...) g(__VA_ARGS__)\n",
             "#warning x\n#line 3\n#include_next <a.h>\n#pragma x\n# 12 \"f\"\n#\n#ident \"x\"\n",
             "#ifndef __M_DEFINED__\n#define__M_DEFINED__\n#endif\n",   // MinGW's xmltrnsf.h, skipped there
             "#if 0\n#foo\n#if\n#endif\n#endif\n",
             "#ifdef __cplusplus\n#undef __cplusplus\n#endif\n",
         }) {
        check(rules_of(S, ok).empty(), "no HP finding for " + std::string(ok));
    }
    check(rules_of(S, "#define C ## a\n") == V{"HP004"}, "HP004: ## first");
    check(rules_of(S, "#define C(a) a ##\n") == V{"HP004"}, "HP004: ## last");
    check(rules_of(S, "#define V __VA_ARGS__\n") == V{"HP005"}, "HP005 in an object-like macro");
    check(rules_of(S, "#define F(x) f(__VA_ARGS__)\n") == V{"HP005"}, "HP005 in a macro without ...");
    check(rules_of(S, "#if\n#endif\n") == V{"HP007"}, "HP007: #if with nothing");
    check(rules_of(S, "#ifdef\n#endif\n") == V{"HP007"}, "HP007: #ifdef with nothing");
    check(rules_of(S, "#ifndef 1\n#endif\n") == V{"HP007"}, "HP007: #ifndef with no name, and no HP001");
    check(rules_of(S, "#undef\n") == V{"HP007"}, "HP007: #undef with nothing");
    check(rules_of(H, "#ifndef G_H\n#define G_H\n#if\n#endif\n#endif\n") == V{"HP007"},
          "inside an include guard, a directive always takes effect");
    check(rules_of(S, "#foo\n") == V{"HP008"}, "HP008");
    check(rules_of(S, "#warnng x\n") == V{"HP008"}, "HP008 for a misspelling, which is not guessed at");
    {
        auto a = analyze(S, "#warnng x\n", {});
        check(first_finding(a) && first_finding(a)->message.find("warning") == std::string::npos,
              "HP008 never suggests a spelling");
    }
    check(rules_of(S, "#define defined 1\n") == V{"HP009"}, "HP009: defined");
    check(rules_of(S, "#undef __FILE__\n") == V{"HP009"}, "HP009: a predefined macro");
    check(rules_of(S, "#define __has_include(x) 0\n") == V{"HP009"}, "HP009: a __has_ operator");
    {
        Options o;
        o.disabled = {"HP002", "HP008"};
        check(rules_of(S, "#foo", o).empty(), "HP rules can be disabled");
    }
    check(rules_of(S, "#foo // hydrogen: allow HP008\n").empty(), "HP rules can be allowed by a marker");

    // A fix's shape and the file's structure, refused when they are not
    // what a rule makes.
    {
        const auto forged = [](std::string rule, std::vector<Edit> fix) {
            Finding f;
            f.rule = std::move(rule);
            f.fix = std::move(fix);
            return f;
        };
        const std::string_view src = "#define A 1 + 2\n";
        check(check_fix_shape(forged("HM002", {{10, 0, "("}, {15, 0, ")"}}), src).has_value(), "a true HM002 shape");
        check(!check_fix_shape(forged("HM002", {{10, 1, "("}, {15, 0, ")"}}), src).has_value(), "a fix may not replace");
        check(!check_fix_shape(forged("HM002", {{10, 0, "(x"}, {15, 0, ")"}}), src).has_value(), "only parentheses");
        check(!check_fix_shape(forged("HM002", {{10, 0, "("}}), src).has_value(), "parentheses must pair");
        check(!check_fix_shape(forged("HG001", {{0, 0, "#pragma once\n"}}), src).has_value(), "HG001 has no fix");
        check(!check_fix_shape(forged("HP002", {{3, 0, "\n"}}), src).has_value(), "HP002 only at the end");
        check(!check_fix_shape(forged("HP001", {{0, 0, "/* "}, {16, 0, " */"}}), src).has_value(),
              "HP001 may not cross a line");
        check(!check_fix_shape(forged("HM002", {{99, 0, "("}, {100, 0, ")"}}), src).has_value(), "past the end");
    }
    check(!check_same_structure("#define A 1\n", "#define A 2\n").has_value(), "a changed token");
    check(check_same_structure("#define A 1\n", "#define A (1)\n").has_value(), "parentheses added");
    check(!check_same_structure("#define A (1)\n", "#define A 1\n").has_value(), "parentheses taken away");
    check(!check_same_structure("#ifdef A\n#endif\n", "#ifdef A\n#endif X\n").has_value(), "tokens added to #endif");
    check(!check_same_structure("#ifdef A\n#if X Y\n#endif\n#endif\n", "#ifdef A\n#if X\n#endif\n#endif\n").has_value(),
          "tokens taken from #if, which no fix does");
    check(!check_same_structure("int a;\n", "int a; int b;\n").has_value(), "code changed");
    check(!check_same_structure("int a;\n", "int a; // hydrogen: no-guard\n").has_value(), "a marker added");
    check(!check_same_structure("#define A 1\n", "\n#define A 1\n").has_value(), "a directive moved");
    check(!check_same_structure("#define A 1\n", "#define A 1\n#define B 2\n").has_value(), "a directive added");
}

// HL001 to HL007: what the bytes are, before any token.
void test_lexical_rules() {
    const auto S = FileKind::source;
    const auto H = FileKind::header;

    // HL001: a backslash, white space, a newline.
    check(rules_of(S, "#define A 1 \\  \nint x;\n") == V{"HL001"}, "HL001");
    fixes_hold(S, "#define A int \\  \n  x\n", "#define A int \\\n  x\n", "HL001 with spaces");
    fixes_hold(S, "#define A int \\\t\r\n  x\r\n", "#define A int \\\r\n  x\r\n", "HL001 with a tab, in CR LF");
    fixes_hold(S, "const char* s = \"a\\ \nb\";\n", "const char* s = \"a\\\nb\";\n", "HL001 in a string literal");
    check(rules_of(S, "auto s = R\"(a\\  \nb)\";\n").empty(), "no HL001 inside a raw string");
    check(rules_of(S, "/* a \\ \n b */\n").empty(), "no HL001 inside a block comment");
    check(rules_of(S, "// c \\ \nint x;\n") == V{"HL002"}, "a // comment's splice is HL002's, not HL001's");
    check(rules_of(S, "int x; \\\n").empty() || rules_of(S, "int x; \\\n") == V{}, "a splice without white space");
    check(rules_of(S, "a \\x\n").empty(), "a backslash not before a newline");

    // HL002: a // comment that runs onto the next line.
    {
        auto a = analyze(S, "// see C:\\dir\\\nint y;\n", {});
        check(first_finding(a) && first_finding(a)->rule == "HL002" && first_finding(a)->fix.empty() &&
                  first_finding(a)->line == 1,
              "HL002, no fix");
    }
    check(rules_of(S, "// one\n// two\n").empty(), "comments that end where they should");

    // HL003: /* in a block comment.
    check(rules_of(S, "/* a /* b */\n") == V{"HL003"}, "HL003");
    check(rules_of(S, "/**/\n/* a */ /* b */\n/* a * / b */\n").empty(), "no HL003 without an inner /*");
    check(rules_of(S, "/* a /* b */ // hydrogen: allow HL003\n").empty(), "HL003 allowed by a marker");

    // HL004: mixed newlines.
    check(rules_of(S, "a;\nb;\r\nc;\n") == V{"HL004"}, "HL004");
    fixes_hold(S, "a;\nb;\r\nc;\n", "a;\nb;\nc;\n", "HL004 to the majority, LF");
    fixes_hold(S, "a;\r\nb;\n", "a;\r\nb;\r\n", "HL004 on a tie, to the first kind");
    fixes_hold(S, "a;\rb;\rc;\n", "a;\rb;\rc;\r", "HL004 to lone CR");
    fixes_hold(S, "a;\r\nb;\r\nc;\nd;", "a;\r\nb;\r\nc;\r\nd;\r\n", "HL004 and HP002 agree on the newline");
    fixes_hold(S, "#define A int \\\r\n x\n#define B 3\n", "#define A int \\\n x\n#define B 3\n",
               "HL004 inside a line splice");
    {
        auto a = analyze(S, "auto s = R\"(x\r\ny)\";\na;\n", {});
        check(first_finding(a) && first_finding(a)->rule == "HL004" && first_finding(a)->fix.empty() &&
                  first_finding(a)->no_fix.find("raw string") != std::string::npos,
              "HL004 with a newline to change inside a raw string: no fix");
        auto b = analyze(S, "a;\nb;\r\nc;\n", {});
        check(first_finding(b) && first_finding(b)->line == 2, "HL004 on the line of the first newline to change");
    }

    // HL005: trigraphs.
    check(rules_of(S, "const char* s = \"what?" "?!\";\n") == V{"HL005"}, "HL005 in a string");
    check(rules_of(S, "// ?" "?/\nint x;\n") == V{"HL005"}, "HL005 in a comment");
    check(rules_of(S, "auto s = R\"(?" "?=)\";\n").empty(), "no HL005 inside a raw string");
    check(rules_of(S, "a ?? b; c ?: d;\n").empty(), "?? alone is no trigraph");

    // HL006: not UTF-8.
    check(rules_of(S, "int x; // \xff\n") == V{"HL006"}, "HL006 for a byte that never starts UTF-8");
    check(rules_of(S, "// \xc0\xaf\n") == V{"HL006"}, "HL006 for an overlong form");
    check(rules_of(S, "// \xed\xa0\x80\n") == V{"HL006"}, "HL006 for a surrogate");
    check(rules_of(S, "// \xf4\x90\x80\x80\n") == V{"HL006"}, "HL006 past U+10FFFF");
    check(rules_of(S, "// \xe2\x82\n") == V{"HL006"}, "HL006 for a sequence cut short");
    check(rules_of(S, "// \xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80\n").empty(), "UTF-8 of every length is fine");
    {
        auto a = analyze(S, "a;\nb; // \xff\n", {});
        check(first_finding(a) && first_finding(a)->line == 2, "HL006 on the line of the first bad byte");
    }

    // HL007: a byte order mark not at the start.
    check(rules_of(S, "int x;\xEF\xBB\xBF\n") == V{"HL007"}, "HL007");
    check(rules_of(H, "\xEF\xBB\xBF#pragma once\n").empty(), "a byte order mark at the start is fine");

    // Found by the fuzzer: an insertion at the offset where a replacement
    // starts goes before it, so a `)` stays on its line when HL004 changes
    // that line's newline.
    fixes_hold(S, "#define A(a) a - 1\r\nb;\nc;\n", "#define A(a) ((a) - 1)\nb;\nc;\n",
               "HM001 and HM002 with HL004 at the end of the line");
    check(apply_edits("ab", std::vector<Edit>{{1, 1, "X"}, {1, 0, ")"}}) == "a)X", "an insertion before a replacement");
    // Found by the fuzzer: fixes that would make a trigraph, or a comment in a
    // comment, are not offered.
    {
        auto a = analyze(S, "#define N(x) no?" "?x\n", {});
        check(first_finding(a) && first_finding(a)->fix.empty() &&
                  first_finding(a)->no_fix.find("trigraph") != std::string::npos,
              "no parenthesis right after ??");
        auto b = analyze(S, "#endif\n", {});
        auto c = analyze(S, "#ifdef A\n#endif \" /* \"\n", {});
        check(first_finding(c) && first_finding(c)->rule == "HP001" && first_finding(c)->fix.empty(),
              "no comment round tokens that hold /*");
        (void)b;
    }
    check(changes_trigraphs("?" "?x", std::vector<Edit>{{2, 0, "("}}), "an insertion after ?? makes a trigraph");
    check(changes_trigraphs("?" "?(x", std::vector<Edit>{{2, 0, " "}}), "an insertion inside one breaks it");
    check(changes_trigraphs("?" "? (", std::vector<Edit>{{2, 1, ""}}), "a deletion that joins one makes it");
    check(changes_trigraphs("a?" "?\\b", std::vector<Edit>{{3, 1, "/"}}), "a backslash made a slash after ??");
    check(!changes_trigraphs("?" "?(x", std::vector<Edit>{{4, 0, ")"}}) && !changes_trigraphs("a?b", std::vector<Edit>{{2, 0, "("}}),
          "edits away from ?? change none");
    {
        Finding f;
        f.rule = "HM002";
        f.fix = {{15, 0, "("}, {16, 0, ")"}};
        check(!check_fix_shape(f, "#define N(x) ?" "?x\n").has_value(), "the shape check refuses a fix that makes a trigraph");
    }

    // The shapes of HL001 and HL004 fixes, held.
    {
        const auto forged = [](std::string rule, std::vector<Edit> fix) {
            Finding f;
            f.rule = std::move(rule);
            f.fix = std::move(fix);
            return f;
        };
        const std::string_view src = "a \\  \nb;\r\nc;\n";
        check(check_fix_shape(forged("HL001", {{3, 2, ""}}), src).has_value(), "a true HL001 shape");
        check(!check_fix_shape(forged("HL001", {{0, 1, ""}}), src).has_value(), "HL001 takes only white space");
        check(!check_fix_shape(forged("HL001", {{3, 1, ""}}), src).has_value(), "HL001 takes all of it, to the newline");
        check(!check_fix_shape(forged("HL001", {{3, 2, "x"}}), src).has_value(), "HL001 inserts nothing");
        check(check_fix_shape(forged("HL004", {{8, 2, "\n"}}), src).has_value(), "a true HL004 shape");
        check(!check_fix_shape(forged("HL004", {{9, 1, "\n"}}), src).has_value(), "HL004 never splits a CR LF");
        check(!check_fix_shape(forged("HL004", {{6, 1, "\n"}}), src).has_value(), "HL004 replaces only newlines");
        check(!check_fix_shape(forged("HL004", {{8, 2, "\n"}, {13, 1, "\r"}}), src).has_value(),
              "HL004 makes every newline one kind");
        check(!check_fix_shape(forged("HL004", {{13, 1, "\n"}}), src).has_value(), "HL004 changes what it replaces");
    }
}

// --all-branches: HP003 to HP009 in groups that may be taken.
void test_all_branches() {
    const auto S = FileKind::source;
    Options o;
    o.all_branches = true;
    check(rules_of(S, "#ifdef X\n#foo\n#endif\n").empty(), "without --all-branches, a group is not judged");
    check(rules_of(S, "#ifdef X\n#foo\n#endif\n", o) == V{"HP008"}, "with it, a group that may be taken is");
    check(rules_of(S, "#if 0\n#foo\n#endif\n", o).empty(), "#if 0 is never taken");
    check(rules_of(S, "#if 1\n#foo\n#endif\n", o) == V{"HP008"}, "#if 1 is");
    check(rules_of(S, "#if 1\n#else\n#foo\n#endif\n", o).empty(), "after #if 1, #else is never taken");
    check(rules_of(S, "#if X\n#elif 0\n#foo\n#endif\n", o).empty(), "#elif 0 is never taken");
    check(rules_of(S, "#if 0\n#elif 1\n#foo\n#else\n#bar\n#endif\n", o) == V{"HP008"},
          "#elif 1 is taken, and the #else after it is not");
    check(rules_of(S, "#if 0\n#ifdef X\n#foo\n#endif\n#endif\n", o).empty(), "inside a group never taken, nothing is");
    check(rules_of(S, "#if X\n#if 0\n#else\n#foo\n#endif\n#endif\n", o) == V{"HP008"}, "#else of #if 0 may be taken");
    check(rules_of(S, "#ifdef X\n#define F(a, a) a\n#define S(x) #y\n#undef __FILE__\n#endif\n", o) ==
              (V{"HP006", "HP003", "HP009"}),
          "HP006, HP003 and HP009 in a group");
    {
        auto a = analyze(S, "#ifdef X\n#foo\n#endif\n", o);
        check(first_finding(a) && first_finding(a)->message.ends_with("(in a conditional group)"),
              "a finding in a group says so");
    }
    // The latent bug in MinGW-w64's xmltrnsf.h: a missing space, in a group
    // its own include order happens never to take.
    check(rules_of(S, "#ifndef __M_DEFINED__\n#define__M_DEFINED__\n#endif\n", o) == V{"HP008"},
          "the missing space of MinGW-w64's xmltrnsf.h");
}

// HT001 to HT003, over files held in memory.
std::vector<std::vector<std::string>> tree_of(const std::vector<std::pair<std::string, std::string>>& files,
                                              std::vector<std::string> paths = {}, Options o = {}) {
    std::vector<Analysis> analyses;
    analyses.reserve(files.size());
    for (const auto& [rel, src] : files) {
        auto a = analyze(file_kind(rel), src, o);
        analyses.push_back(a ? *a : Analysis{});
    }
    std::vector<TreeFile> tf;
    for (std::size_t i = 0; i < files.size(); ++i) {
        tf.push_back(TreeFile{files[i].first, file_kind(files[i].first), files[i].second, &analyses[i]});
    }
    if (paths.empty()) {
        for (const auto& f : files) {
            paths.push_back(f.first);
        }
    }
    std::sort(paths.begin(), paths.end());
    std::vector<std::vector<std::string>> out;
    for (auto& v : tree_rules(tf, paths, o)) {
        out.emplace_back();
        for (const Finding& f : v) {
            out.back().push_back(f.rule + (f.fix.empty() ? "" : "=" + f.fix[0].text));
        }
    }
    return out;
}

void test_tree_rules() {
    using T = std::vector<std::vector<std::string>>;
    const std::string ga = "#ifndef G\n#define G\nint a;\n#endif\n";
    const std::string gb = "#ifndef G\n#define G\nint b;\n#endif\n";
    check(tree_of({{"a.h", ga}, {"b.h", gb}}) == T{{"HT001"}, {"HT001"}}, "HT001 on both headers");
    check(tree_of({{"a.h", ga}, {"x/a.h", ga}}) == T{{}, {}}, "byte-identical copies may share a guard");
    check(tree_of({{"a.h", ga}, {"b.h", gb}, {"c.h", gb}}) == T{{"HT001"}, {"HT001"}, {"HT001"}},
          "three headers, two of them copies");
    check(tree_of({{"a.h", "#ifndef G\n#define G\n#endif\nint a;\n"}, {"b.h", gb}}) == T{{}, {}},
          "a default definition is no include guard");
    check(tree_of({{"a.h", "#ifndef G\n#define G 1\n#endif\n#ifndef H_A\n#define H_A\nint a;\n#endif\n"}, {"b.h", gb}}) ==
              T{{}, {}},
          "a block of shared types before the real guard is not it");
    check(tree_of({{"a.h", "#pragma once\n#ifndef G\n#define G\nint a;\n#endif\n"}, {"b.h", gb}}) ==
              T{{"HT001"}, {"HT001"}},
          "#pragma once beside the guard");
    {
        // A marker on the guard's line allows it.
        Analysis a = *analyze(FileKind::header, "// hydrogen: allow HT001\n" + ga, {});
        Finding f{"HT001", "G", a.guard_line, "shared", {}, "x"};
        add_finding(a, f);
        check(a.findings.empty() && a.suppressed.size() == 1, "HT001 allowed by a marker above the guard");
    }

    // HT002: the case of an #include's path.
    const auto inc = [](std::string p) { return "#include \"" + p + "\"\n"; };
    check(tree_of({{"src/a.c", inc("Foo.h")}}, {"src/a.c", "src/foo.h"}) == T{{"HT002=foo.h"}}, "HT002");
    check(tree_of({{"src/a.c", inc("Sub/X.h")}}, {"src/a.c", "src/sub/x.h"}) == T{{"HT002=sub/x.h"}},
          "HT002 in a directory's name too");
    check(tree_of({{"src/a.c", inc("../Inc/y.h")}}, {"src/a.c", "inc/y.h"}) == T{{"HT002=../inc/y.h"}},
          "HT002 through ..");
    check(tree_of({{"src/a.c", inc("./foo.h")}}, {"src/a.c", "src/foo.h"}) == T{{}}, "the right case: nothing");
    check(tree_of({{"src/a.c", inc("bar.h")}}, {"src/a.c", "src/foo.h"}) == T{{}}, "not beside the includer: nothing");
    check(tree_of({{"src/a.c", inc("FOO.h")}}, {"src/a.c", "src/Foo.h", "src/foo.h"}) == T{{}},
          "two files in other cases: which is meant is not known");
    check(tree_of({{"src/a.c", inc("Foo.h")}}, {"src/a.c", "src/foo.h", "include/Foo.h"}) == T{{"HT002"}},
          "the path as written names another file: no fix");
    check(tree_of({{"src/a.c", inc("../../x.h")}}, {"src/a.c"}) == T{{}}, "outside the tree: nothing");
    check(tree_of({{"src/a.c", inc("C:/x/Foo.h")}}, {"src/a.c"}) == T{{}}, "an absolute path: nothing");
    check(tree_of({{"src/a.c", inc("sub")}}, {"src/a.c", "src/sub/x.h"}) == T{{}}, "a directory, not a file");

    // HT003: backslashes.
    check(tree_of({{"src/a.c", inc("sub\\x.h")}}, {"src/a.c", "src/sub/x.h"}) == T{{"HT003=sub/x.h"}}, "HT003");
    check(tree_of({{"src/a.c", inc("Sub\\X.h")}}, {"src/a.c", "src/sub/x.h"}) == T{{"HT002,HT003=sub/x.h"}},
          "HT002 and HT003 as one finding");
    check(tree_of({{"src/a.c", inc("sub\\y.h")}}, {"src/a.c", "src/sub/x.h"}) == T{{"HT003"}},
          "HT003 for a file not found: no fix");
    check(tree_of({{"src/a.c", inc("sub\\\\x.h")}}, {"src/a.c", "src/sub/x.h"}) == T{{"HT003"}},
          "HT003 with an empty part: no fix");
    {
        Options o;
        o.disabled = {"HT003"};
        check(tree_of({{"src/a.c", inc("Sub\\X.h")}}, {"src/a.c", "src/sub/x.h"}, o) == T{{"HT002=sub\\x.h"}},
              "HT002 alone keeps the backslashes");
        o.disabled = {"HT002", "HT003"};
        check(tree_of({{"src/a.c", inc("Sub\\X.h")}}, {"src/a.c", "src/sub/x.h"}, o) == T{{}}, "both off");
    }
    {
        Analysis a = *analyze(FileKind::source, inc("Foo.h"), {});
        Finding f{"HT002", "Foo.h", 1, "case", {Edit{a.includes[0].off, 3, "foo"}}, {}};
        check(check_fix_shape(f, inc("Foo.h")).has_value(), "a true HT002 shape");
        f.fix[0].text = "fox";
        check(!check_fix_shape(f, inc("Foo.h")).has_value(), "HT002 changes only case");
        Finding g{"HT003", "a\\b.h", 1, "slash", {Edit{11, 1, "/"}}, {}};
        check(check_fix_shape(g, inc("a\\b.h")).has_value(), "a true HT003 shape");
        g.fix[0].text = "\\";
        check(!check_fix_shape(g, inc("a\\b.h")).has_value(), "HT003 must change something");
        Finding h{"HT003", "Ab.h", 1, "slash", {Edit{10, 1, "a"}}, {}};
        check(!check_fix_shape(h, inc("Ab.h")).has_value(), "HT003 alone may not change case");
    }
    check(check_same_structure(inc("Foo.h"), inc("foo.h")).has_value(), "an include's path in another case");
    check(check_same_structure(inc("a\\b.h"), inc("a/b.h")).has_value(), "an include's path with slashes");
    check(!check_same_structure(inc("Foo.h"), inc("Bar.h")).has_value(), "an include's path changed otherwise");
}

void test_rules() {
    const auto H = FileKind::header;
    const auto S = FileKind::source;
    check(rules_of(H, "int f();\n") == V{"HG001"}, "a header without a guard");
    check(rules_of(H, "// hydrogen: no-guard\nX(a)\n").empty(), "the no-guard marker exempts");
    check(rules_of(S, "int f();\n").empty(), "a source file needs no guard");
    check(rules_of(H, "#pragma once\nint f();\n").empty(), "#pragma once");
    check(rules_of(H, "#ifndef A_H\n#define A_H\nint f();\n#endif\n").empty(), "a classic guard");
    check(rules_of(H, "// c\n#if !defined(A_H)\n#define A_H\n#endif // A_H\n").empty(), "#if !defined(X)");
    check(rules_of(H, "#if !defined A_H\n#define A_H\n#endif\n").empty(), "#if !defined X");
    // No guard of either kind anywhere: a typo'd guard and a wrapper that
    // defines nothing are both headers with no guard.
    check(rules_of(H, "#ifndef A_H\n#define B_H\n#endif\n") == V{"HG001"}, "a guard that defines another name");
    check(rules_of(H, "#ifndef RC_INVOKED\n#include <x.h>\n#endif\n") == V{"HG001"}, "a wrapper is no guard");
    // A guard anywhere, however arranged, is not judged: what is outside it,
    // and whether it is complete, depend on what the header is for.
    check(rules_of(H, "#ifndef A_H\n#ifdef Q\n#define A_H\n#endif\n#endif\n").empty(), "a guard under a condition");
    check(rules_of(H, "int a;\n#ifndef A_H\n#define A_H\n#endif\n").empty(), "code before a guard");
    check(rules_of(H, "#ifndef A_H\n#define A_H\n#endif\nint a;\n").empty(), "code after a guard");
    check(rules_of(H, "#ifndef A_H\n#define A_H\n#else\nint a;\n#endif\n").empty(), "a guard with an else branch");
    check(rules_of(H, "#ifndef REQ_V\n#define REQ_V 440\n#endif\n#ifndef A_H\n#define A_H\nint a;\n#endif\n").empty(),
          "a default-value idiom before the guard, as MIDL writes it");
    check(rules_of(H, "#ifndef X_H\n#ifndef Y_H\n#define Y_H\n#endif\n#endif\n").empty(), "a nested guard");
    // HG002: the guard idiom, named with a reserved identifier.
    check(rules_of(H, "#ifndef _A_H\n#define _A_H\n#endif\n") == V{"HG002"}, "_ and a capital");
    check(rules_of(H, "#ifndef A__H\n#define A__H 1\n#endif\n") == V{"HG002"}, "a double underscore, defined as 1");
    check(rules_of(H, "#ifndef _a_h\n#define _a_h\n#endif\n").empty(), "_ and a lowercase letter is not a macro reservation");
    check(rules_of(H, "#ifndef __REQ_V__\n#define __REQ_V__ 440\n#endif\n#pragma once\n").empty(),
          "a default value is no include guard, whatever its name");
    check(rules_of(H, "#ifndef __A_H\n#include <b.h>\n#define __A_H\n#endif\n").empty(),
          "the define must be the guard's first directive to call it the guard");
    check(rules_of(H, "#pragma once\n#ifndef A_H\n#define B_H\n#endif\nint x;\n").empty(), "#pragma once");
    check(rules_of(H, "#ifndef A_H\n#define A_H\n#ifndef __X_FWD__\n#define __X_FWD__\n#endif\n#endif\n").empty(),
          "a reserved name nested inside is no include guard");

    // HM001 and HM002, and the constructs that must not trigger them.
    check(rules_of(S, "#define NEG(x) -x\n") == V{"HM001"}, "a parameter after unary minus");
    check(rules_of(S, "#define ADD(a, b) a + b\n") == V{"HM001,HM002"}, "both in one finding");
    check(rules_of(S, "#define FLAGS A | B\n") == V{"HM002"}, "an object-like expression");
    check(rules_of(S, "#define OK(a, b) ((a) + (b))\n").empty(), "already in parentheses");
    for (const std::string_view trap : {
             "#define SQ(x) x*x\n",                       // * is also a declarator: left out
             "#define PTR(T) T*\n",
             "#define DTOR(T) ~T()\n",
             "#define VEC(T) std::vector<T>\n",
             "#define NESTED(T) A<B<T>>\n",
             "#define DECL(t, n) t n;\n",
             "#define STR(x) #x\n",
             "#define CAT(a, b) a##b\n",
             "#define CALL(f, a) f(a)\n",
             "#define V(...) f(__VA_ARGS__ + 1)\n",
             "#define T Foo<a - 1>\n",                    // a type, or a comparison: < makes it unknown
             "#define PAIR a - 1, b\n",                   // a list: parentheses would change it
             "#define PLUS_ONE + 1\n",                    // made to continue an expression
             "#define NEG_ONE -1\n",
             "#define DECLARE int x = 1 + 2;\n",
             "#define OR ||\n",
             "#define BITS(n) unsigned x : n;\n",
             "#define LOOP do { x = x + 1; } while (0)\n",
             "#define EMPTY\n",
             "#define ARR a[N - 1]\n",
         }) {
        check(rules_of(S, trap).empty(), "no finding for " + std::string(trap));
    }
    check(rules_of(S, "#define T(x) x ? 1 : 2\n") == V{"HM001,HM002"}, "a conditional expression");
    // `not x` indexed, N(a)[0], would bind the index first: both rules hold.
    check(rules_of(S, "#define N(x) not x\n") == V{"HM001,HM002"}, "an alternative operator token");
    check(rules_of(S, "#define G(x) x::value + 1\n") == V{"HM002"}, "a qualified name in an expression");

    // HM003.
    check(rules_of(S, "#define A 1\n#define A 2\n") == V{"HM003"}, "a different redefinition");
    check(rules_of(S, "#define A 1\n#undef A\n#define A 2\n").empty(), "#undef between");
    check(rules_of(S, "#define A 1\n#define A  1\n").empty(), "the same tokens, different leading white space");
    // Inside a call, so that HM002 has nothing to say about them.
    check(rules_of(S, "#define A f(1+2)\n#define A f(1 + 2)\n") == V{"HM003"}, "white space between tokens differs");
    check(rules_of(S, "#define A f(1 /* c */ + 2)\n#define A f(1 + 2)\n").empty(), "a comment is white space");
    {
        std::string deep64(64, '[');
        deep64 += std::string(64, ']');
        check(parse_json(deep64).has_value(), "nesting of exactly 64 is read");
    }
    check(rules_of(S, "#define A 1\n#ifdef X\n#define A 2\n#endif\n").empty(), "under a condition: unknown");
    check(rules_of(H, "#ifndef G_H\n#define G_H\n#define A 1\n#define A 2\n#endif\n") == V{"HM003"},
          "inside a guard counts as unconditional");
    check(rules_of(S, "#define F(a) a\n#define F(b) b\n") == V{"HM003"}, "different parameter names");

    // Refusals where a rule cannot read the file.
    check(rules_of(S, "#define\n").front().starts_with("refused"), "a #define with no name");
    check(rules_of(S, "#define F(a, a) a\n") == V{"HP006"}, "a parameter twice is read, and is HP006");
    check(rules_of(S, "#if X\n#define F(a, a) a\n#endif\n").empty(), "a parameter twice under a condition");
    check(rules_of(S, "#if 0\n#define\n#endif\n").empty(), "a malformed #define under a condition is skipped");
    check(rules_of(S, "#define F(args...) g(args)\n").empty(), "GNU named variadic parameters");

    // Suppression markers: the finding's own line or the line above, one rule
    // or several, in either kind of comment; nothing else.
    {
        auto suppressed_rules = [](FileKind k, std::string_view src) {
            std::vector<std::string> out;
            auto a = analyze(k, src, {});
            if (a) {
                for (const Finding& f : a->suppressed) {
                    out.push_back(f.rule);
                }
            }
            return out;
        };
        const std::string_view same_line = "#define A 1\n#define A 2 // hydrogen: allow HM003\n";
        check(rules_of(S, same_line).empty() && suppressed_rules(S, same_line) == V{"HM003"}, "allowed on its line");
        const std::string_view above = "#define A 1\n// hydrogen: allow HM003\n#define A 2\n";
        check(rules_of(S, above).empty() && suppressed_rules(S, above) == V{"HM003"}, "allowed from the line above");
        check(rules_of(S, "#define A 1\n// hydrogen: allow HM003\n\n#define A 2\n") == V{"HM003"},
              "two lines above allows nothing");
        check(rules_of(S, "#define A 1\n#define A 2 /* hydrogen: allow HM001 */\n") == V{"HM003"},
              "a marker for another rule allows nothing");
        check(rules_of(S, "#define ADD(a, b) a + b /* hydrogen: allow HM001, HM002 */\n").empty(),
              "two rules, comma-separated, in a block comment");
        check(rules_of(S, "#define ADD(a, b) a + b // hydrogen: allow HM002\n") == V{"HM001"},
              "half of a combined finding allowed: the other half stands");
        fixes_hold(S, "#define ADD(a, b) a + b // hydrogen: allow HM002\n",
                   "#define ADD(a, b) (a) + (b) // hydrogen: allow HM002\n", "the half that stands keeps a fix of its own");
        check(rules_of(H, "// hydrogen: allow HG001\nint f();\n").empty(), "HG001 allowed on line 1");
        check(rules_of(S, "#define A 1\n#define A 2 // hydrogen: allow HM03\n").front().starts_with("refused"),
              "a marker naming no rule Hydrogen has is refused");
        check(rules_of(S, "int x; // hydrogen: allow\n").front().starts_with("refused"),
              "a marker naming nothing is refused");
        check(rules_of(S, "#define A 1\n#define A 2 // hydrogen: allowed HM003\n") == V{"HM003"},
              "allowed is not allow");
        check(rules_of(S, "#define A 1\nconst char* s = \"hydrogen: allow HM003\";\n#define A 2\n") == V{"HM003"},
              "a marker in a string is no marker");
    }

    // Disabled rules are not run.
    Options o;
    o.disabled = {"HG001"};
    check(rules_of(H, "int f();\n", o).empty(), "a disabled rule");

    // Fixes: exact edits that make their findings go and stay gone.
    // HG001 has no fix: libstdc++'s bits/stdexcept_throw.h is included more
    // than once on purpose, and #pragma once there stops C++26 compiling.
    {
        auto a = analyze(H, "int f();\n", {});
        check(a && a->findings.size() == 1 && a->findings[0].fix.empty() &&
                  a->findings[0].no_fix.find("hydrogen: no-guard") != std::string::npos,
              "HG001 says what to do, and changes nothing");
    }
    fixes_hold(S, "#define NEG(x) -x\n", "#define NEG(x) -(x)\n", "HM001");
    fixes_hold(S, "#define NEG(x) -x\r\n", "#define NEG(x) -(x)\r\n", "a fix keeps CR LF");
    fixes_hold(S, "\xEF\xBB\xBF#define NEG(x) -x\n", "\xEF\xBB\xBF#define NEG(x) -(x)\n", "after a byte order mark");
    fixes_hold(S, "#define ADD(a, b) a + b\n", "#define ADD(a, b) ((a) + (b))\n", "HM001 and HM002");
    fixes_hold(S, "#define FLAGS A | B\n", "#define FLAGS (A | B)\n", "HM002");
    // Found by the fuzzer: fixing one of two identical definitions would make
    // them an incompatible redefinition, so neither gets a fix.
    {
        auto a = analyze(S, "#define ADD(a, b) a + b\n#define ADD(a, b) a + b\n", {});
        check(a && a->findings.size() == 2 && a->findings[0].fix.empty() && !a->findings[0].no_fix.empty(),
              "a macro defined twice: findings, and no fix to either");
    }
    // Found by the fuzzer: a list against an object-like macro's name.
    fixes_hold(S, "#define S\"a\"+b\n", "#define S (\"a\"+b)\n", "HM002 keeps an object-like macro object-like");
    fixes_hold(S, "#define T::v + 1\n", "#define T (::v + 1)\n", "HM002 after a name with :: against it");
    fixes_hold(S, "#define SUB(a, b) \\\n  a - b\n", "#define SUB(a, b) \\\n  ((a) - (b))\n", "across a splice");
    // The diff a person is shown.
    {
        const std::string_view src = "#pragma once\n#define FLAGS A | B\nint f();\n";
        auto a = analyze(H, src, {});
        check(a && a->findings.size() == 1 &&
                  render_diff("a.h", src, a->findings[0].fix) ==
                      "--- a/a.h\n+++ b/a.h\n@@ -2,1 +2,1 @@\n-#define FLAGS A | B\n+#define FLAGS (A | B)\n",
              "the diff of HM002");
    }
    // The same input gives the same findings, byte for byte.
    {
        const std::string_view src = "#define ADD(a, b) a + b\n#define A 1\n#define A 2\n";
        auto x = analyze(S, src, {});
        auto y = analyze(S, src, {});
        bool same = x && y && x->findings.size() == y->findings.size();
        for (std::size_t i = 0; same && i < x->findings.size(); ++i) {
            same = x->findings[i].message == y->findings[i].message && x->findings[i].line == y->findings[i].line;
        }
        check(same, "deterministic findings");
    }
    test_preprocessor_rules();
    test_lexical_rules();
    test_all_branches();
    test_tree_rules();
    check(all_rules().size() == 27, "twenty-six rules");
    check(file_kind("a.HPP") == FileKind::header && file_kind("b.cc") == FileKind::source &&
              file_kind("c.inl") == FileKind::source && file_kind("d.txt") == FileKind::other && file_kind("Makefile") == FileKind::other,
          "file kinds by extension");
}

// ---------------------------------------------------------------- receipts

Receipt sample() {
    Receipt r;
    r.version = "1.0.0";
    r.target = "src";
    r.disabled = {"HM003"};
    r.outcome = "unresolved";
    r.exit_code = 2;
    ReceiptFile f;
    f.path = "a.h";
    f.sha256 = sha256_hex("x");
    f.status = "unresolved";
    f.findings.push_back(ReceiptFinding{"HG001", "(file)", 1, "neither \"x\"\n", "denied", "report"});
    f.findings.push_back(ReceiptFinding{"HC001", "expected ';'", 4, "expected ';' after struct", "accepted", "repair"});
    r.files.push_back(f);
    ReceiptFile g;
    g.path = "b/c.h";
    g.sha256 = sha256_hex("y");
    g.status = "clean";
    r.files.push_back(g);
    return r;
}

void test_receipt() {
    const std::string text = serialize(sample());
    check(text == serialize(sample()), "serializing twice gives the same bytes");
    auto back = parse_receipt(text);
    check(back.has_value(), "a receipt reads back");
    check(back && serialize(*back) == text, "and serializes to the same bytes");
    check(back && back->all_branches == false && back->files[0].findings[1].kind == "repair",
          "the kind of a change and --all-branches read back");
    Receipt branches = sample();
    branches.all_branches = true;
    auto bb = parse_receipt(serialize(branches));
    check(bb && bb->all_branches, "--all-branches reads back");
    {
        Receipt built = sample();
        built.build = ReceiptBuild{"C:/p/build/compile_commands.json", "gcc", "g++ 16.2.0", "x86_64-w64-mingw32", "",
                                   {{"src/a.cpp", std::string(64, 'a'), std::string(64, 'a')},
                                    {"src/b.cpp", "failed", "not-built"}}};
        const std::string t = serialize(built);
        auto rb = parse_receipt(t);
        check(rb && rb->build && rb->build->units.size() == 2 && rb->build->units[1].after == "not-built" &&
                  serialize(*rb) == t,
              "a receipt with a build reads back, byte for byte");
        built.build->units.clear();
        auto empty = parse_receipt(serialize(built));
        check(empty && empty->build && empty->build->units.empty(), "a build with no units reads back");
        std::string nobuild = text;
        nobuild.replace(nobuild.find("  \"build\": null,\n"), 17, "");
        check(!parse_receipt(nobuild).has_value(), "a receipt without its build member is refused");
    }
    std::string unflagged = text;
    unflagged.replace(unflagged.find("  \"all_branches\": false,\n"), 24, "");
    check(!parse_receipt(unflagged).has_value(), "a receipt without all_branches is refused");
    std::string tampered = text;
    tampered[tampered.find("denied")] = 'D';
    check(!parse_receipt(tampered).has_value(), "a changed byte is caught");
    std::string spaced = text;
    spaced.insert(1, " ");
    check(!parse_receipt(spaced).has_value(), "a reformatted receipt is caught");
    Receipt refused;
    refused.version = "1.0.0";
    refused.target = "x.h";
    refused.outcome = "refused";
    refused.exit_code = 2;
    refused.refusal_file = "x.h";
    refused.refusal_line = 3;
    refused.refusal_reason = "an #endif with no #if";
    auto rb = parse_receipt(serialize(refused));
    check(rb && rb->refusal_line == 3 && rb->refusal_reason == refused.refusal_reason, "a refusal reads back");
}

// ---------------------------------------------------------------- files

void test_files() {
    const fs::path dir = fs::temp_directory_path() / "hydrogen-unit-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path p = dir / "f.txt";
    check(write_file_atomic(p, "first").has_value(), "an atomic write");
    check(write_file_atomic(p, "second, longer").has_value(), "an atomic replace");
    auto r = read_file(p, 1000);
    check(r && *r == "second, longer", "the replaced bytes are read back");
    check(!read_file(p, 3).has_value() && read_file(p, 3).error().code == Exit::refused, "past the limit is a refusal");
    std::size_t entries = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        (void)e;
        ++entries;
    }
    check(entries == 1, "no temporary file is left behind");
    check(write_file_atomic(p, "").has_value() && read_file(p, 10).value_or("x").empty(), "an empty write");
#ifdef _WIN32
    // A file held open with no sharing, as a scanner holds one, for 300 ms:
    // the atomic write waits it out and then succeeds.
    {
        const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(h != INVALID_HANDLE_VALUE, "the file is held exclusively");
        std::thread release([h] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CloseHandle(h);
        });
        const auto written = write_file_atomic(p, "after the hold");
        release.join();
        check(written.has_value(), "an atomic write waits out a transient hold");
        check(read_file(p, 100).value_or("") == "after the hold", "and writes its bytes");
    }
#endif
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------- decisions

Decision answer(std::string_view input, bool prompting = true) {
    std::istringstream in{std::string(input)};
    std::ostringstream out;
    DecisionManager d(in, out, prompting);
    return d.ask();
}

void test_decisions() {
    check(answer("0\n") == Decision::accepted, "[0] accept");
    check(answer("1\n") == Decision::denied, "[1] deny");
    check(answer("  3 \r\n") == Decision::changes_requested, "[3] ask for changes, with spaces and CR");
    check(answer("x\n9\n2\n") == Decision::accepted_everytime, "asked again until a digit 0 to 3");
    check(answer("") == Decision::no_answer, "the input ended");
    check(answer("0\n", false) == Decision::not_asked, "prompting off");
    {
        std::istringstream in{"2\n"};
        std::ostringstream out;
        DecisionManager d(in, out, true);
        const Decision first = d.ask();
        const Decision second = d.ask();
        const Decision third = d.ask();
        check(first == Decision::accepted_everytime && second == Decision::accepted_everytime &&
                  third == Decision::accepted_everytime,
              "[2] accept everytime holds for the rest of the run");
    }
    {
        std::istringstream in{""};
        std::ostringstream out;
        DecisionManager d(in, out, true);
        (void)d.ask();
        check(d.ask() == Decision::no_answer, "after the input ends, every answer is none");
    }
    {
        // A repair: [2] is not offered, and an earlier [2] does not answer.
        std::istringstream in{"2\n1\n2\n0\n"};
        std::ostringstream out;
        DecisionManager d(in, out, true);
        const Decision everytime = d.ask();
        const Decision repair = d.ask(true);
        const Decision again = d.ask(true);
        const Decision fix = d.ask();
        check(everytime == Decision::accepted_everytime && repair == Decision::denied && again == Decision::accepted &&
                  fix == Decision::accepted_everytime && out.str().find("not offered for a repair") != std::string::npos,
              "a repair is asked about by itself, without [2]");
    }
    check(applies(Decision::accepted) && applies(Decision::accepted_everytime) && !applies(Decision::denied) &&
              !applies(Decision::changes_requested) && !applies(Decision::no_answer) && !applies(Decision::not_asked),
          "which decisions apply a change");
}

// ---------------------------------------------------------------- the build, without a compiler

void test_build_parts() {
    using S = std::vector<std::string>;
    // Command lines.
    check(split_windows_command(R"("C:\Program Files\g++.exe" -DX="a b" -c a.cpp)") ==
              S{R"(C:\Program Files\g++.exe)", "-DX=a b", "-c", "a.cpp"},
          "a Windows command line, quoted");
    check(split_windows_command(R"(a\\\"b c\\d "e""f" "g\\")") == S{R"(a\"b)", R"(c\\d)", R"(e"f)", R"(g\)"},
          "backslashes and quotes as CommandLineToArgvW reads them");
    check(split_windows_command("  \t ").empty(), "nothing but white space");
    for (const S& argv : {S{"g++", "-DX=a b", R"(C:\dir\)", "say \"hi\"", ""}, S{R"(a\\"b)", "\\\\"}}) {
        check(split_windows_command(windows_command_line(argv)) == argv, "quoting reads back: " + windows_command_line(argv));
    }
    auto p = split_posix_command(R"(g++ -DX='a b' "c\"d" e\ f "$")");
    check(!p.has_value(), "$ in double quotes is the shell's");
    p = split_posix_command(R"(g++ -DX='a b' "c\"d" e\ f '$x')");
    check(p && *p == S{"g++", "-DX=a b", "c\"d", "e f", "$x"}, "a POSIX command line, quoted");
    for (const std::string_view bad : {"g++ $(x)", "a;b", "a | b", "'open", "\"open", "a\\", "x *.c", "a`b`"}) {
        check(!split_posix_command(bad).has_value(), "refused: " + std::string(bad));
    }
    check(split_posix_command("g++ a#b x~y") == S{"g++", "a#b", "x~y"}, "# and ~ inside a word are letters");

    // An absolute path of this platform: on a drive on Windows, with none elsewhere.
#ifdef _WIN32
    const std::string drive = "C:";
#else
    const std::string drive;
#endif
    const auto at = [&](std::string_view path) { return drive + std::string(path); };

    // The database.
    const std::string root = at("/proj");
    auto db = parse_compile_commands("[{\"directory\": \"" + at("/proj/build") + "\", \"file\": \"../src/a.cpp\"," +
                                     "\"arguments\": [\"g++\", \"-c\", \"../src/a.cpp\"]}, {\"directory\": \"" +
                                     at("/proj/build") + "\", \"file\": \"" + at("/proj/src/b.cpp") +
                                     "\", \"command\": \"g++ -c \\\"" + at("/proj/src/b.cpp") + "\\\"\"}]");
    check(db && db->size() == 2 && (*db)[0].file == fs::path(at("/proj/src/a.cpp")).lexically_normal() &&
              (*db)[1].args == S{"g++", "-c", at("/proj/src/b.cpp")},
          "a database, arguments and command");
    check(!parse_compile_commands("{}").has_value(), "a database that is not a list");
    check(!parse_compile_commands(R"([{"file": "a.c", "arguments": ["cc"]}])").has_value(), "an entry with no directory");
    check(!parse_compile_commands(R"([{"directory": "rel", "file": "a.c", "arguments": ["cc"]}])").has_value(),
          "a relative directory");
    check(!parse_compile_commands(R"([{"directory": "C:/d", "file": "a.c"}])").has_value(), "neither arguments nor command");
    check(!parse_compile_commands(R"([{"directory": "C:/d", "file": "a.c", "arguments": [1]}])").has_value(),
          "arguments that are not strings");

    // Found by the fuzzer: bytes that are not UTF-8 made a path conversion
    // throw. A path never throws now, and a database refuses such strings.
    check(!utf8_path("a\xff" "b").empty() && !utf8_path("\xed\xa0\x80").empty(), "a path from bytes that are not UTF-8");
    check(utf8_path("\xc3\xa9.h") == fs::path(u8"\u00e9.h"), "a path from UTF-8");
    check(!parse_compile_commands("[{\"directory\": \"C:/d\xff\", \"file\": \"a.c\", \"arguments\": [\"cc\"]}]").has_value(),
          "a database path that is not UTF-8");
    check(first_invalid_utf8("ok \xc3\xa9") == std::nullopt && first_invalid_utf8("ab\xc0\xaf") == 2u,
          "where UTF-8 stops");

    // The compiler.
    check(compiler_kind("clang version 23.1.3\nTarget: x86_64-w64-windows-gnu\n") == CompilerKind::clang, "Clang");
    check(compiler_kind("g++.exe (MinGW-W64) 16.2.0\nCopyright (C) 2026 Free Software Foundation, Inc.\n") ==
              CompilerKind::gcc,
          "GCC");
    check(!compiler_kind("Microsoft (R) C/C++ Optimizing Compiler").has_value(), "neither");

    // Diagnostics, as GCC and Clang print them.
    const std::string gcc = "a.cpp: In function 'int f()':\n"
                            "C:/p/a.cpp:5:19: error: expected \xE2\x80\x98;\xE2\x80\x99 before '}' token\n"
                            "fix-it:\"C:/p/a.cpp\":{5:19-5:19}:\";\"\n"
                            "C:/p/a.cpp:1:6: error: 'string' in namespace 'std' does not name a type\n"
                            "C:/p/a.cpp:1:1: note: 'std::string' is defined in header '<string>'; this is probably "
                            "fixable by adding '#include <string>'\n"
                            "fix-it:\"C:/p/a.cpp\":{1:1-1:1}:\"#include <string>\\n\"\n"
                            "C:/p/a.cpp:9:1: warning: extra ';' [-Wextra-semi]\n"
                            "cc1plus.exe: fatal error: no input files\n"
                            "compilation terminated.\n";
    auto d = parse_diagnostics(gcc);
    check(d.size() == 5, "five diagnostics from GCC");
    if (d.size() == 5) {
        check(d[0].file == "C:/p/a.cpp" && d[0].line == 5 && d[0].column == 19 && d[0].severity == "error" &&
                  d[0].message == "expected ';' before '}' token" && d[0].fixits.size() == 1 &&
                  d[0].fixits[0].text == ";",
              "an error, its quotes made ASCII, its fix-it");
        check(d[2].severity == "note" && d[2].parent == 1 && d[2].fixits.size() == 1 &&
                  d[2].fixits[0].text == "#include <string>\n",
              "a note under its error, with its fix-it unescaped");
        check(d[3].option == "-Wextra-semi" && d[3].message == "extra ';'", "a warning's flag taken off its message");
        check(d[4].file.empty() && d[4].severity == "fatal error", "a driver's message has no file");
    }
    const std::string clang = "C:\\p\\a.cpp:1:20: error: expected ';' after struct\r\n"
                              "    1 | struct S { int a; }\r\n"
                              "      |                    ^\r\n"
                              "      |                    ;\r\n"
                              "fix-it:\"C:\\\\p\\\\a.cpp\":{1:20-1:20}:\";\"\r\n"
                              "C:\\p\\a.cpp:2:23: error: member reference type 'S *' is a pointer; did you mean to use "
                              "'->'?\r\n"
                              "fix-it:\"C:\\\\p\\\\a.cpp\":{2:23-2:24}:\"->\"\r\n"
                              "2 errors generated.\r\n";
    d = parse_diagnostics(clang);
    check(d.size() == 2 && d[0].file == "C:\\p\\a.cpp" && d[0].fixits.size() == 1 &&
              d[0].fixits[0].file == "C:\\p\\a.cpp" && d[1].fixits.size() == 1 && d[1].fixits[0].c2 == 24,
          "Clang's, in CR LF, snippets passed by");
    check(parse_diagnostics("x.c:3: error: no column\n").size() == 1 &&
              parse_diagnostics("x.c:3: error: no column\n")[0].line == 3,
          "a place with no column");
    check(parse_diagnostics("fix-it:\"a.c\":{1:1-1:1}:\"x\"\n").empty(), "a fix-it with nothing before it");
    check(parse_diagnostics("fix-it:\"a\\101.c\":{1:1-1:2}:\"\\t\\\"\"\nq\n").empty(), "octal and escapes in a fix-it");
    {
        auto e = parse_diagnostics("a.c:1:1: warning: w\nfix-it:\"a\\101.c\":{1:1-1:2}:\"\\t\\\"\"\n");
        check(e.size() == 1 && e[0].fixits.size() == 1 && e[0].fixits[0].file == "aA.c" && e[0].fixits[0].text == "\t\"",
              "octal and escapes unescaped");
    }

    // Fix-its as edits.
    const std::string_view src = "ab\r\ncd\nef";
    const auto edit = [&](std::uint32_t l1, std::uint32_t c1, std::uint32_t l2, std::uint32_t c2) {
        return fixit_edit(src, FixIt{"f", l1, c1, l2, c2, "X"});
    };
    check(edit(1, 1, 1, 1) && edit(1, 1, 1, 1)->off == 0 && edit(1, 1, 1, 1)->len == 0, "an insertion at the start");
    check(edit(1, 3, 1, 3) && edit(1, 3, 1, 3)->off == 2, "at a line's end, before its CR");
    check(!edit(1, 4, 1, 4), "never between CR and LF");
    check(edit(2, 1, 3, 2) && edit(2, 1, 3, 2)->off == 4 && edit(2, 1, 3, 2)->len == 4, "across lines");
    check(edit(3, 3, 3, 3) && edit(3, 3, 3, 3)->off == 9, "at the end of a last line with no newline");
    check(!edit(4, 1, 4, 1) && !edit(2, 9, 2, 9) && !edit(2, 2, 2, 1) && !edit(0, 1, 1, 1), "outside the file");
    check(!fixit_edit("a\rb", FixIt{"f", 1, 1, 1, 1, "X"}), "a file with a lone CR");

    // Dependency files.
    check(parse_depfile("C:/o/0.o: C:/p/a.cpp C:/p/my\\ dir/x.h \\\n  C:/p/b.h\n") ==
              S{"C:/p/a.cpp", "C:/p/my dir/x.h", "C:/p/b.h"},
          "a dependency file, spaces escaped, lines continued");
    check(parse_depfile("a.o: a.c \\\r\n b$$.h\r\nb.h:\r\n") == S{"a.c", "b$.h"}, "CR LF, $$, and phony targets");

    // Repairs.
    const auto err = [](std::string msg, std::uint32_t l, std::uint32_t c, std::string text, std::uint32_t c2 = 0) {
        Diagnostic e;
        e.file = "a.cpp";
        e.line = l;
        e.column = c;
        e.severity = "error";
        e.message = std::move(msg);
        e.fixits.push_back(FixIt{"a.cpp", l, c, l, c2 == 0 ? c : c2, std::move(text)});
        return e;
    };
    const auto repair = [](std::string_view s, const Diagnostic& e, CompilerKind k = CompilerKind::clang,
                           const std::vector<const Diagnostic*>& notes = {}) { return choose_repair(s, e, notes, k); };
    check(repair("struct S { int a; }\n", err("expected ';' after struct", 1, 20, ";")).id == "semicolon",
          "; after a struct");
    check(repair("int f() { return 1 }\n", err("expected ';' before '}' token", 1, 19, ";")).id == "semicolon",
          "; before }");
    check(repair("int f() { return 1 /* x */\n}\n", err("expected ';'", 1, 19, ";")).id == "semicolon",
          "; before } past a comment");
    check(repair("int a = 1\nint b;\n", err("expected ';' after top level declarator", 1, 10, ";")).id.empty(),
          "no ; anywhere else");
    check(repair("int f(S* p) { return p.a; }\n", err("did you mean to use '->'?", 1, 23, "->", 24)).id == "arrow",
          ". made ->");
    check(repair("int f(S p) { return p->a; }\n", err("did you mean to use '.'?", 1, 22, ".", 24)).id == "dot",
          "-> made .");
    check(repair("T::type x;\n", err("missing 'typename' prior to dependent type name", 1, 1, "typename ")).id ==
              "typename",
          "typename");
    check(repair("x.f<int>();\n", err("use 'template' keyword", 1, 3, "template ")).id == "template", "template, Clang");
    check(repair("x.f<int>();\n", err("use 'template' keyword", 1, 3, "template "), CompilerKind::gcc).id.empty(),
          "no template from GCC");
    check(repair("int x = y;\n", err("use of undeclared identifier 'y'", 1, 9, "z", 10)).id.empty(),
          "a fix-it not on the list");
    {
        Diagnostic e = err("does not name a type", 1, 6, ";");
        e.fixits.clear();
        Diagnostic n;
        n.file = "a.cpp";
        n.severity = "note";
        n.message = "this is probably fixable by adding '#include <string>'";
        n.fixits.push_back(FixIt{"a.cpp", 1, 1, 1, 1, "#include <string>\n"});
        auto r = repair("std::string s;\r\n", e, CompilerKind::gcc, {&n});
        check(r.id == "include" && r.edits.size() == 1 && r.edits[0].text == "#include <string>\r\n",
              "#include from a note, in the file's newline");
        n.fixits[0].text = "#include <boost/x.hpp>\n";
        n.message = "adding '#include <boost/x.hpp>'";
        check(repair("std::string s;\n", e, CompilerKind::gcc, {&n}).id.empty(), "no header that is not standard");
        check(repair("std::string s;\n", e, CompilerKind::gcc, {}).id.empty(), "no change offered: none made");
    }
    {
        Diagnostic e = err("expected ';' after struct", 1, 20, ";");
        e.fixits.push_back(e.fixits[0]);
        check(repair("struct S { int a; }\n", e).id.empty(), "two changes offered: none made");
        e.fixits.pop_back();
        e.fixits[0].file = "b.cpp";
        check(repair("struct S { int a; }\n", e).id.empty(), "a change in another file: none made");
    }

    // Commands moved to the shadow tree.
    Toolchain gnu{CompilerKind::gcc, "g++ 16", "x86_64-w64-mingw32"};
    Toolchain llvm{CompilerKind::clang, "clang 23", "x86_64-w64-windows-gnu"};
    CompileCommand cmd;
    cmd.directory = fs::path(at("/proj/build"));
    cmd.file = fs::path(at("/proj/src/a.cpp")).lexically_normal();
    cmd.args = {"g++", "-I../inc", "-isystem", at("/sdk/inc"), "-I", at("/proj/build/gen"), "-DX=../src/a.cpp", "-c",
                "../src/a.cpp", "-o", "a.o", "-MD", "-MF", "a.d", "-fdiagnostics-color=always"};
    auto sc = shadow_command(cmd, at("/proj"), at("/tmp/sh"), at("/proj/build"), gnu, at("/tmp/o/0.o"), at("/tmp/o/0.d"));
    const auto has = [&](std::string_view a) { return sc && std::find(sc->begin(), sc->end(), a) != sc->end(); };
    check(has("-I" + at("/tmp/sh/inc")) && has(at("/sdk/inc")) && has(at("/proj/build/gen")) && has("-DX=../src/a.cpp") &&
              has(at("/tmp/sh/src/a.cpp")) && !has("a.o") && !has("a.d") && !has("-fdiagnostics-color=always") &&
              has("-g0") && has("-Wno-error") && has("-fdiagnostics-parseable-fixits") &&
              has("-fno-diagnostics-show-caret"),
          "paths into the tree moved, the build directory's kept, outputs Hydrogen's");
    sc = shadow_command(cmd, at("/proj"), at("/tmp/sh"), at("/proj/build"), llvm, at("/tmp/o/0.o"), at("/tmp/o/0.d"));
    check(has("-mno-incremental-linker-compatible") && has("-fdiagnostics-absolute-paths") &&
              !has("-fno-diagnostics-show-caret"),
          "Clang for Windows: no time stamp in the object, carets kept for its fix-its");
    {
        CompileCommand in_source = cmd;
        in_source.directory = fs::path(at("/proj"));
        in_source.args = {"g++", "-Iinc", "-I.", "-c", "src/a.cpp", "-o", "a.o"};
        sc = shadow_command(in_source, at("/proj"), at("/tmp/sh"), at("/proj"), gnu, at("/tmp/o/0.o"), at("/tmp/o/0.d"));
        check(has("-I" + at("/tmp/sh/inc")) && has("-I" + at("/tmp/sh")) && has(at("/tmp/sh/src/a.cpp")),
              "built in the source tree: its paths are moved like any other");
    }
    for (const auto& [bad, why] : std::vector<std::pair<S, std::string>>{
             {{"g++", "@flags.rsp", "-c", "../src/a.cpp"}, "a response file"},
             {{"g++", "-fmodules-ts", "-c", "../src/a.cpp"}, "module scanning: -fmodules-ts"},
             {{"g++", "-fmodule-mapper=a.modmap", "-c", "../src/a.cpp"}, "module scanning: the mapper"},
             {{"g++", "-fdeps-format=p1689r5", "-c", "../src/a.cpp"}, "module scanning: dependencies"},
             {{"clang++", "@CMakeFiles\\a.dir\\a.cpp.obj.modmap", "-c", "../src/a.cpp"}, "module scanning: Clang's map"},
             {{"g++", "../src/a.cpp"}, "no -c"},
             {{"g++", "-E", "-c", "../src/a.cpp"}, "-E"},
             {{at("/VS/cl.exe"), "/c", "../src/a.cpp"}, "cl"},
             {{"clang-cl", "-c", "../src/a.cpp"}, "clang-cl"},
             {{"g++", "-c", "../src/b.cpp"}, "its file not among its arguments"}}) {
        CompileCommand c = cmd;
        c.args = bad;
        check(!shadow_command(c, at("/proj"), at("/tmp/sh"), at("/proj/build"), gnu, "o", "d").has_value(), "refused: " + why);
    }
    {
        CompileCommand c = cmd;
        c.args = {"clang++", "@CMakeFiles/a.dir/a.cpp.obj.modmap", "-c", "../src/a.cpp"};
        const auto r = shadow_command(c, at("/proj"), at("/tmp/sh"), at("/proj/build"), llvm, "o", "d");
        check(!r && r.error().find("CMAKE_CXX_SCAN_FOR_MODULES=OFF") != std::string::npos,
              "a module map is refused as module scanning, with the way out");
    }
    check(path_inside(at("/proj/src/a.cpp"), at("/proj")) && path_inside(at("/proj"), at("/proj")) &&
              !path_inside(at("/project/a.cpp"), at("/proj")) && !path_inside(at("/a.cpp"), at("/proj")) &&
              path_inside(at("/proj/x/../a.c"), at("/proj")),
          "inside a directory, normalized");
#ifdef _WIN32
    check(path_inside("C:/PROJ/x/../a.c", "C:/proj"), "inside a directory, case ignored on Windows");
#else
    check(!path_inside("/PROJ/a.c", "/proj"), "inside a directory, case kept");
#endif
}

// The YAML subset clang-tidy's --export-fixes writes, and what is made of it.
void test_tidy_parts() {
    // What clang-tidy 23 exported for a real file, shortened.
    const std::string_view exported =
        "---\n"
        "MainSourceFile:  'C:/p/a.cpp'\n"
        "Diagnostics:\n"
        "  - DiagnosticName:  modernize-use-nullptr\n"
        "    DiagnosticMessage:\n"
        "      Message:         use nullptr\n"
        "      FilePath:        'C:/p/a.cpp'\n"
        "      FileOffset:      9\n"
        "      Replacements:\n"
        "        - FilePath:        'C:/p/a.cpp'\n"
        "          Offset:          9\n"
        "          Length:          1\n"
        "          ReplacementText: nullptr\n"
        "    Level:           Warning\n"
        "    BuildDirectory:  'C:/p/build'\n"
        "  - DiagnosticName:  readability-braces-around-statements\n"
        "    DiagnosticMessage:\n"
        "      Message:         statement should be inside braces\n"
        "      FilePath:        'C:/p/a.cpp'\n"
        "      FileOffset:      35\n"
        "      Replacements:\n"
        "        - FilePath:        'C:/p/a.cpp'\n"
        "          Offset:          35\n"
        "          Length:          0\n"
        "          ReplacementText: ' {'\n"
        "        - FilePath:        'C:/p/a.cpp'\n"
        "          Offset:          45\n"
        "          Length:          0\n"
        "          ReplacementText: \"\\n}\"\n"
        "    Level:           Warning\n"
        "  - DiagnosticName:  clang-tidy-config\n"
        "    DiagnosticMessage:\n"
        "      Message:         '''x'' check is deprecated'\n"
        "      FilePath:        ''\n"
        "      FileOffset:      0\n"
        "      Replacements:    []\n"
        "    Level:           Warning\n"
        "...\n";
    {
        auto y = parse_yaml(exported);
        check(y.has_value() && y->kind == Json::Kind::object, "the export reads as a mapping");
        const Json* d = y ? y->get("Diagnostics") : nullptr;
        check(d != nullptr && d->kind == Json::Kind::array && d->items.size() == 3, "its diagnostics, a sequence");
        if (d != nullptr && d->items.size() == 3) {
            const Json* m = d->items[1].get("DiagnosticMessage");
            const Json* r = m ? m->get("Replacements") : nullptr;
            check(r != nullptr && r->items.size() == 2 && r->items[0].get_string("ReplacementText") &&
                      *r->items[0].get_string("ReplacementText") == " {" &&
                      *r->items[1].get_string("ReplacementText") == "\n}",
                  "replacements, single- and double-quoted");
            check(*d->items[2].get("DiagnosticMessage")->get_string("Message") == "'x' check is deprecated",
                  "'' is a quote");
        }
        auto t = parse_tidy_export(exported);
        check(t.has_value() && t->size() == 3, "the export's diagnostics");
        if (t && t->size() == 3) {
            const TidyDiagnostic& a = (*t)[0];
            check(a.name == "modernize-use-nullptr" && a.message == "use nullptr" && a.file == "C:/p/a.cpp" &&
                      a.offset == 9 && a.level == "Warning" && a.replacements.size() == 1 &&
                      a.replacements[0].offset == 9 && a.replacements[0].length == 1 &&
                      a.replacements[0].text == "nullptr",
                  "a diagnostic with its replacement");
            check((*t)[1].replacements.size() == 2 && (*t)[1].replacements[1].offset == 45 &&
                      (*t)[2].file.empty() && (*t)[2].replacements.empty(),
                  "two replacements; a diagnostic with no place");
        }
    }

    const auto yaml_ok = [](std::string_view text) { return parse_yaml(text).has_value(); };
    const auto text_at = [](std::string_view text, std::string_view key) -> std::string {
        auto y = parse_yaml(text);
        const std::string* s = y ? y->get_string(key) : nullptr;
        return s ? *s : std::string("(none)");
    };
    check(parse_yaml("").has_value() && parse_yaml("")->kind == Json::Kind::null, "an empty document");
    check(parse_yaml("---\n...\n").has_value() && parse_yaml("# only\n---\n")->kind == Json::Kind::null,
          "a document with nothing in it");
    {
        auto y = parse_yaml("a: 1\nb:\n  - x\n  - 'y''z'\n  - \"q\\tw\"\nc:\n- p\n- - r\n  - s\n-\n  k: v\nd: []\ne: {}\n");
        check(y.has_value(), "mappings and sequences, indented and not");
        if (y) {
            const Json* b = y->get("b");
            const Json* c = y->get("c");
            check(*y->get_string("a") == "1" && b && b->items.size() == 3 && b->items[1].text == "y'z" &&
                      b->items[2].text == "q\tw",
                  "a sequence under its key");
            check(c && c->items.size() == 3 && c->items[0].text == "p" && c->items[1].items.size() == 2 &&
                      c->items[1].items[1].text == "s" && c->items[2].get_string("k") &&
                      *c->items[2].get_string("k") == "v",
                  "a sequence level with its key, nested, and a mapping after a bare dash");
            check(y->get("d")->kind == Json::Kind::array && y->get("e")->kind == Json::Kind::object,
                  "the empty flow collections");
        }
    }
    check(text_at("a: b # c\n# full line\n", "a") == "b", "a comment after a plain scalar");
    check(text_at("a: 'x # y'\n", "a") == "x # y", "# inside quotes");
    check(text_at("a: b#c\n", "a") == "b#c", "# without a space before it");
    check(text_at("a: http://x:8/y\n", "a") == "http://x:8/y", "colons in a value");
    check(text_at("'k: x': v\n", "k: x") == "v", "a quoted key");
    check(text_at("a: \"\\x41\\u00e9\\U0001F600\\n\\\\\\\"\\/\"\n", "a") == "A\xc3\xa9\xf0\x9f\x98\x80\n\\\"/",
          "double-quoted escapes");
    check(text_at("a: b\r\nc: d\r\n", "c") == "d", "CR LF lines");
    check(text_at("a:   b   \n", "a") == "b", "white space around a plain scalar");
    check(parse_yaml("a:\n")->get("a")->kind == Json::Kind::null, "a key with nothing");
    for (const std::string_view bad :
         {"a:\n\tb: c\n", "a: &x b\n", "a: *x\n", "a: !t b\n", "a: |\n  x\n", "a: >\n  x\n", "a: [b]\n",
          "a: {b: c}\n", "a: b\n  c\n", "a: 1\na: 2\n", "---\na: 1\n---\nb: 2\n", "a: 'b\n", "a: \"b\n",
          "a: \"\\q\"\n", "a: \"\\ud800\"\n", "a: \"\\x4\"\n", "a: 'b' c\n", "a: 1\n...\nb: 2\n", "  a: 1\nb: 2\n",
          "%YAML 1.2\n---\na: 1\n", "a: 1\nfoo\n", "- a\nb: c\n", "a:\n  - x\n   - y\n", "--- a\n"}) {
        check(!yaml_ok(bad), "refused YAML: " + std::string(bad));
    }

    // The export's shape, held.
    check(parse_tidy_export("Diagnostics: []\n").has_value() && parse_tidy_export("Diagnostics: []\n")->empty(),
          "an export with no diagnostics");
    check(parse_tidy_export("Diagnostics:\n").has_value(), "an export whose diagnostics are empty");
    check(!parse_tidy_export("MainSourceFile: x\n").has_value(), "an export with no Diagnostics");
    check(!parse_tidy_export("- a\n").has_value(), "an export that is not a mapping");
    const std::string one =
        "Diagnostics:\n"
        "  - DiagnosticName: n\n"
        "    DiagnosticMessage:\n"
        "      Message: m\n"
        "      FilePath: f\n"
        "      FileOffset: OFF\n"
        "      Replacements:\n"
        "        - FilePath: f\n"
        "          Offset: 1\n"
        "          Length: LEN\n"
        "          ReplacementText: t\n"
        "    Notes:\n"
        "      - Message: alternative\n"
        "        FilePath: f\n"
        "        FileOffset: 1\n"
        "        Replacements:\n"
        "          - FilePath: f\n"
        "            Offset: 2\n"
        "            Length: 0\n"
        "            ReplacementText: other\n"
        "    Level: Warning\n";
    const auto with = [&](std::string_view off, std::string_view len) {
        std::string s = one;
        s.replace(s.find("OFF"), 3, off);
        s.replace(s.find("LEN"), 3, len);
        return parse_tidy_export(s);
    };
    check(with("3", "2").has_value() && with("3", "2")->front().replacements.size() == 1 &&
              with("3", "2")->front().replacements[0].text == "t",
          "a note's replacements are not the diagnostic's");
    check(!with("x", "2").has_value() && !with("-1", "2").has_value() && !with("3", "").has_value() &&
              !with("99999999999999999999", "1").has_value(),
          "offsets and lengths that are not numbers");
    check(with("3", "''").has_value() == false, "a quoted length");

    // A replacement as an edit.
    const auto edit = [](std::string_view src, std::uint64_t off, std::uint64_t len, std::string text) {
        return tidy_edit(src, TidyReplacement{"f", off, len, std::move(text)});
    };
    check(edit("abc", 1, 1, "X").has_value() && edit("abc", 1, 1, "X")->off == 1 && edit("abc", 1, 1, "X")->len == 1,
          "a replacement inside the file");
    check(edit("abc", 3, 0, "d").has_value() && edit("", 0, 0, "d").has_value(), "an insertion at the end");
    check(!edit("abc", 4, 0, "d") && !edit("abc", 2, 2, "d") && !edit("abc", 1, ~std::uint64_t{0}, "d"),
          "a replacement past the end");
    check(!edit("a\r\nb", 2, 0, "x") && !edit("a\r\nb", 0, 2, "x") && edit("a\r\nb", 1, 2, "\n").has_value(),
          "a replacement that splits CR LF");
    check(!edit("\xc3\xa9x", 1, 0, "y") && !edit("\xc3\xa9x", 0, 1, "y") && edit("\xc3\xa9x", 2, 1, "y"),
          "a replacement that splits a UTF-8 sequence");
    check(!edit("abc", 0, 1, "\xff"), "replacement text that is not UTF-8");

    check(tidy_version("LLVM (http://llvm.org/):\n  LLVM version 23.1.3\n  Optimized build.\n") ==
              std::optional<std::string>("LLVM version 23.1.3"),
          "clang-tidy's --version");
    check(tidy_version("Ubuntu LLVM version 18.1.3\n  Optimized build.\n") ==
              std::optional<std::string>("Ubuntu LLVM version 18.1.3"),
          "clang-tidy's --version, with a distribution's name before it");
    check(!tidy_version("clang version 23.1.3\nTarget: x86_64-w64-windows-gnu\n") &&
              !tidy_version("g++ (GCC) 16.2.0\n") && !tidy_version(""),
          "a compiler's --version is not clang-tidy's");
}

void test_process() {
#ifdef _WIN32
    auto r = run_process(ProcessSpec{{"cmd", "/c", "echo out& echo err 1>&2& exit 3"}, {}, {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 3 && r->out.starts_with("out") && r->err.starts_with("err") && !r->timed_out,
          "a program's exit code and both its streams");
    r = run_process(ProcessSpec{{"cmd", "/c", "echo %HYDROGEN_TEST_VALUE%"}, {}, {{"HYDROGEN_TEST_VALUE", "a b=c"}},
                                std::chrono::seconds(30), {}});
    check(r && r->out.starts_with("a b=c"), "a variable set in the child's environment");
    r = run_process(ProcessSpec{{"cmd", "/c", "cd"}, fs::temp_directory_path(), {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 0 && !r->out.empty(), "run in a directory");
    const auto t0 = std::chrono::steady_clock::now();
    r = run_process(ProcessSpec{{"cmd", "/c", "ping -n 30 127.0.0.1 >NUL"}, {}, {}, std::chrono::milliseconds(300), {}});
    check(r && r->timed_out && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20),
          "a program past its time is ended, with what it started");
    check(!run_process(ProcessSpec{{"hydrogen-no-such-program-x"}, {}, {}, std::chrono::seconds(5), {}}).has_value(),
          "a program that does not exist");
#else
    auto r = run_process(ProcessSpec{{"sh", "-c", "echo out; echo err 1>&2; exit 3"}, {}, {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 3 && r->out == "out\n" && r->err == "err\n" && !r->timed_out,
          "a program's exit code and both its streams");
    r = run_process(ProcessSpec{{"sh", "-c", "printf %s \"$HYDROGEN_TEST_VALUE\""}, {}, {{"HYDROGEN_TEST_VALUE", "a b=c"}},
                                std::chrono::seconds(30), {}});
    check(r && r->out == "a b=c", "a variable set in the child's environment");
    r = run_process(ProcessSpec{{"printf", "%s|", "a b", "", "$HOME \"'\\"}, {}, {}, std::chrono::seconds(30), {}});
    check(r && r->out == "a b||$HOME \"'\\|", "arguments reach the program as they are, with no shell between");
    r = run_process(ProcessSpec{{"pwd"}, "/", {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 0 && r->out == "/\n", "run in a directory");
    r = run_process(ProcessSpec{{"cat"}, {}, {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 0 && r->out.empty(), "standard input is empty");
    r = run_process(ProcessSpec{{"sh", "-c", "kill -TERM $$"}, {}, {}, std::chrono::seconds(30), {}});
    check(r && r->exit_code == 128 + 15 && !r->timed_out, "a program ended by a signal");
    const auto t0 = std::chrono::steady_clock::now();
    r = run_process(ProcessSpec{{"sleep", "30"}, {}, {}, std::chrono::milliseconds(300), {}});
    check(r && r->timed_out && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20),
          "a program past its time is ended");
    // What it started ends too: the inner shell would write the file after 1 s.
    const fs::path late = fs::temp_directory_path() / "hydrogen-late-test";
    std::error_code ec;
    fs::remove(late, ec);
    r = run_process(ProcessSpec{{"sh", "-c", "(sleep 1; echo late > \"$HYDROGEN_TEST_VALUE\") & wait"}, {},
                                {{"HYDROGEN_TEST_VALUE", late.string()}}, std::chrono::milliseconds(200), {}});
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    check(r && r->timed_out && !fs::exists(late), "and so is what it started");
    fs::remove(late, ec);
    check(!run_process(ProcessSpec{{"hydrogen-no-such-program-x"}, {}, {}, std::chrono::seconds(5), {}}).has_value(),
          "a program that does not exist");
#endif
    check(!run_process(ProcessSpec{}).has_value(), "no program");
}

// ---------------------------------------------------------------- versions

void test_versions() {
    auto a = parse_version("v1.2.3");
    auto b = parse_version("1.10.0");
    check(a && a->major == 1 && a->minor == 2 && a->patch == 3, "v1.2.3");
    check(b && *a < *b, "versions compare by number, not text");
    for (const std::string_view bad : {"01.2.3", "1.2", "v1.2.3-rc1", "1.2.3.4", "", "v", "1..3", "a.b.c"}) {
        check(!parse_version(bad).has_value(), "refuses version " + std::string(bad));
    }
}

// ---------------------------------------------------------------- the updater, without a network

std::string release_doc(std::string_view tag, bool with_asset, bool with_sum, std::string_view scheme = "https") {
    std::string d = "{\"tag_name\": \"" + std::string(tag) + "\", \"name\": \"Hydrogen\", \"assets\": [";
    bool first = true;
    auto add = [&](std::string_view name) {
        d += first ? "" : ", ";
        first = false;
        d += "{\"name\": \"" + std::string(name) + "\", \"size\": 100, \"browser_download_url\": \"" +
             std::string(scheme) + "://github.com/o/h/releases/download/" + std::string(tag) + "/" + std::string(name) +
             "\"}";
    };
    add("hydrogen-linux-x86_64");
    if (with_asset) {
        add("hydrogen-windows-x86_64.exe");
    }
    if (with_sum) {
        add("hydrogen-windows-x86_64.exe.sha256");
    }
    d += "], \"draft\": false}";
    return d;
}

void test_updater() {
    const Version current{1, 0, 0};
    const std::string_view asset = "hydrogen-windows-x86_64.exe";
    const std::string downloads = release_downloads("o/h");
    {
        auto r = choose_release(release_doc("v1.2.0", true, true), current, asset, downloads);
        check(r && *r && (*r)->tag == "v1.2.0" && (*r)->version == Version{1, 2, 0} &&
                  (*r)->asset_url.ends_with("/v1.2.0/hydrogen-windows-x86_64.exe") &&
                  (*r)->checksum_url.ends_with("/v1.2.0/hydrogen-windows-x86_64.exe.sha256"),
              "a newer release is chosen, with its asset and checksum");
    }
    {
        auto same = choose_release(release_doc("1.0.0", true, true), current, asset, downloads);
        auto older = choose_release(release_doc("v0.9.9", true, true), current, asset, downloads);
        check(same && !*same && older && !*older, "the same version and an older one: nothing to do");
    }
    check(!choose_release(release_doc("v2.0.0", false, true), current, asset, downloads).has_value(), "no asset: refused");
    check(!choose_release(release_doc("v2.0.0", true, false), current, asset, downloads).has_value(), "no checksum: refused");
    check(!choose_release(release_doc("v2.0.0", true, true, "http"), current, asset, downloads).has_value(),
          "an asset over plain http: refused");
    check(downloads == "https://github.com/o/h/releases/download/", "a repository's release downloads");
    check(!choose_release(release_doc("v2.0.0", true, true), current, asset, release_downloads("o/other")).has_value(),
          "an asset of another repository: refused");
    check(!choose_release(release_doc("v2.0.0/../../../../../x/y/releases/download/v2.0.0", true, true), current, asset, downloads)
               .has_value(),
          "a tag that walks out of the repository: refused");
    {
        std::string moved = release_doc("v2.0.0", true, true);
        const std::string from = "download/v2.0.0/";
        moved.replace(moved.find(from, moved.find("x86_64.exe")), from.size(), "download/v1.0.0/");
        check(!choose_release(moved, current, asset, downloads).has_value(), "another tag's asset: refused");
    }
    check(!choose_release(release_doc("latest", true, true), current, asset, downloads).has_value(), "a tag that is no version");
    check(!choose_release(release_doc("v2.0.0-rc1", true, true), current, asset, downloads).has_value(), "a pre-release tag");
    check(!choose_release("{\"tag_name\": \"v2.0.0\"}", current, asset, downloads).has_value(), "no assets list");
    check(!choose_release("[1, 2]", current, asset, downloads).has_value(), "not an object");
    check(!choose_release("{\"tag_name\": \"v2.0.0\",", current, asset, downloads).has_value(), "not JSON");
    check(choose_release(release_doc("v1.0.1", false, false), current, "hydrogen-linux-x86_64", downloads).has_value() == false,
          "another platform's asset without its checksum: refused");

#if defined(_WIN32)
    const std::string magic = "MZ";
#elif defined(__APPLE__)
    const std::string magic = "\xCF\xFA\xED\xFE";
#else
    const std::string magic = "\x7F" "ELF";
#endif
    const std::string binary = magic + std::string(200, '\x90');
    const std::string sum = sha256_hex(binary);
    std::string upper = sum;
    for (char& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    check(parse_checksum(sum + "  hydrogen-windows-x86_64.exe\n").value_or("") == sum, "a checksum file, sha256sum style");
    check(parse_checksum(upper).value_or("") == sum, "uppercase hex is read as the same digest");
    check(!parse_checksum(sum.substr(0, 63)).has_value(), "63 hex digits are no SHA-256");
    check(!parse_checksum(sum + "a").has_value(), "65 hex digits are no SHA-256");
    check(!parse_checksum("g" + sum.substr(1)).has_value(), "a digit that is not hex");
    check(check_download(binary, sum).has_value(), "the download with its digest");
    check(!check_download(binary + "x", sum).has_value(), "one byte more: refused");
    const std::string not_pe = "ZM" + std::string(200, '\x90');
    check(!check_download(not_pe, sha256_hex(not_pe)).has_value(), "the right digest of something no executable");

    // Installing, over a stand-in for the running executable.
    const fs::path dir = fs::temp_directory_path() / "hydrogen-update-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path self = dir / "hydrogen.exe";
    (void)write_file_atomic(self, "MZ old");
    auto old = install_binary(self, binary);
    check(old.has_value() && read_file(self, 1000).value_or("") == binary, "the new executable takes its name");
    check(old && read_file(*old, 1000).value_or("") == "MZ old", "the old one is kept beside it");
    check(!fs::exists(dir / "hydrogen.exe.new"), "nothing half-installed is left");
    auto again = install_binary(self, "MZ third");
    check(again && read_file(*again, 1000).value_or("") == binary && read_file(self, 1000).value_or("") == "MZ third",
          "a second install keeps the one before it");
    fs::remove_all(dir, ec);
}


// ---------------------------------------------------------------- repair

void test_repair_parts() {
    // Classes: what varies taken out.
    check(diagnostic_class("'x' was not declared in this scope") == "'_' was not declared in this scope", "class of a name");
    check(diagnostic_class("'x' was not declared in this scope") ==
              diagnostic_class("'longer_name' was not declared in this scope"),
          "two names, one class");
    check(diagnostic_class("expected ';' before '}' token") == "expected '_' before '_' token", "class of tokens");
    check(diagnostic_class("too many arguments (3, expected 2)") == "too many arguments (N, expected N)", "class of numbers");
    check(diagnostic_class("unterminated 'quote") == "unterminated 'quote", "an unclosed quote is kept");
    check(quoted_parts("'a' and \"b\" then 'c'") == std::vector<std::string>{"a", "b", "c"}, "quoted parts");
    check(quoted_parts("none").empty(), "no quoted parts");

    // Places.
    check(offset_of("ab\ncd\n", 2, 2) == std::optional<std::size_t>(4), "offset of 2:2");
    check(offset_of("ab\r\ncd", 2, 1) == std::optional<std::size_t>(4), "offset after CR LF");
    check(offset_of("ab\ncd", 1, 3) == std::optional<std::size_t>(2), "the column at a line's end");
    check(!offset_of("ab\ncd", 1, 4), "past a line's end");
    check(!offset_of("ab\ncd", 3, 1), "past the last line");
    check(!offset_of("a\rb", 1, 1), "a lone CR is refused");
    check(!offset_of("ab", 0, 1) && !offset_of("ab", 1, 0), "line and column count from 1");

    // Distances.
    check(edit_distance("total", "totl", 2) == 1, "one deletion");
    check(edit_distance("form", "from", 2) == 1, "a swap is one edit");
    check(edit_distance("abc", "abc", 2) == 0, "the same");
    check(edit_distance("short", "a_much_longer_name", 2) == 3, "past the cap is cap + 1");
    check(edit_distance("", "ab", 2) == 2, "from nothing");
    check(same_tokens("a + b;", "a+b ;"), "white space aside, the same");
    check(!same_tokens("a+b", "a-b"), "different tokens");
    check(!same_tokens("ab", "a b"), "a space between two names parts them");
    check(same_tokens("f( x )", "f(x)"), "a space beside a bracket parts nothing");
    check(!same_tokens("a+ +b", "a++b"), "a space between punctuators parts them");

    // The tree's index.
    ProjectIndex index;
    index.add("inc/util.hpp", "#pragma once\n// struct Commented {};\nstruct Point { int x; };\nint helper(int);\n"
                              "namespace ns { class Widget; enum class Mode { a }; }\n#define LIMIT 3\n"
                              "typedef unsigned long ulong_t;\nusing Alias = int;\n"
                              "inline int local() { int inner = 2; return inner; }\n");
    index.add("src/a.cpp", "struct NotHeader {};\nint main() { return helper(1); }\n");
    check(index.declaring("Point") == std::vector<std::string>{"inc/util.hpp"}, "a struct is declared");
    check(index.declaring("helper") == std::vector<std::string>{"inc/util.hpp"}, "a function is declared");
    check(index.declaring("Widget").size() == 1 && index.declaring("Mode").size() == 1, "names in a namespace");
    check(index.declaring("LIMIT").size() == 1, "a macro");
    check(index.declaring("ulong_t").size() == 1 && index.declaring("Alias").size() == 1, "typedef and using");
    check(index.declaring("Commented").empty(), "a comment declares nothing");
    check(index.declaring("inner").empty(), "a function's locals are not declarations");
    check(index.declaring("NotHeader").empty(), "a source file's declarations are not offered");
    const auto names = index.names_for("src/a.cpp");
    check(std::ranges::find(names, "NotHeader") != names.end() && std::ranges::find(names, "Point") != names.end(),
          "names for a file: its own and the tree's");
    index.add("inc/util.hpp", "#pragma once\n");
    check(index.declaring("Point").empty(), "a file read again replaces what it declared");

    // The toolchain's index.
    SystemHeaders sys;
    sys.add("vector", "#include <bits/stl_vector.h>\n", true);
    sys.add("bits/stl_vector.h", "namespace std {\ntemplate <class T> class vector { };\n}\n", false);
    sys.add("queue", "#include <vector>\n#include \"bits/heap.h\"\n", true);
    sys.add("bits/heap.h", "namespace std { void push_heap(); }\n", false);
    sys.add("flat", "#include <bits/stl_vector.h>\n", true);
    sys.add("range_a", "#include <bits/range.h>\n", true);
    sys.add("range_b", "#include <bits/other.h>\n#include <bits/range.h>\n", true);
    sys.add("bits/range.h", "namespace std { inline int size_of_thing(int x) { return x; } }\n", false);
    sys.add("bits/other.h", "\n", false);
    sys.finish();
    check(sys.declaring("vector") == std::vector<std::string>{"vector"}, "the header named for a name is the one");
    check(sys.declaring("push_heap") == std::vector<std::string>{"queue"}, "\"x\" beside the file is found");
    check(sys.declaring("size_of_thing") == std::vector<std::string>{"range_a", "range_b"},
          "two minimal headers, the fewer files first");
    check(sys.declaring("nothing").empty(), "an undeclared name");
    {
        // Read from disk: a top-level header reached through another before
        // its own turn is still top-level.
        std::error_code ec;
        const fs::path d = fs::temp_directory_path() / "hydrogen_system_headers_test";
        fs::remove_all(d, ec);
        fs::create_directories(d / "bits", ec);
        (void)write_file_atomic(d / "algorithm", "#include <vector>\n");
        (void)write_file_atomic(d / "vector", "#include <bits/v.h>\n");
        (void)write_file_atomic(d / "bits" / "v.h", "namespace std { template <class T> class vector : base {}; }\n");
        SystemHeaders disk;
        disk.load({d});
        check(disk.files() == 3, "every file reached is read");
        check(disk.declaring("vector") == std::vector<std::string>{"vector"},
              "a header reached through another first is still top-level");
        fs::remove_all(d, ec);
    }

    // Candidates.
    std::map<std::string, std::string> sources = {
        {"src/main.cpp", "#include <cstdio>\nint f() {\n    int total = 0;\n    return totl;\n}\n"},
        {"inc/w.hpp", "#pragma once\nstruct Widget { int n; };\n"},
    };
    ProjectIndex tree;
    for (const auto& [rel, src] : sources) {
        tree.add(rel, src);
    }
    RepairTarget t;
    t.file = "src/main.cpp";
    t.line = 4;
    t.column = 12;
    t.severity = "error";
    t.message = "'totl' was not declared in this scope; did you mean 'total'?";
    t.fixits.push_back(FixIt{"src/main.cpp", 4, 12, 4, 16, "total"});
    auto cands = generate_candidates(t, sources, tree, 16);
    check(!cands.empty() && cands.front().origin == Origin::fixit &&
              apply_edits(sources["src/main.cpp"], cands.front().edits).find("return total;") != std::string::npos,
          "the compiler's fix-it first");
    check(std::ranges::none_of(cands, [](const RepairCandidate& c) { return c.origin == Origin::suggestion; }),
          "the suggestion the fix-it already makes is not made twice");
    check(std::ranges::any_of(cands, [](const RepairCandidate& c) { return c.origin == Origin::token; }),
          "token candidates too");
    check(cands.size() <= 16, "at most the limit");
    std::set<std::string> distinct;
    for (const RepairCandidate& c : cands) {
        distinct.insert(apply_edits(sources[c.file], c.edits));
    }
    check(distinct.size() == cands.size(), "every candidate is different");
    check(generate_candidates(t, sources, tree, 2).size() == 2, "the limit holds");

    RepairTarget nofix = t;
    nofix.fixits.clear();
    cands = generate_candidates(nofix, sources, tree, 16);
    check(std::ranges::any_of(cands, [&](const RepairCandidate& c) {
              return c.origin == Origin::suggestion &&
                     apply_edits(sources["src/main.cpp"], c.edits).find("return total;") != std::string::npos;
          }),
          "a name the message quotes is a suggestion");
    check(std::ranges::any_of(cands, [&](const RepairCandidate& c) { return c.origin == Origin::typo; }) ||
              std::ranges::any_of(cands, [&](const RepairCandidate& c) { return c.origin == Origin::suggestion; }),
          "a near name");

    RepairTarget widget;
    widget.file = "src/main.cpp";
    widget.line = 3;
    widget.column = 5;
    widget.message = "'Widget' was not declared in this scope";
    sources["src/main.cpp"] = "#include <cstdio>\nint f() {\n    Widget w;\n    return w.n;\n}\n";
    tree.add("src/main.cpp", sources["src/main.cpp"]);
    cands = generate_candidates(widget, sources, tree, 16);
    const auto with = [&](Origin o) {
        return std::ranges::find_if(cands, [&](const RepairCandidate& c) { return c.origin == o; });
    };
    check(with(Origin::project_header) != cands.end() &&
              apply_edits(sources["src/main.cpp"], with(Origin::project_header)->edits) ==
                  "#include <cstdio>\n#include \"../inc/w.hpp\"\nint f() {\n    Widget w;\n    return w.n;\n}\n",
          "an #include of the tree's header, after the last #include, its path relative");
    SystemHeaders none;
    check(with(Origin::system_header) == cands.end(), "no toolchain index, no system header");

    RepairTarget vec;
    vec.file = "src/main.cpp";
    vec.line = 3;
    vec.column = 5;
    vec.message = "no template named 'vector' in namespace 'std'";
    sources["src/main.cpp"] = "int f() {\n    std::vector<int> v;\n    vector<int> w;\n}\n";
    vec.line = 3;
    cands = generate_candidates(vec, sources, tree, 16, &sys);
    check(with(Origin::system_header) != cands.end() &&
              apply_edits(sources["src/main.cpp"], with(Origin::system_header)->edits).starts_with("#include <vector>\n"),
          "an #include of the toolchain's header, at the top when there is none");

    RepairTarget arrow;
    arrow.file = "src/main.cpp";
    arrow.line = 1;
    arrow.column = 32;
    arrow.message = "request for member 'x' in 'p', which is of pointer type 'P*' (maybe you meant to use '->' ?)";
    sources["src/main.cpp"] = "int g(P* p) { return p.x; } // p.x\n";
    arrow.column = 24;
    cands = generate_candidates(arrow, sources, tree, 16);
    check(std::ranges::any_of(cands,
                              [&](const RepairCandidate& c) {
                                  return apply_edits(sources["src/main.cpp"], c.edits) ==
                                         "int g(P* p) { return p->x; } // p.x\n";
                              }),
          "a quoted punctuator in place of the one before the name");

    RepairTarget crlf;
    crlf.file = "src/crlf.cpp";
    crlf.line = 2;
    crlf.column = 1;
    crlf.message = "'Widget' was not declared in this scope";
    sources["src/crlf.cpp"] = "#include <cstdio>\r\nWidget w;\r\n";
    cands = generate_candidates(crlf, sources, tree, 16);
    check(with(Origin::project_header) != cands.end() &&
              apply_edits(sources["src/crlf.cpp"], with(Origin::project_header)->edits) ==
                  "#include <cstdio>\r\n#include \"../inc/w.hpp\"\r\nWidget w;\r\n",
          "the file's own newline");
    RepairTarget bad = crlf;
    bad.fixits.push_back(FixIt{"src/crlf.cpp", 1, 1, 1, 1, "x\ny"});
    cands = generate_candidates(bad, sources, tree, 16);
    check(with(Origin::fixit) == cands.end(), "a fix-it with another newline is not made");
    RepairTarget tri = crlf;
    tri.fixits = {FixIt{"src/crlf.cpp", 2, 1, 2, 1, "??"}};
    sources["src/crlf.cpp"] = "#include <cstdio>\r\n=w;\r\n";
    cands = generate_candidates(tri, sources, tree, 16);
    check(with(Origin::fixit) == cands.end(), "a fix-it that makes a trigraph is not made");
    RepairTarget outside = t;
    outside.fixits = {FixIt{"C:/elsewhere/x.h", 1, 1, 1, 1, ";"}};
    cands = generate_candidates(outside, sources, tree, 16);
    check(with(Origin::fixit) == cands.end(), "a fix-it outside the tree is not made");

    // Choosing.
    const auto vc = [](Origin o, std::size_t errors, std::string bytes, std::size_t warnings = 0) {
        VerifiedCandidate v;
        v.candidate.file = "a.cpp";
        v.candidate.origin = o;
        v.candidate.edits = {Edit{0, 0, "x"}};
        v.errors_after = errors;
        v.warnings_added = warnings;
        v.bytes_after = std::move(bytes);
        return v;
    };
    auto ch = choose_candidate({});
    check(ch.order.empty() && !ch.ambiguous, "nothing to choose");
    ch = choose_candidate({vc(Origin::token, 2, "a;b")});
    check(ch.order == std::vector<std::size_t>{0} && !ch.ambiguous, "the only one");
    ch = choose_candidate({vc(Origin::token, 3, "a"), vc(Origin::token, 1, "b")});
    check(ch.order.front() == 1 && !ch.ambiguous, "fewer errors first, and a worse one is no rival");
    ch = choose_candidate({vc(Origin::token, 1, "a ;"), vc(Origin::fixit, 1, "a;")});
    check(ch.order.front() == 1 && !ch.ambiguous, "the same tokens are one repair; the better source first");
    ch = choose_candidate({vc(Origin::typo, 0, "x"), vc(Origin::suggestion, 0, "y")});
    check(ch.order.front() == 1 && !ch.ambiguous, "the compiler's suggestion outranks Hydrogen's guesses");
    ch = choose_candidate({vc(Origin::project_header, 0, "#include \"a.h\""),
                           vc(Origin::project_header, 0, "#include \"b.h\"")});
    check(ch.ambiguous && ch.order.size() == 2, "two different repairs from one source: ambiguous");
    ch = choose_candidate({vc(Origin::fixit, 0, "x"), vc(Origin::note_fixit, 0, "y")});
    check(!ch.ambiguous && ch.order.front() == 0, "the error's own fix-it outranks a note's alternative");
    ch = choose_candidate({vc(Origin::note_fixit, 0, "x"), vc(Origin::note_fixit, 0, "y")});
    check(ch.ambiguous, "two notes' alternatives that differ: ambiguous");
    // Clang 17 and 18 at "total += x" with its ";" missing: "(" ends the
    // reading early, so fewer errors are left than with the right ";".
    const auto shows = [&](VerifiedCandidate v, std::size_t n) {
        v.unmasked = n;
        return v;
    };
    ch = choose_candidate({shows(vc(Origin::token, 2, "x("), 2), vc(Origin::fixit, 3, "x;"),
                           shows(vc(Origin::token, 4, "x>"), 1)});
    check(ch.order == std::vector<std::size_t>{1, 0, 2} && !ch.ambiguous,
          "the compiler's clean fix before a guessed token that shows new errors");
    ch = choose_candidate({shows(vc(Origin::token, 3, "x("), 1), vc(Origin::fixit, 3, "x;")});
    check(ch.order.front() == 1 && !ch.ambiguous, "and with as many errors left");
    ch = choose_candidate({vc(Origin::token, 2, "x)"), vc(Origin::fixit, 3, "x;")});
    check(ch.order.front() == 0, "a guessed token that shows none is ranked by the errors left");
    ch = choose_candidate({shows(vc(Origin::project_header, 1, "#include \"a.h\""), 1), vc(Origin::suggestion, 2, "y")});
    check(ch.order.front() == 0, "a header that lets the compiler read on is ranked by the errors left");
    ch = choose_candidate({shows(vc(Origin::token, 2, "x("), 2), shows(vc(Origin::fixit, 3, "x;"), 1)});
    check(ch.order.front() == 0, "a fix that shows new errors itself has no such place");
    ch = choose_candidate({vc(Origin::project_header, 0, "a", 1), vc(Origin::project_header, 0, "b")});
    check(!ch.ambiguous && ch.order.front() == 1, "fewer warnings added first");

    // Judging.
    const std::string before = "int a;\nint b = x;\nint c = y;\n";
    RepairTarget jt;
    jt.file = "a.cpp";
    jt.line = 2;
    jt.column = 9;
    jt.message = "'x' was not declared";
    RepairCandidate jc{"a.cpp", {Edit{0, 0, "#include \"x.h\"\n"}}, Origin::project_header, ""};
    const std::vector<PlacedError> was = {{"a.cpp", 2, 9, "'x' was not declared"}, {"a.cpp", 3, 9, "'y' was not declared"}};
    auto j = judge_candidate(jt, jc, before, was, {{"a.cpp", 4, 9, "'y' was not declared"}});
    check(j.holds && j.unmasked == 0, "an error carried down a line by an insertion is the same error");
    j = judge_candidate(jt, jc, before, was, {{"a.cpp", 3, 9, "'x' was not declared"}, {"a.cpp", 4, 9, "'y' was not declared"}});
    check(!j.holds && j.why == "its error is still there", "the target where it went");
    j = judge_candidate(jt, jc, before, was, {{"a.cpp", 2, 1, "something new"}, {"a.cpp", 4, 9, "'y' was not declared"}});
    check(!j.holds && j.why.starts_with("a new error"), "a new error before the target");
    j = judge_candidate(jt, jc, before, was,
                        {{"a.cpp", 4, 9, "'y' was not declared"}, {"a.cpp", 4, 12, "revealed"}});
    check(j.holds && j.unmasked == 1, "a new error after the target is revealed, not made");
    j = judge_candidate(jt, jc, before, was, {{"b.cpp", 1, 1, "elsewhere"}});
    check(!j.holds, "a new error in another file, from a source file's edit");
    RepairCandidate hc{"a.hpp", {Edit{0, 0, ";"}}, Origin::token, ""};
    RepairTarget ht;
    ht.file = "a.hpp";
    ht.line = 1;
    ht.column = 1;
    ht.message = "m";
    j = judge_candidate(ht, hc, "x\n", {{"a.hpp", 1, 1, "m"}}, {{"b.cpp", 9, 1, "elsewhere"}});
    check(j.holds && j.unmasked == 1, "a header's repair may reveal errors in a file that includes it");
    j = judge_candidate(ht, hc, "x\n", {{"a.hpp", 1, 1, "m"}}, {{"(unit)", 0, 0, "failed"}});
    check(!j.holds, "a unit that fails with no error in a file is never revealed");
    RepairCandidate same_line{"a.cpp", {Edit{8, 1, "xx"}}, Origin::typo, ""};
    j = judge_candidate(jt, same_line, before, was, {{"a.cpp", 3, 9, "'y' was not declared"}});
    check(j.holds && j.unmasked == 0, "a candidate that removes its error and nothing else");
}

// ---------------------------------------------------------------- the interactive loop

void test_interact_parts() {
    // Commands: exact words, spaces and case aside; nothing guessed.
    const auto cmd = [](std::string_view s) { return parse_command(s).command; };
    check(cmd("yes") == Command::yes && cmd("y") == Command::yes && cmd("  YES \r") == Command::yes, "yes");
    check(cmd("no") == Command::no && cmd("N") == Command::no, "no");
    check(cmd("undo") == Command::undo && cmd("accept all") == Command::accept_all &&
              cmd("Accept   ALL") == Command::accept_all,
          "undo and accept all");
    check(cmd("diff") == Command::diff && cmd("why") == Command::why && cmd("list") == Command::list &&
              cmd("finish") == Command::finish && cmd("quit") == Command::quit && cmd("help") == Command::help &&
              cmd("?") == Command::help,
          "the other words");
    check(cmd("") == Command::empty && cmd("   ") == Command::empty, "an empty line");
    const ParsedCommand p2 = parse_command("pick 2");
    check(p2.command == Command::pick && p2.pick == 2, "pick 2");
    check(parse_command("PICK 12").pick == 12, "pick 12");
    for (const std::string_view bad : {"ye", "yess", "yes please", "fin", "q", "und", "accept", "all", "acceptall",
                                       "pick", "pick 0", "pick 01", "pick x", "pick 2 3", "pick -1", "pick 12345",
                                       "2", "0", "write", "y y", "n o"}) {
        check(cmd(bad) == Command::unknown, "not a command: " + std::string(bad));
    }
    check(parse_command("2").hint.find("pick 2") != std::string::npos, "a bare number is told how to pick");
    check(parse_command("pick").hint.find("pick 2") != std::string::npos, "pick alone is told its form");
    check(parse_command("accept").hint.find("accept all") != std::string::npos, "accept alone is told accept all");
    check(parse_write_answer("write") == WriteAnswer::write && parse_write_answer(" WRITE ") == WriteAnswer::write,
          "write");
    for (const std::string_view bad : {"y", "yes", "w", "writ", "write it", "ok"}) {
        check(parse_write_answer(bad) == WriteAnswer::unknown, "only the word write writes: " + std::string(bad));
    }
    check(parse_write_answer("quit") == WriteAnswer::quit && parse_write_answer("") == WriteAnswer::empty,
          "quit and nothing at the write question");

    // clang's layout.
    check(render_place("int a;\nint b = x;\n", 2, 9) == "    2 | int b = x;\n      |         ^\n", "a place");
    check(render_place("a\n", 5, 1).empty(), "a place not in the file");
    const std::string src = "int f() {\n    return p.x;\n}\n";
    check(render_fixit(src, std::vector<Edit>{Edit{22, 1, "->"}}) ==
              "    2 |     return p.x;\n      |             ^\n      |             ->\n",
          "a replacement of one byte");
    check(render_fixit(src, std::vector<Edit>{Edit{14, 6, "q"}}) ==
              "    2 |     return p.x;\n      |     ^~~~~~\n      |     q\n",
          "a replacement of a word");
    check(render_fixit(src, std::vector<Edit>{Edit{0, 0, "#include <x>\n"}}) ==
              "    1 | int f() {\n      | ^\n      | #include <x>\n",
          "an insertion of a line");
    check(render_fixit("\tx = 1;\n", std::vector<Edit>{Edit{1, 1, "y"}}) ==
              "    1 |         x = 1;\n      |         ^\n      |         y\n",
          "a tab is shown to the next multiple of 8, and the marks follow it");
    check(render_fixit("a\x01" "b\n", std::vector<Edit>{Edit{2, 1, "c"}}) ==
              "    1 | a<01>b\n      |      ^\n      |      c\n",
          "a byte that does not print");
    check(render_fixit("ab\ncd\nef\n", std::vector<Edit>{Edit{1, 4, "Z"}}) ==
              "    1 | ab\n      |  ^\n    2 | cd\n      | ~~\n      |  Z\n",
          "a replacement across lines");
    check(render_fixit("a\r\nb\r\n", std::vector<Edit>{Edit{3, 0, "x\r\ny"}}) ==
              "    2 | b\n      | ^\n      | x\n      | y\n",
          "CR LF lines, and new text of two lines");
    const std::string many = render_fixit("x\n", std::vector<Edit>{Edit{0, 0, "1\n2\n3\n4\n5\n6\n"}}, 4);
    check(many.find("... 4 more lines") != std::string::npos && many.find("      | 3") == std::string::npos,
          "cut at the most lines, saying how many more");
    check(render_fixit("x\n", std::vector<Edit>{Edit{0, 0, "1\n2\n"}}, 4).find("more lines") == std::string::npos,
          "not cut when it fits");

    RepairRecord rec;
    rec.target = RepairTarget{"a.cpp", 1, 9, "error", "'Config' was not declared in this scope", {}, {}};
    rec.source_before = "int run(Config c);\n";
    rec.generated = 5;
    rec.errors_before = 2;
    for (const char* h : {"a.hpp", "b.hpp"}) {
        VerifiedCandidate v;
        v.candidate = RepairCandidate{"a.cpp", {Edit{0, 0, std::string("#include \"") + h + "\"\n"}},
                                      Origin::project_header, std::string("#include \"") + h + "\""};
        v.bytes_before = rec.source_before;
        v.bytes_after = apply_edits(v.bytes_before, v.candidate.edits);
        v.errors_after = 1;
        rec.verified.push_back(v);
    }
    rec.rejected["its error is still there"] = 3;
    rec.choice = choose_candidate(rec.verified);
    const std::string shown = render_record(rec, 4, false);
    check(shown.starts_with("a.cpp:1:9: error: 'Config' was not declared in this scope [repair 4]\n    1 | int run(Config c);\n"),
          "a record starts as clang starts a diagnostic");
    check(shown.find("a.cpp:1:1: note: [1] project-header: #include \"a.hpp\"; errors 2 -> 1, warnings +0 "
                     "[hydrogen-repair-project-header]") != std::string::npos &&
              shown.find("note: [2] project-header: #include \"b.hpp\"") != std::string::npos,
          "every candidate a note, with its check name");
    check(shown.find("note: ambiguous:") != std::string::npos, "an ambiguous record says so");
    check(shown.find("refused") == std::string::npos && render_record(rec, 4, true).find("3 refused: its error is "
                                                                                          "still there") != std::string::npos,
          "why candidates were refused, with details only");

    // clang-tidy's export, read back by Hydrogen's own reader of it.
    std::vector<ExportedFix> fixes = {
        {"hydrogen-repair", "a \"quoted\" message\\", "C:/p/a.cpp", 3,
         {TidyReplacement{"C:/p/a.cpp", 3, 0, "#include <x>\r\n\ttab\x01"}, TidyReplacement{"C:/p/a.cpp", 9, 2, ""}}},
        {"hydrogen-repair-token", "\xC3\xA9t\xC3\xA9", "C:/p/b.cpp", 0, {TidyReplacement{"C:/p/b.cpp", 0, 1, ";"}}},
    };
    auto yaml = export_fixes_yaml(fixes);
    auto back = yaml ? parse_tidy_export(*yaml) : std::unexpected(std::string("not written"));
    check(back.has_value() && back->size() == 2, "the export is read back");
    if (back && back->size() == 2) {
        const TidyDiagnostic& d = (*back)[0];
        check(d.name == "hydrogen-repair" && d.message == fixes[0].message && d.file == "C:/p/a.cpp" && d.offset == 3 &&
                  d.level == "Error",
              "the diagnostic read back");
        check(d.replacements.size() == 2 && d.replacements[0].text == fixes[0].replacements[0].text &&
                  d.replacements[0].offset == 3 && d.replacements[1].length == 2 && d.replacements[1].text.empty(),
              "the replacements read back, escapes and all");
        check((*back)[1].message == "\xC3\xA9t\xC3\xA9", "UTF-8 is kept as it is");
    }
    auto empty = export_fixes_yaml({});
    check(empty && parse_tidy_export(*empty).value_or(std::vector<TidyDiagnostic>{1}).empty(), "an export of nothing");
    check(!export_fixes_yaml({{"n", "m", "f", 0, {TidyReplacement{"f", 0, 0, "\xFF"}}}}), "text that is not UTF-8 is refused");

    // Edits one after another, as one set of the original.
    const std::string orig = "abcdefghij";
    check(compose_edits(orig, {}).empty(), "nothing composed");
    auto one = compose_edits(orig, {{Edit{2, 1, "XY"}}, {Edit{6, 1, "Z"}}});
    check(apply_edits(orig, one) == apply_edits(apply_edits(orig, std::vector<Edit>{Edit{2, 1, "XY"}}),
                                                std::vector<Edit>{Edit{6, 1, "Z"}}) &&
              one.size() == 2,
          "two apart stay two");
    auto joined = compose_edits(orig, {{Edit{2, 1, "XY"}}, {Edit{3, 1, "Q"}}});
    check(joined.size() == 1 && apply_edits(orig, joined) == "abXQdefghij", "an edit inside an earlier one joins it");
    auto undone = compose_edits(orig, {{Edit{2, 1, "XY"}}, {Edit{2, 2, "c"}}});
    check(undone.empty(), "an edit that undoes an earlier one leaves nothing");
    std::uint32_t seed = 2026;
    const auto rnd = [&](std::uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return n == 0 ? 0u : (seed >> 8) % n;
    };
    int composed_wrong = 0;
    for (int round = 0; round < 3000; ++round) {
        std::string text;
        for (std::uint32_t i = 0, n = rnd(30); i < n; ++i) {
            text += static_cast<char>('a' + rnd(26));
        }
        const std::string start = text;
        std::vector<std::vector<Edit>> steps;
        for (std::uint32_t s = 0, n = 1 + rnd(5); s < n; ++s) {
            std::vector<Edit> step;
            std::uint32_t at = 0;
            for (std::uint32_t k = 0, m = 1 + rnd(3); k < m && at <= text.size(); ++k) {
                const std::uint32_t off = at + rnd(static_cast<std::uint32_t>(text.size()) - at + 1);
                const std::uint32_t len = rnd(static_cast<std::uint32_t>(text.size()) - off + 1);
                std::string ins;
                for (std::uint32_t i = 0, q = rnd(4); i < q; ++i) {
                    ins += static_cast<char>('A' + rnd(26));
                }
                if (!step.empty() && step.back().off + step.back().len == off && step.back().len == 0 && len == 0) {
                    break;
                }
                step.push_back(Edit{off, len, ins});
                at = off + len + 1;
            }
            text = apply_edits(text, step);
            steps.push_back(std::move(step));
        }
        if (apply_edits(start, compose_edits(start, steps)) != text) {
            ++composed_wrong;
        }
    }
    check(composed_wrong == 0, "3000 random sequences compose to the text they leave (" + std::to_string(composed_wrong) +
                                   " wrong)");
}
}  // namespace

int main() {
    test_sha256();
    test_json();
    test_lexer();
    test_rules();
    test_receipt();
    test_files();
    test_decisions();
    test_build_parts();
    test_tidy_parts();
    test_repair_parts();
    test_interact_parts();
    test_process();
    test_versions();
    test_updater();
    if (failures > 0) {
        std::print(stderr, "{} of {} checks failed\n", failures, checks);
        return 1;
    }
    std::print("hydrogen_tests: all {} checks passed\n", checks);
    return 0;
}
