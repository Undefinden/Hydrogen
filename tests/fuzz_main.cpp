// hydrogen_fuzz: a seeded fuzzer for everything that reads untrusted bytes --
// the lexer, the rule engine and its fixes, the JSON reader and receipts.
//
//   hydrogen_fuzz [seed] [rounds]
//
// It is built with _GLIBCXX_ASSERTIONS, so every index into a span, a
// string_view or a vector is checked as it runs. For each mutated input it
// holds:
//   - no crash, and (under CTest's time limit) no hang;
//   - analysing twice gives the same result, byte for byte;
//   - applying every fix and analysing again never refuses, removes exactly
//     the findings fixed, and adds none; each fix has its rule's shape, and
//     the file keeps its structure -- what `check` verifies before it writes
//     a file;
//   - a suppressed finding carries no fix, and every line is within the file;
//   - a receipt that parses serializes back to exactly its bytes.
// It prints a SHA-256 of everything it saw: the same seed and rounds give the
// same digest, run after run.

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hydrogen/build.hpp"
#include "hydrogen/engine.hpp"
#include "hydrogen/json.hpp"
#include "hydrogen/lexer.hpp"
#include "hydrogen/receipt.hpp"
#include "hydrogen/sha256.hpp"
#include "hydrogen/tree.hpp"
#include "hydrogen/yaml.hpp"

using namespace hydrogen;

namespace {

std::uint64_t state = 0;

std::uint64_t next() {
    // xorshift64*
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 2685821657736338717ull;
}

std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }

constexpr std::array<std::string_view, 49> seeds = {
    "---\nDiagnostics:\n  - DiagnosticName:  n\n    DiagnosticMessage:\n      Message:         m\n      FilePath:        'a.c'\n      FileOffset:      2\n      Replacements:\n        - FilePath:        'a.c'\n          Offset:          2\n          Length:          1\n          ReplacementText: \"\\n}\"\n    Level:           Warning\n...\n",
    "a: 'x''y'\nb:\n- \"\\u00e9\\t\"\n- c: []\n  d: {}\n",
    "a.c:1:2: error: expected ';' after struct\nfix-it:\"a.c\":{1:2-1:2}:\";\"\nstruct S {}\n",
    "C:\\p\\a.cpp:2:23: error: did you mean to use '->'?\r\nfix-it:\"C:\\\\p\\\\a.cpp\":{2:23-2:24}:\"->\"\r\n",
    "x.o: a.c b\\ c.h \\\n d.h\n[{\"directory\": \"C:/d\", \"file\": \"a.c\", \"command\": \"cc -c 'a b'\"}]\n",
    "#pragma once\nint f();\n",
    "#ifndef A_H\n#define A_H\nint f();\n#endif\n",
    "#ifndef A_H\n#define B_H\n#endif\n",
    "#define ADD(a, b) a + b\n#define NEG(x) -x\n#define FLAGS A | B\n",
    "#define A 1\n#define A 2\n#undef A\n#define A 3 // hydrogen: allow HM003\n",
    "#define T(x) x ? 1 : 2\n#define N(x) not x\n#define G(x) x::value + 1\n",
    "#define SQ(x) x*x\n#define PTR(T) T*\n#define V(...) f(__VA_ARGS__ + 1)\n",
    "auto r = R\"x(\n#define Y\n)x\";\n#define Z 1+2\n",
    "/* a\n b */ #define X \\\n 1\n#define Y \\  \t\n 2\n",
    "int x = 1'000'000;\nchar c = 'a';\n#error don't\n",
    "#if 1\n#elif 2\n#else\n#endif\n#ifdef Q\n#define Q 1\n#endif\n",
    "\xEF\xBB\xBF#pragma once\r\n#define A(a) a - 1\r\n",
    "// hydrogen: no-guard\nX(a)\n#define S \"a\" 'b' 1.5e+3 0x1p-2\n",
    "#ifndef __REQ__\n#define __REQ__ 440\n#endif\n#ifndef _H_\n#define _H_\n#endif\n",
    "#define CAT(a, b) a##b\n#define STR(x) #x\n#define F(args...) g(args)\n",
    "#define T a<::b>\n#define E\n#\n# 12 \"file\"\n",
    "#define ADD(a, b) a + b /* hydrogen: allow HM001, HM002 */\n",
    "#define LOOP do { x = x + 1; } while (0)\n#define ARR a[N - 1]\n",
    "#define X (a) + (b)\n#define Y sizeof x + 1\n#define Z ! x || y\n",
    "#if !defined(A_H)\n#define A_H\n#define M(a,b,c) a<<b|c\n#endif\n",
    "#ifdef A B\n#else not A\n#endif A /* c */\n#undef X Y\n",
    "#ifndef A_H X\n#define A_H\n#endif A_H\nint x;",
    "#define S(x) #y\n#define C ## a\n#define V __VA_ARGS__\n#define F(a, a) a\n",
    "#if\n#endif\n#ifdef\n#endif\n#foo\n#define defined 1\n#undef __FILE__\n",
    "#ifdef A\n#endif \"*/\"\n#ifdef B\n#endif hydrogen: no-guard\nint y; \\",
    "a;\r\n#ifdef A\r\n#endif A\r\nb;",
    "#include \"Foo.h\"\n#include \"sub\\\\Y.h\"\n#include \"../inc/z.h\"\nint x;\n",
    "a;\nb;\r\nc;\rd; \\  \n// c \\\ne;\n",
    "/* a /* b */ // ?" "?/\n\xff\xc3\xa9 x\xEF\xBB\xBF;\n",
    "#ifndef SHARED\n#define SHARED\n#ifdef X\n#defnie Y\n#elif 0\n#foo\n#endif\n#endif\n",
    "auto s = R\"(\r\n?" "?= \\ \n)\";\n#define A int \\ \r\n x\n",
    "#if 0\n#bad\n#elif 1\n#define F(a, a) a\n#else\n#undef __LINE__\n#endif\n",
    "", "\n", "#", "#define", "'", "\"", "/*", "R\"(", "\\", "\\\n", "#if", "#endif",
};

constexpr std::array<std::string_view, 55> words = {
    "#", "##", "#define ", "#undef ", "#if ", "#ifdef ", "#ifndef ", "#elif ", "#else", "#endif", "#pragma once",
    "\\\n", "\\ \n", "/*", "*/", "//", "\"", "'", "R\"x(", ")x\"", "(", ")", ",", "...", "__VA_ARGS__",
    " + ", "-", "<", ">>", "?", ":", "not ", "1'0", "\n", "\r\n", "\r", " ", "\t", "\xEF\xBB\xBF",
    "hydrogen: allow HM001", "hydrogen: allow HM002 HM003", "hydrogen: no-guard", "hydrogen: allow ", "%:",
    "#endif X", "#else Y", "#foo", "*/",
    "#include \"Foo.h\"\n", "#include \"sub\\\\y.h\"\n", "#include \"SUB/Y.H\"\n", "?" "?=", "\xff", "\xc3\xa9",
    "#if 0\n",
};

std::string mutate(std::string s) {
    const int n = 1 + static_cast<int>(below(6));
    for (int i = 0; i < n; ++i) {
        const std::size_t at = below(s.size() + 1);
        switch (below(7)) {
            case 0:  // a byte changed
                if (!s.empty()) {
                    s[below(s.size())] = static_cast<char>(next());
                }
                break;
            case 1:  // a byte inserted
                s.insert(at, 1, static_cast<char>(next()));
                break;
            case 2:  // a range deleted
                if (!s.empty()) {
                    s.erase(below(s.size()), 1 + below(8));
                }
                break;
            case 3:  // a word of the grammar inserted
            case 4:
                s.insert(at, words[below(words.size())]);
                break;
            case 5:  // a range repeated
                if (!s.empty()) {
                    const std::size_t b = below(s.size());
                    s.insert(at, s.substr(b, 1 + below(24)));
                }
                break;
            default:  // another seed spliced in
                s.insert(at, seeds[below(seeds.size())]);
                break;
        }
    }
    return s;
}

Sha256 all;
std::uint64_t failures = 0;

void feed(std::string_view s) {
    all.update(s);
    all.update(std::string_view("\x1F", 1));
}

void fail(std::string_view what, std::string_view input) {
    ++failures;
    if (failures <= 5) {
        std::print(stderr, "hydrogen_fuzz: {} for input ({} bytes, as hex):\n", what, input.size());
        for (const char c : input) {
            std::print(stderr, "{:02x}", static_cast<unsigned char>(c));
        }
        std::print(stderr, "\n");
    }
}

std::string describe(const std::expected<Analysis, LexRefusal>& a) {
    if (!a) {
        return "refused:" + std::to_string(a.error().line) + ":" + a.error().reason;
    }
    std::string d;
    for (const Finding& f : a->findings) {
        d += f.rule + "|" + f.key + "|" + std::to_string(f.line) + "|" + f.message + "|" + f.no_fix + "|";
        for (const Edit& e : f.fix) {
            d += std::to_string(e.off) + "," + std::to_string(e.len) + "," + e.text + ";";
        }
        d += "\n";
    }
    for (const Finding& f : a->suppressed) {
        d += "s|" + f.rule + "|" + f.key + "|" + std::to_string(f.line) + "|" + f.message + "\n";
    }
    return d;
}

std::map<std::pair<std::string, std::string>, int> tally(const std::vector<Finding>& fs, bool skip_fixable) {
    std::map<std::pair<std::string, std::string>, int> t;
    for (const Finding& f : fs) {
        if (skip_fixable && !f.fix.empty()) {
            continue;
        }
        ++t[{f.rule, f.key}];
    }
    return t;
}

void source_round(const std::string& input, FileKind kind, const Options& o = {}) {
    const auto a = analyze(kind, input, o);
    const auto b = analyze(kind, input, o);
    const std::string da = describe(a);
    if (da != describe(b)) {
        fail("two analyses differ", input);
    }
    feed(da);
    if (!a) {
        return;
    }
    const std::size_t lines = static_cast<std::size_t>(std::count(input.begin(), input.end(), '\n')) +
                              static_cast<std::size_t>(std::count(input.begin(), input.end(), '\r')) + 1;
    std::vector<Edit> edits;
    for (const Finding& f : a->findings) {
        if (f.line < 1 || f.line > lines) {
            fail("a finding's line is outside the file", input);
        }
        if (f.fix.empty() && f.no_fix.empty()) {
            fail("a finding with no fix that does not say why", input);
        }
        edits.insert(edits.end(), f.fix.begin(), f.fix.end());
        if (!f.fix.empty()) {
            feed(render_diff("f.h", input, f.fix));
            if (auto shape = check_fix_shape(f, input); !shape) {
                fail("a fix without its rule's shape: " + shape.error(), input);
            }
        }
    }
    for (const Finding& f : a->suppressed) {
        if (!f.fix.empty()) {
            fail("a suppressed finding carries a fix", input);
        }
    }
    if (edits.empty()) {
        return;
    }
    const std::string fixed = apply_edits(input, edits);
    const auto again = analyze(kind, fixed, o);
    if (!again) {
        fail("a fixed file is refused: " + again.error().reason, input);
        return;
    }
    if (tally(again->findings, false) != tally(a->findings, true)) {
        fail("fixing did not remove exactly the findings fixed", input);
    }
    if (auto same = check_same_structure(input, fixed); !same) {
        fail("a fix changed the file's structure: " + same.error(), input);
    }
}

// The tree rules over the input as src/x.c (or src/x.h) among neighbours
// that it may include and share a guard with: each fix has its rule's shape
// and keeps the file's structure, and applying them all removes exactly the
// findings fixed, adding none.
void tree_round(const std::string& input, FileKind kind) {
    const std::string self = kind == FileKind::header ? "src/x.h" : "src/x.c";
    const std::vector<std::pair<std::string, std::string>> others = {
        {"src/foo.h", "#ifndef SHARED\n#define SHARED\nint foo();\n#endif\n"},
        {"src/sub/y.h", "#ifndef A_H\n#define A_H\nint y();\n#endif\n"},
        {"inc/z.h", "#pragma once\n"},
    };
    std::vector<std::string> paths = {self, "src/foo.h", "src/sub/y.h", "inc/z.h", "src/Sub2/w.h", "src/sub2/W.h"};
    std::sort(paths.begin(), paths.end());
    const auto run = [&](const std::string& src) -> std::optional<std::vector<Finding>> {
        auto mine = analyze(kind, src, {});
        if (!mine) {
            return std::nullopt;
        }
        std::vector<Analysis> as{*mine};
        for (const auto& o : others) {
            as.push_back(*analyze(FileKind::header, o.second, {}));
        }
        std::vector<TreeFile> tf{{self, kind, src, &as[0]}};
        for (std::size_t i = 0; i < others.size(); ++i) {
            tf.push_back(TreeFile{others[i].first, FileKind::header, others[i].second, &as[i + 1]});
        }
        return tree_rules(tf, paths, {})[0];
    };
    const auto a = run(input);
    if (!a) {
        return;
    }
    std::vector<Edit> edits;
    std::string seen;
    for (const Finding& f : *a) {
        seen += f.rule + " " + f.key + "\n";
        if (f.fix.empty() && f.no_fix.empty()) {
            fail("a tree finding with no fix that does not say why", input);
        }
        if (!f.fix.empty()) {
            if (auto shape = check_fix_shape(f, input); !shape) {
                fail("a tree fix without its rule's shape: " + shape.error(), input);
            }
            edits.insert(edits.end(), f.fix.begin(), f.fix.end());
        }
    }
    feed(seen);
    if (edits.empty()) {
        return;
    }
    std::sort(edits.begin(), edits.end(), [](const Edit& x, const Edit& y) { return x.off < y.off; });
    for (std::size_t i = 1; i < edits.size(); ++i) {
        if (edits[i].off < edits[i - 1].off + edits[i - 1].len) {
            fail("two tree fixes overlap", input);
            return;
        }
    }
    const std::string fixed = apply_edits(input, edits);
    if (auto same = check_same_structure(input, fixed); !same) {
        fail("a tree fix changed the file's structure: " + same.error(), input);
    }
    const auto again = run(fixed);
    if (!again) {
        fail("a file with its tree fixes is refused", input);
    } else if (tally(*again, false) != tally(*a, true)) {
        fail("tree fixes did not remove exactly the findings fixed", input);
    }
}

// The build's readers, over bytes as a compiler or a database might give
// them: never a crash, and a fix-it's edit always inside the file.
void build_round(const std::string& input) {
    const auto d = parse_diagnostics(input);
    std::string seen = std::to_string(d.size());
    for (const Diagnostic& x : d) {
        seen += "|" + x.severity + ":" + std::to_string(x.fixits.size());
        for (const FixIt& f : x.fixits) {
            if (const auto e = fixit_edit(input, f)) {
                if (e->off > input.size() || e->len > input.size() - e->off) {
                    fail("a fix-it's edit outside the file", input);
                }
            }
        }
        if (x.severity == "error") {
            std::vector<const Diagnostic*> notes;
            const RepairChoice r = choose_repair(input, x, notes, CompilerKind::clang);
            if (!r.id.empty()) {
                Finding f{"HC001", x.message, 1, x.message, r.edits, {}};
                f.repair = r.id;
                if (auto shape = check_fix_shape(f, input); !shape) {
                    fail("a repair without its shape: " + shape.error(), input);
                }
            }
        }
    }
    seen += "|" + std::to_string(parse_depfile(input).size());
    seen += "|" + std::to_string(split_windows_command(input).size());
    const auto p = split_posix_command(input);
    seen += p ? "|" + std::to_string(p->size()) : "|" + p.error();
    const auto c = parse_compile_commands(input);
    seen += c ? "|" + std::to_string(c->size()) : "|" + c.error();
    feed(seen);
}

// The YAML reader and the export over mutated bytes: never a crash, and a
// replacement's edit always inside the file.
void yaml_round(const std::string& input) {
    const auto y = parse_yaml(input);
    std::string seen = y ? "y" + std::to_string(static_cast<int>(y->kind)) : "n" + y.error();
    const auto t = parse_tidy_export(input);
    if (t) {
        seen += "|" + std::to_string(t->size());
        for (const TidyDiagnostic& d : *t) {
            for (const TidyReplacement& r : d.replacements) {
                if (const auto e = tidy_edit(input, r)) {
                    if (e->off > input.size() || e->len > input.size() - e->off || e->off != r.offset ||
                        e->len != r.length) {
                        fail("a replacement's edit outside the file, or not the replacement", input);
                    }
                }
            }
        }
    } else {
        seen += "|" + t.error();
    }
    feed(seen);
}

// A random document, written as clang-tidy's writer does (block style,
// scalars plain, single- or double-quoted), must read back as itself.
Json random_json(int depth) {
    Json j;
    const std::size_t pick = depth <= 0 ? 2 + below(2) : below(5);
    if (pick == 0 || pick == 1) {
        j.kind = pick == 0 ? Json::Kind::object : Json::Kind::array;
        const std::size_t n = below(4);
        for (std::size_t i = 0; i < n; ++i) {
            Json v = random_json(depth - 1);
            if (j.kind == Json::Kind::array) {
                j.items.push_back(std::move(v));
                continue;
            }
            std::string k;
            for (std::size_t c = 1 + below(4); c > 0; --c) {
                k += static_cast<char>('a' + below(3));
            }
            if (std::find(j.keys.begin(), j.keys.end(), k) == j.keys.end()) {
                j.keys.push_back(k);
                j.values.push_back(std::move(v));
            }
        }
        return j;
    }
    if (pick == 4) {
        return j;  // null
    }
    j.kind = Json::Kind::string;
    static constexpr std::string_view alphabet = "ab_ -:#'\"\\./{}[]*&!|>\t\x01\x7f\xc3\xa9 01";
    for (std::size_t n = below(9); n > 0; --n) {
        j.text += alphabet[below(alphabet.size())];
    }
    return j;
}

bool plain_safe(std::string_view s) {
    if (s.empty() || s == "-" || s.starts_with("- ") || s.front() == ' ' || s.back() == ' ' ||
        std::string_view("'\"[{&*!|>%@`#").find(s.front()) != std::string_view::npos) {
        return false;
    }
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7f || (s[i] == ':' && (i + 1 == s.size() || s[i + 1] == ' ')) ||
            (s[i] == '#' && i > 0 && s[i - 1] == ' ')) {
            return false;
        }
    }
    return true;
}

std::string scalar_yaml(std::string_view s) {
    const std::size_t style = below(3);
    if (style == 0 && plain_safe(s)) {
        return std::string(s);
    }
    const bool controls = std::ranges::any_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x20; });
    if (style == 1 && !controls) {
        std::string out = "'";
        for (const char c : s) {
            out += c == '\'' ? std::string("''") : std::string(1, c);
        }
        return out + "'";
    }
    std::string out = "\"";
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\t') {
            out += "\\t";
        } else if (u < 0x20 || u == 0x7f) {
            out += std::format("\\x{:02X}", u);
        } else {
            out += c;
        }
    }
    return out + "\"";
}

void yaml_block(const Json& j, std::size_t indent, std::string& out);

// What follows `key:` or `- `: a scalar on the line, or a block below.
void yaml_value(const Json& v, std::size_t indent, std::string& out) {
    if (v.kind == Json::Kind::string) {
        out += " " + scalar_yaml(v.text) + "\n";
    } else if (v.kind == Json::Kind::null) {
        out += "\n";
    } else if (v.kind == Json::Kind::array && v.items.empty()) {
        out += " []\n";
    } else if (v.kind == Json::Kind::object && v.keys.empty()) {
        out += " {}\n";
    } else {
        out += "\n";
        yaml_block(v, indent, out);
    }
}

void yaml_block(const Json& j, std::size_t indent, std::string& out) {
    const std::string pad(indent, ' ');
    if (j.kind == Json::Kind::object) {
        for (std::size_t i = 0; i < j.keys.size(); ++i) {
            out += pad + j.keys[i] + ":";
            // A sequence under a key: indented, or level with the key.
            const bool level = j.values[i].kind == Json::Kind::array && below(2) == 0;
            yaml_value(j.values[i], level ? indent : indent + 2, out);
        }
        return;
    }
    for (const Json& item : j.items) {
        if (item.kind == Json::Kind::object && !item.keys.empty() && below(2) == 0) {
            // `- key: value`, the mapping's other keys under the first.
            std::string inner;
            yaml_block(item, indent + 2, inner);
            out += pad + "- " + inner.substr(indent + 2);
            continue;
        }
        out += pad + "-";
        yaml_value(item, indent + 2, out);
    }
}

bool same_json(const Json& a, const Json& b) {
    if (a.kind != b.kind || a.text != b.text || a.items.size() != b.items.size() || a.keys != b.keys) {
        return false;
    }
    for (std::size_t i = 0; i < a.items.size(); ++i) {
        if (!same_json(a.items[i], b.items[i])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < a.values.size(); ++i) {
        if (!same_json(a.values[i], b.values[i])) {
            return false;
        }
    }
    return true;
}

void yaml_generated_round() {
    Json doc = random_json(4);
    if (doc.kind != Json::Kind::object && doc.kind != Json::Kind::array) {
        return;
    }
    if (doc.keys.empty() && doc.items.empty()) {
        return;
    }
    std::string text = below(2) == 0 ? "---\n" : "";
    yaml_block(doc, 0, text);
    if (below(2) == 0) {
        text += "...\n";
    }
    const auto back = parse_yaml(text);
    if (!back) {
        fail("a document as clang-tidy writes it is refused: " + back.error(), text);
    } else if (!same_json(*back, doc)) {
        fail("a document as clang-tidy writes it reads back as another", text);
    }
    feed(text);
}

void receipt_round(const std::string& input) {
    const auto j = parse_json(input);
    feed(j ? "json" : j.error());
    const auto r = parse_receipt(input);
    if (r) {
        if (serialize(*r) != input) {
            fail("a receipt that parsed is not its own serialization", input);
        }
        feed("receipt");
    } else {
        feed(r.error().message);
    }
}

void lexer_round(const std::string& input) {
    // Spans far too small: every way of running out must be a refusal.
    std::array<Token, 3> toks{};
    std::array<Directive, 2> dirs{};
    std::array<Allow, 1> allows{};
    const auto r = lex(input, toks, dirs, allows);
    feed(r ? std::to_string(r->tokens) + "/" + std::to_string(r->directives) : r.error().reason);
    std::array<LexRegion, 1> regions{};
    const auto g = lex(input, toks, dirs, allows, regions);
    feed(g ? std::to_string(g->regions) : g.error().reason);
}

std::string sample_receipt(std::size_t files) {
    Receipt r;
    r.version = "1.0.0";
    r.target = "src";
    r.disabled = {"HM003"};
    r.outcome = files % 2 == 0 ? "clean" : "unresolved";
    r.exit_code = files % 2 == 0 ? 0 : 2;
    for (std::size_t i = 0; i < files; ++i) {
        ReceiptFile f;
        f.path = "d/f" + std::to_string(i) + ".h";
        f.sha256 = sha256_hex(f.path);
        f.status = i % 2 == 0 ? "clean" : "unresolved";
        if (i % 2 == 1) {
            f.findings.push_back(ReceiptFinding{"HM002", "X", 3, "macro X: \"q\"\n", "denied", i % 4 == 1 ? "fix" : "repair"});
        }
        r.files.push_back(f);
    }
    return serialize(r);
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t seed = 0x9E3779B97F4A7C15ull;
    std::uint64_t rounds = 1000000;
    if (argc > 1) {
        std::from_chars(argv[1], argv[1] + std::char_traits<char>::length(argv[1]), seed);
    }
    if (argc > 2) {
        std::from_chars(argv[2], argv[2] + std::char_traits<char>::length(argv[2]), rounds);
    }
    state = seed == 0 ? 1 : seed;
    const std::array<std::string, 4> receipts = {sample_receipt(0), sample_receipt(1), sample_receipt(3),
                                                 sample_receipt(6)};
    for (std::uint64_t i = 0; i < rounds; ++i) {
        std::string input = mutate(std::string(seeds[below(seeds.size())]));
        source_round(input, (i & 1) ? FileKind::header : FileKind::source);
        if (i % 4 == 1) {
            Options all;
            all.all_branches = true;
            source_round(input, FileKind::source, all);
        }
        if (i % 8 == 3) {
            build_round(input);
        }
        if (i % 8 == 5) {
            yaml_round(input);
            yaml_generated_round();
        }
        if (i % 4 == 2) {
            tree_round(input, (i & 4) ? FileKind::header : FileKind::source);
        }
        if (i % 8 == 0) {
            lexer_round(input);
        }
        if (i % 4 == 0) {
            std::string r = receipts[below(receipts.size())];
            if (below(4) != 0) {
                r = mutate(std::move(r));
            }
            receipt_round(r);
        }
    }
    const auto digest = all.finish();
    std::print("hydrogen_fuzz: seed {} rounds {} failures {} digest {}\n", seed, rounds, failures, to_hex(digest));
    return failures == 0 ? 0 : 1;
}
