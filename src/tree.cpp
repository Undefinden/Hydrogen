#include "hydrogen/tree.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace hydrogen {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string join(const std::vector<std::string>& parts) {
    std::string out;
    for (const std::string& p : parts) {
        if (!out.empty()) {
            out += '/';
        }
        out += p;
    }
    return out;
}

// The tree as directories and their entries.
class Listing {
public:
    explicit Listing(std::span<const std::string> paths) {
        for (const std::string& p : paths) {
            files_.insert(p);
            std::string dir;
            std::size_t start = 0;
            while (true) {
                const std::size_t slash = p.find('/', start);
                const std::string name = p.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
                children_[dir].insert(name);
                if (slash == std::string::npos) {
                    break;
                }
                dir = dir.empty() ? name : dir + "/" + name;
                start = slash + 1;
            }
        }
    }

    bool is_file(const std::string& rel) const { return files_.contains(rel); }

    // The entry of dir named name: itself if it is there in that case, or the
    // one entry named so in another case; nothing if none, or more than one.
    std::optional<std::string> entry(const std::string& dir, std::string_view name) const {
        const auto it = children_.find(dir);
        if (it == children_.end()) {
            return std::nullopt;
        }
        if (it->second.contains(std::string(name))) {
            return std::string(name);
        }
        const std::string want = lower(name);
        std::optional<std::string> found;
        for (const std::string& c : it->second) {
            if (lower(c) == want) {
                if (found) {
                    return std::nullopt;
                }
                found = c;
            }
        }
        return found;
    }

    // Whether some file's path is p, or ends with /p.
    bool ends_somewhere(std::string_view p) const {
        for (const std::string& f : files_) {
            if (f == p || (f.size() > p.size() && f.ends_with(p) && f[f.size() - p.size() - 1] == '/')) {
                return true;
            }
        }
        return false;
    }

private:
    std::set<std::string> files_;
    std::map<std::string, std::set<std::string>> children_;
};

std::string list_others(const std::vector<std::string>& names) {
    std::string out;
    const std::size_t shown = std::min<std::size_t>(names.size(), 5);
    for (std::size_t i = 0; i < shown; ++i) {
        out += (i == 0 ? "" : i + 1 == shown && shown == names.size() ? " and " : ", ") + names[i];
    }
    if (names.size() > shown) {
        out += " and " + std::to_string(names.size() - shown) + " more";
    }
    return out;
}

// HT002 and HT003 on one #include.
std::optional<Finding> include_rule(const TreeFile& file, const IncludeFact& inc, const Listing& listing,
                                    bool case_on, bool slash_on) {
    const std::string_view text = inc.path;
    const bool backslash = text.find('\\') != std::string_view::npos;
    if (text.empty() || text.front() == '/' || text.front() == '\\' || (text.size() >= 2 && text[1] == ':')) {
        return std::nullopt;  // absolute: outside what the tree shows
    }
    // The path's parts, split at either separator.
    std::vector<std::string> parts;
    bool empty_part = false;
    {
        std::size_t start = 0;
        while (true) {
            const std::size_t sep = text.find_first_of("/\\", start);
            parts.emplace_back(text.substr(start, sep == std::string_view::npos ? std::string_view::npos : sep - start));
            empty_part = empty_part || parts.back().empty();
            if (sep == std::string_view::npos) {
                break;
            }
            start = sep + 1;
        }
    }
    const std::string as_written = std::string(text);
    const auto report_slash = [&](std::string why) -> std::optional<Finding> {
        if (!backslash || !slash_on) {
            return std::nullopt;
        }
        return Finding{"HT003", as_written, inc.line,
                       "#include \"" + as_written + "\" uses backslashes, which only some compilers read as separators",
                       {}, std::move(why)};
    };
    if (empty_part) {
        return report_slash("the path has an empty part, so which file it names is not certain");
    }
    // Resolved from the includer's directory, part by part, each in the case
    // the tree has it.
    std::vector<std::string> dir;
    {
        std::size_t start = 0;
        const std::string& rel = file.rel;
        while (true) {
            const std::size_t slash = rel.find('/', start);
            if (slash == std::string::npos) {
                break;
            }
            dir.push_back(rel.substr(start, slash - start));
            start = slash + 1;
        }
    }
    std::vector<std::string> actual;   // each part as the tree spells it
    bool other_case = false;
    for (const std::string& part : parts) {
        if (part == ".") {
            actual.push_back(part);
            continue;
        }
        if (part == "..") {
            if (dir.empty()) {
                return report_slash("the file it names is outside the tree checked");
            }
            dir.pop_back();
            actual.push_back(part);
            continue;
        }
        const auto e = listing.entry(join(dir), part);
        if (!e) {
            return report_slash("the file it names is not beside the including file, so the path to put instead is "
                                "not known");
        }
        other_case = other_case || *e != part;
        actual.push_back(*e);
        dir.push_back(*e);
    }
    if (!listing.is_file(join(dir))) {
        return report_slash("it names a directory, not a file");
    }
    const bool fix_case = other_case && case_on;
    const bool fix_slash = backslash && slash_on;
    if (!fix_case && !fix_slash) {
        return std::nullopt;
    }
    // The path again, each part in the tree's case if HT002 is on, each
    // separator `/` if HT003 is.
    std::string now;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            const std::size_t sep_at = now.size();
            now += fix_slash ? '/' : text[sep_at];
        }
        now += fix_case ? actual[i] : parts[i];
    }
    const std::string rule = fix_case && fix_slash ? "HT002,HT003" : fix_case ? "HT002" : "HT003";
    std::string message;
    if (fix_case) {
        message = "#include \"" + as_written + "\" names " + join(dir) +
                  " in another case: it is found only where file names ignore case";
    }
    if (fix_slash) {
        message += (message.empty() ? "#include \"" + as_written + "\" uses" : ", and uses") +
                   std::string(" backslashes, which only some compilers read as separators");
    }
    Finding f{rule, as_written, inc.line, message, {}, {}};
    std::string slashed = as_written;
    std::replace(slashed.begin(), slashed.end(), '\\', '/');
    if (fix_case && listing.ends_somewhere(slashed)) {
        f.no_fix = "another file in the tree has this path in this case, which a case-sensitive build may reach "
                   "through an -I directory instead";
    } else if (changes_trigraphs(file.src, std::vector<Edit>{Edit{inc.off, inc.len, now}})) {
        f.no_fix = "the fix would make or break a trigraph, ?? and one of = / ' ( ) ! < > -, which C before C23 replaces";
    } else {
        f.fix.push_back(Edit{inc.off, inc.len, now});

    }
    return f;
}

}  // namespace

std::vector<std::vector<Finding>> tree_rules(std::span<const TreeFile> files, std::span<const std::string> paths,
                                             const Options& options) {
    const auto on = [&](std::string_view rule) { return !options.disabled.contains(std::string(rule)); };
    std::vector<std::vector<Finding>> out(files.size());

    // HT001: headers that share an include guard.
    if (on("HT001")) {
        std::map<std::string, std::vector<std::size_t>> by_guard;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (files[i].kind == FileKind::header && !files[i].analysis->guard.empty()) {
                by_guard[files[i].analysis->guard].push_back(i);
            }
        }
        for (const auto& [guard, group] : by_guard) {
            if (group.size() < 2) {
                continue;
            }
            // Byte-identical copies (libstdc++ installs gthr-default.h as a
            // copy of gthr-posix.h) lose nothing by sharing a guard: only
            // headers that differ are named.
            for (const std::size_t i : group) {
                std::vector<std::string> others;
                for (const std::size_t k : group) {
                    if (k != i && files[k].src != files[i].src) {
                        others.push_back(files[k].rel);
                    }
                }
                if (others.empty()) {
                    continue;
                }
                out[i].push_back(Finding{"HT001", guard, files[i].analysis->guard_line,
                                         "the include guard " + guard + " is also the guard of " + list_others(others) +
                                             ": whichever is included second comes out empty",
                                         {}, "which header to rename, and to what, is the writer's to say"});
            }
        }
    }

    // HT002 and HT003: quoted #includes resolved beside their includer.
    const bool case_on = on("HT002");
    const bool slash_on = on("HT003");
    if (case_on || slash_on) {
        const Listing listing(paths);
        for (std::size_t i = 0; i < files.size(); ++i) {
            for (const IncludeFact& inc : files[i].analysis->includes) {
                if (auto f = include_rule(files[i], inc, listing, case_on, slash_on)) {
                    out[i].push_back(std::move(*f));
                }
            }
        }
    }
    for (std::vector<Finding>& v : out) {
        std::stable_sort(v.begin(), v.end(), [](const Finding& a, const Finding& b) { return a.line < b.line; });
    }
    return out;
}

}  // namespace hydrogen
