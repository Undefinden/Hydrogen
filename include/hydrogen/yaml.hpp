#pragma once

// The part of YAML that clang-tidy's --export-fixes writes, read into the
// same Json tree as the JSON reader gives -- and nothing more, refused
// rather than guessed at:
//   - one document, with `---` and `...` around it or not;
//   - block mappings (`key: value`, `key:` and a deeper block);
//   - block sequences (`- value`, `- key: value` opening a mapping, `-` and a
//     deeper block), indented under their key or level with it;
//   - scalars: plain, 'single-quoted' ('' is a quote), "double-quoted" (the
//     escapes \\ \" \/ \0 \a \b \t \n \v \f \r \e \x.. \u.... \U........),
//     and the empty flow collections [] and {};
//   - comments on lines of their own, and after a plain scalar.
// Anchors, aliases, tags, block scalars (| >), flow collections with
// anything in them, multi-line scalars and tabs in indentation are refused.
// Every scalar is a Json string: the reader does not decide what is a number.

#include <expected>
#include <string>
#include <string_view>

#include "hydrogen/json.hpp"

namespace hydrogen {

std::expected<Json, std::string> parse_yaml(std::string_view text);

}  // namespace hydrogen
