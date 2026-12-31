#include "hydrogen/build.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <system_error>
#include <thread>

#include "hydrogen/json.hpp"
#include "hydrogen/platform.hpp"
#include "hydrogen/process.hpp"
#include "hydrogen/sha256.hpp"
#include "hydrogen/yaml.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace hydrogen {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t compdb_limit = std::size_t{256} << 20;
constexpr std::size_t object_limit = std::size_t{1} << 30;
constexpr std::uintmax_t shadow_limit = std::uintmax_t{2} << 30;

std::string slashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

#ifdef _WIN32
constexpr bool fold_case = true;
#else
constexpr bool fold_case = false;
#endif

std::string fold(std::string s) {
    if (fold_case) {
        std::transform(s.begin(), s.end(), s.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
    }
    return s;
}

fs::path absolute_normal(const fs::path& p, const fs::path& base) {
    fs::path a = p.is_absolute() ? p : base / p;
    return a.lexically_normal();
}

// The relative part of p under dir, forward slashes, or nothing.
std::optional<std::string> relative_under(const fs::path& p, const fs::path& dir) {
    std::string a = fold(slashes(display_path(p.lexically_normal())));
    std::string d = fold(slashes(display_path(dir.lexically_normal())));
    while (d.size() > 1 && d.back() == '/') {
        d.pop_back();
    }
    if (a == d) {
        return std::string();
    }
    if (a.size() > d.size() && a.compare(0, d.size(), d) == 0 && a[d.size()] == '/') {
        // From the original, not the folded copy: keep the file's own case.
        const std::string orig = slashes(display_path(p.lexically_normal()));
        return orig.substr(d.size() + 1);
    }
    return std::nullopt;
}

std::string unescape_fixit(std::string_view s, std::size_t& i, bool& ok) {
    // s[i] is the opening quote.
    std::string out;
    ok = false;
    if (i >= s.size() || s[i] != '"') {
        return out;
    }
    ++i;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '"') {
            ++i;
            ok = true;
            return out;
        }
        if (c == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n >= '0' && n <= '7') {
                int v = 0;
                std::size_t k = i + 1;
                for (int d = 0; d < 3 && k < s.size() && s[k] >= '0' && s[k] <= '7'; ++d, ++k) {
                    v = v * 8 + (s[k] - '0');
                }
                out += static_cast<char>(v);
                i = k;
                continue;
            }
            switch (n) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                default: out += n; break;
            }
            i += 2;
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

bool parse_number(std::string_view s, std::size_t& i, std::uint32_t& v) {
    const std::size_t start = i;
    std::uint64_t n = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && n < 0xFFFFFFFFull) {
        n = n * 10 + static_cast<std::uint64_t>(s[i] - '0');
        ++i;
    }
    v = static_cast<std::uint32_t>(std::min<std::uint64_t>(n, 0xFFFFFFFFull));
    return i > start;
}

std::optional<FixIt> parse_fixit(std::string_view line) {
    if (!line.starts_with("fix-it:")) {
        return std::nullopt;
    }
    std::size_t i = 7;
    bool ok = false;
    FixIt f;
    f.file = unescape_fixit(line, i, ok);
    if (!ok || line.substr(i, 2) != ":{") {
        return std::nullopt;
    }
    i += 2;
    if (!parse_number(line, i, f.l1) || i >= line.size() || line[i++] != ':' || !parse_number(line, i, f.c1) ||
        i >= line.size() || line[i++] != '-' || !parse_number(line, i, f.l2) || i >= line.size() ||
        line[i++] != ':' || !parse_number(line, i, f.c2) || line.substr(i, 2) != "}:") {
        return std::nullopt;
    }
    i += 2;
    f.text = unescape_fixit(line, i, ok);
    if (!ok || i != line.size()) {
        return std::nullopt;
    }
    return f;
}

// GCC writes quotes as U+2018 and U+2019 in a UTF-8 locale; LC_ALL=C is set
// for it, and these are made ASCII besides, so a message is one text.
std::string ascii_quotes(std::string s) {
    for (const std::string_view q : {"\xE2\x80\x98", "\xE2\x80\x99"}) {
        for (std::size_t p = s.find(q); p != std::string::npos; p = s.find(q, p)) {
            s.replace(p, q.size(), "'");
        }
    }
    return s;
}

std::optional<Diagnostic> parse_diagnostic_line(std::string_view line) {
    static constexpr std::string_view sevs[] = {"fatal error", "error", "warning", "note"};
    std::size_t best = std::string_view::npos;
    std::string_view sev;
    for (const std::string_view s : sevs) {
        const std::string needle = ": " + std::string(s) + ": ";
        const std::size_t p = line.find(needle);
        if (p != std::string_view::npos && (best == std::string_view::npos || p < best)) {
            best = p;
            sev = s;
        }
    }
    if (best == std::string_view::npos) {
        return std::nullopt;
    }
    Diagnostic d;
    d.severity = std::string(sev);
    std::string_view loc = line.substr(0, best);
    std::string_view msg = line.substr(best + sev.size() + 4);
    // file:line:col, file:line, or file (a driver's own message).
    const auto trailing_number = [](std::string_view& s, std::uint32_t& v) {
        const std::size_t c = s.rfind(':');
        if (c == std::string_view::npos || c + 1 >= s.size()) {
            return false;
        }
        std::size_t i = c + 1;
        if (!parse_number(s, i, v) || i != s.size()) {
            return false;
        }
        s = s.substr(0, c);
        return true;
    };
    std::uint32_t a = 0, b = 0;
    if (trailing_number(loc, a)) {
        if (trailing_number(loc, b)) {
            d.line = b;
            d.column = a;
        } else {
            d.line = a;
        }
        d.file = std::string(loc);
    } else {
        d.file.clear();  // a program's name, not a source file
    }
    std::string m(msg);
    if (!m.empty() && m.back() == ']') {
        const std::size_t open = m.rfind(" [");
        if (open != std::string::npos && open + 2 < m.size() && m[open + 2] == '-') {
            d.option = m.substr(open + 2, m.size() - open - 3);
            m.resize(open);
        }
    }
    d.message = ascii_quotes(std::move(m));
    return d;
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

// Whether the first thing after off, past white space and comments, is `}`.
bool brace_next(std::string_view src, std::size_t off) {
    std::size_t i = off;
    while (i < src.size()) {
        const char c = src[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            ++i;
        } else if (src.substr(i, 2) == "//") {
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
        } else if (src.substr(i, 2) == "/*") {
            const std::size_t e = src.find("*/", i + 2);
            if (e == std::string_view::npos) {
                return false;
            }
            i = e + 2;
        } else {
            return c == '}';
        }
    }
    return false;
}

// One compiler names a file the same way in one run: compared as text, its
// separators and (on Windows) its case aside.
bool same_file(std::string_view a, std::string_view b) {
    return fold(slashes(std::string(a))) == fold(slashes(std::string(b)));
}

unsigned process_number() {
#ifdef _WIN32
    return static_cast<unsigned>(GetCurrentProcessId());
#else
    return static_cast<unsigned>(getpid());
#endif
}

std::string kind_name(CompilerKind k) { return k == CompilerKind::clang ? "Clang" : "GCC"; }

}  // namespace

bool path_inside(const fs::path& p, const fs::path& dir) {
    std::error_code ec;
    const fs::path base = fs::current_path(ec);
    return relative_under(absolute_normal(p, base), absolute_normal(dir, base)).has_value();
}

// Inside dir, and not dir itself: a build directory that is the checked
// directory holds the project's own files, so nothing in it is left out.
static bool strictly_under(const fs::path& p, const fs::path& dir) {
    const auto rel = relative_under(p, dir);
    return rel && !rel->empty();
}

// ---------------------------------------------------------------- the database

std::vector<std::string> split_windows_command(std::string_view s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (true) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) {
            ++i;
        }
        if (i >= s.size()) {
            break;
        }
        std::string arg;
        bool quoted = false;
        while (i < s.size()) {
            const char c = s[i];
            if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
                break;
            }
            if (c == '\\') {
                std::size_t n = 0;
                while (i < s.size() && s[i] == '\\') {
                    ++n;
                    ++i;
                }
                if (i < s.size() && s[i] == '"') {
                    arg.append(n / 2, '\\');
                    if (n % 2 == 1) {
                        arg += '"';
                        ++i;
                    }
                } else {
                    arg.append(n, '\\');
                }
                continue;
            }
            if (c == '"') {
                if (quoted && i + 1 < s.size() && s[i + 1] == '"') {
                    arg += '"';
                    i += 2;
                    continue;
                }
                quoted = !quoted;
                ++i;
                continue;
            }
            arg += c;
            ++i;
        }
        out.push_back(std::move(arg));
    }
    return out;
}

std::expected<std::vector<std::string>, std::string> split_posix_command(std::string_view s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (true) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) {
            ++i;
        }
        if (i >= s.size()) {
            break;
        }
        std::string arg;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\n') {
            const char c = s[i];
            if (c == '\'') {
                const std::size_t e = s.find('\'', i + 1);
                if (e == std::string_view::npos) {
                    return std::unexpected(std::string("a single quote that never closes"));
                }
                arg.append(s.substr(i + 1, e - i - 1));
                i = e + 1;
            } else if (c == '"') {
                ++i;
                while (true) {
                    if (i >= s.size()) {
                        return std::unexpected(std::string("a double quote that never closes"));
                    }
                    const char d = s[i];
                    if (d == '"') {
                        ++i;
                        break;
                    }
                    if (d == '$' || d == '`') {
                        return std::unexpected("a shell expansion (" + std::string(1, d) +
                                               "), whose meaning is the shell's");
                    }
                    if (d == '\\' && i + 1 < s.size() && std::string_view("$`\"\\\n").find(s[i + 1]) != std::string_view::npos) {
                        if (s[i + 1] != '\n') {
                            arg += s[i + 1];
                        }
                        i += 2;
                        continue;
                    }
                    arg += d;
                    ++i;
                }
            } else if (c == '\\') {
                if (i + 1 >= s.size()) {
                    return std::unexpected(std::string("a backslash at the end of the command"));
                }
                if (s[i + 1] != '\n') {
                    arg += s[i + 1];
                }
                i += 2;
            } else if (std::string_view("$`*?[;|&<>()~#").find(c) != std::string_view::npos &&
                       !(c == '#' && !arg.empty()) && !(c == '~' && !arg.empty())) {
                return std::unexpected("shell syntax (" + std::string(1, c) + "), whose meaning is the shell's");
            } else {
                arg += c;
                ++i;
            }
        }
        out.push_back(std::move(arg));
    }
    return out;
}

std::expected<std::vector<CompileCommand>, std::string> parse_compile_commands(std::string_view text) {
    auto j = parse_json(text);
    if (!j) {
        return std::unexpected("not JSON: " + j.error());
    }
    if (j->kind != Json::Kind::array) {
        return std::unexpected(std::string("not an array of entries"));
    }
    std::vector<CompileCommand> out;
    for (std::size_t n = 0; n < j->items.size(); ++n) {
        const Json& e = j->items[n];
        const std::string where = "entry " + std::to_string(n + 1);
        const std::string* dir = e.get_string("directory");
        const std::string* file = e.get_string("file");
        if (dir == nullptr || file == nullptr) {
            return std::unexpected(where + " has no directory or file");
        }
        if (first_invalid_utf8(*dir) || first_invalid_utf8(*file)) {
            return std::unexpected(where + ": a path that is not UTF-8");
        }
        CompileCommand c;
        c.directory = utf8_path(*dir);
        if (!c.directory.is_absolute()) {
            return std::unexpected(where + ": its directory is not an absolute path");
        }
        c.directory = c.directory.lexically_normal();
        c.file = absolute_normal(utf8_path(*file), c.directory);
        if (const Json* args = e.get("arguments"); args != nullptr) {
            if (args->kind != Json::Kind::array || args->items.empty()) {
                return std::unexpected(where + ": arguments is not a list of strings");
            }
            for (const Json& a : args->items) {
                if (a.kind != Json::Kind::string) {
                    return std::unexpected(where + ": arguments is not a list of strings");
                }
                if (first_invalid_utf8(a.text)) {
                    return std::unexpected(where + ": an argument that is not UTF-8");
                }
                c.args.push_back(a.text);
            }
        } else if (const std::string* cmd = e.get_string("command"); cmd != nullptr) {
            if (first_invalid_utf8(*cmd)) {
                return std::unexpected(where + ": a command that is not UTF-8");
            }
#ifdef _WIN32
            c.args = split_windows_command(*cmd);
#else
            auto split = split_posix_command(*cmd);
            if (!split) {
                return std::unexpected(where + ": " + split.error());
            }
            c.args = std::move(*split);
#endif
            if (c.args.empty()) {
                return std::unexpected(where + ": an empty command");
            }
        } else {
            return std::unexpected(where + " has neither arguments nor command");
        }
        out.push_back(std::move(c));
    }
    return out;
}

// ---------------------------------------------------------------- the compiler

std::optional<CompilerKind> compiler_kind(std::string_view v) {
    if (v.find("clang version") != std::string_view::npos) {
        return CompilerKind::clang;
    }
    if (v.find("Free Software Foundation") != std::string_view::npos || v.find("(GCC)") != std::string_view::npos) {
        return CompilerKind::gcc;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------- diagnostics

std::vector<Diagnostic> parse_diagnostics(std::string_view text) {
    std::vector<Diagnostic> out;
    std::size_t last_top = SIZE_MAX;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view line = text.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.empty() || line[0] == ' ' || line[0] == '\t') {
            continue;  // a snippet, a caret, or a continued "from" line
        }
        if (auto f = parse_fixit(line)) {
            if (!out.empty()) {
                out.back().fixits.push_back(std::move(*f));
            }
            continue;
        }
        if (line.starts_with("In file included from ")) {
            continue;
        }
        auto d = parse_diagnostic_line(line);
        if (!d) {
            continue;
        }
        if (d->severity == "note") {
            d->parent = last_top;
        } else {
            last_top = out.size();
        }
        out.push_back(std::move(*d));
    }
    return out;
}

std::optional<Edit> fixit_edit(std::string_view src, const FixIt& f) {
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r' && (i + 1 >= src.size() || src[i + 1] != '\n')) {
            return std::nullopt;
        }
    }
    const auto offset = [&](std::uint32_t line, std::uint32_t col) -> std::optional<std::size_t> {
        if (line < 1 || col < 1) {
            return std::nullopt;
        }
        std::size_t start = 0;
        for (std::uint32_t l = 1; l < line; ++l) {
            const std::size_t nl = src.find('\n', start);
            if (nl == std::string_view::npos) {
                return std::nullopt;
            }
            start = nl + 1;
        }
        std::size_t end = src.find('\n', start);
        if (end == std::string_view::npos) {
            end = src.size();
        }
        if (end > start && src[end - 1] == '\r') {
            --end;
        }
        if (std::size_t{col} - 1 > end - start) {
            return std::nullopt;
        }
        return start + col - 1;
    };
    const auto a = offset(f.l1, f.c1);
    const auto b = offset(f.l2, f.c2);
    if (!a || !b || *b < *a) {
        return std::nullopt;
    }
    return Edit{static_cast<std::uint32_t>(*a), static_cast<std::uint32_t>(*b - *a), f.text};
}

std::vector<std::string> parse_depfile(std::string_view text) {
    std::string joined;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == '\n' || text[i + 1] == '\r')) {
            i += (text[i + 1] == '\r' && i + 2 < text.size() && text[i + 2] == '\n') ? 2 : 1;
            joined += ' ';
            continue;
        }
        joined += text[i];
    }
    std::vector<std::string> out;
    std::size_t lpos = 0;
    while (lpos < joined.size()) {
        std::size_t lend = joined.find('\n', lpos);
        if (lend == std::string::npos) {
            lend = joined.size();
        }
        std::string_view line(joined.data() + lpos, lend - lpos);
        lpos = lend + 1;
        // The target ends at the first ": " -- not at a drive's colon.
        std::size_t colon = line.find(": ");
        if (colon == std::string_view::npos) {
            if (line.ends_with(":")) {
                continue;
            }
            colon = line.find(":\t");
            if (colon == std::string_view::npos) {
                continue;
            }
        }
        std::string_view rest = line.substr(colon + 2);
        std::string cur;
        for (std::size_t i = 0; i <= rest.size(); ++i) {
            const char c = i < rest.size() ? rest[i] : ' ';
            if (c == '\\' && i + 1 < rest.size() && (rest[i + 1] == ' ' || rest[i + 1] == '#')) {
                cur += rest[i + 1];
                ++i;
            } else if (c == '$' && i + 1 < rest.size() && rest[i + 1] == '$') {
                cur += '$';
                ++i;
            } else if (c == ' ' || c == '\t' || c == '\r') {
                if (!cur.empty()) {
                    out.push_back(std::move(cur));
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------- repairs

RepairChoice choose_repair(std::string_view src, const Diagnostic& error, std::span<const Diagnostic* const> notes,
                           CompilerKind kind) {
    RepairChoice r;
    std::vector<const FixIt*> fixes;
    bool from_note = false;
    for (const FixIt& f : error.fixits) {
        fixes.push_back(&f);
    }
    if (fixes.empty()) {
        for (const Diagnostic* n : notes) {
            if (n->message.find("#include") == std::string::npos) {
                continue;
            }
            for (const FixIt& f : n->fixits) {
                fixes.push_back(&f);
                from_note = true;
            }
        }
    }
    if (fixes.empty()) {
        r.why_not = "the compiler offers no change: what was meant is the writer's to say";
        return r;
    }
    if (fixes.size() != 1) {
        r.why_not = "the compiler offers " + std::to_string(fixes.size()) + " changes, and Hydrogen repairs one at most";
        return r;
    }
    const FixIt& f = *fixes[0];
    if (!same_file(f.file, error.file)) {
        r.why_not = "the compiler's change is in another file";
        return r;
    }
    const auto e = fixit_edit(src, f);
    if (!e) {
        r.why_not = "the compiler's change is not inside the file as Hydrogen reads it";
        return r;
    }
    const std::string& m = error.message;
    Edit edit = *e;
    std::string id;
    if (!from_note && edit.len == 0 && edit.text == ";") {
        bool after_type = false;
        for (const std::string_view t : {"struct", "class", "union", "enum"}) {
            after_type = after_type || m.find("expected ';' after " + std::string(t)) != std::string::npos;
        }
        if (after_type || brace_next(src, edit.off)) {
            id = "semicolon";
        } else {
            r.why_not = "a missing `;` is repaired only before `}` or after a type's definition, where nothing else "
                        "can be meant";
            return r;
        }
    } else if (!from_note && edit.len == 0 && edit.text == "typename " && m.find("typename") != std::string::npos) {
        id = "typename";
    } else if (!from_note && edit.len == 0 && edit.text == "template " && m.find("template") != std::string::npos &&
               kind == CompilerKind::clang) {
        id = "template";
    } else if (!from_note && edit.len == 1 && src.substr(edit.off, 1) == "." && edit.text == "->" &&
               m.find("->") != std::string::npos) {
        id = "arrow";
    } else if (!from_note && edit.len == 2 && src.substr(edit.off, 2) == "->" && edit.text == "." &&
               (m.find("'.'") != std::string::npos || m.find("->") != std::string::npos)) {
        id = "dot";
    } else if (from_note && edit.len == 0 && edit.text.starts_with("#include <") && edit.text.ends_with(">\n") &&
               (edit.off == 0 || src[edit.off - 1] == '\n')) {
        const std::string header = edit.text.substr(10, edit.text.size() - 12);
        if (!is_standard_header(header)) {
            r.why_not = "<" + header + "> is not a standard header";
            return r;
        }
        edit.text = "#include <" + header + ">" + newline_of(src);
        id = "include";
    } else {
        r.why_not = "the compiler's change is not on Hydrogen's repair list";
        return r;
    }
    if (changes_trigraphs(src, std::vector<Edit>{edit})) {
        r.why_not = "the compiler's change would make or break a trigraph";
        return r;
    }
    r.id = id;
    r.edits.push_back(std::move(edit));
    return r;
}

// ---------------------------------------------------------------- the build

std::expected<std::vector<std::string>, std::string> shadow_command(const CompileCommand& cmd, const fs::path& root,
                                                                    const fs::path& shadow, const fs::path& build_dir,
                                                                    const Toolchain& tool, const fs::path& object,
                                                                    const fs::path& depfile) {
    const std::vector<std::string>& a = cmd.args;
    if (a.empty()) {
        return std::unexpected(std::string("an empty command"));
    }
    std::string driver = fold(slashes(a[0]));
    if (const std::size_t s = driver.rfind('/'); s != std::string::npos) {
        driver = driver.substr(s + 1);
    }
    if (driver.ends_with(".exe")) {
        driver.resize(driver.size() - 4);
    }
    if (driver == "cl" || driver == "clang-cl") {
        return std::unexpected("an MSVC-style driver (" + driver + "), whose options Hydrogen does not read");
    }
    const bool build_inside = strictly_under(build_dir, root);
    const auto map = [&](std::string_view p) -> std::string {
        const fs::path abs = absolute_normal(utf8_path(p), cmd.directory);
        if (build_inside && relative_under(abs, build_dir)) {
            return slashes(display_path(abs));
        }
        if (auto rel = relative_under(abs, root)) {
            return slashes(display_path(rel->empty() ? shadow : shadow / utf8_path(*rel)));
        }
        return std::string(p);
    };
    std::vector<std::string> out;
    fs::path program = utf8_path(a[0]);
    if (!program.is_absolute() && (a[0].find('/') != std::string::npos || a[0].find('\\') != std::string::npos)) {
        program = absolute_normal(program, cmd.directory);
    }
    out.push_back(slashes(display_path(program)) == slashes(a[0]) ? a[0] : display_path(program));
    static constexpr std::string_view path_options[] = {"-isystem", "-iquote", "-idirafter", "-include", "-imacros",
                                                        "-I"};
    static constexpr std::string_view valued[] = {"-D", "-U", "-x", "-target", "-Xclang", "-Xpreprocessor",
                                                  "-Xassembler", "-Xlinker", "-arch", "-iprefix", "-iwithprefix",
                                                  "-iwithprefixbefore", "-isysroot", "--sysroot", "-B"};
    static constexpr std::string_view dropped_with_value[] = {"-o", "-MF", "-MT", "-MQ"};
    static constexpr std::string_view dropped[] = {"-MD", "-MMD", "-MP", "-fcolor-diagnostics",
                                                   "-fno-color-diagnostics", "-fdiagnostics-parseable-fixits",
                                                   "-fdiagnostics-show-caret", "-fno-diagnostics-show-caret",
                                                   "-fdiagnostics-absolute-paths"};
    bool compile_only = false;
    bool saw_file = false;
    for (std::size_t i = 1; i < a.size(); ++i) {
        const std::string& s = a[i];
        // CMake's scan for C++20 modules (its default for C++20 and later with
        // Ninja): the map these name is written by the build as it scans,
        // and a unit compiled alone has none. Dropping them would compile
        // another language mode than the build's.
        if (s == "-fmodules-ts" || s.starts_with("-fmodule-mapper=") || s.starts_with("-fdeps-") ||
            (s.starts_with("@") && s.ends_with(".modmap"))) {
            return std::unexpected("CMake's C++20 module scanning (" + s +
                                   "), whose module map the build writes as it scans; for a project without "
                                   "modules, configure with -DCMAKE_CXX_SCAN_FOR_MODULES=OFF");
        }
        if (s.starts_with("@")) {
            return std::unexpected("a response file (" + s + "), whose contents the database does not show");
        }
        if (s == "-c") {
            compile_only = true;
            out.push_back(s);
            continue;
        }
        if (s == "-E" || s == "-S" || s == "-M" || s == "-MM" || s == "-fsyntax-only") {
            return std::unexpected("not a compile to an object (" + s + ")");
        }
        if (std::find(dropped_with_value, std::end(dropped_with_value), s) != std::end(dropped_with_value)) {
            ++i;
            continue;
        }
        if ((s.starts_with("-o") && s.size() > 2) || std::find(dropped, std::end(dropped), s) != std::end(dropped) ||
            s.starts_with("-fdiagnostics-color") || s.starts_with("-fdiagnostics-format") ||
            s.starts_with("-fmessage-length") || s.starts_with("-fdiagnostics-urls") ||
            s.starts_with("-fdiagnostics-column-unit") || s.starts_with("-MF") || s.starts_with("-MT") ||
            s.starts_with("-MQ")) {
            continue;
        }
        bool done = false;
        for (const std::string_view opt : path_options) {
            if (s == opt) {
                out.push_back(s);
                if (i + 1 < a.size()) {
                    out.push_back(map(a[++i]));
                }
                done = true;
                break;
            }
            if (s.starts_with(opt) && s.size() > opt.size()) {
                out.push_back(std::string(opt) + map(std::string_view(s).substr(opt.size())));
                done = true;
                break;
            }
        }
        if (done) {
            continue;
        }
        if (std::find(valued, std::end(valued), s) != std::end(valued)) {
            out.push_back(s);
            if (i + 1 < a.size()) {
                out.push_back(a[++i]);
            }
            continue;
        }
        if (!s.empty() && s[0] != '-') {
            if (absolute_normal(utf8_path(s), cmd.directory) == cmd.file) {
                out.push_back(map(s));
                saw_file = true;
                continue;
            }
        }
        out.push_back(s);
    }
    if (!compile_only) {
        return std::unexpected(std::string("not a compile to an object (no -c)"));
    }
    if (!saw_file) {
        return std::unexpected(std::string("its source file is not among its arguments"));
    }
    out.push_back("-o");
    out.push_back(display_path(object));
    out.push_back("-MD");
    out.push_back("-MF");
    out.push_back(display_path(depfile));
    out.push_back("-g0");
    out.push_back("-Wno-error");
    out.push_back("-fdiagnostics-parseable-fixits");
    if (tool.kind == CompilerKind::gcc) {
        out.push_back("-fno-diagnostics-show-caret");
        out.push_back("-fdiagnostics-color=never");
        out.push_back("-fdiagnostics-urls=never");
        out.push_back("-fdiagnostics-column-unit=byte");
    } else {
        out.push_back("-fno-color-diagnostics");
        out.push_back("-fdiagnostics-absolute-paths");
        if (tool.target.find("windows") != std::string::npos || tool.target.find("mingw") != std::string::npos ||
            tool.target.find("cygwin") != std::string::npos) {
            out.push_back("-mno-incremental-linker-compatible");
        }
    }
    return out;
}

std::string Build::compile_commands_path() const { return display_path(compdb_); }

std::string Build::relative_in_shadow(std::string_view path) const {
    if (path.empty()) {
        return {};
    }
    const fs::path p = absolute_normal(utf8_path(path), shadow_);
    if (auto rel = relative_under(p, shadow_); rel && !rel->empty()) {
        return *rel;
    }
    return {};
}

std::expected<std::unique_ptr<Build>, Error> Build::open(const fs::path& root_in, const fs::path& compdb_in) {
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    std::unique_ptr<Build> b(new Build());
    b->root_ = absolute_normal(root_in, cwd);
    fs::path compdb = absolute_normal(compdb_in, cwd);
    if (fs::is_directory(compdb, ec)) {
        compdb /= "compile_commands.json";
    }
    b->compdb_ = compdb;
    auto text = read_file(compdb, compdb_limit);
    if (!text) {
        return std::unexpected(text.error().code == Exit::refused ? text.error()
                                                                  : io_error("cannot read the compilation database " +
                                                                             display_path(compdb) + ": " +
                                                                             text.error().message));
    }
    auto cmds = parse_compile_commands(*text);
    if (!cmds) {
        return std::unexpected(refusal("the compilation database " + display_path(compdb) + " cannot be read: " +
                                       cmds.error()));
    }
    b->build_dir_ = compdb.parent_path();
    b->build_dir_inside_ = strictly_under(b->build_dir_, b->root_);

    std::vector<CompileCommand> mine;
    std::set<std::string> seen;
    for (CompileCommand& c : *cmds) {
        if (!relative_under(c.file, b->root_) || (b->build_dir_inside_ && relative_under(c.file, b->build_dir_))) {
            continue;
        }
        // One unit per source and command: databases list a file once per
        // configuration, and the same command twice is one unit.
        std::string key = display_path(c.file) + "\n";
        for (const std::string& s : c.args) {
            key += s + "\n";
        }
        if (seen.insert(key).second) {
            mine.push_back(std::move(c));
        }
    }
    if (mine.empty()) {
        return std::unexpected(refusal("no unit of " + display_path(compdb) + " compiles a file in " +
                                       display_path(b->root_)));
    }

    // The compiler, asked who it is: every unit must name GCC, or every unit
    // Clang. Each distinct program is asked once.
    std::map<std::string, Toolchain> asked;
    bool first = true;
    for (const CompileCommand& c : mine) {
        fs::path program = utf8_path(c.args[0]);
        if (!program.is_absolute() &&
            (c.args[0].find('/') != std::string::npos || c.args[0].find('\\') != std::string::npos)) {
            program = absolute_normal(program, c.directory);
        }
        const std::string key = display_path(program);
        if (!asked.contains(key)) {
            ProcessSpec v{{key, "--version"}, c.directory, {{"LC_ALL", "C"}, {"LANG", "C"}},
                          std::chrono::seconds(60), {}};
            auto ver = run_process(v);
            if (!ver) {
                return std::unexpected(refusal("the compiler " + key + " cannot be run: " + ver.error().message));
            }
            const auto kind = compiler_kind(ver->out + ver->err);
            if (ver->exit_code != 0 || !kind) {
                return std::unexpected(refusal("the compiler " + key +
                                               " is neither GCC nor Clang by its --version, and Hydrogen reads only "
                                               "theirs"));
            }
            ProcessSpec m{{key, "-dumpmachine"}, c.directory, {{"LC_ALL", "C"}}, std::chrono::seconds(60), {}};
            auto mach = run_process(m);
            Toolchain t;
            t.kind = *kind;
            const std::string& vo = ver->out.empty() ? ver->err : ver->out;
            t.version = vo.substr(0, vo.find_first_of("\r\n"));
            if (mach && mach->exit_code == 0) {
                t.target = mach->out.substr(0, mach->out.find_first_of("\r\n"));
            }
            asked[key] = t;
        }
        const Toolchain& t = asked[key];
        if (first) {
            b->tool_ = t;
            first = false;
        } else if (t.kind != b->tool_.kind) {
            return std::unexpected(refusal("the database's units use both GCC and Clang; Hydrogen builds with one"));
        }
    }

    // The shadow tree, in the temporary directory and never inside the root.
    static std::atomic<unsigned> counter{0};
    fs::path temp = fs::temp_directory_path(ec);
#ifndef _WIN32
    // By its real name: on macOS it is reached through a link (/var is
    // /private/var), and Clang names files by where they really are.
    if (!ec) {
        temp = fs::canonical(temp, ec);
    }
#endif
    if (ec) {
        return std::unexpected(io_error("no temporary directory for the build: " + ec.message()));
    }
    b->shadow_base_ = temp / ("hydrogen-build-" + std::to_string(process_number()) + "-" +
                              std::to_string(counter.fetch_add(1)));
    if (relative_under(absolute_normal(b->shadow_base_, cwd), b->root_)) {
        b->shadow_base_.clear();
        return std::unexpected(refusal("the temporary directory is inside " + display_path(b->root_) +
                                       ", where a copy of it cannot go"));
    }
    fs::remove_all(b->shadow_base_, ec);
    b->shadow_ = b->shadow_base_ / "tree";
    fs::create_directories(b->shadow_, ec);
    fs::create_directories(b->shadow_base_ / "out", ec);
    if (ec) {
        return std::unexpected(io_error("cannot make " + display_path(b->shadow_base_) + ": " + ec.message()));
    }
    std::uintmax_t total = 0;
    fs::recursive_directory_iterator it(b->root_, fs::directory_options::none, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& e = *it;
        std::error_code fec;
        if (is_link(e.path())) {
            it.disable_recursion_pending();
            continue;
        }
        const auto rel = relative_under(e.path(), b->root_);
        if (!rel) {
            continue;
        }
        if (e.is_directory(fec)) {
            if (e.path().filename() == ".git" || (b->build_dir_inside_ && relative_under(e.path(), b->build_dir_))) {
                it.disable_recursion_pending();
                continue;
            }
            fs::create_directories(b->shadow_ / utf8_path(*rel), fec);
            continue;
        }
        if (!e.is_regular_file(fec)) {
            continue;
        }
        total += e.file_size(fec);
        if (total > shadow_limit) {
            return std::unexpected(refusal(display_path(b->root_) + " is larger than the 2 GiB Hydrogen copies for a "
                                                                    "build"));
        }
        fs::copy_file(e.path(), b->shadow_ / utf8_path(*rel), fs::copy_options::overwrite_existing, fec);
        if (fec) {
            return std::unexpected(io_error("cannot copy " + display_path(e.path()) + ": " + fec.message()));
        }
    }
    if (ec) {
        return std::unexpected(io_error("cannot walk " + display_path(b->root_) + ": " + ec.message()));
    }

    for (std::size_t i = 0; i < mine.size(); ++i) {
        Unit u;
        u.rel = *relative_under(mine[i].file, b->root_);
        u.object = b->shadow_base_ / "out" / (std::to_string(i) + ".o");
        u.depfile = b->shadow_base_ / "out" / (std::to_string(i) + ".d");
        u.cwd = mine[i].directory;
        auto argv = shadow_command(mine[i], b->root_, b->shadow_, b->build_dir_, b->tool_, u.object, u.depfile);
        if (!argv) {
            return std::unexpected(refusal("the unit for " + u.rel + " is refused: " + argv.error()));
        }
        u.argv = std::move(*argv);
        // What clang-tidy reads: the command up to Hydrogen's own `-o`, after
        // which come only Hydrogen's additions.
        u.tidy_argv = u.argv;
        for (std::size_t k = u.tidy_argv.size(); k >= 2; --k) {
            if (u.tidy_argv[k - 2] == "-o" && u.tidy_argv[k - 1] == display_path(u.object)) {
                u.tidy_argv.resize(k - 2);
                break;
            }
        }
        b->units_.push_back(std::move(u));
    }
    return b;
}

Build::~Build() {
    if (!shadow_base_.empty() && shadow_base_.filename().string().starts_with("hydrogen-build-")) {
        std::error_code ec;
        fs::remove_all(shadow_base_, ec);
    }
}

std::expected<void, Error> Build::put(const std::string& rel, std::string_view bytes) {
    return write_file_atomic(shadow_ / utf8_path(rel), bytes);
}

std::expected<std::vector<UnitResult>, Error> Build::compile(const std::vector<bool>& only) {
    std::vector<UnitResult> results(units_.size());
    std::vector<std::size_t> todo;
    for (std::size_t i = 0; i < units_.size(); ++i) {
        results[i].file = units_[i].rel;
        if (only.empty() || (i < only.size() && only[i])) {
            todo.push_back(i);
        }
    }
    std::atomic<std::size_t> next{0};
    std::mutex failure_lock;
    std::optional<Error> failure;
    const auto work = [&] {
        for (;;) {
            const std::size_t k = next.fetch_add(1);
            if (k >= todo.size()) {
                return;
            }
            const std::size_t i = todo[k];
            const Unit& u = units_[i];
            std::error_code ec;
            fs::remove(u.object, ec);
            fs::remove(u.depfile, ec);
            ProcessSpec spec{u.argv, u.cwd, {{"SOURCE_DATE_EPOCH", "1"}, {"LC_ALL", "C"}, {"LANG", "C"}},
                             std::chrono::minutes(10), shadow_base_ / "out"};
            auto r = run_process(spec);
            if (!r) {
                const std::lock_guard g(failure_lock);
                if (!failure) {
                    failure = r.error();
                }
                return;
            }
            UnitResult& res = results[i];
            res.ran = true;
            res.timed_out = r->timed_out;
            res.output = r->err + r->out;
            res.diagnostics = parse_diagnostics(res.output);
            if (r->exit_code == 0 && !r->timed_out && fs::is_regular_file(u.object, ec)) {
                auto obj = read_file(u.object, object_limit);
                if (obj) {
                    res.compiled = true;
                    res.object_sha256 = sha256_hex(*obj);
                }
            }
            if (auto d = read_file(u.depfile, compdb_limit)) {
                res.deps = parse_depfile(*d);
            }
        }
    };
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const std::size_t n = std::min<std::size_t>(hw, todo.size());
    {
        std::vector<std::jthread> pool;
        for (std::size_t t = 0; t < n; ++t) {
            pool.emplace_back(work);
        }
    }
    if (failure) {
        return std::unexpected(*failure);
    }
    // A unit that reads a checked file from the real tree, not the copy,
    // would compile the same before and after whatever was fixed.
    for (std::size_t i = 0; i < units_.size(); ++i) {
        for (const std::string& d : results[i].deps) {
            const fs::path p = absolute_normal(utf8_path(d), units_[i].cwd);
            if (relative_under(p, root_) && !(build_dir_inside_ && relative_under(p, build_dir_))) {
                return std::unexpected(refusal("the unit for " + units_[i].rel + " reads " + display_path(p) +
                                               " from the tree itself, not from Hydrogen's copy, so a fix there "
                                               "could not be checked"));
            }
        }
    }
    return results;
}

std::vector<bool> Build::affected(const std::vector<UnitResult>& before, const std::set<std::string>& changed) const {
    std::vector<bool> out(units_.size(), false);
    for (std::size_t i = 0; i < units_.size() && i < before.size(); ++i) {
        if (!before[i].compiled || changed.contains(units_[i].rel)) {
            out[i] = true;
            continue;
        }
        for (const std::string& d : before[i].deps) {
            const fs::path p = absolute_normal(utf8_path(d), units_[i].cwd);
            if (auto rel = relative_under(p, shadow_); rel && changed.contains(*rel)) {
                out[i] = true;
                break;
            }
        }
    }
    return out;
}

BuildSummary Build::summarize(const std::vector<UnitResult>& results, const std::map<std::string, std::string>& sources,
                              const std::set<std::string>& disabled) const {
    BuildSummary s;
    bool all_compiled = true;
    for (const UnitResult& r : results) {
        all_compiled = all_compiled && r.compiled;
        s.compiled += r.compiled ? 1 : 0;
        s.failed += r.compiled ? 0 : 1;
    }
    struct Seen {
        Diagnostic d;
        std::vector<Diagnostic> notes;
        std::string fix_key;
        bool consistent = true;
        std::string rel;
    };
    std::vector<Seen> unique;
    std::map<std::string, std::size_t> index;
    for (std::size_t u = 0; u < results.size(); ++u) {
        const UnitResult& r = results[u];
        if (r.timed_out) {
            s.refusals.push_back("the unit for " + r.file + " ran past its time");
            continue;
        }
        bool placed_error = false;
        for (std::size_t k = 0; k < r.diagnostics.size(); ++k) {
            const Diagnostic& d = r.diagnostics[k];
            if (d.severity == "note") {
                continue;
            }
            const bool is_error = d.severity == "error" || d.severity == "fatal error";
            placed_error = placed_error || (is_error && !d.file.empty() && d.line > 0);
            std::vector<Diagnostic> notes;
            for (std::size_t n = k + 1; n < r.diagnostics.size() && r.diagnostics[n].severity == "note"; ++n) {
                notes.push_back(r.diagnostics[n]);
            }
            const std::string rel = relative_in_shadow(d.file);
            std::string fix_key;
            for (const FixIt& f : d.fixits) {
                fix_key += std::to_string(f.l1) + ":" + std::to_string(f.c1) + "-" + std::to_string(f.l2) + ":" +
                           std::to_string(f.c2) + "=" + f.text + "\n";
            }
            for (const Diagnostic& n : notes) {
                for (const FixIt& f : n.fixits) {
                    fix_key += "note " + std::to_string(f.l1) + ":" + std::to_string(f.c1) + "=" + f.text + "\n";
                }
            }
            const std::string key = (rel.empty() ? d.file : rel) + "\n" + std::to_string(d.line) + ":" +
                                    std::to_string(d.column) + "\n" + d.severity + "\n" + d.message;
            if (auto it = index.find(key); it != index.end()) {
                Seen& seen = unique[it->second];
                seen.consistent = seen.consistent && seen.fix_key == fix_key;
                continue;
            }
            index[key] = unique.size();
            unique.push_back(Seen{d, std::move(notes), fix_key, true, rel});
        }
        if (!r.compiled && !placed_error) {
            s.refusals.push_back("the unit for " + r.file + " failed with no error Hydrogen can place in a file:\n" +
                                 r.output);
        }
    }
    const std::string by = kind_name(tool_.kind);
    for (const Seen& seen : unique) {
        const Diagnostic& d = seen.d;
        const bool is_error = d.severity == "error" || d.severity == "fatal error";
        const auto src = seen.rel.empty() ? sources.end() : sources.find(seen.rel);
        if (src == sources.end()) {
            if (is_error || d.severity == "warning") {
                s.outside.push_back((d.file.empty() ? std::string("(no file)") : slashes(d.file)) +
                                    (d.line > 0 ? ":" + std::to_string(d.line) : std::string()) + ": " + d.severity +
                                    ": " + d.message);
            }
            continue;
        }
        Finding f;
        f.key = d.message;
        f.line = d.line > 0 ? d.line : 1;
        if (is_error) {
            if (disabled.contains("HC001")) {
                continue;
            }
            f.rule = "HC001";
            f.message = by + " " + d.severity + ": " + d.message;
            if (!seen.consistent) {
                f.no_fix = "the units that see it disagree about the change";
            } else {
                std::vector<const Diagnostic*> notes;
                for (const Diagnostic& n : seen.notes) {
                    notes.push_back(&n);
                }
                RepairChoice rc = choose_repair(src->second, d, notes, tool_.kind);
                if (rc.id.empty()) {
                    f.no_fix = rc.why_not;
                } else {
                    f.repair = rc.id;
                    f.fix = std::move(rc.edits);
                }
            }
        } else if (d.severity == "warning") {
            if (d.fixits.empty()) {
                ++s.unjudged_warnings;
                continue;
            }
            if (disabled.contains("HC002")) {
                continue;
            }
            f.rule = "HC002";
            f.message = by + " warning: " + d.message + (d.option.empty() ? "" : " [" + d.option + "]");
            std::vector<Edit> edits;
            bool ok = seen.consistent;
            for (const FixIt& x : d.fixits) {
                const auto e = ok && same_file(x.file, d.file) ? fixit_edit(src->second, x) : std::nullopt;
                if (!e) {
                    ok = false;
                    break;
                }
                edits.push_back(*e);
            }
            if (!seen.consistent) {
                f.no_fix = "the units that see it disagree about the change";
            } else if (!ok) {
                f.no_fix = "the compiler's change is not inside the file as Hydrogen reads it";
            } else if (!all_compiled) {
                f.no_fix = "not every unit compiles, so the change cannot be held to the object code";
            } else if (changes_trigraphs(src->second, edits)) {
                f.no_fix = "the compiler's change would make or break a trigraph";
            } else {
                f.fix = std::move(edits);
                if (auto shape = check_fix_shape(f, src->second); !shape) {
                    f.fix.clear();
                    f.no_fix = shape.error();
                }
            }
        } else {
            continue;
        }
        s.findings.push_back(BuildFinding{seen.rel, std::move(f)});
    }
    std::stable_sort(s.findings.begin(), s.findings.end(), [](const BuildFinding& a, const BuildFinding& b) {
        return a.file != b.file ? a.file < b.file : a.finding.line < b.finding.line;
    });
    return s;
}


// ---------------------------------------------------------------- clang-tidy

namespace {

constexpr std::size_t tidy_config_limit = std::size_t{1} << 20;

std::optional<std::uint64_t> tidy_number(const Json* j) {
    if (j == nullptr || j->kind != Json::Kind::string || j->text.empty() || j->text.size() > 19) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (const char c : j->text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return v;
}

// A scalar that may be written empty: `Key:` reads as null, `Key: ''` as "".
const std::string* tidy_text(const Json* j) {
    static const std::string empty;
    if (j == nullptr) {
        return nullptr;
    }
    if (j->kind == Json::Kind::null) {
        return &empty;
    }
    return j->kind == Json::Kind::string ? &j->text : nullptr;
}

std::uint32_t line_at(std::string_view src, std::uint64_t off) {
    const std::size_t end = static_cast<std::size_t>(std::min<std::uint64_t>(off, src.size()));
    std::uint32_t line = 1;
    for (std::size_t i = 0; i < end; ++i) {
        if (src[i] == '\n' || (src[i] == '\r' && (i + 1 >= src.size() || src[i + 1] != '\n'))) {
            ++line;
        }
    }
    return line;
}

// Every newline in text is nl.
bool newlines_are(std::string_view text, std::string_view nl) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r' && text[i] != '\n') {
            continue;
        }
        const std::string_view seq = text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'
                                         ? text.substr(i, 2)
                                         : text.substr(i, 1);
        if (seq != nl) {
            return false;
        }
        i += seq.size() - 1;
    }
    return true;
}

}  // namespace

std::expected<std::vector<TidyDiagnostic>, std::string> parse_tidy_export(std::string_view yaml) {
    auto doc = parse_yaml(yaml);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (doc->kind != Json::Kind::object) {
        return std::unexpected(std::string("not a mapping"));
    }
    const Json* diags = doc->get("Diagnostics");
    if (diags == nullptr) {
        return std::unexpected(std::string("no Diagnostics"));
    }
    std::vector<TidyDiagnostic> out;
    if (diags->kind == Json::Kind::null) {
        return out;
    }
    if (diags->kind != Json::Kind::array) {
        return std::unexpected(std::string("Diagnostics is not a sequence"));
    }
    for (std::size_t n = 0; n < diags->items.size(); ++n) {
        const Json& d = diags->items[n];
        const std::string where = "diagnostic " + std::to_string(n + 1) + ": ";
        if (d.kind != Json::Kind::object) {
            return std::unexpected(where + "not a mapping");
        }
        const std::string* name = d.get_string("DiagnosticName");
        const std::string* level = d.get_string("Level");
        const Json* msg = d.get("DiagnosticMessage");
        if (name == nullptr || level == nullptr || msg == nullptr || msg->kind != Json::Kind::object) {
            return std::unexpected(where + "no DiagnosticName, Level or DiagnosticMessage");
        }
        const std::string* message = tidy_text(msg->get("Message"));
        const std::string* file = tidy_text(msg->get("FilePath"));
        const auto offset = tidy_number(msg->get("FileOffset"));
        if (message == nullptr || file == nullptr || !offset) {
            return std::unexpected(where + "no Message, FilePath or FileOffset");
        }
        TidyDiagnostic t{*name, *message, *file, *offset, *level, {}};
        const Json* reps = msg->get("Replacements");
        if (reps != nullptr && reps->kind != Json::Kind::null) {
            if (reps->kind != Json::Kind::array) {
                return std::unexpected(where + "Replacements is not a sequence");
            }
            for (const Json& r : reps->items) {
                const std::string* rf = r.kind == Json::Kind::object ? tidy_text(r.get("FilePath")) : nullptr;
                const auto ro = r.kind == Json::Kind::object ? tidy_number(r.get("Offset")) : std::nullopt;
                const auto rl = r.kind == Json::Kind::object ? tidy_number(r.get("Length")) : std::nullopt;
                const std::string* rt = r.kind == Json::Kind::object ? tidy_text(r.get("ReplacementText")) : nullptr;
                if (rf == nullptr || !ro || !rl || rt == nullptr) {
                    return std::unexpected(where + "a replacement without FilePath, Offset, Length or ReplacementText");
                }
                t.replacements.push_back(TidyReplacement{*rf, *ro, *rl, *rt});
            }
        }
        out.push_back(std::move(t));
    }
    return out;
}

std::optional<Edit> tidy_edit(std::string_view src, const TidyReplacement& r) {
    if (src.size() > 0xFFFFFFFFu || r.offset > src.size() || r.length > src.size() - r.offset) {
        return std::nullopt;
    }
    const auto splits = [&](std::size_t b) {
        if (b == 0 || b >= src.size()) {
            return false;
        }
        return (src[b - 1] == '\r' && src[b] == '\n') || (static_cast<unsigned char>(src[b]) & 0xC0) == 0x80;
    };
    const std::size_t off = static_cast<std::size_t>(r.offset);
    const std::size_t len = static_cast<std::size_t>(r.length);
    if (splits(off) || splits(off + len) || first_invalid_utf8(r.text)) {
        return std::nullopt;
    }
    return Edit{static_cast<std::uint32_t>(off), static_cast<std::uint32_t>(len), r.text};
}

std::optional<std::string> tidy_version(std::string_view v) {
    std::optional<std::string> line;
    std::size_t p = 0;
    while (p < v.size()) {
        std::size_t e = v.find_first_of("\r\n", p);
        if (e == std::string_view::npos) {
            e = v.size();
        }
        std::string_view l = v.substr(p, e - p);
        p = e + 1;
        while (!l.empty() && (l.front() == ' ' || l.front() == '\t')) {
            l.remove_prefix(1);
        }
        while (!l.empty() && (l.back() == ' ' || l.back() == '\t')) {
            l.remove_suffix(1);
        }
        if (l.find("clang version") != std::string_view::npos) {
            return std::nullopt;  // a compiler's, not clang-tidy's
        }
        // A distribution puts its name first: "Ubuntu LLVM version 18.1.3".
        if (!line && (l.starts_with("LLVM version ") || l.find(" LLVM version ") != std::string_view::npos)) {
            line = std::string(l);
        }
    }
    return line;
}

std::expected<std::vector<fs::path>, Error> Build::system_include_dirs() const {
    if (units_.empty()) {
        return std::vector<fs::path>{};
    }
    // The first unit's compiler, with the options that choose its library.
    const Unit& u = units_.front();
    std::vector<std::string> argv = {u.argv.front()};
    for (std::size_t i = 1; i < u.argv.size(); ++i) {
        const std::string& a = u.argv[i];
        if (a.starts_with("-std=") || a.starts_with("-stdlib=") || a.starts_with("--target=") ||
            a.starts_with("--sysroot=") || a == "-nostdinc" || a == "-nostdinc++") {
            argv.push_back(a);
        } else if ((a == "-isystem" || a == "--sysroot" || a == "-target") && i + 1 < u.argv.size()) {
            argv.push_back(a);
            argv.push_back(u.argv[++i]);
        } else if (a.starts_with("-isystem")) {
            argv.push_back(a);
        }
    }
    const fs::path empty = shadow_base_ / "out" / "empty.cpp";
    if (auto w = write_file_atomic(empty, ""); !w) {
        return std::unexpected(w.error());
    }
    argv.insert(argv.end(), {"-E", "-v", display_path(empty), "-o", display_path(shadow_base_ / "out" / "empty.ii")});
    auto r = run_process(ProcessSpec{argv, u.cwd, {{"LC_ALL", "C"}, {"LANG", "C"}}, std::chrono::seconds(60),
                                     shadow_base_ / "out"});
    if (!r) {
        return std::unexpected(r.error());
    }
    std::vector<fs::path> out;
    const std::string& text = r->err;
    std::size_t p = text.find("#include <...> search starts here:");
    if (p == std::string::npos) {
        return out;
    }
    p = text.find('\n', p);
    while (p != std::string::npos && p + 1 < text.size()) {
        std::size_t e = text.find('\n', p + 1);
        std::string line = text.substr(p + 1, (e == std::string::npos ? text.size() : e) - p - 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.starts_with("End of search list")) {
            break;
        }
        while (!line.empty() && line.front() == ' ') {
            line.erase(0, 1);
        }
        if (const std::size_t fw = line.find(" (framework directory)"); fw != std::string::npos) {
            line.erase(fw);
        }
        std::error_code ec;
        if (!line.empty() && fs::is_directory(utf8_path(line), ec)) {
            out.push_back(fs::weakly_canonical(utf8_path(line), ec));
        }
        p = e;
    }
    return out;
}

std::expected<std::string, Error> Build::open_tidy(const std::string& program) {
    std::error_code ec;
    std::string run = program;
    if (program.find('/') != std::string::npos || program.find('\\') != std::string::npos) {
        run = display_path(absolute_normal(utf8_path(program), fs::current_path(ec)));
    }
    ProcessSpec v{{run, "--version"}, shadow_base_, {{"LC_ALL", "C"}, {"LANG", "C"}}, std::chrono::seconds(60), {}};
    auto ver = run_process(v);
    if (!ver) {
        return std::unexpected(refusal("clang-tidy (" + run + ") cannot be run: " + ver.error().message));
    }
    const auto line = tidy_version(ver->out + ver->err);
    if (ver->exit_code != 0 || !line) {
        return std::unexpected(refusal(run + " is not clang-tidy by its --version"));
    }
    tidy_program_ = run;

    // The configuration: what is inside the tree is in the copy; the nearest
    // .clang-tidy above the tree is put above the copy, so that clang-tidy
    // finds what it would find for the tree itself, and nothing of the
    // temporary directory's. With none, clang-tidy's own default, written out.
    std::string config = "Checks: 'clang-diagnostic-*,clang-analyzer-*'\n";
    for (fs::path d = root_; d.has_parent_path() && d.parent_path() != d;) {
        d = d.parent_path();
        const fs::path c = d / ".clang-tidy";
        if (fs::is_regular_file(c, ec)) {
            auto text = read_file(c, tidy_config_limit);
            if (!text) {
                return std::unexpected(io_error("cannot read " + display_path(c) + ": " + text.error().message));
            }
            if (text->find("InheritParentConfig") != std::string::npos) {
                return std::unexpected(refusal(display_path(c) +
                                               " inherits configuration from further up, which Hydrogen does not "
                                               "follow into its copy"));
            }
            config = std::move(*text);
            break;
        }
    }
    if (auto w = write_file_atomic(shadow_base_ / ".clang-tidy", config); !w) {
        return std::unexpected(w.error());
    }

    // The database clang-tidy reads: the shadow commands, without Hydrogen's
    // object, dependency and diagnostic options (GCC's would be unknown to it).
    std::string db = "[\n";
    for (std::size_t i = 0; i < units_.size(); ++i) {
        const Unit& u = units_[i];
        db += i == 0 ? "  {" : ",\n  {";
        db += "\"directory\": ";
        append_json_string(db, slashes(display_path(u.cwd)));
        db += ", \"file\": ";
        append_json_string(db, slashes(display_path(shadow_ / utf8_path(u.rel))));
        db += ", \"arguments\": [";
        for (std::size_t k = 0; k < u.tidy_argv.size(); ++k) {
            if (k > 0) {
                db += ", ";
            }
            append_json_string(db, u.tidy_argv[k]);
        }
        db += "]}";
    }
    db += "\n]\n";
    fs::create_directories(shadow_base_ / "tidy", ec);
    if (auto w = write_file_atomic(shadow_base_ / "tidy" / "compile_commands.json", db); !w) {
        return std::unexpected(w.error());
    }
    return *line;
}

std::expected<std::vector<TidyResult>, Error> Build::tidy(const std::vector<bool>& only) {
    std::vector<TidyResult> results(units_.size());
    std::vector<std::size_t> todo;
    for (std::size_t i = 0; i < units_.size(); ++i) {
        results[i].file = units_[i].rel;
        if (only.empty() || (i < only.size() && only[i])) {
            todo.push_back(i);
        }
    }
    std::atomic<std::size_t> next{0};
    std::mutex failure_lock;
    std::optional<Error> failure;
    const auto fail_with = [&](Error e) {
        const std::lock_guard g(failure_lock);
        if (!failure) {
            failure = std::move(e);
        }
    };
    const auto work = [&] {
        for (;;) {
            const std::size_t k = next.fetch_add(1);
            if (k >= todo.size()) {
                return;
            }
            const std::size_t i = todo[k];
            const Unit& u = units_[i];
            const fs::path yaml = shadow_base_ / "out" / (std::to_string(i) + ".tidy.yaml");
            std::error_code ec;
            fs::remove(yaml, ec);
            ProcessSpec spec{{tidy_program_, "-p", display_path(shadow_base_ / "tidy"),
                              "--export-fixes=" + display_path(yaml), "--quiet", "--header-filter=.*",
                              "--warnings-as-errors=-*", slashes(display_path(shadow_ / utf8_path(u.rel)))},
                             u.cwd,
                             {{"LC_ALL", "C"}, {"LANG", "C"}},
                             std::chrono::minutes(10),
                             shadow_base_ / "out"};
            auto r = run_process(spec);
            if (!r) {
                fail_with(r.error());
                return;
            }
            TidyResult& res = results[i];
            res.ran = true;
            res.timed_out = r->timed_out;
            res.exit_code = r->exit_code;
            res.output = r->err + r->out;
            if (fs::exists(yaml, ec)) {
                auto text = read_file(yaml, compdb_limit);
                if (!text) {
                    fail_with(io_error("cannot read clang-tidy's export for " + u.rel + ": " + text.error().message));
                    return;
                }
                auto d = parse_tidy_export(*text);
                if (!d) {
                    fail_with(refusal("clang-tidy's export for " + u.rel + " cannot be read: " + d.error()));
                    return;
                }
                res.diagnostics = std::move(*d);
            }
        }
    };
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const std::size_t n = std::min<std::size_t>(hw, todo.size());
    {
        std::vector<std::jthread> pool;
        for (std::size_t t = 0; t < n; ++t) {
            pool.emplace_back(work);
        }
    }
    if (failure) {
        return std::unexpected(*failure);
    }
    return results;
}

BuildSummary Build::summarize_tidy(const std::vector<TidyResult>& results, const std::vector<UnitResult>& units,
                                   const std::map<std::string, std::string>& sources,
                                   const std::set<std::string>& disabled) const {
    BuildSummary s;
    const bool all_compiled =
        !units.empty() && std::ranges::all_of(units, [](const UnitResult& u) { return u.compiled; });
    struct Seen {
        TidyDiagnostic d;
        std::string fix_key;
        bool consistent = true;
        std::string rel;
    };
    std::vector<Seen> unique;
    std::map<std::string, std::size_t> index;
    for (const TidyResult& r : results) {
        if (r.timed_out) {
            s.refusals.push_back("clang-tidy ran past ten minutes on " + r.file);
            continue;
        }
        bool error = false;
        for (const TidyDiagnostic& d : r.diagnostics) {
            error = error || d.level == "Error" || d.name == "clang-diagnostic-error";
        }
        if (r.ran && r.exit_code != 0 && r.diagnostics.empty()) {
            s.refusals.push_back("clang-tidy failed on " + r.file + " and exported nothing:\n" + r.output);
            continue;
        }
        if (error) {
            ++s.tidy_errors;
            ++s.failed;
        } else if (r.ran) {
            ++s.compiled;
        }
        for (const TidyDiagnostic& d : r.diagnostics) {
            std::string fix_key;
            for (const TidyReplacement& x : d.replacements) {
                fix_key += fold(slashes(x.file)) + "@" + std::to_string(x.offset) + "+" + std::to_string(x.length) +
                           "=" + x.text + "\n";
            }
            const std::string rel = relative_in_shadow(d.file);
            const std::string key = (rel.empty() ? fold(slashes(d.file)) : rel) + "\n" + std::to_string(d.offset) +
                                    "\n" + d.name + "\n" + d.message;
            if (auto it = index.find(key); it != index.end()) {
                Seen& seen = unique[it->second];
                seen.consistent = seen.consistent && seen.fix_key == fix_key;
                continue;
            }
            index[key] = unique.size();
            unique.push_back(Seen{d, std::move(fix_key), true, rel});
        }
    }
    for (const Seen& seen : unique) {
        const TidyDiagnostic& d = seen.d;
        if (d.name.starts_with("clang-diagnostic-")) {
            ++s.left_to_compiler;
            continue;
        }
        const auto src = seen.rel.empty() ? sources.end() : sources.find(seen.rel);
        if (src == sources.end()) {
            s.outside.push_back((d.file.empty() ? std::string("(no file)") : slashes(d.file)) + ": clang-tidy " +
                                d.name + ": " + d.message);
            continue;
        }
        if (d.replacements.empty()) {
            ++s.unjudged_warnings;
            continue;
        }
        if (disabled.contains("HX001")) {
            continue;
        }
        Finding f;
        f.rule = "HX001";
        f.key = d.name + ": " + d.message;
        f.line = line_at(src->second, d.offset);
        f.message = "clang-tidy " + d.name + ": " + d.message;
        std::vector<Edit> edits;
        bool inside = true, here = true;
        for (const TidyReplacement& x : d.replacements) {
            if (relative_in_shadow(x.file) != seen.rel) {
                here = false;
                break;
            }
            const auto e = tidy_edit(src->second, x);
            if (!e) {
                inside = false;
                break;
            }
            edits.push_back(*e);
        }
        const std::string nl = newline_of(src->second);
        if (!seen.consistent) {
            f.no_fix = "the units that see it disagree about the change";
        } else if (!here) {
            f.no_fix = "clang-tidy's change reaches into another file";
        } else if (!inside) {
            f.no_fix = "clang-tidy's change is not inside the file as Hydrogen reads it";
        } else if (!std::ranges::all_of(edits, [&](const Edit& e) { return newlines_are(e.text, nl); })) {
            f.no_fix = "clang-tidy's change has newlines that are not the file's own";
        } else if (!all_compiled) {
            f.no_fix = "not every unit compiles, so the change cannot be held to the object code";
        } else if (s.tidy_errors > 0) {
            f.no_fix = "clang-tidy could not read every unit without an error, so its changes are not taken";
        } else if (changes_trigraphs(src->second, edits)) {
            f.no_fix = "clang-tidy's change would make or break a trigraph";
        } else {
            f.fix = std::move(edits);
            if (auto shape = check_fix_shape(f, src->second); !shape) {
                f.fix.clear();
                f.no_fix = shape.error();
            }
        }
        s.findings.push_back(BuildFinding{seen.rel, std::move(f)});
    }
    std::stable_sort(s.findings.begin(), s.findings.end(), [](const BuildFinding& a, const BuildFinding& b) {
        return a.file != b.file ? a.file < b.file : a.finding.line < b.finding.line;
    });
    return s;
}

}  // namespace hydrogen
