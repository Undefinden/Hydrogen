#include "hydrogen/receipt.hpp"

#include <charconv>

#include "hydrogen/json.hpp"
#include "hydrogen/platform.hpp"
#include "hydrogen/sha256.hpp"

namespace hydrogen {
namespace {

constexpr std::string_view digest_lead = "  \"digest\": \"";

void str(std::string& out, std::string_view s) { append_json_string(out, s); }

// Everything but the digest: the bytes the digest is of.
std::string body(const Receipt& r) {
    std::string o;
    o += "{\n";
    o += "  \"hydrogen\": ";
    str(o, r.version);
    o += ",\n  \"format\": 1,\n  \"target\": ";
    str(o, r.target);
    o += ",\n  \"disabled\": [";
    bool first = true;
    for (const std::string& d : r.disabled) {
        o += first ? "" : ", ";
        str(o, d);
        first = false;
    }
    o += "],\n  \"all_branches\": ";
    o += r.all_branches ? "true" : "false";
    o += ",\n  \"build\": ";
    if (r.build) {
        const ReceiptBuild& b = *r.build;
        o += "{\"compile_commands\": ";
        str(o, b.compile_commands);
        o += ", \"compiler\": ";
        str(o, b.compiler);
        o += ", \"version\": ";
        str(o, b.version);
        o += ", \"target\": ";
        str(o, b.target);
        o += ", \"tidy\": ";
        str(o, b.tidy);
        o += ", \"units\": [";
        for (std::size_t i = 0; i < b.units.size(); ++i) {
            o += i == 0 ? "\n" : ",\n";
            o += "    {\"file\": ";
            str(o, b.units[i].file);
            o += ", \"before\": ";
            str(o, b.units[i].before);
            o += ", \"after\": ";
            str(o, b.units[i].after);
            o += "}";
        }
        o += b.units.empty() ? "]}" : "\n  ]}";
    } else {
        o += "null";
    }
    o += ",\n  \"outcome\": ";
    str(o, r.outcome);
    o += ",\n  \"exit_code\": " + std::to_string(r.exit_code) + ",\n  \"refusal\": ";
    if (r.outcome == "refused") {
        o += "{\"file\": ";
        str(o, r.refusal_file);
        o += ", \"line\": " + std::to_string(r.refusal_line) + ", \"reason\": ";
        str(o, r.refusal_reason);
        o += "}";
    } else {
        o += "null";
    }
    o += ",\n  \"files\": [";
    for (std::size_t i = 0; i < r.files.size(); ++i) {
        const ReceiptFile& f = r.files[i];
        o += i == 0 ? "\n" : ",\n";
        o += "    {\n      \"path\": ";
        str(o, f.path);
        o += ",\n      \"sha256\": ";
        str(o, f.sha256);
        o += ",\n      \"status\": ";
        str(o, f.status);
        o += ",\n      \"findings\": [";
        for (std::size_t k = 0; k < f.findings.size(); ++k) {
            const ReceiptFinding& x = f.findings[k];
            o += k == 0 ? "\n" : ",\n";
            o += "        {\"rule\": ";
            str(o, x.rule);
            o += ", \"key\": ";
            str(o, x.key);
            o += ", \"line\": " + std::to_string(x.line) + ", \"message\": ";
            str(o, x.message);
            o += ", \"decision\": ";
            str(o, x.decision);
            o += ", \"kind\": ";
            str(o, x.kind);
            o += "}";
        }
        o += f.findings.empty() ? "]\n    }" : "\n      ]\n    }";
    }
    o += r.files.empty() ? "],\n" : "\n  ],\n";
    return o;
}

Error bad(std::string what) { return refusal("not a Hydrogen receipt: " + std::move(what)); }

std::expected<std::string, Error> need_string(const Json& j, std::string_view key) {
    const std::string* s = j.get_string(key);
    if (s == nullptr) {
        return std::unexpected(bad("no string \"" + std::string(key) + "\""));
    }
    return *s;
}

std::expected<long long, Error> need_int(const Json& j, std::string_view key) {
    const Json* v = j.get(key);
    if (v == nullptr || v->kind != Json::Kind::number) {
        return std::unexpected(bad("no number \"" + std::string(key) + "\""));
    }
    long long n = 0;
    const auto [p, ec] = std::from_chars(v->text.data(), v->text.data() + v->text.size(), n);
    if (ec != std::errc() || p != v->text.data() + v->text.size() || n < 0 || n > 0xFFFFFFFFll) {
        return std::unexpected(bad("\"" + std::string(key) + "\" is not a whole number in range"));
    }
    return n;
}

}  // namespace

std::string serialize(const Receipt& receipt) {
    std::string out = body(receipt);
    const std::string digest = sha256_hex(out);
    out += digest_lead;
    out += digest;
    out += "\"\n}\n";
    return out;
}

std::expected<Receipt, Error> parse_receipt(std::string_view text) {
    const std::size_t at = text.rfind(digest_lead);
    if (at == std::string_view::npos || at == 0 || text[at - 1] != '\n') {
        return std::unexpected(bad("no digest line"));
    }
    const std::string_view tail = text.substr(at + digest_lead.size());
    if (tail.size() != 64 + 4 || tail.substr(64) != "\"\n}\n") {
        return std::unexpected(bad("the digest line is not the last, or not 64 hex digits"));
    }
    if (sha256_hex(text.substr(0, at)) != tail.substr(0, 64)) {
        return std::unexpected(refusal("the receipt's digest does not match its contents: it was changed"));
    }
    auto doc = parse_json(text);
    if (!doc) {
        return std::unexpected(bad(doc.error()));
    }
    const Json& j = *doc;
    if (j.kind != Json::Kind::object) {
        return std::unexpected(bad("not an object"));
    }
    Receipt r;
    auto version = need_string(j, "hydrogen");
    auto target = need_string(j, "target");
    auto outcome = need_string(j, "outcome");
    auto code = need_int(j, "exit_code");
    if (!version || !target || !outcome || !code) {
        return std::unexpected(!version ? version.error() : !target ? target.error() : !outcome ? outcome.error()
                                                                                                 : code.error());
    }
    r.version = *version;
    r.target = *target;
    r.outcome = *outcome;
    r.exit_code = static_cast<int>(*code);
    const Json* disabled = j.get("disabled");
    if (disabled == nullptr || disabled->kind != Json::Kind::array) {
        return std::unexpected(bad("no \"disabled\" list"));
    }
    for (const Json& d : disabled->items) {
        if (d.kind != Json::Kind::string) {
            return std::unexpected(bad("a disabled rule that is not a string"));
        }
        r.disabled.insert(d.text);
    }
    const Json* branches = j.get("all_branches");
    if (branches == nullptr || branches->kind != Json::Kind::boolean) {
        return std::unexpected(bad("no \"all_branches\" flag"));
    }
    r.all_branches = branches->boolean;
    const Json* build = j.get("build");
    if (build == nullptr || (build->kind != Json::Kind::null && build->kind != Json::Kind::object)) {
        return std::unexpected(bad("no \"build\" member"));
    }
    if (build->kind == Json::Kind::object) {
        ReceiptBuild b;
        auto cc = need_string(*build, "compile_commands");
        auto compiler = need_string(*build, "compiler");
        auto version = need_string(*build, "version");
        auto target = need_string(*build, "target");
        auto tidy = need_string(*build, "tidy");
        const Json* units = build->get("units");
        if (!cc || !compiler || !version || !target || !tidy || units == nullptr ||
            units->kind != Json::Kind::array) {
            return std::unexpected(bad("a build without its database, compiler, version, target, tidy and units"));
        }
        b.compile_commands = *cc;
        b.compiler = *compiler;
        b.version = *version;
        b.target = *target;
        b.tidy = *tidy;
        for (const Json& u : units->items) {
            auto file = need_string(u, "file");
            auto before = need_string(u, "before");
            auto after = need_string(u, "after");
            if (!file || !before || !after) {
                return std::unexpected(bad("a unit without its file, before and after"));
            }
            b.units.push_back(ReceiptUnit{*file, *before, *after});
        }
        r.build = std::move(b);
    }
    const Json* ref = j.get("refusal");
    if (ref != nullptr && ref->kind == Json::Kind::object) {
        auto file = need_string(*ref, "file");
        auto line = need_int(*ref, "line");
        auto reason = need_string(*ref, "reason");
        if (!file || !line || !reason) {
            return std::unexpected(bad("a refusal without its file, line and reason"));
        }
        r.refusal_file = *file;
        r.refusal_line = static_cast<std::uint32_t>(*line);
        r.refusal_reason = *reason;
    }
    const Json* files = j.get("files");
    if (files == nullptr || files->kind != Json::Kind::array) {
        return std::unexpected(bad("no \"files\" list"));
    }
    for (const Json& f : files->items) {
        ReceiptFile rf;
        auto path = need_string(f, "path");
        auto sha = need_string(f, "sha256");
        auto status = need_string(f, "status");
        if (!path || !sha || !status) {
            return std::unexpected(bad("a file without its path, sha256 and status"));
        }
        rf.path = *path;
        rf.sha256 = *sha;
        rf.status = *status;
        const Json* fs = f.get("findings");
        if (fs == nullptr || fs->kind != Json::Kind::array) {
            return std::unexpected(bad("a file without its findings"));
        }
        for (const Json& x : fs->items) {
            ReceiptFinding rx;
            auto rule = need_string(x, "rule");
            auto key = need_string(x, "key");
            auto line = need_int(x, "line");
            auto message = need_string(x, "message");
            auto decision = need_string(x, "decision");
            auto kind = need_string(x, "kind");
            if (!rule || !key || !line || !message || !decision || !kind) {
                return std::unexpected(bad("a finding without its rule, key, line, message, decision and kind"));
            }
            rx.kind = *kind;
            rx.rule = *rule;
            rx.key = *key;
            rx.line = static_cast<std::uint32_t>(*line);
            rx.message = *message;
            rx.decision = *decision;
            rf.findings.push_back(std::move(rx));
        }
        r.files.push_back(std::move(rf));
    }
    // Canonical or nothing: the receipt must be exactly what Hydrogen would
    // write for what it says, so no reformatting, reordering or extra member
    // passes for the same receipt.
    if (serialize(r) != text) {
        return std::unexpected(bad("it is not in Hydrogen's canonical form"));
    }
    return r;
}

std::expected<void, Error> write_receipt(const std::filesystem::path& path, const Receipt& receipt) {
    return write_file_atomic(path, serialize(receipt));
}

}  // namespace hydrogen
