#include "hydrogen/json.hpp"

#include <cstdint>

namespace hydrogen {

const Json* Json::get(std::string_view key) const {
    if (kind != Kind::object) {
        return nullptr;
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == key) {
            return &values[i];
        }
    }
    return nullptr;
}

const std::string* Json::get_string(std::string_view key) const {
    const Json* v = get(key);
    if (v == nullptr || v->kind != Kind::string) {
        return nullptr;
    }
    return &v->text;
}

namespace {

constexpr int max_depth = 64;

class Parser {
public:
    explicit Parser(std::string_view s) : s_(s) {}

    std::expected<Json, std::string> document() {
        Json v;
        if (auto r = value(v, 0); !r) {
            return std::unexpected(r.error());
        }
        skip_ws();
        if (i_ != s_.size()) {
            return std::unexpected(where("text after the document"));
        }
        return v;
    }

private:
    std::string where(std::string_view what) const { return std::string(what) + " at byte " + std::to_string(i_); }

    void skip_ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) {
            ++i_;
        }
    }

    bool literal(std::string_view word) {
        if (s_.substr(i_, word.size()) == word) {
            i_ += word.size();
            return true;
        }
        return false;
    }

    std::expected<void, std::string> value(Json& v, int depth) {
        if (depth >= max_depth) {
            return std::unexpected(where("nesting deeper than 64"));
        }
        skip_ws();
        if (i_ >= s_.size()) {
            return std::unexpected(where("the document ends where a value should be"));
        }
        const char c = s_[i_];
        if (c == '{') {
            return object(v, depth);
        }
        if (c == '[') {
            return array(v, depth);
        }
        if (c == '"') {
            v.kind = Json::Kind::string;
            return string(v.text);
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return number(v);
        }
        if (literal("true")) {
            v.kind = Json::Kind::boolean;
            v.boolean = true;
            return {};
        }
        if (literal("false")) {
            v.kind = Json::Kind::boolean;
            v.boolean = false;
            return {};
        }
        if (literal("null")) {
            v.kind = Json::Kind::null;
            return {};
        }
        return std::unexpected(where("no value"));
    }

    std::expected<void, std::string> object(Json& v, int depth) {
        v.kind = Json::Kind::object;
        ++i_;
        skip_ws();
        if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            return {};
        }
        while (true) {
            skip_ws();
            if (i_ >= s_.size() || s_[i_] != '"') {
                return std::unexpected(where("an object key that is not a string"));
            }
            std::string key;
            if (auto r = string(key); !r) {
                return r;
            }
            if (v.get(key) != nullptr) {
                return std::unexpected(where("a key given twice"));
            }
            skip_ws();
            if (i_ >= s_.size() || s_[i_] != ':') {
                return std::unexpected(where("no ':' after a key"));
            }
            ++i_;
            Json member;
            if (auto r = value(member, depth + 1); !r) {
                return r;
            }
            v.keys.push_back(std::move(key));
            v.values.push_back(std::move(member));
            skip_ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                return {};
            }
            return std::unexpected(where("an object that does not continue or close"));
        }
    }

    std::expected<void, std::string> array(Json& v, int depth) {
        v.kind = Json::Kind::array;
        ++i_;
        skip_ws();
        if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            return {};
        }
        while (true) {
            Json item;
            if (auto r = value(item, depth + 1); !r) {
                return r;
            }
            v.items.push_back(std::move(item));
            skip_ws();
            if (i_ < s_.size() && s_[i_] == ',') {
                ++i_;
                continue;
            }
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                return {};
            }
            return std::unexpected(where("an array that does not continue or close"));
        }
    }

    static int hexval(char c) {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    }

    std::expected<std::uint32_t, std::string> hex4() {
        if (i_ + 4 > s_.size()) {
            return std::unexpected(where("a \\u escape cut short"));
        }
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const int d = hexval(s_[i_ + static_cast<std::size_t>(k)]);
            if (d < 0) {
                return std::unexpected(where("a \\u escape that is not hex"));
            }
            v = v * 16 + static_cast<std::uint32_t>(d);
        }
        i_ += 4;
        return v;
    }

    static void utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    std::expected<void, std::string> string(std::string& out) {
        ++i_;
        while (true) {
            if (i_ >= s_.size()) {
                return std::unexpected(where("a string that never ends"));
            }
            const auto c = static_cast<unsigned char>(s_[i_]);
            if (c == '"') {
                ++i_;
                return {};
            }
            if (c < 0x20) {
                return std::unexpected(where("a control character in a string"));
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                ++i_;
                continue;
            }
            ++i_;
            if (i_ >= s_.size()) {
                return std::unexpected(where("an escape cut short"));
            }
            const char e = s_[i_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    auto hi = hex4();
                    if (!hi) {
                        return std::unexpected(hi.error());
                    }
                    std::uint32_t cp = *hi;
                    if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return std::unexpected(where("a lone low surrogate"));
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (s_.substr(i_, 2) != "\\u") {
                            return std::unexpected(where("a high surrogate with no low one"));
                        }
                        i_ += 2;
                        auto lo = hex4();
                        if (!lo) {
                            return std::unexpected(lo.error());
                        }
                        if (*lo < 0xDC00 || *lo > 0xDFFF) {
                            return std::unexpected(where("a high surrogate with no low one"));
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (*lo - 0xDC00);
                    }
                    utf8(out, cp);
                    break;
                }
                default:
                    return std::unexpected(where("an escape JSON does not have"));
            }
        }
    }

    std::expected<void, std::string> number(Json& v) {
        const std::size_t start = i_;
        auto digit = [&](std::size_t k) { return k < s_.size() && s_[k] >= '0' && s_[k] <= '9'; };
        if (s_[i_] == '-') {
            ++i_;
        }
        if (!digit(i_)) {
            return std::unexpected(where("a number with no digits"));
        }
        if (s_[i_] == '0') {
            ++i_;
        } else {
            while (digit(i_)) {
                ++i_;
            }
        }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            if (!digit(i_)) {
                return std::unexpected(where("a fraction with no digits"));
            }
            while (digit(i_)) {
                ++i_;
            }
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) {
                ++i_;
            }
            if (!digit(i_)) {
                return std::unexpected(where("an exponent with no digits"));
            }
            while (digit(i_)) {
                ++i_;
            }
        }
        v.kind = Json::Kind::number;
        v.text = std::string(s_.substr(start, i_ - start));
        return {};
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

}  // namespace

std::expected<Json, std::string> parse_json(std::string_view text) {
    return Parser(text).document();
}

void append_json_string(std::string& out, std::string_view s) {
    static constexpr char digits[] = "0123456789abcdef";
    out.push_back('"');
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    out += "\\u00";
                    out.push_back(digits[c >> 4]);
                    out.push_back(digits[c & 15]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

}  // namespace hydrogen
