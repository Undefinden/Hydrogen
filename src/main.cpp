// hydrogen -- a strict, deterministic gatekeeper for C and C++ header guards
// and macro hygiene.
//
//   hydrogen check <path> [--no-input | --prompt] [--disable <RULE>]...
//   hydrogen verify <receipt>
//   hydrogen update [--check]
//   hydrogen rules
//   hydrogen version
//
// Exit codes: 0 clean; 1 there were findings and every one was fixed by an
// accepted change; 2 refused, unproven, or a finding left unresolved; 3 an
// I/O error or a usage error.

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <print>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "hydrogen/decision.hpp"
#include "hydrogen/engine.hpp"
#include "hydrogen/interact.hpp"
#include "hydrogen/json.hpp"
#include "hydrogen/error.hpp"
#include "hydrogen/platform.hpp"
#include "hydrogen/receipt.hpp"
#include "hydrogen/repair.hpp"
#include "hydrogen/sha256.hpp"
#include "hydrogen/build.hpp"
#include "hydrogen/tree.hpp"
#include "hydrogen/updater.hpp"

namespace fs = std::filesystem;
using namespace hydrogen;

namespace {

constexpr std::size_t source_limit = std::size_t{64} << 20;   // bytes of one file Hydrogen reads
constexpr std::size_t receipt_limit = std::size_t{16} << 20;

constexpr std::string_view usage_text =
    "usage:\n"
    "  hydrogen check <path> [--no-input | --prompt] [--all-branches] [--build <compile_commands> [--tidy[=<clang-tidy>]]]\n"
    "                        [--disable <RULE>]...\n"
    "  hydrogen repair <dir> --build <compile_commands> [--fix | --fix=best | --no-input | --prompt]\n"
    "                        [--export-fixes=<file>] [--candidates=<n>] [--max-rounds=<n>]\n"
    "  hydrogen undo <dir>\n"
    "  hydrogen verify <receipt>\n"
    "  hydrogen update [--check]\n"
    "  hydrogen rules\n"
    "  hydrogen version\n";

int usage(std::string_view why) {
    std::print(stderr, "hydrogen: {}\n{}", why, usage_text);
    return static_cast<int>(Exit::io);
}

int fail(const Error& e) {
    std::print(stderr, "hydrogen: {}\n", e.message);
    return static_cast<int>(e.code);
}

struct Target {
    fs::path path;   // as it is opened
    std::string rel; // as it is recorded: relative to the receipt, forward slashes
    FileKind kind;
};

// The files a check reads, in byte order of their recorded paths. A
// directory is walked without following links; links and .git are passed by.
// paths gets every regular file there, of any kind, for the tree rules: for
// one file, the files beside it.
std::expected<std::vector<Target>, Error> collect(const fs::path& root, bool is_dir, std::vector<std::string>& paths) {
    std::vector<Target> out;
    if (!is_dir) {
        std::error_code dec;
        const fs::path parent = root.parent_path().empty() ? fs::path(".") : root.parent_path();
        for (fs::directory_iterator d(parent, dec), end; !dec && d != end; d.increment(dec)) {
            std::error_code fec;
            if (!is_link(d->path()) && d->is_regular_file(fec)) {
                paths.push_back(display_path(d->path().filename()));
            }
        }
        std::sort(paths.begin(), paths.end());
        const FileKind k = file_kind(display_path(root.filename()));
        if (k == FileKind::other) {
            return std::unexpected(io_error(display_path(root) + " is not a C or C++ file Hydrogen reads"));
        }
        out.push_back(Target{root, display_path(root.filename()), k});
        return out;
    }
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec);
    if (ec) {
        return std::unexpected(io_error("cannot walk " + display_path(root) + ": " + ec.message()));
    }
    for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            return std::unexpected(io_error("cannot walk " + display_path(root) + ": " + ec.message()));
        }
        const fs::directory_entry& e = *it;
        if (is_link(e.path())) {
            // Not followed, file or directory: a junction to a parent would
            // make the walk endless, and a link's target is another tree.
            it.disable_recursion_pending();
            continue;
        }
        if (e.is_directory(ec)) {
            if (e.path().filename() == ".git" || e.path().filename() == ".hydrogen-undo") {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!e.is_regular_file(ec)) {
            continue;
        }
        paths.push_back(display_path(e.path().lexically_relative(root)));
        const FileKind k = file_kind(display_path(e.path().filename()));
        if (k == FileKind::other) {
            continue;
        }
        out.push_back(Target{e.path(), display_path(e.path().lexically_relative(root)), k});
    }
    std::sort(paths.begin(), paths.end());
    std::sort(out.begin(), out.end(), [](const Target& a, const Target& b) { return a.rel < b.rel; });
    return out;
}

// A finding of the compiler's or clang-tidy's: the build, not the token
// structure, holds its fix, and after a fix its findings may be fewer.
bool from_oracle(std::string_view rule) { return rule.starts_with("HC") || rule.starts_with("HX"); }

// The rule, key pairs of a set of findings, counted: what a fix's
// verification compares.
std::map<std::pair<std::string, std::string>, int> tally(const std::vector<Finding>& findings,
                                                         const std::vector<bool>& skip) {
    std::map<std::pair<std::string, std::string>, int> t;
    for (std::size_t i = 0; i < findings.size(); ++i) {
        if (!skip.empty() && skip[i]) {
            continue;
        }
        ++t[{findings[i].rule, findings[i].key}];
    }
    return t;
}

// One file of a check: its bytes, what was found, what was decided.
struct Work {
    Target t;
    std::string src;
    Analysis analysis;                  // the engine's findings and the tree rules'
    Analysis engine;                    // the engine's alone, for analysing the tree again
    std::vector<std::string> decisions; // one per finding
    std::vector<bool> taken;            // one per finding: its fix is applied
    std::vector<Edit> edits;            // of the findings taken, in order
    std::string final_bytes;
};

// Whether an edit touches bytes another one does: a fix is applied only if it
// overlaps no fix already accepted in the file.
bool overlaps(const std::vector<Edit>& accepted, const std::vector<Edit>& fix) {
    for (const Edit& a : accepted) {
        for (const Edit& b : fix) {
            const std::uint64_t a0 = a.off, a1 = std::uint64_t{a.off} + a.len;
            const std::uint64_t b0 = b.off, b1 = std::uint64_t{b.off} + b.len;
            if ((a.len > 0 && b.len > 0 && a0 < b1 && b0 < a1) || (a.len > 0 && b.len == 0 && a0 < b0 && b0 < a1) ||
                (b.len > 0 && a.len == 0 && b0 < a0 && a0 < b1) || (a.len == 0 && b.len == 0 && a0 == b0)) {
                return true;
            }
        }
    }
    return false;
}

// The tree rules' findings added to each file's.
void add_tree_findings(std::vector<Work>& work, const std::vector<std::string>& paths, const Options& options) {
    std::vector<TreeFile> files;
    files.reserve(work.size());
    for (const Work& w : work) {
        files.push_back(TreeFile{w.t.rel, w.t.kind, w.src, &w.analysis});
    }
    auto found = tree_rules(files, paths, options);
    for (std::size_t i = 0; i < work.size(); ++i) {
        for (Finding& f : found[i]) {
            add_finding(work[i].analysis, std::move(f));
        }
    }
}

int check(std::span<const std::string_view> args) {
    std::string_view target_arg;
    std::string_view build_arg;
    std::optional<std::string> tidy_arg;
    bool no_input = false;
    bool prompt = false;
    Options options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--no-input") {
            no_input = true;
        } else if (a == "--prompt") {
            prompt = true;
        } else if (a == "--all-branches") {
            options.all_branches = true;
        } else if (a == "--build") {
            if (i + 1 >= args.size()) {
                return usage("--build needs a compilation database, or the directory that holds one");
            }
            build_arg = args[++i];
        } else if (a == "--tidy") {
            tidy_arg = "clang-tidy";
        } else if (a.starts_with("--tidy=")) {
            if (a.size() == 7) {
                return usage("--tidy= needs the clang-tidy to run");
            }
            tidy_arg = std::string(a.substr(7));
        } else if (a == "--disable") {
            if (i + 1 >= args.size()) {
                return usage("--disable needs a rule");
            }
            const std::string_view rule = args[++i];
            const auto rules = all_rules();
            if (std::find(rules.begin(), rules.end(), rule) == rules.end()) {
                return usage("no rule " + std::string(rule) + " (see hydrogen rules)");
            }
            options.disabled.insert(std::string(rule));
        } else if (a.starts_with("--")) {
            return usage("no option " + std::string(a));
        } else if (target_arg.empty()) {
            target_arg = a;
        } else {
            return usage("check takes one path");
        }
    }
    if (target_arg.empty()) {
        return usage("check needs a path");
    }
    if (no_input && prompt) {
        return usage("--no-input and --prompt say opposite things");
    }
    const fs::path root = utf8_path(target_arg);
    std::error_code ec;
    const auto status = fs::status(root, ec);
    if (ec || !fs::exists(status)) {
        return fail(io_error("no such file or directory: " + std::string(target_arg)));
    }
    const bool is_dir = fs::is_directory(status);
    if (tidy_arg && build_arg.empty()) {
        return usage("--tidy needs --build: clang-tidy reads the build's compilation database");
    }
    if (!build_arg.empty() && !is_dir) {
        return usage("--build checks a directory: the tree its units are built from");
    }
    std::vector<std::string> paths;
    auto targets = collect(root, is_dir, paths);
    if (!targets) {
        return fail(targets.error());
    }
    fs::path receipt_dir = is_dir ? root : root.parent_path();
    if (receipt_dir.empty()) {
        receipt_dir = ".";
    }
    const fs::path receipt_path = receipt_dir / receipt_name;

    Receipt receipt;
    receipt.version = HYDROGEN_VERSION;
    receipt.target = std::string(target_arg);
    receipt.disabled = options.disabled;
    receipt.all_branches = options.all_branches;

    const bool prompting = prompt || (!no_input && stdin_is_terminal());
    DecisionManager decide(std::cin, std::cout, prompting);
    std::size_t total = 0, applied = 0, suppressed = 0;
    std::vector<Work> work;

    // What the receipt says of each file read so far: written last, or when
    // a run is refused, with the bytes as the run leaves them.
    auto record_files = [&](bool written) {
        receipt.files.clear();
        for (const Work& w : work) {
            ReceiptFile rf;
            rf.path = w.t.rel;
            for (std::size_t i = 0; i < w.analysis.findings.size(); ++i) {
                const Finding& f = w.analysis.findings[i];
                rf.findings.push_back(ReceiptFinding{f.rule, f.key, f.line, f.message,
                                                     i < w.decisions.size() ? w.decisions[i] : "not-asked",
                                                     f.fix.empty() ? "report" : f.repair.empty() ? "fix" : "repair"});
            }
            for (const Finding& f : w.analysis.suppressed) {
                rf.findings.push_back(ReceiptFinding{f.rule, f.key, f.line, f.message, "suppressed", "report"});
            }
            const bool all_taken = written && std::all_of(w.taken.begin(), w.taken.end(), [](bool b) { return b; });
            rf.status = w.analysis.findings.empty() ? "clean" : all_taken ? "resolved" : "unresolved";
            rf.sha256 = sha256_hex(written ? w.final_bytes : w.src);
            receipt.files.push_back(std::move(rf));
        }
    };
    auto seal = [&](Exit code, std::string outcome) {
        receipt.outcome = std::move(outcome);
        receipt.exit_code = static_cast<int>(code);
        if (auto w = write_receipt(receipt_path, receipt); !w) {
            return fail(w.error());
        }
        std::print("hydrogen: {}: {} file{}, {} finding{}, {} fixed, {} allowed by markers; receipt {}\n",
                   receipt.outcome, receipt.files.size(), receipt.files.size() == 1 ? "" : "s", total,
                   total == 1 ? "" : "s", applied, suppressed, display_path(receipt_path));
        return static_cast<int>(code);
    };
    auto refuse_run = [&](const std::string& file, std::uint32_t line, const std::string& reason) {
        std::print("{}:{}: refused: {}\n", file, line, reason);
        receipt.refusal_file = file;
        receipt.refusal_line = line;
        receipt.refusal_reason = reason;
        record_files(false);
        applied = 0;
        return seal(Exit::refused, "refused");
    };

    // 0. With --build: the database read, the compiler asked, the shadow tree
    //    made. A build directory inside the tree is not checked: its files
    //    are the build's, not the project's, and are not in the copy.
    std::unique_ptr<Build> build;
    std::vector<UnitResult> before_units;
    std::vector<TidyResult> before_tidy;
    if (!build_arg.empty()) {
        auto b = Build::open(root, utf8_path(build_arg));
        if (!b) {
            if (b.error().code == Exit::refused) {
                return refuse_run("(build)", 0, b.error().message);
            }
            return fail(b.error());
        }
        build = std::move(*b);
        if (build->build_dir_inside()) {
            const auto inside = [&](const std::string& rel) { return path_inside(root / utf8_path(rel), build->build_dir()); };
            std::erase_if(*targets, [&](const Target& t) { return inside(t.rel); });
            std::erase_if(paths, inside);
        }
        receipt.build = ReceiptBuild{build->compile_commands_path(),
                                     build->toolchain().kind == CompilerKind::clang ? "clang" : "gcc",
                                     build->toolchain().version, build->toolchain().target, "", {}};
        if (tidy_arg) {
            auto v = build->open_tidy(*tidy_arg);
            if (!v) {
                if (v.error().code == Exit::refused) {
                    return refuse_run("(build)", 0, v.error().message);
                }
                return fail(v.error());
            }
            receipt.build->tidy = *v;
        }
    }

    // 1. Every file read and analysed, then the rules over the tree. A file
    //    no rule can read refuses the run before anything is asked.
    work.reserve(targets->size());
    for (const Target& t : *targets) {
        auto src = read_file(t.path, source_limit);
        if (!src) {
            if (src.error().code == Exit::refused) {
                return refuse_run(t.rel, 0, src.error().message);
            }
            return fail(src.error());
        }
        auto analysis = analyze(t.kind, *src, options);
        if (!analysis) {
            return refuse_run(t.rel, analysis.error().line, analysis.error().reason);
        }
        Analysis engine = *analysis;
        work.push_back(Work{t, std::move(*src), std::move(*analysis), std::move(engine), {}, {}, {}, {}});
    }
    add_tree_findings(work, paths, options);

    // 1b. With --build: every unit compiled in the shadow tree, and each
    //     compiler diagnostic in a checked file made a finding.
    auto sources_of = [&](bool final_bytes) {
        std::map<std::string, std::string> s;
        for (const Work& w : work) {
            s[w.t.rel] = final_bytes ? w.final_bytes : w.src;
        }
        return s;
    };
    auto add_build_findings = [&](std::vector<Work>& into, BuildSummary& summary) {
        for (BuildFinding& bf : summary.findings) {
            for (Work& w : into) {
                if (w.t.rel == bf.file) {
                    add_finding(w.analysis, std::move(bf.finding));
                    break;
                }
            }
        }
    };
    if (build) {
        auto units = build->compile();
        if (!units) {
            if (units.error().code == Exit::refused) {
                return refuse_run("(build)", 0, units.error().message);
            }
            return fail(units.error());
        }
        before_units = std::move(*units);
        BuildSummary summary = build->summarize(before_units, sources_of(false), options.disabled);
        std::print("hydrogen: built {} unit{} with {} ({}): {} compiled, {} failed; {} warning{} without a fix-it, not "
                   "judged\n",
                   build->units(), build->units() == 1 ? "" : "s", build->toolchain().version,
                   build->toolchain().target, summary.compiled, summary.failed, summary.unjudged_warnings,
                   summary.unjudged_warnings == 1 ? "" : "s");
        for (std::size_t i = 0; i < summary.outside.size() && i < 50; ++i) {
            std::print("  outside the check: {}\n", summary.outside[i]);
        }
        if (summary.outside.size() > 50) {
            std::print("  outside the check: and {} more\n", summary.outside.size() - 50);
        }
        if (!summary.refusals.empty()) {
            return refuse_run("(build)", 0, summary.refusals.front());
        }
        add_build_findings(work, summary);
        for (std::size_t i = 0; i < before_units.size(); ++i) {
            receipt.build->units.push_back(ReceiptUnit{before_units[i].file,
                                                       before_units[i].compiled ? before_units[i].object_sha256
                                                                                : "failed",
                                                       "not-built"});
        }
    }

    // 1c. With --tidy: clang-tidy over every unit, and each diagnostic of a
    //     check that carries its own fix, in a checked file, made a finding.
    const auto show_outside = [](const std::vector<std::string>& outside) {
        for (std::size_t i = 0; i < outside.size() && i < 50; ++i) {
            std::print("  outside the check: {}\n", outside[i]);
        }
        if (outside.size() > 50) {
            std::print("  outside the check: and {} more\n", outside.size() - 50);
        }
    };
    if (build && tidy_arg) {
        auto t = build->tidy();
        if (!t) {
            if (t.error().code == Exit::refused) {
                return refuse_run("(build)", 0, t.error().message);
            }
            return fail(t.error());
        }
        before_tidy = std::move(*t);
        BuildSummary ts = build->summarize_tidy(before_tidy, before_units, sources_of(false), options.disabled);
        std::print("hydrogen: clang-tidy ({}) read {} unit{}, {} with an error; {} diagnostic{} without a fix, not "
                   "judged; {} left to the compiler\n",
                   receipt.build->tidy, build->units(), build->units() == 1 ? "" : "s", ts.tidy_errors,
                   ts.unjudged_warnings, ts.unjudged_warnings == 1 ? "" : "s", ts.left_to_compiler);
        show_outside(ts.outside);
        if (!ts.refusals.empty()) {
            return refuse_run("(build)", 0, ts.refusals.front());
        }
        add_build_findings(work, ts);
    }

    // 2. Each finding shown, and each fix asked about, file by file.
    for (Work& w : work) {
        const std::vector<Finding>& findings = w.analysis.findings;
        w.taken.assign(findings.size(), false);
        for (std::size_t i = 0; i < findings.size(); ++i) {
            const Finding& f = findings[i];
            ++total;
            std::print("{}:{}: {} {}\n", w.t.rel, f.line, f.rule, f.message);
            if (f.fix.empty()) {
                std::print("  no fix: {}\n", f.no_fix);
                w.decisions.push_back("no-fix");
                continue;
            }
            if (overlaps(w.edits, f.fix)) {
                std::print("  no fix: its change overlaps one already accepted in this file\n");
                w.decisions.push_back("no-fix");
                continue;
            }
            std::fputs(render_diff(w.t.rel, w.src, f.fix).c_str(), stdout);
            std::fflush(stdout);
            const Decision d = decide.ask(!f.repair.empty());
            w.decisions.push_back(decision_name(d));
            if (applies(d)) {
                w.taken[i] = true;
                w.edits.insert(w.edits.end(), f.fix.begin(), f.fix.end());
            }
        }
        // Allowed by a marker: shown and recorded, never asked about, and no
        // part of the file's status.
        for (const Finding& f : w.analysis.suppressed) {
            ++suppressed;
            std::print("{}:{}: {} {} (allowed by a hydrogen: allow marker)\n", w.t.rel, f.line, f.rule, f.message);
        }
        w.final_bytes = w.edits.empty() ? w.src : apply_edits(w.src, w.edits);
    }

    // 3. Every accepted fix verified before any file is written: each has
    //    its rule's shape; each changed file keeps its structure; and every
    //    file, analysed again with the tree rules over the changed tree, has
    //    exactly the findings it had less the ones fixed.
    bool any_change = false;
    for (Work& w : work) {
        if (w.edits.empty()) {
            continue;
        }
        any_change = true;
        for (std::size_t i = 0; i < w.analysis.findings.size(); ++i) {
            if (w.taken[i]) {
                if (auto shape = check_fix_shape(w.analysis.findings[i], w.src); !shape) {
                    return refuse_run(w.t.rel, w.analysis.findings[i].line,
                                      "a fix did not verify: " + shape.error() + "; no file was changed");
                }
            }
        }
        // A compiler's fix or repair changes code tokens: the build, not the
        // token structure, is what holds it (step 3b).
        const bool by_compiler = std::ranges::any_of(std::views::iota(std::size_t{0}, w.analysis.findings.size()),
                                                     [&](std::size_t i) {
                                                         return w.taken[i] && from_oracle(w.analysis.findings[i].rule);
                                                     });
        if (!by_compiler) {
            if (auto same = check_same_structure(w.src, w.final_bytes); !same) {
                return refuse_run(w.t.rel, 0, "a fix did not verify: " + same.error() + "; no file was changed");
            }
        }
    }
    if (any_change) {
        std::vector<Work> again;
        again.reserve(work.size());
        for (const Work& w : work) {
            if (w.edits.empty()) {
                // Unchanged: the engine's findings as they were; the tree's
                // are found again below, over the changed tree.
                again.push_back(Work{w.t, w.src, w.engine, {}, {}, {}, {}, {}});
                continue;
            }
            auto a = analyze(w.t.kind, w.final_bytes, options);
            if (!a) {
                return refuse_run(w.t.rel, a.error().line,
                                  "a fix made a file Hydrogen cannot read: " + a.error().reason + "; no file was changed");
            }
            again.push_back(Work{w.t, w.final_bytes, std::move(*a), {}, {}, {}, {}, {}});
        }
        add_tree_findings(again, paths, options);
        // 3b. With --build: the fixed files put in the shadow tree and the
        //     units that read them compiled again. A unit that compiled must
        //     compile to the same object, byte for byte; the build's findings
        //     join the rest for the comparison below.
        if (build) {
            std::set<std::string> changed;
            for (const Work& w : work) {
                if (!w.edits.empty()) {
                    changed.insert(w.t.rel);
                    if (auto p = build->put(w.t.rel, w.final_bytes); !p) {
                        return fail(p.error());
                    }
                }
            }
            const std::vector<bool> redo = build->affected(before_units, changed);
            auto after = build->compile(redo);
            if (!after) {
                if (after.error().code == Exit::refused) {
                    return refuse_run("(build)", 0, after.error().message + "; no file was changed");
                }
                return fail(after.error());
            }
            std::vector<UnitResult> merged = before_units;
            std::size_t compared = 0;
            for (std::size_t i = 0; i < merged.size(); ++i) {
                if (!redo[i]) {
                    continue;
                }
                const UnitResult& a = (*after)[i];
                receipt.build->units[i].after = a.compiled ? a.object_sha256 : "failed";
                if (before_units[i].compiled) {
                    ++compared;
                    if (!a.compiled) {
                        return refuse_run(before_units[i].file, 0,
                                          "a fix did not verify: the unit compiled before and does not after; no file "
                                          "was changed");
                    }
                    if (a.object_sha256 != before_units[i].object_sha256) {
                        return refuse_run(before_units[i].file, 0,
                                          "a fix did not verify: the unit's object code changed (" +
                                              before_units[i].object_sha256.substr(0, 16) + "... before, " +
                                              a.object_sha256.substr(0, 16) +
                                              "... after), so the fix changed what the code does; no file was changed");
                    }
                }
                merged[i] = a;
            }
            std::map<std::string, std::string> fixed_sources;
            for (const Work& w : again) {
                fixed_sources[w.t.rel] = w.src;
            }
            BuildSummary summary = build->summarize(merged, fixed_sources, options.disabled);
            if (!summary.refusals.empty()) {
                return refuse_run("(build)", 0, summary.refusals.front() + "; no file was changed");
            }
            add_build_findings(again, summary);
            std::print("hydrogen: the fixed tree compiled again: {} unit{} rebuilt, {} object{} byte-identical\n",
                       std::count(redo.begin(), redo.end(), true), std::count(redo.begin(), redo.end(), true) == 1 ? "" : "s",
                       compared, compared == 1 ? "" : "s");
            if (tidy_arg) {
                auto ta = build->tidy(redo);
                if (!ta) {
                    if (ta.error().code == Exit::refused) {
                        return refuse_run("(build)", 0, ta.error().message + "; no file was changed");
                    }
                    return fail(ta.error());
                }
                std::vector<TidyResult> merged_tidy = before_tidy;
                for (std::size_t i = 0; i < merged_tidy.size(); ++i) {
                    if (redo[i]) {
                        merged_tidy[i] = std::move((*ta)[i]);
                    }
                }
                BuildSummary ts = build->summarize_tidy(merged_tidy, merged, fixed_sources, options.disabled);
                if (!ts.refusals.empty()) {
                    return refuse_run("(build)", 0, ts.refusals.front() + "; no file was changed");
                }
                add_build_findings(again, ts);
                std::print("hydrogen: clang-tidy read the fixed tree again: {} unit{}\n",
                           std::count(redo.begin(), redo.end(), true),
                           std::count(redo.begin(), redo.end(), true) == 1 ? "" : "s");
            }
        }
        for (std::size_t k = 0; k < work.size(); ++k) {
            // Hydrogen's own findings: exactly those left. The compiler's: a
            // subset of those left -- each fixed one gone and none new, while
            // errors that followed from a repaired one may go with it.
            auto now = tally(again[k].analysis.findings, {});
            auto want = tally(work[k].analysis.findings, work[k].taken);
            bool holds = true;
            for (auto it = now.begin(); it != now.end();) {
                if (from_oracle(it->first.first)) {
                    const auto w = want.find(it->first);
                    holds = holds && w != want.end() && it->second <= w->second;
                    it = now.erase(it);
                } else {
                    ++it;
                }
            }
            std::erase_if(want, [](const auto& e) { return from_oracle(e.first.first); });
            if (!holds || now != want) {
                return refuse_run(work[k].t.rel, 0,
                                  "a fix did not verify: analysed again, the findings are not the ones left; no file "
                                  "was changed");
            }
        }
    }

    // 4. Written, each file atomically.
    for (Work& w : work) {
        if (w.edits.empty()) {
            continue;
        }
        if (auto wr = write_file_atomic(w.t.path, w.final_bytes); !wr) {
            return fail(wr.error());
        }
        applied += static_cast<std::size_t>(std::count(w.taken.begin(), w.taken.end(), true));
    }
    record_files(true);
    bool unresolved = false, resolved = false;
    for (const ReceiptFile& rf : receipt.files) {
        unresolved = unresolved || rf.status == "unresolved";
        resolved = resolved || rf.status == "resolved";
    }
    if (unresolved) {
        return seal(Exit::refused, "unresolved");
    }
    if (resolved) {
        return seal(Exit::resolved, "resolved");
    }
    return seal(Exit::clean, "clean");
}

// ---------------------------------------------------------------- repair

constexpr const char* undo_dir_name = ".hydrogen-undo";
constexpr const char* undo_manifest = "manifest.json";

constexpr std::string_view repair_help =
    "  yes, y       take the repair shown (refused when it is ambiguous)\n"
    "  no, n        leave this error\n"
    "  pick N       take candidate N\n"
    "  undo         take back the last repair taken; again for the one before\n"
    "  accept all   take every unambiguous repair from here; ambiguous ones are still asked\n"
    "  diff         every candidate as a unified diff\n"
    "  why          what was tried, why candidates were refused, fix-its uncut\n"
    "  list         the decisions so far\n"
    "  finish       stop asking; the tree is checked, then write is asked for\n"
    "  quit         write nothing\n"
    "  help, ?      this\n"
    "  Nothing is written until the loop ends and you type write.\n";

// The interactive loop: one line at a time from in, until a reply for the
// engine. See interact.hpp.
RepairReply ask_repair(std::istream& in, const RepairRecord& rec, const std::vector<RepairRecord>& so_far,
                       bool can_undo) {
    const auto taken_so_far = [&] {
        return static_cast<std::size_t>(
            std::ranges::count_if(so_far, [](const RepairRecord& r) { return r.taken.has_value(); }));
    };
    const std::size_t n = rec.choice.order.size();
    const auto menu = [&] {
        std::print("{}  no  {}diff  why  list  help | accept all  finish  quit\nrepair> ",
                   rec.choice.ambiguous ? (n == 2 ? std::string("pick 1  pick 2")
                                                  : "pick 1 .. pick " + std::to_string(n))
                   : n > 1              ? "yes  pick N"
                                        : "yes",
                   can_undo ? "undo  " : "");
        std::fflush(stdout);
    };
    menu();
    bool quit_asked = false;
    std::string line;
    while (std::getline(in, line)) {
        const ParsedCommand c = parse_command(line);
        if (quit_asked && c.command != Command::quit) {
            std::print("  quit not confirmed: carrying on\n");
            quit_asked = false;
        }
        switch (c.command) {
            case Command::yes:
                if (rec.choice.ambiguous) {
                    std::print("  yes takes one repair, and {} hold equally well: type pick 1 .. pick {}, or no\n", n, n);
                    break;
                }
                return RepairReply{RepairReply::Kind::take, 0};
            case Command::pick:
                if (c.pick == 0 || c.pick > n) {
                    std::print("  there is no candidate {}: there {} {}\n", c.pick, n == 1 ? "is" : "are", n);
                    break;
                }
                return RepairReply{RepairReply::Kind::take, c.pick - 1};
            case Command::no: return RepairReply{RepairReply::Kind::leave, 0};
            case Command::undo:
                if (!can_undo) {
                    std::print("  nothing to undo: no repair has been taken\n");
                    break;
                }
                return RepairReply{RepairReply::Kind::undo, 0};
            case Command::accept_all: return RepairReply{RepairReply::Kind::accept_all, 0};
            case Command::finish: return RepairReply{RepairReply::Kind::finish, 0};
            case Command::quit:
                if (taken_so_far() == 0 || quit_asked) {
                    return RepairReply{RepairReply::Kind::quit, 0};
                }
                std::print("  quit throws away {} repair{} taken: type quit again to write nothing, anything else to "
                           "carry on\n",
                           taken_so_far(), taken_so_far() == 1 ? "" : "s");
                quit_asked = true;
                break;
            case Command::diff:
                for (std::size_t k = 0; k < n; ++k) {
                    const VerifiedCandidate& v = rec.verified[rec.choice.order[k]];
                    std::print("  [{}] {}\n", k + 1, v.candidate.description);
                    std::fputs(render_diff(v.candidate.file, v.bytes_before, v.candidate.edits).c_str(), stdout);
                }
                break;
            case Command::why: std::fputs(render_record(rec, so_far.size() + 1, true).c_str(), stdout); break;
            case Command::list:
                if (so_far.empty()) {
                    std::print("  no decision yet\n");
                }
                for (std::size_t k = 0; k < so_far.size(); ++k) {
                    const RepairRecord& r = so_far[k];
                    std::print("  repair {}  {}:{}  {}{}\n", k + 1, r.target.file, r.target.line, r.decision,
                               r.taken ? ": " + r.verified[*r.taken].candidate.description : std::string());
                }
                break;
            case Command::help: std::fputs(repair_help.data(), stdout); break;
            case Command::empty: std::print("  an empty line does nothing: type help for the commands\n"); break;
            case Command::unknown:
                std::print("  not a command: {}\n",
                           c.hint.empty() ? "\"" + line + "\" (type help for the commands)" : c.hint);
                break;
        }
        menu();
    }
    std::print("\n  the input ended: quit, nothing written\n");
    return RepairReply{RepairReply::Kind::quit, 0};
}

// What the manifest of an undo directory says, or why it is not Hydrogen's.
struct UndoEntry {
    std::string path, orig, before, after;
};
struct UndoManifest {
    std::string receipt_sha256;
    std::vector<UndoEntry> files;
};

std::expected<UndoManifest, Error> read_undo(const fs::path& dir) {
    auto text = read_file(dir / undo_manifest, receipt_limit);
    if (!text) {
        return std::unexpected(text.error());
    }
    auto j = parse_json(*text);
    const auto bad = [&] { return refusal(display_path(dir / undo_manifest) + " is not a Hydrogen undo manifest"); };
    if (!j || j->kind != Json::Kind::object) {
        return std::unexpected(bad());
    }
    const auto str = [](const Json& o, const char* k) -> std::optional<std::string> {
        const Json* v = o.get(k);
        return v != nullptr && v->kind == Json::Kind::string ? std::optional(v->text) : std::nullopt;
    };
    const auto tag = str(*j, "hydrogen_undo");
    const Json* files = j->get("files");
    if (!tag || *tag != "1" || files == nullptr || files->kind != Json::Kind::array) {
        return std::unexpected(bad());
    }
    UndoManifest m;
    m.receipt_sha256 = str(*j, "receipt_sha256").value_or("");
    for (const Json& f : files->items) {
        auto p = str(f, "path"), o = str(f, "orig"), b = str(f, "before"), a = str(f, "after");
        if (!p || !o || !b || !a || o->find_first_of("/\\") != std::string::npos || p->find("..") != std::string::npos) {
            return std::unexpected(bad());
        }
        m.files.push_back(UndoEntry{*p, *o, *b, *a});
    }
    return m;
}

std::string undo_json(const UndoManifest& m) {
    std::string o = "{\n  \"hydrogen_undo\": \"1\",\n  \"version\": ";
    append_json_string(o, HYDROGEN_VERSION);
    o += ",\n  \"receipt_sha256\": ";
    append_json_string(o, m.receipt_sha256);
    o += ",\n  \"files\": [";
    for (std::size_t i = 0; i < m.files.size(); ++i) {
        const UndoEntry& e = m.files[i];
        o += i == 0 ? "\n" : ",\n";
        o += "    {\"path\": ";
        append_json_string(o, e.path);
        o += ", \"orig\": ";
        append_json_string(o, e.orig);
        o += ", \"before\": ";
        append_json_string(o, e.before);
        o += ", \"after\": ";
        append_json_string(o, e.after);
        o += "}";
    }
    return o + "\n  ]\n}\n";
}

// The undo directory emptied of what Hydrogen put there, and removed; or why
// it is left (it holds something else).
std::expected<void, Error> remove_undo(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        return {};
    }
    auto m = read_undo(dir);
    if (!m) {
        return std::unexpected(refusal(display_path(dir) + " is there and is not Hydrogen's; it is left as it is"));
    }
    for (const UndoEntry& e : m->files) {
        fs::remove(dir / utf8_path(e.orig), ec);
    }
    fs::remove(dir / undo_manifest, ec);
    if (!fs::remove(dir, ec) || ec) {
        return std::unexpected(io_error("cannot remove " + display_path(dir) + ": it holds files Hydrogen did not put there"));
    }
    return {};
}

// `hydrogen repair <dir> --build <compile_commands>`: see repair.hpp.
int repair(std::span<const std::string_view> args) {
    std::string_view target_arg, build_arg;
    std::optional<std::string> export_arg;
    RepairOptions ro;
    bool no_input = false, prompt = false, fix = false, fix_best = false;
    const auto number = [](std::string_view s, std::size_t& out) {
        std::size_t v = 0;
        if (s.empty() || s.size() > 6) {
            return false;
        }
        for (const char c : s) {
            if (c < '0' || c > '9') {
                return false;
            }
            v = v * 10 + static_cast<std::size_t>(c - '0');
        }
        out = v;
        return v > 0;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--no-input") {
            no_input = true;
        } else if (a == "--prompt") {
            prompt = true;
        } else if (a == "--fix") {
            fix = true;
        } else if (a == "--fix=best") {
            fix_best = true;
        } else if (a.starts_with("--export-fixes=")) {
            if (a.size() == 15) {
                return usage("--export-fixes= needs the file to write");
            }
            export_arg = std::string(a.substr(15));
        } else if (a.starts_with("--candidates=")) {
            if (!number(a.substr(13), ro.candidates)) {
                return usage("--candidates= needs a number from 1");
            }
        } else if (a.starts_with("--max-rounds=")) {
            if (!number(a.substr(13), ro.max_rounds)) {
                return usage("--max-rounds= needs a number from 1");
            }
        } else if (a == "--build") {
            if (i + 1 >= args.size()) {
                return usage("--build needs a compilation database, or the directory that holds one");
            }
            build_arg = args[++i];
        } else if (a.starts_with("--")) {
            return usage("no option " + std::string(a));
        } else if (target_arg.empty()) {
            target_arg = a;
        } else {
            return usage("repair takes one directory");
        }
    }
    if (target_arg.empty()) {
        return usage("repair needs a directory");
    }
    if (build_arg.empty()) {
        return usage("repair needs --build: the compiler finds the errors and judges every repair");
    }
    if (int{no_input} + int{prompt} + int{fix} + int{fix_best} > 1) {
        return usage("--no-input, --prompt, --fix and --fix=best are one choice each");
    }
    const fs::path root = utf8_path(target_arg);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        return usage("repair works on a directory: the tree its units are built from");
    }
    ro.mode = fix                               ? RepairMode::fix
              : fix_best                        ? RepairMode::fix_best
              : no_input                        ? RepairMode::report
              : (prompt || stdin_is_terminal()) ? RepairMode::ask
                                                : RepairMode::report;

    std::vector<std::string> paths;
    auto targets = collect(root, true, paths);
    if (!targets) {
        return fail(targets.error());
    }
    auto b = Build::open(root, utf8_path(build_arg));
    if (!b) {
        return fail(b.error());
    }
    std::unique_ptr<Build> build = std::move(*b);
    if (build->build_dir_inside()) {
        std::erase_if(*targets, [&](const Target& t) { return path_inside(root / utf8_path(t.rel), build->build_dir()); });
    }
    std::map<std::string, std::string> sources;
    std::map<std::string, fs::path> where;
    for (const Target& t : *targets) {
        auto src = read_file(t.path, source_limit);
        if (!src) {
            return fail(src.error());
        }
        sources[t.rel] = std::move(*src);
        where[t.rel] = t.path;
    }
    const std::map<std::string, std::string> original = sources;

    const RepairAsk ask = [](const RepairRecord& rec, const std::vector<RepairRecord>& so_far, bool can_undo) {
        return ask_repair(std::cin, rec, so_far, can_undo);
    };
    auto outcome = run_repair(*build, sources, ro, ask);
    if (!outcome) {
        return fail(outcome.error());
    }
    if (outcome->quit) {
        std::print("hydrogen: quit: no file written, no receipt\n");
        return static_cast<int>(Exit::refused);
    }

    std::vector<std::string> changed;
    for (const auto& [rel, bytes] : outcome->sources) {
        if (bytes != original.at(rel)) {
            changed.push_back(rel);
        }
    }
    std::map<std::string, std::size_t> repairs_in;
    for (const RepairRecord& r : outcome->records) {
        if (r.taken) {
            ++repairs_in[r.verified[*r.taken].candidate.file];
        }
    }
    std::print("hydrogen: the tree compiled again: {} unit{}, every unit that compiled before compiles to the same "
               "object; {} error{} before, {} after\n",
               outcome->final.size(), outcome->final.size() == 1 ? "" : "s", outcome->errors_before,
               outcome->errors_before == 1 ? "" : "s", outcome->errors_after);

    // Asked before anything is written, when the repairs were asked about.
    if (!changed.empty() && ro.mode == RepairMode::ask) {
        std::print("hydrogen: ready to write {} file{}:\n", changed.size(), changed.size() == 1 ? "" : "s");
        for (const std::string& rel : changed) {
            std::print("  {}  {} repair{}\n", rel, repairs_in[rel], repairs_in[rel] == 1 ? "" : "s");
        }
        bool go = false;
        std::string line;
        while (true) {
            std::print("type write to write {}, or quit to write nothing\nwrite> ", changed.size() == 1 ? "it" : "them");
            std::fflush(stdout);
            if (!std::getline(std::cin, line)) {
                std::print("\n  the input ended: nothing written\n");
                break;
            }
            const WriteAnswer w = parse_write_answer(line);
            if (w == WriteAnswer::write) {
                go = true;
                break;
            }
            if (w == WriteAnswer::quit) {
                break;
            }
            std::print("  only the word write writes the files\n");
        }
        if (!go) {
            std::print("hydrogen: quit: no file written, no receipt\n");
            return static_cast<int>(Exit::refused);
        }
    }

    // clang-tidy's export: what is written; with nothing taken, the repair
    // each unambiguous error would take.
    if (export_arg) {
        std::vector<ExportedFix> fixes;
        const auto abs = [&](const std::string& rel) {
            std::error_code aec;
            std::string p = display_path(fs::absolute(root / utf8_path(rel), aec).lexically_normal());
            std::replace(p.begin(), p.end(), '\\', '/');
            return p;
        };
        if (!changed.empty()) {
            for (const std::string& rel : changed) {
                std::vector<std::vector<Edit>> steps;
                std::string message;
                for (const RepairRecord& r : outcome->records) {
                    if (r.taken && r.verified[*r.taken].candidate.file == rel) {
                        steps.push_back(r.verified[*r.taken].candidate.edits);
                        message += (message.empty() ? "" : "; ") + r.verified[*r.taken].candidate.description;
                    }
                }
                std::vector<Edit> edits = compose_edits(original.at(rel), steps);
                if (apply_edits(original.at(rel), edits) != outcome->sources.at(rel)) {
                    return fail(refusal("the repairs of " + rel + " do not compose into one set; nothing exported"));
                }
                ExportedFix f{"hydrogen-repair", message, abs(rel), edits.empty() ? 0 : edits.front().off, {}};
                for (const Edit& e : edits) {
                    f.replacements.push_back(TidyReplacement{abs(rel), e.off, e.len, e.text});
                }
                fixes.push_back(std::move(f));
            }
        } else {
            for (const RepairRecord& r : outcome->records) {
                if (r.choice.order.empty() || r.choice.ambiguous) {
                    continue;
                }
                const RepairCandidate& c = r.verified[r.choice.order.front()].candidate;
                ExportedFix f{"hydrogen-repair-" + std::string(origin_name(c.origin)),
                              r.target.message + " -- " + c.description, abs(c.file),
                              c.edits.empty() ? 0 : c.edits.front().off, {}};
                for (const Edit& e : c.edits) {
                    f.replacements.push_back(TidyReplacement{abs(c.file), e.off, e.len, e.text});
                }
                fixes.push_back(std::move(f));
            }
        }
        auto yaml = export_fixes_yaml(fixes);
        if (!yaml) {
            return fail(refusal(yaml.error()));
        }
        if (auto w = write_file_atomic(utf8_path(*export_arg), *yaml); !w) {
            return fail(w.error());
        }
        std::print("hydrogen: exported {} fix{} in clang-tidy's form to {}\n", fixes.size(),
                   fixes.size() == 1 ? "" : "es", *export_arg);
    }

    // Written: every file still as it was read; the originals kept for
    // hydrogen undo; then every changed file.
    for (const std::string& rel : changed) {
        auto now = read_file(where[rel], source_limit);
        if (!now || *now != original.at(rel)) {
            return fail(refusal(rel + " changed while Hydrogen worked; no file was changed"));
        }
    }
    const fs::path undo_dir = root / undo_dir_name;
    UndoManifest manifest;
    if (!changed.empty()) {
        if (fs::exists(undo_dir, ec)) {
            if (auto r = remove_undo(undo_dir); !r) {
                return fail(r.error());
            }
            std::print("hydrogen: the backup of the run before this one is replaced\n");
        }
        fs::create_directories(undo_dir, ec);
        for (std::size_t i = 0; i < changed.size(); ++i) {
            const std::string& rel = changed[i];
            const std::string orig = std::to_string(i) + ".orig";
            if (auto w = write_file_atomic(undo_dir / orig, original.at(rel)); !w) {
                return fail(w.error());
            }
            manifest.files.push_back(UndoEntry{rel, orig, sha256_hex(original.at(rel)),
                                               sha256_hex(outcome->sources.at(rel))});
        }
        if (auto w = write_file_atomic(undo_dir / undo_manifest, undo_json(manifest)); !w) {
            return fail(w.error());
        }
    }
    for (const std::string& rel : changed) {
        if (auto wr = write_file_atomic(where[rel], outcome->sources.at(rel)); !wr) {
            return fail(wr.error());
        }
    }

    Receipt receipt;
    receipt.version = HYDROGEN_VERSION;
    receipt.target = std::string(target_arg);
    receipt.build = ReceiptBuild{build->compile_commands_path(),
                                 build->toolchain().kind == CompilerKind::clang ? "clang" : "gcc",
                                 build->toolchain().version, build->toolchain().target, "", {}};
    for (std::size_t i = 0; i < outcome->baseline.size(); ++i) {
        const UnitResult& a = outcome->baseline[i];
        const UnitResult& z = outcome->final[i];
        receipt.build->units.push_back(ReceiptUnit{a.file, a.compiled ? a.object_sha256 : "failed",
                                                   z.compiled ? z.object_sha256 : "failed"});
    }
    std::map<std::string, ReceiptFile> files;
    for (const RepairRecord& r : outcome->records) {
        ReceiptFile& rf = files[r.target.file];
        rf.path = r.target.file;
        std::string message = r.target.message;
        if (r.taken) {
            const VerifiedCandidate& v = r.verified[*r.taken];
            message += " -- " + std::string(origin_name(v.candidate.origin)) + ": " + v.candidate.description;
        }
        rf.findings.push_back(ReceiptFinding{"repair", r.cls, r.target.line, message, r.decision,
                                             r.verified.empty() ? "report" : "repair"});
    }
    for (const std::string& rel : changed) {
        files[rel].path = rel;
    }
    for (auto& [rel, rf] : files) {
        rf.sha256 = sha256_hex(outcome->sources.at(rel));
        rf.status = outcome->files_with_errors.contains(rel) ? "unresolved" : "resolved";
        receipt.files.push_back(std::move(rf));
    }
    const Exit code = outcome->errors_before == 0 ? Exit::clean
                      : outcome->errors_after == 0 ? Exit::resolved
                                                   : Exit::refused;
    receipt.outcome = code == Exit::clean ? "clean" : code == Exit::resolved ? "resolved" : "unresolved";
    receipt.exit_code = static_cast<int>(code);
    const fs::path receipt_path = root / receipt_name;
    if (auto w = write_receipt(receipt_path, receipt); !w) {
        return fail(w.error());
    }
    if (!changed.empty()) {
        manifest.receipt_sha256 = sha256_hex(serialize(receipt));
        if (auto w = write_file_atomic(undo_dir / undo_manifest, undo_json(manifest)); !w) {
            return fail(w.error());
        }
    }

    std::size_t taken = 0, ambiguous = 0, as_best = 0;
    for (const RepairRecord& r : outcome->records) {
        taken += r.taken ? 1 : 0;
        ambiguous += r.decision == "ambiguous" ? 1 : 0;
        as_best += r.decision == "best" ? 1 : 0;
    }
    std::print("hydrogen: by class of error:\n");
    for (const auto& [cls, n] : outcome->classes) {
        if (n.first + n.second > 0) {
            std::print("  {} repaired, {} left: {}\n", n.first, n.second, cls);
        }
    }
    std::print("hydrogen: {}: {} error{} before, {} after; {} repair{} taken, {} ambiguous left, {} ambiguous taken as "
               "the best; {} file{} written{}; receipt {}\n",
               receipt.outcome, outcome->errors_before, outcome->errors_before == 1 ? "" : "s", outcome->errors_after,
               taken, taken == 1 ? "" : "s", ambiguous, as_best, changed.size(), changed.size() == 1 ? "" : "s",
               changed.empty() ? "" : " (hydrogen undo puts them back)", display_path(receipt_path));
    return static_cast<int>(code);
}

// `hydrogen undo <dir>`: the files the last repair wrote put back, when each
// is still as it wrote it.
int undo(std::span<const std::string_view> args) {
    if (args.size() != 1) {
        return usage("undo takes the directory a repair ran on");
    }
    const fs::path root = utf8_path(args.front());
    const fs::path dir = root / undo_dir_name;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return fail(refusal("nothing to undo: " + display_path(dir) + " is not there"));
    }
    auto m = read_undo(dir);
    if (!m) {
        return fail(m.error());
    }
    std::vector<std::string> origs;
    std::vector<std::string> problems;
    for (const UndoEntry& e : m->files) {
        auto orig = read_file(dir / utf8_path(e.orig), source_limit);
        auto now = read_file(root / utf8_path(e.path), source_limit);
        if (!orig || sha256_hex(*orig) != e.before) {
            problems.push_back(e.path + ": its backup is not the file as it was");
        } else if (!now || sha256_hex(*now) != e.after) {
            problems.push_back(e.path + ": changed since the repair wrote it");
        }
        origs.push_back(orig ? *orig : std::string());
    }
    if (!problems.empty()) {
        for (const std::string& p : problems) {
            std::print("{}\n", p);
        }
        return fail(refusal("nothing undone: putting the files back would lose what changed since"));
    }
    for (std::size_t i = 0; i < m->files.size(); ++i) {
        if (auto w = write_file_atomic(root / utf8_path(m->files[i].path), origs[i]); !w) {
            return fail(w.error());
        }
        std::print("{}: put back\n", m->files[i].path);
    }
    const fs::path receipt_path = root / receipt_name;
    if (auto r = read_file(receipt_path, receipt_limit); r && !m->receipt_sha256.empty() && sha256_hex(*r) == m->receipt_sha256) {
        fs::remove(receipt_path, ec);
        std::print("hydrogen: the repair's receipt is removed: it described the files undone\n");
    }
    if (auto r = remove_undo(dir); !r) {
        return fail(r.error());
    }
    std::print("hydrogen: undone: {} file{} put back\n", m->files.size(), m->files.size() == 1 ? "" : "s");
    return static_cast<int>(Exit::clean);
}

int verify(std::span<const std::string_view> args) {
    if (args.size() != 1) {
        return usage("verify takes one receipt");
    }
    const fs::path path = utf8_path(args[0]);
    auto text = read_file(path, receipt_limit);
    if (!text) {
        return fail(text.error());
    }
    auto receipt = parse_receipt(*text);
    if (!receipt) {
        return fail(receipt.error());
    }
    fs::path dir = path.parent_path();
    if (dir.empty()) {
        dir = ".";
    }
    Options options;
    options.disabled = receipt->disabled;
    options.all_branches = receipt->all_branches;
    bool all_ok = true;
    // Every file read and checked against its digest; then the ones recorded
    // clean or resolved analysed again, the tree rules with them, over the
    // files beside the receipt (only its own directory when every file it
    // names is there, as a check of one file reads them).
    std::vector<Work> files;
    std::vector<bool> good(receipt->files.size(), false);
    std::vector<std::string> messages(receipt->files.size());
    bool nested = false;
    for (std::size_t i = 0; i < receipt->files.size(); ++i) {
        const ReceiptFile& f = receipt->files[i];
        nested = nested || f.path.find('/') != std::string::npos;
        const fs::path file = dir / utf8_path(f.path);
        auto bytes = read_file(file, source_limit);
        if (!bytes) {
            messages[i] = "missing or unreadable: " + bytes.error().message;
            continue;
        }
        if (sha256_hex(*bytes) != f.sha256) {
            messages[i] = "changed since the receipt";
            continue;
        }
        const FileKind kind = file_kind(display_path(file.filename()));
        auto again = analyze(kind, *bytes, options);
        if (!again) {
            messages[i] = "Hydrogen cannot read it now: " + again.error().reason;
            continue;
        }
        good[i] = true;
        files.push_back(Work{Target{file, f.path, kind}, std::move(*bytes), std::move(*again), {}, {}, {}, {}, {}});
    }
    std::vector<std::string> paths;
    if (nested) {
        (void)collect(dir, true, paths);
    } else {
        std::error_code dec;
        for (fs::directory_iterator d(dir, dec), end; !dec && d != end; d.increment(dec)) {
            std::error_code fec;
            if (!is_link(d->path()) && d->is_regular_file(fec)) {
                paths.push_back(display_path(d->path().filename()));
            }
        }
        std::sort(paths.begin(), paths.end());
    }
    add_tree_findings(files, paths, options);
    std::size_t k = 0;
    for (std::size_t i = 0; i < receipt->files.size(); ++i) {
        const ReceiptFile& f = receipt->files[i];
        if (good[i]) {
            const Work& w = files[k++];
            if ((f.status == "clean" || f.status == "resolved") && !w.analysis.findings.empty()) {
                messages[i] = "recorded " + f.status + ", but checking it again does not agree";
                good[i] = false;
            }
        }
        if (good[i]) {
            std::print("{}: ok\n", f.path);
        } else {
            std::print("{}: {}\n", f.path, messages[i]);
            all_ok = false;
        }
    }
    if (!all_ok) {
        std::print("hydrogen: the receipt does not hold\n");
        return static_cast<int>(Exit::refused);
    }
    std::print("hydrogen: the receipt holds: {} file{}, outcome {}\n", receipt->files.size(),
               receipt->files.size() == 1 ? "" : "s", receipt->outcome);
    return static_cast<int>(Exit::clean);
}

int update(std::span<const std::string_view> args) {
    bool check_only = false;
    for (const std::string_view a : args) {
        if (a == "--check") {
            check_only = true;
        } else {
            return usage("update takes only --check");
        }
    }
    auto r = run_update(check_only);
    if (!r) {
        return fail(r.error());
    }
    std::print("hydrogen: {}\n", *r);
    return static_cast<int>(Exit::clean);
}

int rules() {
    std::print(
        "HG001 missing-guard              a header with neither #pragma once nor an include guard anywhere\n"
        "HG002 reserved-guard-name        an include guard named with a reserved identifier\n"
        "HM001 unparenthesized-parameter  a macro parameter beside an expression operator\n"
        "HM002 unparenthesized-expression  a macro whose replacement is an expression not in parentheses\n"
        "HM003 incompatible-redefinition  a macro defined again, differently, with no #undef between\n"
        "HP001 extra-directive-tokens     tokens after #else, #endif, or the name of #ifdef, #ifndef, #undef\n"
        "HP002 missing-final-newline      a file that does not end in a newline\n"
        "HP003 stringize-without-parameter  # in a function-like macro not followed by a parameter\n"
        "HP004 concat-at-edge             ## at the start or end of a replacement list\n"
        "HP005 va-args-outside-variadic   __VA_ARGS__ in a macro that takes no ...\n"
        "HP006 duplicate-parameter        a macro parameter named twice\n"
        "HP007 empty-condition            #if with no condition; #ifdef, #ifndef or #undef with no name\n"
        "HP008 unknown-directive          a directive of neither the standard nor GCC, Clang or MSVC\n"
        "HP009 reserved-macro-name        #define or #undef of defined, a __has_ operator, or a predefined macro\n"
        "HL001 splice-with-white-space    white space between a backslash and the newline it splices\n"
        "HL002 continued-line-comment     a // comment a backslash carries onto the next line\n"
        "HL003 nested-comment-opener      /* inside a block comment\n"
        "HL004 mixed-newlines             LF, CR LF and lone CR newlines in one file\n"
        "HL005 trigraph                   a trigraph, which C before C23 replaces and C++17 does not\n"
        "HL006 invalid-utf8               bytes that are not UTF-8\n"
        "HL007 misplaced-bom              a UTF-8 byte order mark after the start of the file\n"
        "HT001 shared-guard               an include guard that guards another, different header too\n"
        "HT002 include-case               an #include path in a case only a case-insensitive file system finds\n"
        "HT003 include-backslash          an #include path with backslashes\n"
        "HC001 compiler-error             with --build: a compiler error; repaired only from the repair list\n"
        "HC002 compiler-warning           with --build: a warning with a fix-it of its own, held to the objects\n"
        "HX001 tidy                       with --build --tidy: a clang-tidy check's own fix, held to the objects\n");

    return static_cast<int>(Exit::clean);
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> owned = utf8_arguments(argc, argv);
    const std::vector<std::string_view> args(owned.begin(), owned.end());
    if (args.empty()) {
        return usage("no command");
    }
    const std::string_view cmd = args.front();
    const std::span<const std::string_view> rest(args.data() + 1, args.size() - 1);
    if (cmd == "check") {
        return check(rest);
    }
    if (cmd == "repair") {
        return repair(rest);
    }
    if (cmd == "undo") {
        return undo(rest);
    }
    if (cmd == "verify") {
        return verify(rest);
    }
    if (cmd == "update") {
        return update(rest);
    }
    if (cmd == "rules" && rest.empty()) {
        return rules();
    }
    if (cmd == "version" && rest.empty()) {
        std::print("hydrogen {}\n", HYDROGEN_VERSION);
        return static_cast<int>(Exit::clean);
    }
    return usage("no command " + std::string(cmd));
}
