#pragma once

// The tree rules: what no one file shows, read over every file a check
// covers. No build is needed: only the files and their names.
//
//   HT001 shared-guard       two or more headers with one include guard (as
//                            HG002 defines one). Whichever is read second
//                            comes out empty, and no compiler says so: it is
//                            not an error. No fix: which header should be
//                            renamed, and to what, is the writer's to say;
//                            headers that share one on purpose (one of two
//                            platform versions, say) carry a marker,
//                            `hydrogen:` `allow HT001`.
//   HT002 include-case       `#include "a/Foo.h"` where the file beside the
//                            includer is a/foo.h: found where file names
//                            ignore case, and not where they do not. Fix: the
//                            path in the file's own case -- none when the
//                            path as written names another file in the tree,
//                            which a case-sensitive build may reach through
//                            an -I directory instead.
//   HT003 include-backslash  `#include "a\b.h"`: a backslash in a header name
//                            is conditionally-supported in C++ and undefined
//                            in C. Fix: `/` for each `\` -- when the file is
//                            found beside the includer, so the path is known
//                            to name it.
//   A quoted #include is resolved only from the includer's own directory, the
//   first place every compiler looks; where -I directories lead is the
//   build's, and a path not found there is no finding (HT003 aside, which is
//   about the bytes). Absolute paths and paths with an empty part (`a//b.h`)
//   are left alone.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hydrogen/engine.hpp"

namespace hydrogen {

struct TreeFile {
    std::string rel;            // relative to the root checked, forward slashes
    FileKind kind;
    std::string_view src;
    const Analysis* analysis;   // the engine's, for its facts
};

// The tree rules' findings for each file, in the order of files, before any
// marker is applied (add_finding does that). paths holds every regular file
// under the root, of any kind, relative with forward slashes: where an
// #include may lead.
std::vector<std::vector<Finding>> tree_rules(std::span<const TreeFile> files, std::span<const std::string> paths,
                                             const Options& options);

}  // namespace hydrogen
