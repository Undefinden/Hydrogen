#include "hydrogen/yaml.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace hydrogen {

namespace {

struct Line {
    std::size_t indent = 0;
    std::string text;  // after the indentation, trailing white space taken off
    std::size_t number = 0;
};

using Result = std::expected<Json, std::string>;

std::string at(const Line& l) { return "line " + std::to_string(l.number) + ": "; }

bool seq_item(std::string_view s) { return s == "-" || s.starts_with("- "); }

void utf8(std::string& out, std::uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// A quoted scalar starting at s[0]; end is set past its closing quote.
std::expected<std::string, std::string> quoted(std::string_view s, std::size_t& end) {
    std::string out;
    const char q = s[0];
    std::size_t i = 1;
    while (i < s.size()) {
        const char c = s[i];
        if (q == '\'') {
            if (c == '\'') {
                if (i + 1 < s.size() && s[i + 1] == '\'') {
                    out += '\'';
                    i += 2;
                    continue;
                }
                end = i + 1;
                return out;
            }
            out += c;
            ++i;
            continue;
        }
        if (c == '"') {
            end = i + 1;
            return out;
        }
        if (c != '\\') {
            out += c;
            ++i;
            continue;
        }
        if (i + 1 >= s.size()) {
            break;
        }
        const char e = s[i + 1];
        i += 2;
        std::size_t digits = 0;
        switch (e) {
            case '\\': out += '\\'; break;
            case '"': out += '"'; break;
            case '/': out += '/'; break;
            case ' ': out += ' '; break;
            case '0': out += '\0'; break;
            case 'a': out += '\a'; break;
            case 'b': out += '\b'; break;
            case 't': out += '\t'; break;
            case 'n': out += '\n'; break;
            case 'v': out += '\v'; break;
            case 'f': out += '\f'; break;
            case 'r': out += '\r'; break;
            case 'e': out += '\x1B'; break;
            case 'N': utf8(out, 0x85); break;
            case '_': utf8(out, 0xA0); break;
            case 'L': utf8(out, 0x2028); break;
            case 'P': utf8(out, 0x2029); break;
            case 'x': digits = 2; break;
            case 'u': digits = 4; break;
            case 'U': digits = 8; break;
            default: return std::unexpected("an escape \\" + std::string(1, e) + " YAML does not have");
        }
        if (digits > 0) {
            std::uint32_t v = 0;
            for (std::size_t k = 0; k < digits; ++k) {
                const int h = i + k < s.size() ? hex(s[i + k]) : -1;
                if (h < 0) {
                    return std::unexpected(std::string("an escape with too few hex digits"));
                }
                v = v * 16 + static_cast<std::uint32_t>(h);
            }
            if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
                return std::unexpected(std::string("an escape that is no Unicode character"));
            }
            if (digits == 2) {
                out += static_cast<char>(v);  // \x is a byte in LLVM's output
            } else {
                utf8(out, v);
            }
            i += digits;
        }
    }
    return std::unexpected(std::string("a quoted scalar that does not end on its line"));
}

class Parser {
public:
    explicit Parser(std::vector<Line> lines) : lines_(std::move(lines)) {}

    Result document() {
        if (lines_.empty()) {
            return Json{};
        }
        auto r = block(lines_[0].indent);
        if (r && pos_ < lines_.size()) {
            return std::unexpected(at(lines_[pos_]) + "indented less than the document's start");
        }
        return r;
    }

private:
    Result block(std::size_t indent) {
        return seq_item(lines_[pos_].text) ? sequence(indent) : mapping(indent);
    }

    // Where a mapping key's colon is: `: ` or a colon at the end, outside
    // quotes. npos if this is no key.
    std::expected<std::size_t, std::string> key_colon(std::string_view s) const {
        std::size_t i = 0;
        if (!s.empty() && (s[0] == '\'' || s[0] == '"')) {
            std::size_t end = 0;
            auto q = quoted(s, end);
            if (!q) {
                return std::unexpected(q.error());
            }
            i = end;
            while (i < s.size() && s[i] == ' ') {
                ++i;
            }
            return i < s.size() && s[i] == ':' && (i + 1 == s.size() || s[i + 1] == ' ') ? i : std::string_view::npos;
        }
        for (; i < s.size(); ++i) {
            if (s[i] == ':' && (i + 1 == s.size() || s[i + 1] == ' ')) {
                return i;
            }
            if (s[i] == '#' && i > 0 && s[i - 1] == ' ') {
                return std::string_view::npos;
            }
        }
        return std::string_view::npos;
    }

    Result scalar(std::string_view s, const Line& l) const {
        Json j;
        j.kind = Json::Kind::string;
        if (s == "[]") {
            j.kind = Json::Kind::array;
            return j;
        }
        if (s == "{}") {
            j.kind = Json::Kind::object;
            return j;
        }
        if (s.empty()) {
            j.kind = Json::Kind::null;
            return j;
        }
        if (std::string_view("[{&*!|>%@`").find(s[0]) != std::string_view::npos) {
            return std::unexpected(at(l) + "YAML Hydrogen does not read (" + std::string(1, s[0]) + ")");
        }
        if (s[0] == '\'' || s[0] == '"') {
            std::size_t end = 0;
            auto q = quoted(s, end);
            if (!q) {
                return std::unexpected(at(l) + q.error());
            }
            std::string_view rest = s.substr(end);
            while (!rest.empty() && rest[0] == ' ') {
                rest.remove_prefix(1);
            }
            if (!rest.empty() && rest[0] != '#') {
                return std::unexpected(at(l) + "text after a quoted scalar");
            }
            j.text = std::move(*q);
            return j;
        }
        std::string_view v = s;
        for (std::size_t i = 1; i < v.size(); ++i) {
            if (v[i] == '#' && v[i - 1] == ' ') {
                v = v.substr(0, i);
                break;
            }
        }
        while (!v.empty() && v.back() == ' ') {
            v.remove_suffix(1);
        }
        j.text = std::string(v);
        return j;
    }

    Result mapping(std::size_t indent) {
        Json obj;
        obj.kind = Json::Kind::object;
        while (pos_ < lines_.size() && lines_[pos_].indent == indent && !seq_item(lines_[pos_].text)) {
            const Line line = lines_[pos_];
            auto colon = key_colon(line.text);
            if (!colon) {
                return std::unexpected(at(line) + colon.error());
            }
            if (*colon == std::string_view::npos) {
                return std::unexpected(at(line) + "a line that is no key, in a mapping");
            }
            std::string_view k(line.text.data(), *colon);
            while (!k.empty() && k.back() == ' ') {
                k.remove_suffix(1);
            }
            auto key = scalar(k, line);
            if (!key || key->kind != Json::Kind::string) {
                return std::unexpected(key ? at(line) + "a key that is not a scalar" : key.error());
            }
            if (std::find(obj.keys.begin(), obj.keys.end(), key->text) != obj.keys.end()) {
                return std::unexpected(at(line) + "the key " + key->text + " twice");
            }
            std::string_view rest = std::string_view(line.text).substr(*colon + 1);
            while (!rest.empty() && rest[0] == ' ') {
                rest.remove_prefix(1);
            }
            ++pos_;
            Json value;
            if (rest.empty() || rest[0] == '#') {
                if (pos_ < lines_.size() &&
                    (lines_[pos_].indent > indent || (lines_[pos_].indent == indent && seq_item(lines_[pos_].text)))) {
                    auto v = block(lines_[pos_].indent);
                    if (!v) {
                        return v;
                    }
                    value = std::move(*v);
                }
            } else {
                auto v = scalar(rest, line);
                if (!v) {
                    return v;
                }
                value = std::move(*v);
                if (pos_ < lines_.size() && lines_[pos_].indent > indent) {
                    return std::unexpected(at(lines_[pos_]) + "a scalar that runs onto another line");
                }
            }
            obj.keys.push_back(key->text);
            obj.values.push_back(std::move(value));
        }
        if (pos_ < lines_.size() && lines_[pos_].indent > indent) {
            return std::unexpected(at(lines_[pos_]) + "indented deeper than the mapping it is in");
        }
        return obj;
    }

    Result sequence(std::size_t indent) {
        Json arr;
        arr.kind = Json::Kind::array;
        while (pos_ < lines_.size() && lines_[pos_].indent == indent && seq_item(lines_[pos_].text)) {
            Line& line = lines_[pos_];
            std::size_t off = 1;
            while (off < line.text.size() && line.text[off] == ' ') {
                ++off;
            }
            const std::string content = line.text.substr(off);
            if (content.empty()) {
                ++pos_;
                Json item;
                if (pos_ < lines_.size() && lines_[pos_].indent > indent) {
                    auto v = block(lines_[pos_].indent);
                    if (!v) {
                        return v;
                    }
                    item = std::move(*v);
                }
                arr.items.push_back(std::move(item));
                continue;
            }
            auto colon = key_colon(content);
            if (!colon) {
                return std::unexpected(at(line) + colon.error());
            }
            if (*colon != std::string_view::npos || seq_item(content)) {
                // `- key: value`: a mapping whose first line is this one,
                // at the column its key starts in.
                line.indent += off;
                line.text = content;
                auto v = block(line.indent);
                if (!v) {
                    return v;
                }
                arr.items.push_back(std::move(*v));
                continue;
            }
            auto v = scalar(content, line);
            if (!v) {
                return v;
            }
            ++pos_;
            if (pos_ < lines_.size() && lines_[pos_].indent > indent) {
                return std::unexpected(at(lines_[pos_]) + "a scalar that runs onto another line");
            }
            arr.items.push_back(std::move(*v));
        }
        if (pos_ < lines_.size() && lines_[pos_].indent > indent) {
            return std::unexpected(at(lines_[pos_]) + "indented deeper than the sequence it is in");
        }
        return arr;
    }

    std::vector<Line> lines_;
    std::size_t pos_ = 0;
};

}  // namespace

std::expected<Json, std::string> parse_yaml(std::string_view text) {
    std::vector<Line> lines;
    bool started = false, ended = false;
    std::size_t number = 0;
    std::size_t p = 0;
    while (p < text.size()) {
        std::size_t e = text.find('\n', p);
        if (e == std::string_view::npos) {
            e = text.size();
        }
        std::string_view raw = text.substr(p, e - p);
        p = e + 1;
        ++number;
        if (!raw.empty() && raw.back() == '\r') {
            raw.remove_suffix(1);
        }
        std::size_t indent = 0;
        while (indent < raw.size() && raw[indent] == ' ') {
            ++indent;
        }
        if (indent < raw.size() && raw[indent] == '\t') {
            return std::unexpected("line " + std::to_string(number) + ": a tab in the indentation");
        }
        std::string_view content = raw.substr(indent);
        while (!content.empty() && (content.back() == ' ' || content.back() == '\t')) {
            content.remove_suffix(1);
        }
        if (content.empty() || content[0] == '#') {
            continue;
        }
        if (ended) {
            return std::unexpected("line " + std::to_string(number) + ": more after the document's end");
        }
        if (indent == 0 && content == "---") {
            if (started || !lines.empty()) {
                return std::unexpected("line " + std::to_string(number) + ": more than one document");
            }
            started = true;
            continue;
        }
        if (indent == 0 && content == "...") {
            ended = true;
            continue;
        }
        if (content.starts_with("%") || content.starts_with("--- ")) {
            return std::unexpected("line " + std::to_string(number) + ": YAML Hydrogen does not read");
        }
        lines.push_back(Line{indent, std::string(content), number});
    }
    Parser parser(std::move(lines));
    return parser.document();
}

}  // namespace hydrogen
