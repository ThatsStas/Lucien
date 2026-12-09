#include "config.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <toml.hpp>

namespace lucien::config {
namespace {

// The declared schema. Anything else in the document is an unknown key,
// the contract BurntSushi's MetaData.Undecoded() feeds to the Go loader's
// "config: unknown key(s): ..." error.
constexpr std::array<std::string_view, 16> kTopLevelKeys = {
    "bind",
    "port",
    "notes_dir",
    "index_path",
    "clients",
    "whisper_url",
    "whisper_language",
    "backoff_base_seconds",
    "backoff_factor",
    "backoff_cap_seconds",
    "max_retries",
    "worker_idle_poll_seconds",
    "trash_retention_days",
    "max_upload_mb",
    "tls_cert_file",
    "tls_key_file",
};
constexpr std::array<std::string_view, 2> kClientKeys = {"name",
                                                         "token_sha256"};

// Mimics Go's %q for the values that reach these messages: printable ASCII
// passes through, quote, backslash, the C0 controls (letter escapes where
// Go has them, \xNN otherwise) and DEL get escaped. Copied from
// domain/note.cc, which carries the same KNOWN GAPS note: Go also escapes
// non-printable Unicode runes and malformed UTF-8 bytes; this
// implementation passes both through raw. The phase-4 upgrade must land in
// both copies (or lift them into a shared util at that point).
std::string QuoteGo(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (const unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\a':  // 0x07
                out += "\\a";
                break;
            case '\b':  // 0x08
                out += "\\b";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\v':  // 0x0b
                out += "\\v";
                break;
            case '\f':  // 0x0c
                out += "\\f";
                break;
            case '\r':
                out += "\\r";
                break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\x";
                    out += kHex[c >> 4];
                    out += kHex[c & 0x0f];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}

bool IsHex64(std::string_view s) {
    if (s.size() != 64)
        return false;
    for (const char ch : s) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                         (ch >= 'A' && ch <= 'F');
        if (!hex)
            return false;
    }
    return true;
}

// Emulates the observable contract of the Go loader's url.Parse gate:
// an absolute URL whose scheme is http or https (Go lowercases the scheme,
// so "HTTP://..." passes) with a non-empty host. SIMPLIFICATIONS vs Go's
// full parser, all outside anything the tests or the whisper client reach:
// (1) control characters and spaces are rejected wholesale, while Go
// rejects control characters anywhere but spaces only inside the host or
// userinfo, so this gate is STRICTER for spaces in path/query
// ("http://h/a b" passes Go, fails here); (2) userinfo is stripped at the
// last '@' before the emptiness check (Go's u.Host excludes userinfo);
// (3) port syntax is not validated (Go rejects a malformed port at parse
// time; a bad port here fails loudly at first request instead), and
// neither are percent-escapes (Go rejects "%zz" at parse time, this gate
// never inspects escapes); (4) IPv6 brackets are not validated
// ("http://[::1/x" passes here, fails Go's "missing ']'" check).
bool IsAbsoluteHTTPURL(std::string_view s) {
    for (const unsigned char c : s) {
        if (c <= 0x20 || c == 0x7f)
            return false;
    }
    const auto colon = s.find(':');
    if (colon == std::string_view::npos)
        return false;
    const std::string_view scheme = s.substr(0, colon);
    // Scheme grammar: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
    if (scheme.empty())
        return false;
    const char first = scheme[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z')))
        return false;
    for (const char c : scheme.substr(1)) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) {
            return false;
        }
    }
    std::string lowered(scheme);
    std::transform(
        lowered.begin(), lowered.end(), lowered.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lowered != "http" && lowered != "https")
        return false;
    // An opaque URI ("http:path") has no host in Go and fails the gate.
    std::string_view rest = s.substr(colon + 1);
    if (rest.rfind("//", 0) != 0)
        return false;
    rest.remove_prefix(2);
    const auto authority_end   = rest.find_first_of("/?#");
    std::string_view authority = rest.substr(0, authority_end);
    if (const auto at = authority.find_last_of('@');
        at != std::string_view::npos) {
        authority.remove_prefix(at + 1);
    }
    return !authority.empty();
}

// Strict field getters: an absent key yields the zero value (Go leaves the
// struct field at its zero value), but a PRESENT key of the wrong TOML type
// is a decode error in BurntSushi, so it surfaces under the same
// "config: parse:" envelope instead of being swallowed.
std::expected<std::string, std::string> GetStr(const toml::table& tbl,
                                               std::string_view key) {
    if (!tbl.contains(key))
        return std::string{};
    const auto value = tbl[key].value<std::string>();
    if (!value) {
        return std::unexpected("config: parse: key \"" + std::string(key) +
                               "\": expected string");
    }
    return *value;
}

std::expected<int64_t, std::string> GetInt(const toml::table& tbl,
                                           std::string_view key) {
    if (!tbl.contains(key))
        return int64_t{0};
    const auto node = tbl[key];
    // Kind-strict on purpose: toml++'s value<int64_t>() coerces bool to
    // int (true -> 1), while BurntSushi rejects bool->int at decode time.
    // is_integer() admits genuine TOML integers only; on such a node
    // value<int64_t>() is exact.
    if (!node.is_integer()) {
        return std::unexpected("config: parse: key \"" + std::string(key) +
                               "\": expected integer");
    }
    return *node.value<int64_t>();
}

}  // namespace

std::expected<Config, std::string> Parse(std::string_view data) {
    toml::table tbl;
    try {
        tbl = toml::parse(data);
    } catch (const toml::parse_error& e) {
        return std::unexpected(std::string("config: parse: ") + e.what());
    }

    // Decode phase (BurntSushi's toml.Decode): every declared field with
    // its type check, then the clients array of tables.
    Config cfg;

    struct StrField {
        std::string_view key;
        std::string* dest;
    };
    const StrField str_fields[] = {
        {"bind", &cfg.bind},
        {"notes_dir", &cfg.notes_dir},
        {"index_path", &cfg.index_path},
        {"whisper_url", &cfg.whisper_url},
        {"whisper_language", &cfg.whisper_language},
        {"tls_cert_file", &cfg.tls_cert_file},
        {"tls_key_file", &cfg.tls_key_file},
    };
    for (const auto& f : str_fields) {
        auto v = GetStr(tbl, f.key);
        if (!v)
            return std::unexpected(v.error());
        *f.dest = std::move(*v);
    }

    struct IntField {
        std::string_view key;
        int64_t* dest;
    };
    const IntField int_fields[] = {
        {"port", &cfg.port},
        {"backoff_base_seconds", &cfg.backoff_base_seconds},
        {"backoff_factor", &cfg.backoff_factor},
        {"backoff_cap_seconds", &cfg.backoff_cap_seconds},
        {"max_retries", &cfg.max_retries},
        {"worker_idle_poll_seconds", &cfg.worker_idle_poll_seconds},
        {"trash_retention_days", &cfg.trash_retention_days},
        {"max_upload_mb", &cfg.max_upload_mb},
    };
    for (const auto& f : int_fields) {
        auto v = GetInt(tbl, f.key);
        if (!v)
            return std::unexpected(v.error());
        *f.dest = *v;
    }

    if (tbl.contains("clients")) {
        const auto arr = tbl["clients"].as_array();
        if (!arr) {
            return std::unexpected(
                "config: parse: key \"clients\": expected array of tables");
        }
        for (const auto& el : *arr) {
            const auto el_tbl = el.as_table();
            if (!el_tbl) {
                return std::unexpected(
                    "config: parse: clients element: expected table");
            }
            Client client;
            auto name = GetStr(*el_tbl, "name");
            if (!name)
                return std::unexpected(name.error());
            auto token = GetStr(*el_tbl, "token_sha256");
            if (!token)
                return std::unexpected(token.error());
            client.name         = std::move(*name);
            client.token_sha256 = std::move(*token);
            cfg.clients.push_back(std::move(client));
        }
    }

    // Unknown-key phase (md.Undecoded()): BurntSushi reports the keys in
    // document order, nesting keys inside [[clients]] as "clients.<key>";
    // toml++'s table iteration order is unspecified, so the collected keys
    // are sorted for determinism. Single-key messages, the only case the
    // Go suite pins, are identical under either order. GRANULARITY GAP:
    // for an unknown TABLE BurntSushi enumerates the table key AND each
    // leaf beneath it ("client, client.name, client.token_sha256"), and
    // dotted keys recurse ("clients.aa.bb"); this walker reports only the
    // offending key itself ("client", "clients.aa"). The reject/accept
    // partition and the envelope are identical; only the message detail
    // differs (disclosed in the plan's config port notes).
    std::vector<std::string> unknown;
    for (const auto& [key, node] : tbl) {
        (void)node;
        const std::string_view kv(key);
        if (std::find(kTopLevelKeys.begin(), kTopLevelKeys.end(), kv) ==
            kTopLevelKeys.end()) {
            unknown.emplace_back(kv);
        }
    }
    if (tbl.contains("clients")) {
        if (const auto arr = tbl["clients"].as_array()) {
            for (const auto& el : *arr) {
                const auto el_tbl = el.as_table();
                if (!el_tbl)
                    continue;  // shape error already reported above
                for (const auto& [ckey, cnode] : *el_tbl) {
                    (void)cnode;
                    const std::string_view cv(ckey);
                    if (std::find(kClientKeys.begin(), kClientKeys.end(), cv) ==
                        kClientKeys.end()) {
                        unknown.push_back("clients." + std::string(cv));
                    }
                }
            }
        }
    }
    if (!unknown.empty()) {
        std::sort(unknown.begin(), unknown.end());
        std::string joined;
        for (std::size_t i = 0; i < unknown.size(); ++i) {
            if (i)
                joined += ", ";
            joined += unknown[i];
        }
        return std::unexpected("config: unknown key(s): " + joined);
    }

    // applyDefaults (config.go): only == 0 selects the default, so an
    // explicit negative reaches validate.
    if (cfg.whisper_language.empty())
        cfg.whisper_language = "auto";
    if (cfg.backoff_base_seconds == 0)
        cfg.backoff_base_seconds = 60;
    if (cfg.backoff_factor == 0)
        cfg.backoff_factor = 2;
    if (cfg.backoff_cap_seconds == 0)
        cfg.backoff_cap_seconds = 3600;
    if (cfg.max_retries == 0)
        cfg.max_retries = 10;
    if (cfg.worker_idle_poll_seconds == 0)
        cfg.worker_idle_poll_seconds = 30;
    if (cfg.trash_retention_days == 0)
        cfg.trash_retention_days = 30;
    if (cfg.max_upload_mb == 0)
        cfg.max_upload_mb = 50;

    // validate (config.go), in the Go check order.
    for (const auto& [name, value] :
         {std::pair<std::string_view, std::string_view>{"bind", cfg.bind},
          {"notes_dir", cfg.notes_dir},
          {"index_path", cfg.index_path},
          {"whisper_url", cfg.whisper_url}}) {
        if (value.empty()) {
            return std::unexpected(std::string("config: ") + std::string(name) +
                                   " is required");
        }
    }
    if (cfg.port < 0 || cfg.port > 65535) {
        return std::unexpected("config: port " + std::to_string(cfg.port) +
                               " out of range 0..65535");
    }
    if (cfg.clients.empty()) {
        return std::unexpected(
            "config: clients is required (at least one {name, token_sha256})");
    }
    std::set<std::string> seen;
    for (const auto& cl : cfg.clients) {
        if (cl.name.empty()) {
            return std::unexpected("config: client with empty name");
        }
        if (seen.count(cl.name)) {
            return std::unexpected("config: duplicate client name " +
                                   QuoteGo(cl.name));
        }
        seen.insert(cl.name);
        if (!IsHex64(cl.token_sha256)) {
            return std::unexpected("config: client " + QuoteGo(cl.name) +
                                   ": token_sha256 must be 64 hex chars");
        }
    }
    if (!IsAbsoluteHTTPURL(cfg.whisper_url)) {
        return std::unexpected("config: whisper_url " +
                               QuoteGo(cfg.whisper_url) +
                               " is not an absolute http(s) URL");
    }
    if (cfg.backoff_base_seconds <= 0) {
        return std::unexpected("config: backoff_base_seconds must be > 0");
    }
    if (cfg.backoff_factor < 1) {
        return std::unexpected("config: backoff_factor must be >= 1");
    }
    if (cfg.backoff_cap_seconds < cfg.backoff_base_seconds) {
        return std::unexpected(
            "config: backoff_cap_seconds must be >= backoff_base_seconds");
    }
    if (cfg.max_retries < 0) {
        return std::unexpected("config: max_retries must be >= 0");
    }
    if (cfg.worker_idle_poll_seconds < 0) {
        return std::unexpected("config: worker_idle_poll_seconds must be >= 0");
    }
    if (cfg.trash_retention_days <= 0) {
        return std::unexpected("config: trash_retention_days must be > 0");
    }
    if (cfg.max_upload_mb <= 0) {
        return std::unexpected("config: max_upload_mb must be > 0");
    }
    return cfg;
}

std::expected<Config, std::string> Load(const std::string& path) {
    // Go's os.ReadFile fails on a directory at the read step (EISDIR:
    // "read <path>: is a directory") and config.go wraps that in the read
    // envelope. libstdc++'s ifstream "opens" a directory successfully and
    // reads nothing, which would flow an empty document into validate;
    // detect the directory and mirror Go's error class.
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        return std::unexpected("config: read " + path + ": read " + path +
                               ": is a directory");
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        // Go wraps the *fs.PathError ("open <path>: <reason>"); the C++
        // loader flattens it to the errno reason. Untested surface: the
        // startup path logs and exits either way.
        const int err = errno;
        return std::unexpected("config: read " + path + ": " +
                               std::generic_category().message(err));
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return Parse(buf.str());
}

}  // namespace lucien::config