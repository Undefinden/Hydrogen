#include "hydrogen/repair.hpp"

#include <algorithm>
#include <array>
#include <print>

#include "hydrogen/interact.hpp"
#include "hydrogen/platform.hpp"

namespace hydrogen {

namespace {

bool ident_start(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool ident_char(char c) { return ident_start(c) || (c >= '0' && c <= '9'); }
bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

std::string slashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::string newline_of(std::string_view src) {
    std::size_t crlf = 0, lf = 0;
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\n') {
            (i > 0 && src[i - 1] == '\r' ? crlf : lf) += 1;
        }
    }
    return crlf > lf ? "\r\n" : "\n";
}

bool is_header(std::string_view rel) { return file_kind(rel) == FileKind::header; }

constexpr std::array<std::string_view, 40> keywords = {
    "alignas", "alignof", "auto",     "bool",    "break",   "case",      "char",     "const",
    "constexpr", "continue", "decltype", "default", "delete", "do",       "double",   "else",
    "enum",    "extern",  "false",    "float",   "for",     "if",        "inline",   "int",
    "long",    "new",     "noexcept", "nullptr", "return",  "short",     "signed",   "sizeof",
    "static",  "struct",  "switch",   "template", "this",   "true",      "typedef",  "void"};

bool keyword(std::string_view s) {
    static constexpr std::array<std::string_view, 16> more = {"class",    "namespace", "union",  "unsigned",
                                                              "using",    "virtual",   "while",  "throw",
                                                              "typename", "typeid",    "public", "private",
                                                              "protected", "operator", "friend", "static_assert"};
    return std::find(keywords.begin(), keywords.end(), s) != keywords.end() ||
           std::find(more.begin(), more.end(), s) != more.end();
}

// A name: an identifier, or one qualified with ::.
bool name_like(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    std::size_t i = s.starts_with("::") ? 2 : 0;
    if (i >= s.size() || !ident_start(s[i])) {
        return false;
    }
    for (; i < s.size(); ++i) {
        if (!ident_char(s[i]) && s[i] != ':') {
            return false;
        }
    }
    return s.find(":::") == std::string_view::npos && !s.ends_with(":");
}

// A header as a message quotes it: <x>, x.h and the like, or #include <x>.
std::optional<std::string> header_like(std::string_view s) {
    if (s.starts_with("#include ")) {
        s.remove_prefix(9);
    }
    if (s.size() > 2 && s.front() == '<' && s.back() == '>' &&
        std::ranges::all_of(s.substr(1, s.size() - 2), [](char c) {
            return ident_char(c) || c == '/' || c == '.' || c == '-' || c == '+';
        })) {
        return std::string(s);
    }
    static constexpr std::array<std::string_view, 7> exts = {".h", ".hh", ".hpp", ".hxx", ".inc", ".ipp", ".tcc"};
    const bool path = !s.empty() && std::ranges::all_of(s, [](char c) {
        return ident_char(c) || c == '/' || c == '.' || c == '-' || c == '+';
    });
    if (path && std::ranges::any_of(exts, [&](std::string_view e) { return s.ends_with(e); })) {
        return "\"" + std::string(s) + "\"";
    }
    return std::nullopt;
}

// The identifier round off: [begin, end), empty when there is none.
std::pair<std::size_t, std::size_t> name_at(std::string_view src, std::size_t off) {
    if (off >= src.size() || !ident_char(src[off])) {
        return {off, off};
    }
    std::size_t b = off, e = off;
    while (b > 0 && ident_char(src[b - 1])) {
        --b;
    }
    while (e < src.size() && ident_char(src[e])) {
        ++e;
    }
    if (!ident_start(src[b])) {
        return {off, off};
    }
    return {b, e};
}

// Where an #include goes: after the last #include line, else after an include
// guard's #define or a #pragma once, else at the start. The newline to put
// before it when the line there has none.
std::pair<std::size_t, bool> include_point(std::string_view src) {
    std::size_t after_include = std::string_view::npos, after_guard = std::string_view::npos;
    std::size_t p = 0;
    int lines = 0;
    while (p < src.size()) {
        std::size_t e = src.find('\n', p);
        const std::size_t next = e == std::string_view::npos ? src.size() : e + 1;
        std::string_view l = src.substr(p, next - p);
        std::size_t i = 0;
        while (i < l.size() && (l[i] == ' ' || l[i] == '\t')) {
            ++i;
        }
        if (i < l.size() && l[i] == '#') {
            ++i;
            while (i < l.size() && (l[i] == ' ' || l[i] == '\t')) {
                ++i;
            }
            const std::string_view d = l.substr(i);
            if (d.starts_with("include")) {
                after_include = next;
            } else if (lines < 64 && (d.starts_with("pragma once") || d.starts_with("define")) &&
                       after_guard == std::string_view::npos) {
                after_guard = next;
            }
        }
        ++lines;
        p = next;
    }
    std::size_t at = after_include != std::string_view::npos ? after_include
                     : after_guard != std::string_view::npos ? after_guard
                                                             : 0;
    const bool needs_newline = at > 0 && src[at - 1] != '\n';
    return {at, needs_newline};
}

std::string relative_path(const std::string& from_file, const std::string& to) {
    std::vector<std::string> a, b;
    const auto split = [](const std::string& s, std::vector<std::string>& out) {
        std::size_t p = 0;
        while (true) {
            const std::size_t e = s.find('/', p);
            out.push_back(s.substr(p, e == std::string::npos ? std::string::npos : e - p));
            if (e == std::string::npos) {
                break;
            }
            p = e + 1;
        }
    };
    split(from_file, a);
    split(to, b);
    a.pop_back();  // the file's own name
    std::size_t k = 0;
    while (k < a.size() && k + 1 < b.size() && a[k] == b[k]) {
        ++k;
    }
    std::string out;
    for (std::size_t i = k; i < a.size(); ++i) {
        out += "../";
    }
    for (std::size_t i = k; i < b.size(); ++i) {
        out += b[i];
        if (i + 1 < b.size()) {
            out += '/';
        }
    }
    return out;
}

std::string edits_key(const std::string& file, const std::vector<Edit>& edits) {
    std::string k = file + "\n";
    for (const Edit& e : edits) {
        k += std::to_string(e.off) + "+" + std::to_string(e.len) + "=" + e.text + "\n";
    }
    return k;
}

// Every newline of text is nl.
bool newlines_are(std::string_view text, std::string_view nl) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r' && text[i] != '\n') {
            continue;
        }
        const std::string_view seq =
            text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n' ? text.substr(i, 2) : text.substr(i, 1);
        if (seq != nl) {
            return false;
        }
        i += seq.size() - 1;
    }
    return true;
}

}  // namespace

std::vector<std::string> quoted_parts(std::string_view m) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < m.size(); ++i) {
        if (m[i] != '\'' && m[i] != '"') {
            continue;
        }
        const std::size_t e = m.find(m[i], i + 1);
        if (e == std::string_view::npos) {
            break;
        }
        out.emplace_back(m.substr(i + 1, e - i - 1));
        i = e;
    }
    return out;
}

std::string diagnostic_class(std::string_view m) {
    std::string out;
    for (std::size_t i = 0; i < m.size(); ++i) {
        const char c = m[i];
        if (c == '\'' || c == '"') {
            const std::size_t e = m.find(c, i + 1);
            if (e != std::string_view::npos) {
                out += "'_'";
                i = e;
                continue;
            }
        }
        if (c >= '0' && c <= '9') {
            while (i + 1 < m.size() && m[i + 1] >= '0' && m[i + 1] <= '9') {
                ++i;
            }
            out += 'N';
            continue;
        }
        out += c;
    }
    return out;
}

std::optional<std::size_t> offset_of(std::string_view src, std::uint32_t line, std::uint32_t column) {
    if (line == 0 || column == 0) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r' && (i + 1 >= src.size() || src[i + 1] != '\n')) {
            return std::nullopt;
        }
    }
    std::size_t pos = 0;
    for (std::uint32_t l = 1; l < line; ++l) {
        const std::size_t nl = src.find('\n', pos);
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        pos = nl + 1;
    }
    std::size_t end = src.find('\n', pos);
    if (end == std::string_view::npos) {
        end = src.size();
    }
    if (end > pos && src[end - 1] == '\r') {
        --end;
    }
    const std::size_t off = pos + (column - 1);
    if (column - 1 > end - pos) {
        return std::nullopt;
    }
    return off;
}

std::size_t edit_distance(std::string_view a, std::string_view b, std::size_t cap) {
    const std::size_t n = a.size(), m = b.size();
    if ((n > m ? n - m : m - n) > cap) {
        return cap + 1;
    }
    std::vector<std::vector<std::size_t>> d(n + 1, std::vector<std::size_t>(m + 1));
    for (std::size_t i = 0; i <= n; ++i) {
        d[i][0] = i;
    }
    for (std::size_t j = 0; j <= m; ++j) {
        d[0][j] = j;
    }
    for (std::size_t i = 1; i <= n; ++i) {
        std::size_t row_min = cap + 1;
        for (std::size_t j = 1; j <= m; ++j) {
            const std::size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
            std::size_t v = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                v = std::min(v, d[i - 2][j - 2] + 1);
            }
            d[i][j] = v;
            row_min = std::min(row_min, v);
        }
        if (row_min > cap) {
            return cap + 1;
        }
    }
    return std::min(d[n][m], cap + 1);
}

bool same_tokens(std::string_view a, std::string_view b) {
    // White space taken out where it parts nothing: kept as one space between
    // two name characters or two punctuators, where taking it out would join
    // two tokens into one.
    const auto norm = [](std::string_view s) {
        std::string out;
        std::size_t i = 0;
        while (i < s.size()) {
            if (!space(s[i])) {
                out += s[i++];
                continue;
            }
            while (i < s.size() && space(s[i])) {
                ++i;
            }
            if (!out.empty() && i < s.size()) {
                const char p = out.back(), n = s[i];
                const bool names = ident_char(p) && ident_char(n);
                const bool puncts = !ident_char(p) && !ident_char(n);
                if (names || puncts) {
                    out += ' ';
                }
            }
        }
        return out;
    };
    return norm(a) == norm(b);
}

// ---------------------------------------------------------------- the index

namespace {

// What a file declares at file and namespace scope (when declared is given),
// its identifiers, and the headers it includes, spelled <x> or "x".
void scan_source(std::string_view s, std::set<std::string>* declared, std::set<std::string>& ids,
                 std::vector<std::string>* includes) {
    const auto declare = [&](const std::string& n) {
        if (declared != nullptr && !n.empty() && !keyword(n)) {
            declared->insert(n);
        }
    };
    struct Tok {
        std::string text;
        bool ident;
    };
    std::vector<Tok> toks;
    std::vector<char> braces;  // 'n' a namespace's or extern's, 'o' any other
    bool line_start = true;
    std::size_t i = 0;
    const auto flush_statement = [&](std::size_t from) {
        // A statement's tokens at file scope, read for what they declare.
        const bool file_scope = std::ranges::all_of(braces, [](char c) { return c == 'n'; });
        if (!file_scope) {
            return;
        }
        for (std::size_t k = from; k < toks.size(); ++k) {
            const Tok& t = toks[k];
            if (!t.ident) {
                continue;
            }
            const auto next = [&](std::size_t o) -> std::string_view {
                return k + o < toks.size() ? std::string_view(toks[k + o].text) : std::string_view();
            };
            if (t.text == "struct" || t.text == "class" || t.text == "union" || t.text == "enum") {
                std::size_t o = 1;
                if (t.text == "enum" && (next(1) == "class" || next(1) == "struct")) {
                    o = 2;
                }
                const std::string_view after = next(o + 1);
                if (k + o < toks.size() && toks[k + o].ident &&
                    (after == "{" || after == ":" || after == ";" || after == "final")) {
                    declare(toks[k + o].text);
                }
            } else if (t.text == "using" && k + 2 < toks.size() && toks[k + 1].ident && next(2) == "=") {
                declare(toks[k + 1].text);
            } else if (t.text == "namespace" && k + 1 < toks.size() && toks[k + 1].ident) {
                declare(toks[k + 1].text);
            } else if (t.text == "typedef") {
                std::string last;
                int depth = 0;
                for (std::size_t q = k + 1; q < toks.size() && toks[q].text != ";"; ++q) {
                    if (toks[q].text == "(" || toks[q].text == "{" || toks[q].text == "[") {
                        ++depth;
                    } else if (toks[q].text == ")" || toks[q].text == "}" || toks[q].text == "]") {
                        --depth;
                    } else if (toks[q].ident && (depth == 0 || (q > 0 && toks[q - 1].text == "*"))) {
                        last = toks[q].text;
                    }
                }
                declare(last);
            } else if (!keyword(t.text) && k > from) {
                // A function or a variable: a name after a type-like token,
                // followed by ( ; = [ or {.
                const Tok& p = toks[k - 1];
                const std::string_view n1 = next(1);
                const bool after_type = (p.ident && !keyword(p.text)) || p.text == "*" || p.text == "&" ||
                                        p.text == ">" || p.text == "int" || p.text == "void" ||
                                        p.text == "char" || p.text == "bool" || p.text == "double" ||
                                        p.text == "auto" || p.text == "long" || p.text == "float";
                if (after_type && (n1 == "(" || n1 == ";" || n1 == "=" || n1 == "[" || n1 == "{")) {
                    declare(t.text);
                }
            }
        }
    };
    std::size_t statement_from = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '\n') {
            line_start = true;
            ++i;
            continue;
        }
        if (space(c)) {
            ++i;
            continue;
        }
        if (s.substr(i, 2) == "//") {
            while (i < s.size() && s[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (s.substr(i, 2) == "/*") {
            const std::size_t e = s.find("*/", i + 2);
            i = e == std::string_view::npos ? s.size() : e + 2;
            continue;
        }
        if (c == '#' && line_start) {
            std::size_t e = i;
            while (e < s.size() && s[e] != '\n') {
                e = (s[e] == '\\' && e + 1 < s.size() && (s[e + 1] == '\n' || s[e + 1] == '\r')) ? e + 2 : e + 1;
            }
            std::string_view d = s.substr(i + 1, e - i - 1);
            while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) {
                d.remove_prefix(1);
            }
            if (d.starts_with("define")) {
                d.remove_prefix(6);
                while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) {
                    d.remove_prefix(1);
                }
                std::size_t n = 0;
                while (n < d.size() && ident_char(d[n])) {
                    ++n;
                }
                if (n > 0 && ident_start(d[0])) {
                    declare(std::string(d.substr(0, n)));
                    ids.insert(std::string(d.substr(0, n)));
                }
            } else if (includes != nullptr && d.starts_with("include") && !d.starts_with("include_next")) {
                d.remove_prefix(7);
                while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) {
                    d.remove_prefix(1);
                }
                const char close = d.empty() ? 0 : d.front() == '<' ? '>' : d.front() == '"' ? '"' : 0;
                if (const std::size_t q = close == 0 ? std::string_view::npos : d.find(close, 1);
                    q != std::string_view::npos) {
                    includes->emplace_back(d.substr(0, q + 1));
                }
            }
            i = e;
            continue;
        }
        line_start = false;
        if (c == '"' || c == '\'') {
            std::size_t e = i + 1;
            while (e < s.size() && s[e] != c && s[e] != '\n') {
                e += s[e] == '\\' ? 2 : 1;
            }
            i = std::min(e + 1, s.size());
            toks.push_back(Tok{std::string(1, c), false});
            continue;
        }
        if (ident_start(c)) {
            std::size_t e = i;
            while (e < s.size() && ident_char(s[e])) {
                ++e;
            }
            std::string w(s.substr(i, e - i));
            if (!keyword(w)) {
                ids.insert(w);
            }
            toks.push_back(Tok{std::move(w), true});
            i = e;
            continue;
        }
        if (c >= '0' && c <= '9') {
            while (i < s.size() && (ident_char(s[i]) || s[i] == '.' || s[i] == '\'')) {
                ++i;
            }
            toks.push_back(Tok{"0", false});
            continue;
        }
        toks.push_back(Tok{std::string(1, c), false});
        ++i;
        if (c == ';' || c == '{' || c == '}') {
            if (c != '}') {
                flush_statement(statement_from);
            }
            if (c == '{') {
                bool ns = false;
                for (std::size_t k = statement_from; k + 1 < toks.size(); ++k) {
                    ns = ns || toks[k].text == "namespace" || toks[k].text == "extern";
                }
                braces.push_back(ns ? 'n' : 'o');
            } else if (c == '}' && !braces.empty()) {
                braces.pop_back();
            }
            statement_from = toks.size();
        }
    }
    flush_statement(statement_from);
}

}  // namespace

void ProjectIndex::add(const std::string& rel, std::string_view s) {
    for (auto& [name, files] : declared_in_) {
        files.erase(rel);
    }
    std::set<std::string>& ids = idents_[rel];
    ids.clear();
    std::set<std::string> declared;
    scan_source(s, is_header(rel) ? &declared : nullptr, ids, nullptr);
    for (const std::string& n : declared) {
        declared_in_[n].insert(rel);
    }
}

std::vector<std::string> ProjectIndex::declaring(std::string_view name) const {
    const auto it = declared_in_.find(std::string(name));
    return it == declared_in_.end() ? std::vector<std::string>{}
                                    : std::vector<std::string>(it->second.begin(), it->second.end());
}

std::vector<std::string> ProjectIndex::names_for(const std::string& rel) const {
    std::set<std::string> all;
    if (const auto it = idents_.find(rel); it != idents_.end()) {
        all.insert(it->second.begin(), it->second.end());
    }
    for (const auto& [name, files] : declared_in_) {
        if (!files.empty()) {
            all.insert(name);
        }
    }
    return {all.begin(), all.end()};
}

std::vector<std::string> ProjectIndex::files() const {
    std::vector<std::string> out;
    for (const auto& [rel, ids] : idents_) {
        out.push_back(rel);
    }
    return out;
}


// ---------------------------------------------------------------- the toolchain

void SystemHeaders::add(const std::string& name, std::string_view text, bool top) {
    std::set<std::string> declared, ids;
    std::vector<std::string> inc;
    scan_source(text, &declared, ids, &inc);
    std::vector<std::string>& to = includes_[name];
    const std::size_t slash = name.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string() : name.substr(0, slash + 1);
    for (const std::string& i : inc) {
        const std::string inner = i.substr(1, i.size() - 2);
        // "x" is looked for beside the file first; kept as both, the one
        // that is a file of the index wins in finish().
        to.push_back(i.front() == '"' && !dir.empty() ? dir + inner + "\n" + inner : inner);
    }
    for (const std::string& n : declared) {
        declared_in_[n].insert(name);
    }
    if (top) {
        top_.insert(name);
    }
}

void SystemHeaders::finish() {
    for (auto& [file, inc] : includes_) {
        for (std::string& i : inc) {
            if (const std::size_t nl = i.find('\n'); nl != std::string::npos) {
                i = includes_.contains(i.substr(0, nl)) ? i.substr(0, nl) : i.substr(nl + 1);
            }
        }
    }
    reach_.clear();
    for (const std::string& t : top_) {
        std::set<std::string>& r = reach_[t];
        std::vector<std::string> todo = {t};
        while (!todo.empty()) {
            const std::string f = std::move(todo.back());
            todo.pop_back();
            if (!r.insert(f).second) {
                continue;
            }
            if (const auto it = includes_.find(f); it != includes_.end()) {
                for (const std::string& i : it->second) {
                    if (!r.contains(i)) {
                        todo.push_back(i);
                    }
                }
            }
        }
    }
}

void SystemHeaders::load(const std::vector<std::filesystem::path>& dirs) {
    namespace fs = std::filesystem;
    std::set<std::string> done;
    std::vector<std::pair<std::string, bool>> todo;
    const auto find = [&](const std::string& name) -> std::optional<fs::path> {
        for (const fs::path& d : dirs) {
            std::error_code ec;
            const fs::path p = d / utf8_path(name);
            if (fs::is_regular_file(p, ec)) {
                return p;
            }
        }
        return std::nullopt;
    };
    for (const fs::path& d : dirs) {
        std::error_code ec;
        for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            const std::string name = display_path(it->path().filename());
            const std::string ext = display_path(it->path().extension());
            if (it->is_regular_file(fec) && !name.starts_with(".") && (ext.empty() || ext == ".h")) {
                todo.emplace_back(name, true);
            }
        }
    }
    // Top-level by where it is, not by when it is read: one may be reached
    // through another before its own turn.
    std::vector<std::string> tops;
    for (const auto& [name, top] : todo) {
        tops.push_back(name);
    }
    std::reverse(todo.begin(), todo.end());
    while (!todo.empty()) {
        auto [name, top] = std::move(todo.back());
        todo.pop_back();
        if (!done.insert(name).second) {
            continue;
        }
        const auto p = find(name);
        if (!p) {
            continue;
        }
        auto text = read_file(*p, std::size_t{8} << 20);
        if (!text) {
            continue;
        }
        add(name, *text, false);
        for (const std::string& i : includes_[name]) {
            const std::size_t nl = i.find('\n');
            if (nl != std::string::npos) {
                todo.emplace_back(find(i.substr(0, nl)) ? i.substr(0, nl) : i.substr(nl + 1), false);
            } else {
                todo.emplace_back(i, false);
            }
        }
    }
    for (const std::string& t : tops) {
        if (includes_.contains(t)) {
            top_.insert(t);
        }
    }
    finish();
}

std::vector<std::string> SystemHeaders::declaring(std::string_view name) const {
    const auto it = declared_in_.find(std::string(name));
    if (it == declared_in_.end()) {
        return {};
    }
    const auto declares = [&](const std::string& top) {
        const std::set<std::string>& r = reach_.at(top);
        return std::ranges::any_of(it->second, [&](const std::string& f) { return r.contains(f); });
    };
    std::vector<std::string> found;
    for (const std::string& t : top_) {
        if (declares(t)) {
            found.push_back(t);
        }
    }
    std::vector<std::string> minimal;
    for (const std::string& t : found) {
        const std::set<std::string>& r = reach_.at(t);
        if (std::ranges::none_of(found, [&](const std::string& o) { return o != t && r.contains(o); })) {
            minimal.push_back(t);
        }
    }
    // A header named for the name (vector, stdio.h for stdio) is the one.
    for (const std::string& t : found) {
        if (t == name || t == std::string(name) + ".h") {
            return {t};
        }
    }
    // Else the fewest #include steps to a declaration, then the fewest files.
    const auto depth = [&](const std::string& top) {
        std::map<std::string, std::size_t> seen = {{top, 0}};
        std::vector<std::string> level = {top};
        for (std::size_t d = 0; !level.empty(); ++d) {
            std::vector<std::string> next;
            for (const std::string& f : level) {
                if (it->second.contains(f)) {
                    return d;
                }
                if (const auto inc = includes_.find(f); inc != includes_.end()) {
                    for (const std::string& i : inc->second) {
                        if (seen.emplace(i, d + 1).second) {
                            next.push_back(i);
                        }
                    }
                }
            }
            level = std::move(next);
        }
        return SIZE_MAX;
    };
    std::vector<std::pair<std::pair<std::size_t, std::size_t>, std::string>> ranked;
    for (const std::string& t : minimal) {
        ranked.push_back({{depth(t), reach_.at(t).size()}, t});
    }
    std::sort(ranked.begin(), ranked.end());
    minimal.clear();
    for (auto& [k, t] : ranked) {
        minimal.push_back(std::move(t));
    }
    return minimal;
}
// ---------------------------------------------------------------- candidates

std::string_view origin_name(Origin o) {
    switch (o) {
        case Origin::fixit: return "fixit";
        case Origin::note_fixit: return "note-fixit";
        case Origin::suggestion: return "suggestion";
        case Origin::named_header: return "named-header";
        case Origin::project_header: return "project-header";
        case Origin::system_header: return "system-header";
        case Origin::typo: return "typo";
        case Origin::token: return "token";
    }
    return "?";
}

std::vector<RepairCandidate> generate_candidates(const RepairTarget& t,
                                                 const std::map<std::string, std::string>& sources,
                                                 const ProjectIndex& index, std::size_t limit,
                                                 const SystemHeaders* system) {
    std::vector<RepairCandidate> out;
    std::set<std::string> seen;
    const auto add = [&](RepairCandidate c) {
        if (out.size() >= limit || c.edits.empty()) {
            return;
        }
        const auto it = sources.find(c.file);
        if (it == sources.end()) {
            return;
        }
        const std::string& src = it->second;
        const std::string nl = newline_of(src);
        std::vector<Edit> sorted = c.edits;
        std::stable_sort(sorted.begin(), sorted.end(), [](const Edit& a, const Edit& b) { return a.off < b.off; });
        for (std::size_t i = 0; i < sorted.size(); ++i) {
            const Edit& e = sorted[i];
            if (e.off > src.size() || e.len > src.size() - e.off || !newlines_are(e.text, nl)) {
                return;
            }
            for (const std::size_t b : {static_cast<std::size_t>(e.off), static_cast<std::size_t>(e.off) + e.len}) {
                if (b > 0 && b < src.size() && src[b - 1] == '\r' && src[b] == '\n') {
                    return;
                }
            }
            if (i > 0) {
                const Edit& p = sorted[i - 1];
                if (p.off + p.len > e.off || (p.off == e.off && p.len == 0 && e.len == 0)) {
                    return;
                }
            }
        }
        if (apply_edits(src, sorted) == src || changes_trigraphs(src, sorted)) {
            return;
        }
        c.edits = std::move(sorted);
        if (seen.insert(edits_key(c.file, c.edits)).second) {
            out.push_back(std::move(c));
        }
    };
    const auto fixits_candidate = [&](const std::vector<FixIt>& fixits, Origin o, const std::string& what) {
        if (fixits.empty()) {
            return;
        }
        RepairCandidate c;
        c.file = fixits.front().file;
        c.origin = o;
        c.description = what;
        for (const FixIt& f : fixits) {
            const auto it = sources.find(f.file);
            if (f.file != c.file || it == sources.end()) {
                return;
            }
            const auto e = fixit_edit(it->second, f);
            if (!e) {
                return;
            }
            c.edits.push_back(*e);
        }
        add(std::move(c));
    };

    // 1, 2. The compiler's own fix-its.
    fixits_candidate(t.fixits, Origin::fixit, "the compiler's fix-it");
    for (const Diagnostic& n : t.notes) {
        fixits_candidate(n.fixits, Origin::note_fixit, "a note's fix-it: " + n.message);
    }

    const auto it = sources.find(t.file);
    if (it == sources.end()) {
        return out;
    }
    const std::string& src = it->second;
    const std::optional<std::size_t> off = offset_of(src, t.line, t.column);
    std::vector<std::string> parts = quoted_parts(t.message);
    for (const Diagnostic& n : t.notes) {
        for (std::string& q : quoted_parts(n.message)) {
            parts.push_back(std::move(q));
        }
    }
    const auto [nb, ne] = off ? name_at(src, *off) : std::pair<std::size_t, std::size_t>{0, 0};
    const std::string name = src.substr(nb, ne - nb);
    const bool named = !name.empty() && std::ranges::find(parts, name) != parts.end();
    const auto replace_name = [&](const std::string& with, Origin o, const std::string& what) {
        add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(nb), static_cast<std::uint32_t>(ne - nb), with}},
                            o, what});
    };

    // 3. A name the message quotes, for the name it quotes at the error.
    if (named) {
        for (const std::string& q : parts) {
            if (q != name && name_like(q) && !keyword(q)) {
                replace_name(q, Origin::suggestion, "'" + name + "' made '" + q + "', as the compiler names it");
            }
        }
    }

    // 4, 5. An #include: of a header the compiler names, or of one of the
    // tree's that declares the name.
    const auto [ip, needs_nl] = include_point(src);
    const std::string nl = newline_of(src);
    const auto include = [&](const std::string& spelled, Origin o, const std::string& what) {
        if (src.find("#include " + spelled) != std::string::npos) {
            return;
        }
        add(RepairCandidate{t.file,
                            {Edit{static_cast<std::uint32_t>(ip), 0,
                                  (needs_nl ? nl : std::string()) + "#include " + spelled + nl}},
                            o, what});
    };
    for (const std::string& q : parts) {
        if (const auto h = header_like(q)) {
            include(*h, Origin::named_header, "#include " + *h + ", the header the compiler names");
        }
    }
    if (named || (!name.empty() && !keyword(name))) {
        for (const std::string& h : index.declaring(name)) {
            if (h != t.file) {
                include("\"" + relative_path(t.file, h) + "\"", Origin::project_header,
                        "#include \"" + relative_path(t.file, h) + "\", which declares '" + name + "'");
            }
        }
    }

    if (system != nullptr && !name.empty() && !keyword(name)) {
        std::size_t k = 0;
        for (const std::string& h : system->declaring(name)) {
            if (k++ == 3) {
                break;
            }
            include("<" + h + ">", Origin::system_header,
                    "#include <" + h + ">, a header of the toolchain that declares '" + name + "'");
        }
    }

    // 6. A near name: of the tree, for a name at the error; or of a file of
    // the tree, for a header path the error quotes on an #include line.
    if (named && !keyword(name)) {
        const std::size_t cap = name.size() <= 4 ? 1 : 2;
        std::vector<std::pair<std::size_t, std::string>> near;
        for (const std::string& n : index.names_for(t.file)) {
            if (n != name) {
                if (const std::size_t d = edit_distance(name, n, cap); d <= cap) {
                    near.emplace_back(d, n);
                }
            }
        }
        std::sort(near.begin(), near.end());
        for (std::size_t k = 0; k < near.size() && k < 4; ++k) {
            replace_name(near[k].second, Origin::typo,
                         "'" + name + "' made '" + near[k].second + "', a name of the tree " +
                             std::to_string(near[k].first) + " edit" + (near[k].first == 1 ? "" : "s") + " away");
        }
    }
    if (off) {
        std::size_t ls = *off;
        while (ls > 0 && src[ls - 1] != '\n') {
            --ls;
        }
        std::size_t le = src.find('\n', ls);
        if (le == std::string::npos) {
            le = src.size();
        }
        const std::string_view line = std::string_view(src).substr(ls, le - ls);
        const std::size_t hash = line.find_first_not_of(" \t");
        if (hash != std::string_view::npos && line[hash] == '#' && line.find("include") != std::string_view::npos) {
            for (const std::string& q : parts) {
                const std::size_t at = line.find(q);
                if (q.empty() || at == std::string_view::npos || header_like(q)) {
                    continue;
                }
                std::vector<std::pair<std::size_t, std::string>> near;
                for (const std::string& f : index.files()) {
                    if (!is_header(f) || f == t.file) {
                        continue;
                    }
                    const std::string r = relative_path(t.file, f);
                    if (const std::size_t d = edit_distance(q, r, 2); d <= 2 && r != q) {
                        near.emplace_back(d, r);
                    }
                }
                std::sort(near.begin(), near.end());
                for (std::size_t k = 0; k < near.size() && k < 3; ++k) {
                    add(RepairCandidate{t.file,
                                        {Edit{static_cast<std::uint32_t>(ls + at), static_cast<std::uint32_t>(q.size()),
                                              near[k].second}},
                                        Origin::typo, "\"" + q + "\" made \"" + near[k].second + "\", a file of the tree"});
                }
            }
        }
    }

    // 7. One token. The punctuators near the error: at it, and just before it
    //    or before the name at it. Any punctuator the diagnostics quote is put
    //    in place of each, or inserted; then the common ones are inserted, the
    //    one at the error deleted, and member access turned between . and ->.
    if (off) {
        const auto punct_at = [&](std::size_t p) -> std::size_t {
            static constexpr std::array<std::string_view, 27> multi = {
                "->*", "...", "<<=", ">>=", "<=>", "->", "::", "<<", ">>", "<=", ">=", "==", "!=", "&&",
                "||",  "++",  "--",  "+=",  "-=",  "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##"};
            for (const std::string_view m : multi) {
                if (std::string_view(src).substr(p, m.size()) == m) {
                    return m.size();
                }
            }
            return p < src.size() && std::string_view("+-*/%&|^!~=<>?:.,;()[]{}#").find(src[p]) != std::string_view::npos
                       ? 1
                       : 0;
        };
        const auto punct_before = [&](std::size_t p) -> std::optional<std::pair<std::size_t, std::size_t>> {
            while (p > 0 && space(src[p - 1])) {
                --p;
            }
            for (std::size_t len = 3; len >= 1; --len) {
                if (p >= len && punct_at(p - len) == len) {
                    return std::pair{p - len, len};
                }
            }
            return std::nullopt;
        };
        std::vector<std::pair<std::size_t, std::size_t>> near;  // offset, length
        if (const std::size_t n = punct_at(*off)) {
            near.emplace_back(*off, n);
        }
        for (const std::size_t from : {*off, nb}) {
            if (const auto p = punct_before(from); p && std::ranges::find(near, *p) == near.end()) {
                near.push_back(*p);
            }
        }
        std::size_t prev = *off;
        while (prev > 0 && space(src[prev - 1])) {
            --prev;
        }
        std::vector<std::size_t> places = {prev};
        if (*off != prev) {
            places.push_back(*off);
        }
        for (const std::string& q : parts) {
            const bool punct = !q.empty() && q.size() <= 3 &&
                               std::ranges::all_of(q, [](char ch) {
                                   return std::string_view("+-*/%&|^!~=<>?:.,;()[]{}#").find(ch) != std::string_view::npos;
                               });
            if (!punct) {
                continue;
            }
            for (const auto& [p, n] : near) {
                if (src.compare(p, n, q) != 0) {
                    add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(n), q}},
                                        Origin::token, "'" + src.substr(p, n) + "' made '" + q + "', as quoted"});
                }
            }
            for (const std::size_t p : places) {
                add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(p), 0, q}}, Origin::token,
                                    "'" + q + "' inserted, as quoted"});
            }
        }
        for (const std::size_t p : places) {
            for (const std::string_view tok : {";", ")", "]", "}", ",", ">", "("}) {
                add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(p), 0, std::string(tok)}}, Origin::token,
                                    "'" + std::string(tok) + "' inserted"});
            }
        }
        if (!near.empty() && near.front().first == *off) {
            add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(*off), static_cast<std::uint32_t>(near.front().second), ""}},
                                Origin::token, "'" + src.substr(*off, near.front().second) + "' deleted"});
        }
        for (const auto& [p, n] : near) {
            const std::string_view tok = std::string_view(src).substr(p, n);
            if (tok == "->" || tok == ".") {
                const std::string other = tok == "->" ? "." : "->";
                add(RepairCandidate{t.file, {Edit{static_cast<std::uint32_t>(p), static_cast<std::uint32_t>(n), other}},
                                    Origin::token, "'" + std::string(tok) + "' made '" + other + "'"});
            }
        }
    }
    return out;
}

CandidateChoice choose_candidate(const std::vector<VerifiedCandidate>& v) {
    CandidateChoice c;
    for (std::size_t i = 0; i < v.size(); ++i) {
        c.order.push_back(i);
    }
    const auto bytes = [&](std::size_t i) {
        std::size_t n = 0;
        for (const Edit& e : v[i].candidate.edits) {
            n += e.len + e.text.size();
        }
        return n;
    };
    // A compiler stops early at some wrong tokens: "(" for a missing ";" can
    // leave fewer errors only because the rest were never looked for. Where
    // the compiler has a fix of its own that shows no new error, a token
    // Hydrogen guessed that does show one comes after everything else.
    const bool clean_fix = std::ranges::any_of(v, [](const VerifiedCandidate& x) {
        return x.candidate.origin <= Origin::suggestion && x.unmasked == 0 && x.warnings_added == 0;
    });
    const auto derails = [&](std::size_t i) {
        return clean_fix && v[i].candidate.origin == Origin::token && v[i].unmasked > 0;
    };
    std::stable_sort(c.order.begin(), c.order.end(), [&](std::size_t a, std::size_t b) {
        const auto ka = std::make_tuple(derails(a), v[a].errors_after, v[a].warnings_added, static_cast<int>(v[a].candidate.origin),
                                        bytes(a));
        const auto kb = std::make_tuple(derails(b), v[b].errors_after, v[b].warnings_added, static_cast<int>(v[b].candidate.origin),
                                        bytes(b));
        return ka < kb;
    });
    if (v.empty()) {
        c.why = "no candidate compiled";
        return c;
    }
    const VerifiedCandidate& best = v[c.order.front()];
    std::vector<std::size_t> different;
    for (std::size_t k = 1; k < c.order.size(); ++k) {
        const VerifiedCandidate& o = v[c.order[k]];
        if (derails(c.order[k]) || o.errors_after != best.errors_after || o.warnings_added != best.warnings_added) {
            break;
        }
        if (best.candidate.file != o.candidate.file || !same_tokens(best.bytes_after, o.bytes_after)) {
            different.push_back(c.order[k]);
        }
    }
    if (different.empty()) {
        const bool tied = c.order.size() > 1 && !derails(c.order[1]) && v[c.order[1]].errors_after == best.errors_after &&
                          v[c.order[1]].warnings_added == best.warnings_added;
        c.why = c.order.size() == 1 ? "the only candidate that holds"
                : tied               ? "the candidates as good as it give the same tokens"
                : derails(c.order.back())
                    ? "every other candidate leaves more errors, adds warnings, or is a guess that shows new errors"
                    : "every other candidate leaves more errors or adds warnings";
        return c;
    }
    const bool compilers = best.candidate.origin <= Origin::suggestion;
    const bool lesser = std::ranges::all_of(different, [&](std::size_t i) { return v[i].candidate.origin > best.candidate.origin; });
    if (compilers && lesser) {
        c.why = "the compiler's own " + std::string(origin_name(best.candidate.origin)) +
                " outranks the other candidates, which are Hydrogen's";
        return c;
    }
    c.ambiguous = true;
    c.why = std::to_string(different.size() + 1) + " different candidates hold equally well";
    return c;
}

// ---------------------------------------------------------------- the loop

namespace {

bool is_error(const Diagnostic& d) { return d.severity == "error" || d.severity == "fatal error"; }

// The errors of results, one per place and message; and the warnings, by
// file and message.
std::vector<PlacedError> errors_of(const Build& build, const std::vector<UnitResult>& results) {
    std::vector<PlacedError> out;
    std::set<std::string> places;
    for (const UnitResult& r : results) {
        bool placed = false;
        for (const Diagnostic& d : r.diagnostics) {
            if (!is_error(d)) {
                continue;
            }
            const std::string rel = build.rel_of(d.file);
            PlacedError e{rel.empty() ? slashes(d.file) : rel, d.line, d.column, d.message};
            placed = true;
            if (places.insert(e.file + "\n" + std::to_string(e.line) + ":" + std::to_string(e.column) + "\n" + e.message)
                    .second) {
                out.push_back(std::move(e));
            }
        }
        if (r.ran && !r.compiled && !placed) {
            out.push_back(PlacedError{"(unit)", 0, 0, r.file + " failed with no error in a file"});
        }
    }
    return out;
}

std::map<std::string, std::size_t> warnings_of(const Build& build, const std::vector<UnitResult>& results) {
    std::map<std::string, std::size_t> out;
    std::set<std::string> places;
    for (const UnitResult& r : results) {
        for (const Diagnostic& d : r.diagnostics) {
            if (d.severity != "warning") {
                continue;
            }
            const std::string rel = build.rel_of(d.file);
            const std::string where = rel.empty() ? slashes(d.file) : rel;
            if (places.insert(where + "\n" + std::to_string(d.line) + ":" + std::to_string(d.column) + "\n" + d.message)
                    .second) {
                ++out[where + "\n" + d.message];
            }
        }
    }
    return out;
}

}  // namespace

Judgement judge_candidate(const RepairTarget& t, const RepairCandidate& c, std::string_view before,
                          const std::vector<PlacedError>& was, const std::vector<PlacedError>& now) {
    Judgement j;
    const std::string after = apply_edits(before, c.edits);
    // A place of c's file before, as it is after.
    const auto carry = [&](std::uint32_t line, std::uint32_t column) -> std::pair<std::uint32_t, std::uint32_t> {
        const auto off = offset_of(before, line, column);
        if (!off) {
            return {line, column};
        }
        std::size_t n = *off;
        for (const Edit& e : c.edits) {
            if (e.off + e.len <= *off) {
                n = n + e.text.size() - e.len;  // before it: moved
            } else if (e.off < *off) {
                n -= *off - e.off;  // inside an edit: its start
            }
        }
        n = std::min(n, after.size());
        std::uint32_t l = 1, col = 1;
        for (std::size_t i = 0; i < n; ++i) {
            if (after[i] == '\n') {
                ++l;
                col = 1;
            } else {
                ++col;
            }
        }
        return {l, col};
    };
    const auto key = [](const std::string& f, std::uint32_t l, std::uint32_t col, const std::string& m) {
        return f + "\n" + std::to_string(l) + ":" + std::to_string(col) + "\n" + m;
    };
    std::map<std::string, std::size_t> before_errors;
    for (const PlacedError& e : was) {
        const auto [l, col] = e.file == c.file ? carry(e.line, e.column) : std::pair{e.line, e.column};
        ++before_errors[key(e.file, l, col, e.message)];
    }
    const auto [tl, tc] = t.file == c.file ? carry(t.line, t.column) : std::pair{t.line, t.column};
    for (const PlacedError& e : now) {
        if (e.file == t.file && e.line == tl && e.message == t.message) {
            j.why = "its error is still there";
            return j;
        }
    }
    const bool in_header = file_kind(c.file) == FileKind::header;
    for (const PlacedError& e : now) {
        auto it = before_errors.find(key(e.file, e.line, e.column, e.message));
        if (it != before_errors.end() && it->second > 0) {
            --it->second;
            continue;
        }
        const bool after_target = e.file == t.file && (e.line > tl || (e.line == tl && e.column > tc));
        const bool through_include = in_header && e.file != c.file && e.file != "(unit)";
        if (!after_target && !through_include) {
            j.why = "a new error at " + e.file + ":" + std::to_string(e.line) + ": " + e.message;
            return j;
        }
        ++j.unmasked;
    }
    j.holds = true;
    return j;
}

std::vector<RepairTarget> repair_targets(const Build& build, const std::vector<UnitResult>& results,
                                         const std::map<std::string, std::string>& sources) {
    std::vector<RepairTarget> out;
    std::set<std::string> seen;
    for (const UnitResult& r : results) {
        for (std::size_t i = 0; i < r.diagnostics.size(); ++i) {
            const Diagnostic& d = r.diagnostics[i];
            if (!is_error(d)) {
                continue;
            }
            RepairTarget t;
            t.file = build.rel_of(d.file);
            if (t.file.empty() || !sources.contains(t.file)) {
                continue;
            }
            const std::string key = t.file + "\n" + std::to_string(d.line) + ":" + std::to_string(d.column) + "\n" +
                                    d.message;
            if (!seen.insert(key).second) {
                continue;
            }
            t.line = d.line;
            t.column = d.column;
            t.severity = d.severity;
            t.message = d.message;
            const auto map_fixits = [&](std::vector<FixIt> fx) {
                for (FixIt& f : fx) {
                    const std::string rel = build.rel_of(f.file);
                    f.file = rel.empty() ? slashes(f.file) : rel;
                }
                return fx;
            };
            t.fixits = map_fixits(d.fixits);
            for (std::size_t k = i + 1; k < r.diagnostics.size(); ++k) {
                if (r.diagnostics[k].parent == i) {
                    Diagnostic n = r.diagnostics[k];
                    const std::string rel = build.rel_of(n.file);
                    n.file = rel.empty() ? slashes(n.file) : rel;
                    n.fixits = map_fixits(n.fixits);
                    t.notes.push_back(std::move(n));
                }
            }
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::expected<RepairOutcome, Error> run_repair(Build& build, std::map<std::string, std::string> sources,
                                               const RepairOptions& options, const RepairAsk& ask) {
    RepairOutcome out;
    auto first = build.compile();
    if (!first) {
        return std::unexpected(first.error());
    }
    out.baseline = *first;
    std::vector<UnitResult> units = *first;
    ProjectIndex index;
    for (const auto& [rel, src] : sources) {
        index.add(rel, src);
    }
    out.errors_before = errors_of(build, units).size();

    // Whether the tree with units holds every object the run began with.
    const auto keeps_objects = [&](const std::vector<UnitResult>& rs) -> std::optional<std::string> {
        for (std::size_t i = 0; i < out.baseline.size(); ++i) {
            if (out.baseline[i].compiled && (!rs[i].compiled || rs[i].object_sha256 != out.baseline[i].object_sha256)) {
                return out.baseline[i].file;
            }
        }
        return std::nullopt;
    };

    // The repairs taken, last on top, for undo.
    struct Taken {
        std::size_t record;
        std::string file;
        std::string bytes_before;
    };
    std::vector<Taken> stack;
    bool accept_all = false;
    SystemHeaders system;  // read when the first error is taken up
    bool system_loaded = false;
    std::set<std::string> attempted;
    std::size_t rounds = 0;  // errors taken up; a question asked again is not one
    while (rounds < options.max_rounds) {
        const std::vector<RepairTarget> targets = repair_targets(build, units, sources);
        const RepairTarget* pick = nullptr;
        std::string pick_key;
        for (const RepairTarget& t : targets) {
            const std::string key = t.file + "\n" + std::to_string(t.line) + ":" + std::to_string(t.column) + "\n" +
                                    t.message;
            if (!attempted.contains(key)) {
                pick = &t;
                pick_key = key;
                break;
            }
        }
        if (pick == nullptr) {
            break;
        }
        attempted.insert(pick_key);
        ++rounds;
        RepairRecord rec;
        rec.target = *pick;
        rec.cls = diagnostic_class(pick->message);
        rec.source_before = sources[pick->file];
        if (!system_loaded) {
            system_loaded = true;
            if (auto dirs = build.system_include_dirs(); dirs && !dirs->empty()) {
                system.load(*dirs);
                std::print("hydrogen: indexed {} toolchain headers from {} include director{}\n", system.files(),
                           dirs->size(), dirs->size() == 1 ? "y" : "ies");
            }
        }
        const std::vector<RepairCandidate> cands =
            generate_candidates(*pick, sources, index, options.candidates, &system);
        rec.generated = cands.size();
        const std::vector<PlacedError> was_errors = errors_of(build, units);
        const std::map<std::string, std::size_t> was_warnings = warnings_of(build, units);
        rec.errors_before = was_errors.size();
        std::vector<std::vector<UnitResult>> results_of;
        for (const RepairCandidate& c : cands) {
            const std::string was = sources[c.file];
            const std::string bytes = apply_edits(was, c.edits);
            if (auto p = build.put(c.file, bytes); !p) {
                return std::unexpected(p.error());
            }
            const std::vector<bool> redo = build.affected(units, {c.file});
            auto after = build.compile(redo);
            if (auto p = build.put(c.file, was); !p) {
                return std::unexpected(p.error());
            }
            if (!after) {
                return std::unexpected(after.error());
            }
            std::vector<UnitResult> merged = units;
            for (std::size_t i = 0; i < merged.size(); ++i) {
                if (redo[i]) {
                    merged[i] = std::move((*after)[i]);
                }
            }
            if (keeps_objects(merged)) {
                ++rec.rejected["it changes the object of a unit that compiled"];
                continue;
            }
            const std::vector<PlacedError> now_errors = errors_of(build, merged);
            const Judgement j = judge_candidate(*pick, c, was, was_errors, now_errors);
            if (!j.holds) {
                ++rec.rejected[j.why.starts_with("a new error") ? std::string("it makes a new error before its target")
                                                                : j.why];
                continue;
            }
            std::size_t warned = 0;
            for (const auto& [k, n] : warnings_of(build, merged)) {
                const auto w = was_warnings.find(k);
                const std::size_t before_n = w == was_warnings.end() ? 0 : w->second;
                warned += n > before_n ? n - before_n : 0;
            }
            VerifiedCandidate v;
            v.candidate = c;
            v.errors_after = now_errors.size();
            v.warnings_added = warned;
            v.bytes_before = was;
            v.bytes_after = bytes;
            v.unmasked = j.unmasked;
            rec.verified.push_back(std::move(v));
            results_of.push_back(std::move(merged));
        }
        rec.choice = choose_candidate(rec.verified);
        const std::size_t number = out.records.size() + 1;
        std::fputs(render_record(rec, number, options.mode != RepairMode::ask).c_str(), stdout);
        std::fflush(stdout);

        // Taken without asking: a token edit only with fewer errors (one can
        // move an error on rather than mend it); any other with its error gone
        // and none new before it, as a fix that lets the compiler read on may
        // reveal more.
        const auto progress = [&](std::size_t order_index) {
            const VerifiedCandidate& v = rec.verified[rec.choice.order[order_index]];
            return v.errors_after < was_errors.size() || v.candidate.origin != Origin::token;
        };
        const auto where = [&]() {
            return pick->file + ":" + std::to_string(pick->line) + ":" + std::to_string(pick->column);
        };
        std::optional<std::size_t> take;  // index into order
        bool finish = false;
        if (rec.verified.empty()) {
            rec.decision = "no-fix";
        } else if (options.mode == RepairMode::report) {
            rec.decision = "not-asked";
        } else if (options.mode == RepairMode::fix || options.mode == RepairMode::fix_best ||
                   (accept_all && !rec.choice.ambiguous && progress(0))) {
            if (rec.choice.ambiguous && options.mode != RepairMode::fix_best) {
                rec.decision = "ambiguous";
            } else if (!progress(0)) {
                rec.decision = "no-progress";
            } else {
                take = 0;
                rec.decision = rec.choice.ambiguous ? "best" : "auto";
            }
        } else {
            const RepairReply reply = ask(rec, out.records, !stack.empty());
            switch (reply.kind) {
                case RepairReply::Kind::take:
                    take = reply.index;
                    rec.decision = "accepted";
                    break;
                case RepairReply::Kind::leave:
                    rec.decision = "denied";
                    break;
                case RepairReply::Kind::accept_all:
                    accept_all = true;
                    if (!rec.choice.ambiguous && progress(0)) {
                        take = 0;
                        rec.decision = "auto";
                    } else {
                        // Not one accept all takes: asked again, with the rest.
                        attempted.erase(pick_key);
                        --rounds;
                        continue;
                    }
                    break;
                case RepairReply::Kind::finish:
                    rec.decision = "not-asked";
                    finish = true;
                    break;
                case RepairReply::Kind::quit:
                    out.quit = true;
                    out.records.push_back(std::move(rec));
                    out.sources = std::move(sources);
                    return out;
                case RepairReply::Kind::undo: {
                    if (stack.empty()) {
                        attempted.erase(pick_key);
                        --rounds;
                        continue;
                    }
                    Taken t = std::move(stack.back());
                    stack.pop_back();
                    sources[t.file] = t.bytes_before;
                    if (auto p = build.put(t.file, t.bytes_before); !p) {
                        return std::unexpected(p.error());
                    }
                    const std::vector<bool> redo = build.affected(units, {t.file});
                    auto again = build.compile(redo);
                    if (!again) {
                        return std::unexpected(again.error());
                    }
                    for (std::size_t i = 0; i < units.size(); ++i) {
                        if (redo[i]) {
                            units[i] = std::move((*again)[i]);
                        }
                    }
                    index.add(t.file, t.bytes_before);
                    RepairRecord& back = out.records[t.record];
                    --out.classes[back.cls].first;
                    back.taken.reset();
                    back.decision = "undone";
                    std::erase_if(attempted, [&](const std::string& k) {
                        return k.starts_with(t.file + "\n") || k.starts_with(pick->file + "\n");
                    });
                    --rounds;
                    attempted.erase(pick_key);
                    std::print("{}:{}:{}: note: undone: repair {}; the copy of {} compiled again, {} error{} in the tree\n",
                               back.target.file, back.target.line, back.target.column, t.record + 1, t.file,
                               errors_of(build, units).size(), errors_of(build, units).size() == 1 ? "" : "s");
                    continue;
                }
            }
        }
        if (take && *take < rec.choice.order.size()) {
            const std::size_t vi = rec.choice.order[*take];
            const VerifiedCandidate& v = rec.verified[vi];
            stack.push_back(Taken{out.records.size(), v.candidate.file, v.bytes_before});
            rec.taken = vi;
            sources[v.candidate.file] = v.bytes_after;
            if (auto p = build.put(v.candidate.file, v.bytes_after); !p) {
                return std::unexpected(p.error());
            }
            units = std::move(results_of[vi]);
            index.add(v.candidate.file, v.bytes_after);
            std::erase_if(attempted, [&](const std::string& k) { return k.starts_with(v.candidate.file + "\n"); });
            ++out.classes[rec.cls].first;
            std::print("{}: note: FIX-IT taken: [{}] ({}), in the copy; written when the run ends\n", where(), *take + 1,
                       rec.decision);
        } else {
            std::print("{}: note: left: {}\n", where(), rec.decision);
        }
        out.records.push_back(std::move(rec));
        if (finish) {
            break;
        }
    }

    // Once more, every unit: the tree as it will be written.
    auto last = build.compile();
    if (!last) {
        return std::unexpected(last.error());
    }
    if (const auto changed = keeps_objects(*last)) {
        return std::unexpected(refusal("the repaired tree did not verify: the unit for " + *changed +
                                       " compiled before the run and does not compile to the same object after; no "
                                       "file was changed"));
    }
    out.final = *last;
    const std::vector<PlacedError> left = errors_of(build, out.final);
    out.errors_after = left.size();
    for (const PlacedError& e : left) {
        out.files_with_errors.insert(e.file);
    }
    for (const RepairTarget& t : repair_targets(build, out.final, sources)) {
        ++out.classes[diagnostic_class(t.message)].second;
    }
    out.sources = std::move(sources);
    return out;
}

}  // namespace hydrogen
