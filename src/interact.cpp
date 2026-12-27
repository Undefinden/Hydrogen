#include "hydrogen/interact.hpp"

#include <algorithm>
#include <format>
#include <map>

namespace hydrogen {

namespace {

constexpr std::string_view gutter_blank = "      | ";

// A line as it is shown, and the column each byte of it starts at (one more
// for its end): tabs to the next multiple of 8, a byte that does not print
// as <XX>, a UTF-8 sequence as one column.
struct Shown {
    std::string text;
    std::vector<std::size_t> col;
};

Shown show(std::string_view line) {
    Shown s;
    std::size_t c = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        s.col.push_back(c);
        const auto b = static_cast<unsigned char>(line[i]);
        if (b == '\t') {
            const std::size_t to = (c / 8 + 1) * 8;
            s.text.append(to - c, ' ');
            c = to;
        } else if (b >= 0x20 && b < 0x7F) {
            s.text += line[i];
            ++c;
        } else if (b >= 0xC0 && b < 0xF8) {
            s.text += line[i];
            ++c;
        } else if (b >= 0x80 && b < 0xC0) {
            s.text += line[i];  // continues the character before it
        } else {
            s.text += std::format("<{:02X}>", static_cast<unsigned>(b));
            c += 4;
        }
    }
    s.col.push_back(c);
    return s;
}

struct Line {
    std::size_t begin = 0, end = 0;  // end before the newline (and a CR before it)
    std::size_t next = 0;            // after the newline
    std::uint32_t number = 1;
};

// The line of src that holds off.
Line line_at(std::string_view src, std::size_t off) {
    Line l;
    off = std::min(off, src.size());
    if (off > 0) {
        const std::size_t nl = src.rfind('\n', off - 1);
        l.begin = nl == std::string_view::npos ? 0 : nl + 1;
    }
    l.number = static_cast<std::uint32_t>(std::count(src.begin(), src.begin() + static_cast<std::ptrdiff_t>(l.begin), '\n') + 1);
    std::size_t e = src.find('\n', l.begin);
    l.next = e == std::string_view::npos ? src.size() : e + 1;
    e = e == std::string_view::npos ? src.size() : e;
    if (e > l.begin && src[e - 1] == '\r') {
        --e;
    }
    l.end = e;
    return l;
}

std::string numbered(std::uint32_t number, const std::string& text) {
    return std::format("{:>5} | {}\n", number, text);
}

std::string lower_words(std::string_view s) {
    std::string out;
    bool gap = false;
    for (const char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            gap = !out.empty();
            continue;
        }
        if (gap) {
            out += ' ';
            gap = false;
        }
        out += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }
    return out;
}

bool utf8_valid(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > s.size()) {
            return false;
        }
        std::uint32_t cp = n == 1 ? b : n == 2 ? (b & 0x1F) : n == 3 ? (b & 0x0F) : (b & 0x07);
        for (std::size_t k = 1; k < n; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c >> 6) != 2) {
                return false;
            }
            cp = (cp << 6) | (c & 0x3F);
        }
        const std::uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < least[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += n;
    }
    return true;
}

std::string yaml_quoted(std::string_view s) {
    std::string out = "\"";
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (b < 0x20 || b == 0x7F) {
                    out += std::format("\\u{:04X}", static_cast<unsigned>(b));
                } else {
                    out += ch;
                }
        }
    }
    return out + "\"";
}

}  // namespace

std::string render_place(std::string_view src, std::uint32_t line, std::uint32_t column) {
    const auto off = offset_of(src, line, column);
    if (!off) {
        return {};
    }
    const Line l = line_at(src, *off);
    const Shown s = show(src.substr(l.begin, l.end - l.begin));
    const std::size_t at = std::min(*off - l.begin, s.col.size() - 1);
    return numbered(l.number, s.text) + std::string(gutter_blank) + std::string(s.col[at], ' ') + "^\n";
}

std::string render_fixit(std::string_view src, std::span<const Edit> edits_in, std::size_t max_lines) {
    std::vector<Edit> edits(edits_in.begin(), edits_in.end());
    std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.off < b.off; });
    std::vector<std::string> lines;
    for (const Edit& e : edits) {
        const std::size_t end = std::min<std::size_t>(src.size(), std::size_t{e.off} + e.len);
        Line l = line_at(src, e.off);
        Shown s = show(src.substr(l.begin, l.end - l.begin));
        const auto col_of = [&](std::size_t off) { return s.col[std::min(off - l.begin, s.col.size() - 1)]; };
        const std::size_t c0 = col_of(e.off);
        lines.push_back(numbered(l.number, s.text));
        if (e.len == 0) {
            lines.push_back(std::string(gutter_blank) + std::string(c0, ' ') + "^\n");
        } else {
            const std::size_t c1 = col_of(std::min(end, l.end));
            lines.push_back(std::string(gutter_blank) + std::string(c0, ' ') + "^" +
                            std::string(c1 > c0 + 1 ? c1 - c0 - 1 : 0, '~') + "\n");
            // What it replaces on the lines after.
            while (end > l.next && l.next < src.size()) {
                l = line_at(src, l.next);
                s = show(src.substr(l.begin, l.end - l.begin));
                const std::size_t c = col_of(std::min(end, l.end));
                lines.push_back(numbered(l.number, s.text));
                lines.push_back(std::string(gutter_blank) + std::string(c, '~') + "\n");
            }
        }
        // The new text, from the mark's column.
        std::string_view text = e.text;
        bool first = true;
        while (!text.empty()) {
            std::size_t nl = text.find('\n');
            std::string_view piece = text.substr(0, nl);
            if (!piece.empty() && piece.back() == '\r') {
                piece.remove_suffix(1);
            }
            lines.push_back(std::string(gutter_blank) + std::string(first ? c0 : 0, ' ') + show(piece).text + "\n");
            first = false;
            if (nl == std::string_view::npos) {
                break;
            }
            text.remove_prefix(nl + 1);
        }
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (max_lines != 0 && i == max_lines && lines.size() > max_lines + 1) {
            out += std::string(gutter_blank) + std::format("... {} more lines: type why to see them\n", lines.size() - i);
            break;
        }
        out += lines[i];
    }
    return out;
}

std::string render_record(const RepairRecord& rec, std::size_t number, bool details) {
    const RepairTarget& t = rec.target;
    const std::string where = std::format("{}:{}:{}", t.file, t.line, t.column);
    std::string out = std::format("{}: {}: {} [repair {}]\n", where, t.severity.empty() ? "error" : t.severity,
                                  t.message, number);
    out += render_place(rec.source_before, t.line, t.column);
    out += std::format("{}: note: {} candidate{} tried, {} held", where, rec.generated, rec.generated == 1 ? "" : "s",
                       rec.verified.size());
    if (!rec.verified.empty()) {
        out += "; each keeps every unit that compiled byte-identical";
    }
    out += "\n";
    if (details) {
        for (const auto& [why, n] : rec.rejected) {
            out += std::format("{}: note: {} refused: {}\n", where, n, why);
        }
    }
    for (std::size_t k = 0; k < rec.choice.order.size(); ++k) {
        const VerifiedCandidate& v = rec.verified[rec.choice.order[k]];
        const RepairCandidate& c = v.candidate;
        const std::size_t first = c.edits.empty() ? 0 : c.edits.front().off;
        const Line l = line_at(v.bytes_before, first);
        const std::string revealed = v.unmasked == 0 ? std::string() : std::format(" ({} revealed after it)", v.unmasked);
        out += std::format("{}:{}:{}: note: [{}] {}: {}; errors {} -> {}{}, warnings +{} [hydrogen-repair-{}]\n", c.file,
                           l.number, first - l.begin + 1, k + 1, origin_name(c.origin), c.description,
                           rec.errors_before, v.errors_after, revealed, v.warnings_added, origin_name(c.origin));
        out += render_fixit(v.bytes_before, c.edits, details ? 0 : 12);
    }
    if (rec.choice.ambiguous) {
        out += std::format("{}: note: ambiguous: {}; Hydrogen will not choose between them\n", where, rec.choice.why);
    } else if (rec.choice.order.size() > 1) {
        out += std::format("{}: note: [1] is the one: {}\n", where, rec.choice.why);
    }
    return out;
}

ParsedCommand parse_command(std::string_view line) {
    const std::string w = lower_words(line);
    ParsedCommand p;
    if (w.empty()) {
        p.command = Command::empty;
    } else if (w == "yes" || w == "y") {
        p.command = Command::yes;
    } else if (w == "no" || w == "n") {
        p.command = Command::no;
    } else if (w == "undo") {
        p.command = Command::undo;
    } else if (w == "accept all") {
        p.command = Command::accept_all;
    } else if (w == "diff") {
        p.command = Command::diff;
    } else if (w == "why") {
        p.command = Command::why;
    } else if (w == "list") {
        p.command = Command::list;
    } else if (w == "finish") {
        p.command = Command::finish;
    } else if (w == "quit") {
        p.command = Command::quit;
    } else if (w == "help" || w == "?") {
        p.command = Command::help;
    } else if (w.starts_with("pick")) {
        const std::string_view n = std::string_view(w).substr(4);
        const bool digits = n.size() >= 2 && n.size() <= 4 && n[0] == ' ' && n[1] != '0' &&
                            std::ranges::all_of(n.substr(1), [](char ch) { return ch >= '0' && ch <= '9'; });
        if (digits) {
            p.command = Command::pick;
            for (const char ch : n.substr(1)) {
                p.pick = p.pick * 10 + static_cast<std::size_t>(ch - '0');
            }
        } else {
            p.hint = "pick needs a candidate's number, as in pick 2";
        }
    } else if (std::ranges::all_of(w, [](char ch) { return ch >= '0' && ch <= '9'; })) {
        p.hint = "a number alone does nothing: type pick " + w + " to take candidate " + w;
    } else if (w == "accept" || w == "all" || w == "a") {
        p.hint = "to take every unambiguous repair from here, type accept all";
    } else if (w == "write") {
        p.hint = "write is asked for when the loop ends: type finish to end it";
    }
    return p;
}

WriteAnswer parse_write_answer(std::string_view line) {
    const std::string w = lower_words(line);
    return w == "write" ? WriteAnswer::write : w == "quit" ? WriteAnswer::quit : w.empty() ? WriteAnswer::empty
                                                                                           : WriteAnswer::unknown;
}

std::expected<std::string, std::string> export_fixes_yaml(const std::vector<ExportedFix>& fixes) {
    std::string out = "---\nMainSourceFile:  ''\n";
    if (fixes.empty()) {
        return out + "Diagnostics:     []\n...\n";
    }
    out += "Diagnostics:\n";
    for (const ExportedFix& f : fixes) {
        for (const TidyReplacement& r : f.replacements) {
            if (!utf8_valid(r.text) || !utf8_valid(r.file)) {
                return std::unexpected("a replacement in " + r.file + " is not UTF-8, which the document must be");
            }
        }
        if (!utf8_valid(f.message) || !utf8_valid(f.file) || !utf8_valid(f.name)) {
            return std::unexpected("a diagnostic of " + f.file + " is not UTF-8, which the document must be");
        }
        out += "  - DiagnosticName:  " + yaml_quoted(f.name) + "\n";
        out += "    DiagnosticMessage:\n";
        out += "      Message:         " + yaml_quoted(f.message) + "\n";
        out += "      FilePath:        " + yaml_quoted(f.file) + "\n";
        out += "      FileOffset:      " + std::to_string(f.offset) + "\n";
        if (f.replacements.empty()) {
            out += "      Replacements:    []\n";
        } else {
            out += "      Replacements:\n";
            for (const TidyReplacement& r : f.replacements) {
                out += "        - FilePath:        " + yaml_quoted(r.file) + "\n";
                out += "          Offset:          " + std::to_string(r.offset) + "\n";
                out += "          Length:          " + std::to_string(r.length) + "\n";
                out += "          ReplacementText: " + yaml_quoted(r.text) + "\n";
            }
        }
        out += "    Level:           Error\n";
    }
    return out + "...\n";
}

std::vector<Edit> compose_edits(std::string_view original, const std::vector<std::vector<Edit>>& steps) {
    std::vector<Edit> acc;  // of original, sorted, apart
    for (const std::vector<Edit>& step : steps) {
        std::vector<Edit> sorted = step;
        std::stable_sort(sorted.begin(), sorted.end(), [](const Edit& a, const Edit& b) { return a.off > b.off; });
        for (const Edit& e : sorted) {  // from the end, so the ones before keep their places
            const std::string current = apply_edits(original, acc);
            // Where each replacement so far is in the current text.
            std::vector<std::size_t> at;
            long long delta = 0;
            for (const Edit& a : acc) {
                at.push_back(static_cast<std::size_t>(static_cast<long long>(a.off) + delta));
                delta += static_cast<long long>(a.text.size()) - static_cast<long long>(a.len);
            }
            const std::size_t cs = e.off, ce = std::size_t{e.off} + e.len;
            std::size_t us = cs, ue = ce;
            std::vector<std::size_t> joined;
            for (std::size_t k = 0; k < acc.size(); ++k) {
                const std::size_t ks = at[k], ke = at[k] + acc[k].text.size();
                if (ks <= ce && cs <= ke) {  // touching or overlapping
                    joined.push_back(k);
                    us = std::min(us, ks);
                    ue = std::max(ue, ke);
                }
            }
            // A place of the current text outside every replacement, in the
            // original: back past the replacements that end at or before it.
            const auto outside = [&](std::size_t p) {
                long long d = 0;
                for (std::size_t k = 0; k < acc.size(); ++k) {
                    if (at[k] + acc[k].text.size() <= p) {
                        d += static_cast<long long>(acc[k].text.size()) - static_cast<long long>(acc[k].len);
                    }
                }
                return static_cast<std::size_t>(static_cast<long long>(p) - d);
            };
            // The joined replacements are neighbours; the span starts at the
            // first one's start when it starts first, and ends likewise.
            const std::size_t os = !joined.empty() && at[joined.front()] <= cs ? acc[joined.front()].off : outside(cs);
            const std::size_t oe = !joined.empty() && at[joined.back()] + acc[joined.back()].text.size() >= ce
                                       ? std::size_t{acc[joined.back()].off} + acc[joined.back()].len
                                       : outside(ce);
            Edit merged{static_cast<std::uint32_t>(os), static_cast<std::uint32_t>(oe - os),
                        current.substr(us, cs - us) + e.text + current.substr(ce, ue - ce)};
            for (auto k = joined.rbegin(); k != joined.rend(); ++k) {
                acc.erase(acc.begin() + static_cast<std::ptrdiff_t>(*k));
            }
            acc.insert(std::upper_bound(acc.begin(), acc.end(), merged,
                                        [](const Edit& a, const Edit& b) { return a.off < b.off; }),
                       merged);
        }
    }
    // An edit that changes nothing is left out.
    std::erase_if(acc, [&](const Edit& a) { return original.substr(a.off, a.len) == a.text; });
    return acc;
}

}  // namespace hydrogen
