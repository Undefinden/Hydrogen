#pragma once

// A strict JSON reader (RFC 8259) and the string escaping the receipt writer
// uses. Small on purpose: receipts and GitHub's release document are all it
// reads. Numbers are kept as their text; duplicate keys are refused, since a
// document that says two things about one key says nothing certain.

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace hydrogen {

struct Json {
    enum class Kind { null, boolean, number, string, array, object };

    Kind kind = Kind::null;
    bool boolean = false;
    std::string text;               // a string's value, or a number's text
    std::vector<Json> items;        // an array's elements
    std::vector<std::string> keys;  // an object's keys, in document order
    std::vector<Json> values;       // and their values

    // The member named key, or nullptr if there is none or this is no object.
    const Json* get(std::string_view key) const;
    // A string member's value, or nullptr.
    const std::string* get_string(std::string_view key) const;
};

// The document, or why it is not one.
std::expected<Json, std::string> parse_json(std::string_view text);

// s as a JSON string, quotes included, appended to out. Every byte below 0x20
// and DEL are escaped; other bytes pass through, so the receipt's text is
// exactly the bytes it was given.
void append_json_string(std::string& out, std::string_view s);

}  // namespace hydrogen
