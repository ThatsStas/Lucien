// The HTTP layer (DESIGN.md 5), counterpart of internal/api/server.go.
// Built under the FAST-PATH contract (docs/CPP-FAST-PATH-PLAN.md): the
// Go byte-parity regime is retired. OUR contracts: strict RFC 8259
// input via nlohmann (duplicate keys last-wins, unknown members
// ignored, exact lowercase field names, ill-formed UTF-8 rejected),
// our own short error texts, whole-second RFC 3339 UTC timestamps.
// Chassis: envelope, auth gate, access log, health, 404 shapes; read
// routes (list/tags/get); create routes (JSON + multipart audio).
// The mutation arms (append/patch/delete/reindex) land in S2.

#include "api/server.h"

#include <httplib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api/json.h"
#include "domain/note.h"
#include "jsonutil/jsonutil.h"
#include "store/codec.h"
#include "third_party/sha256/sha256.h"

namespace lucien::api {
namespace {

// The per-request reason carrier. Go's responseMeta rides the
// statusWriter (server.go:94-120); httplib offers the type-erased
// res.user_data instead, and the access-log wrapper brackets its life.
struct ReasonSlot {
    std::string reason;
};

// Go logs r.RemoteAddr (server.go:137,165,170). httplib fills
// req.remote_addr/remote_port from the socket peer before the handler
// runs; X-Forwarded-For is honored only when the TCP peer itself is a
// configured trusted proxy, and the port configures none, so the value
// is the true peer. Shape: Go's ip:port.
std::string FormatRemote(const httplib::Request& req) {
    return req.remote_addr + ":" + std::to_string(req.remote_port);
}

// Log-field sanitizer (OUR contract): interpolated fields can carry
// attacker-controlled bytes — the request path arrives
// PERCENT-DECODED (a crafted target smuggles CR/LF), and reason texts
// echo query values and multipart filenames. Left raw, either forges
// log records and breaches the one-line-per-request invariant
// physically. Every control character (C0 and DEL) is percent-encoded
// (%XX, uppercase hex) before interpolation; printables and UTF-8 pass
// through untouched.
std::string SanitizeLogField(std::string_view s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7f) {
            out += '%';
            out += kHex[(uc >> 4) & 0xf];
            out += kHex[uc & 0xf];
        } else {
            out += c;
        }
    }
    return out;
}

// server.go:125-139's access line. Two call sites preserve Go's
// one-line-per-request invariant: the handler wrapper for requests
// that reach a handler, and the pre-request auth seam for bounces
// that never reach one.
void EmitAccess(const std::shared_ptr<log::Logger>& logger,
                const httplib::Request& req, int status,
                std::chrono::steady_clock::duration dur,
                const std::string& reason) {
    const auto dur_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(dur).count();
    logger->Log(log::Level::Debug, "http request method=" + req.method +
                                       " path=" + SanitizeLogField(req.path) +
                                       " status=" + std::to_string(status) +
                                       " dur_ms=" + std::to_string(dur_ms) +
                                       " remote=" + FormatRemote(req) +
                                       " reason=" + SanitizeLogField(reason));
}

// server.go:749-758's jsonOut: Content-Type application/json, the
// compact body, and Go's Encoder.Encode trailing newline. The body is
// pre-serialized by the api/json emitters: nlohmann plays the PARSING
// role only (the stack ruling), and no nlohmann dump reproduces Go's
// escape rules anyway (U+2028/U+2029 stay raw there; Go escapes them
// even without the HTML set).
void JsonOut(httplib::Response& res, int status, std::string_view body) {
    res.status = status;
    res.set_content(std::string(body) + "\n", "application/json");
}

// server.go:760-764's jsonErr: the {"error": msg} envelope, and the
// reason rides the per-request slot so the access line can state it.
void JsonErr(httplib::Response& res, int status, std::string_view msg) {
    if (auto pp = res.user_data.get<ReasonSlot*>("lucien_reason")) {
        (*pp)->reason = std::string(msg);
    }
    JsonOut(res, status, ErrorEnvelope(msg));
}

// subtle.ConstantTimeCompare's counterpart (server.go:189): XOR
// accumulation, no early exit. Like Go, unequal lengths answer false
// immediately (lengths are public; only the bytes are secret).
bool ConstantTimeEquals(std::span<const unsigned char> a,
                        std::span<const unsigned char> b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char acc = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        acc |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return acc == 0;
}

// hex.DecodeString's counterpart: invalid input (odd length, non-hex
// digit, upper or lower case alike) reads as nullopt, which the caller
// skips exactly as Go skips the decode error.
std::optional<std::vector<unsigned char>> HexDecode(std::string_view s) {
    if (s.size() % 2 != 0) {
        return std::nullopt;
    }
    std::vector<unsigned char> out;
    out.reserve(s.size() / 2);
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < s.size(); i += 2) {
        const int hi = hex_val(s[i]);
        const int lo = hex_val(s[i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return out;
}

// server.go:179-194's matchClient: hash the candidate, constant-time
// compare against every configured hash, return the client name.
// Comparison cost is identical for every client: no timing signal
// about which one matched. "" means no client matched.
std::string MatchClient(const std::vector<config::Client>& clients,
                        const std::string& token) {
    if (token.empty()) {
        return "";
    }
    const auto sum = sha256::Compute(
        std::as_bytes(std::span<const char>(token.data(), token.size())));
    for (const auto& c : clients) {
        auto want = HexDecode(c.token_sha256);
        if (!want || want->size() != sum.size()) {
            continue;
        }
        if (ConstantTimeEquals(sum, *want)) {
            return c.name;
        }
    }
    return "";
}

// server.go:153-162's decision ladder: empty reason = accepted, and
// client_out names the matched client.
std::string AuthReason(const std::vector<config::Client>& clients,
                       const httplib::Request& req, std::string* client_out) {
    const std::string h      = req.get_header_value("Authorization");
    const std::string prefix = "Bearer ";
    if (h.empty()) {
        return "missing_header";
    }
    if (h.compare(0, prefix.size(), prefix) != 0) {
        return "malformed_header";
    }
    *client_out = MatchClient(clients, h.substr(prefix.size()));
    return client_out->empty() ? "unknown_token" : "";
}

// ---- the read routes --------------------------------------------------------

// Parses a simple duration: an optional leading '-', digits, and a unit
// suffix (ns, us, ms, s, m, h). OUR contract (the Go ParseDuration
// replica is retired): no fractional magnitudes, no compound sums, no
// unicode micro-sign. Overflow answers nullopt.
std::optional<std::chrono::nanoseconds> ParseDuration(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    std::size_t i                  = (s[0] == '-') ? 1 : 0;
    const std::size_t digits_start = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        ++i;
    }
    if (i == digits_start) {
        return std::nullopt;
    }
    int64_t mult                = 0;
    const std::string_view unit = s.substr(i);
    if (unit == "ns") {
        mult = 1;
    } else if (unit == "us") {
        mult = 1000;
    } else if (unit == "ms") {
        mult = 1000000;
    } else if (unit == "s") {
        mult = 1000000000LL;
    } else if (unit == "m") {
        mult = 60LL * 1000000000LL;
    } else if (unit == "h") {
        mult = 3600LL * 1000000000LL;
    } else {
        return std::nullopt;
    }

    const std::string magnitude(s.substr(digits_start, i - digits_start));
    errno               = 0;
    char* end           = nullptr;
    const long long mag = std::strtoll(magnitude.c_str(), &end, 10);
    if (errno == ERANGE || end == nullptr || *end != '\0') {
        return std::nullopt;
    }
    if (mag > std::numeric_limits<int64_t>::max() / mult) {
        return std::nullopt;
    }
    const long long signed_mag = (s[0] == '-') ? -mag : mag;
    return std::chrono::nanoseconds(signed_mag * mult);
}

// Parses a strict integer: optional sign, digits only, full consumption,
// int64 range. Leading whitespace is rejected (OUR contract; the Go Atoi
// replica is retired).
bool ParseInt(std::string_view s, long long* out) {
    if (s.empty()) {
        return false;
    }
    const char first = s[0];
    if (first == ' ' || first == '\t' || first == '\n' || first == '\r' ||
        first == '\v' || first == '\f') {
        return false;
    }
    const std::string str(s);
    errno             = 0;
    char* end         = nullptr;
    const long long v = std::strtoll(str.c_str(), &end, 10);
    if (errno == ERANGE || end == str.c_str() || *end != '\0') {
        return false;
    }
    *out = v;
    return true;
}

// parseAge (OUR contract): day suffixes ("7d") take an integer path
// rejecting negatives; everything else is a simple duration. Ages round
// UP to whole seconds (ceil), which keeps the index's "> 0" disable
// guard meaningful and non-positive ages inert.
std::optional<std::chrono::seconds> ParseAge(std::string_view v) {
    if (v.ends_with("d")) {
        long long n = 0;
        if (!ParseInt(v.substr(0, v.size() - 1), &n) || n < 0) {
            return std::nullopt;
        }
        // The day multiply needs the same range guard ParseDuration
        // carries: seconds(n) * 86400 overflows signed int64 (UB) for
        // n above INT64_MAX / 86400. Reject; the caller answers 400.
        if (n > std::numeric_limits<long long>::max() / 86400) {
            return std::nullopt;
        }
        return std::chrono::seconds(n) * 86400;
    }
    const auto d = ParseDuration(v);
    if (!d) {
        return std::nullopt;
    }
    return std::chrono::ceil<std::chrono::seconds>(*d);
}

// server.go:735-747's parseBool: "" skips the filter, true/false set
// it, anything else is invalid.
enum class BoolParse { Absent, True, False, Invalid };

BoolParse ParseBool(std::string_view v) {
    if (v.empty()) {
        return BoolParse::Absent;
    }
    if (v == "true") {
        return BoolParse::True;
    }
    if (v == "false") {
        return BoolParse::False;
    }
    return BoolParse::Invalid;
}

// Go's q.Get: the FIRST value of a key (absent reads as ""). httplib's
// Params is an insertion-ordered multimap, so "first" is query order.
std::string FirstParam(const httplib::Params& params, std::string_view key) {
    const auto it = params.find(std::string(key));
    return it == params.end() ? std::string() : it->second;
}

// server.go:546-562's storeErr: the sentinel map. Go's default arm maps
// EVERYTHING ELSE to 400 with the error text (comment aspirational, code
// is law); the C++ kinds mirror the sentinels one-for-one.
void StoreErr(httplib::Response& res,
              const std::shared_ptr<log::Logger>& logger,
              const store::StoreError& err) {
    switch (err.kind) {
        case store::StoreErrorKind::NotFound:
            JsonErr(res, 404, "note not found");
            break;
        case store::StoreErrorKind::Corrupt:
            logger->Log(log::Level::Error,
                        "corrupt note file err=" + err.message);
            JsonErr(res, 500, "note file corrupt");
            break;
        case store::StoreErrorKind::Io:
            // The taxonomy declares Io a SERVER error (errors.h): a
            // disk or git failure is not the client's fault, so it
            // answers 500, and the assembled internal text stays in
            // the log instead of leaking into the envelope.
            logger->Log(log::Level::Error, "store io err=" + err.message);
            JsonErr(res, 500, "storage failure");
            break;
        case store::StoreErrorKind::PendingTranscription:
            JsonErr(res, 409, "transcription in flight; retry after it lands");
            break;
        case store::StoreErrorKind::EntryNotFound:
            JsonErr(res, 400, err.message);
            break;
        case store::StoreErrorKind::UnsupportedAudio:
            JsonErr(res, 415, err.message);
            break;
        default:
            JsonErr(res, 400, err.message);
            break;
    }
}

// handleList: every query parameter of DESIGN.md 5.4, validated in the
// documented order, then the index query. modified_since rides the
// codec's RFC3339 parser (OUR contract: lenient read — fractions
// truncate, offsets honour; leap seconds and malformed shapes reject).
void HandleList(const httplib::Request& req, httplib::Response& res,
                index::Index& idx, store::Store& store,
                const std::shared_ptr<log::Logger>& logger) {
    index::Filters f;
    f.now = store.Now();
    // state: repeated param, OR-combined; each value must be valid.
    for (const auto& kv : req.params) {
        if (kv.first != "state") {
            continue;
        }
        if (!domain::IsValidState(kv.second)) {
            JsonErr(res, 400, "invalid state " + kv.second);
            return;
        }
        f.states.push_back(kv.second);
    }
    // tag: repeated param, AND-combined; no validation (the index
    // matches literally).
    for (const auto& kv : req.params) {
        if (kv.first == "tag") {
            f.tags.push_back(kv.second);
        }
    }
    f.q                       = FirstParam(req.params, "q");
    const std::string min_age = FirstParam(req.params, "min_age");
    if (!min_age.empty()) {
        const auto d = ParseAge(min_age);
        if (!d) {
            JsonErr(res, 400, "invalid min_age " + min_age);
            return;
        }
        f.min_age = *d;
    }
    const std::string max_age = FirstParam(req.params, "max_age");
    if (!max_age.empty()) {
        const auto d = ParseAge(max_age);
        if (!d) {
            JsonErr(res, 400, "invalid max_age " + max_age);
            return;
        }
        f.max_age = *d;
    }
    const std::string modified_since = FirstParam(req.params, "modified_since");
    if (!modified_since.empty()) {
        const auto t = store::ParseTimestamp(modified_since);
        if (!t) {
            JsonErr(res, 400, "invalid modified_since " + modified_since);
            return;
        }
        f.modified_since = *t;
    }
    switch (ParseBool(FirstParam(req.params, "remind_due"))) {
        case BoolParse::Absent:
            break;
        case BoolParse::True:
            f.remind_due = true;
            break;
        case BoolParse::False:
            f.remind_due = false;
            break;
        case BoolParse::Invalid:
            JsonErr(res, 400, "invalid remind_due");
            return;
    }
    switch (ParseBool(FirstParam(req.params, "defer_due"))) {
        case BoolParse::Absent:
            break;
        case BoolParse::True:
            f.defer_due = true;
            break;
        case BoolParse::False:
            f.defer_due = false;
            break;
        case BoolParse::Invalid:
            JsonErr(res, 400, "invalid defer_due");
            return;
    }
    const std::string proc = FirstParam(req.params, "processing_status");
    if (!proc.empty()) {
        if (proc != "pending" && proc != "running" && proc != "failed") {
            JsonErr(res, 400, "invalid processing_status " + proc);
            return;
        }
        f.processing_status = proc;
    }
    const std::string limit_s = FirstParam(req.params, "limit");
    if (!limit_s.empty()) {
        long long n = 0;
        if (!ParseInt(limit_s, &n) || n < 0) {
            JsonErr(res, 400, "invalid limit");
            return;
        }
        // The index clamps >1000 to 1000; saturating here keeps the
        // int cast in-domain with the same observable result.
        f.limit = static_cast<int>(std::clamp<long long>(n, 0, 1000));
    }
    const std::string offset_s = FirstParam(req.params, "offset");
    if (!offset_s.empty()) {
        long long n = 0;
        if (!ParseInt(offset_s, &n) || n < 0) {
            JsonErr(res, 400, "invalid offset");
            return;
        }
        // A past-the-max offset selects nothing either way.
        f.offset = static_cast<int>(
            std::clamp<long long>(n, 0, std::numeric_limits<int>::max()));
    }
    auto result = idx.Query(f);
    if (!result) {
        logger->Log(log::Level::Error,
                    "list query err=" + result.error().message);
        JsonErr(res, 500, "query failed");
        return;
    }
    JsonOut(res, 200, SerializeListResult(*result));
}

// server.go:388-396's handleTags: pure index read.
void HandleTags(httplib::Response& res, index::Index& idx,
                const std::shared_ptr<log::Logger>& logger) {
    auto tags = idx.Tags();
    if (!tags) {
        logger->Log(log::Level::Error,
                    "tags query err=" + tags.error().message);
        JsonErr(res, 500, "tags query failed");
        return;
    }
    JsonOut(res, 200, SerializeTags(*tags));
}

// server.go:398-405's handleGet: truth comes from the file.
void HandleGet(const std::string& id, httplib::Response& res,
               store::Store& store,
               const std::shared_ptr<log::Logger>& logger) {
    auto note = store.Read(id);
    if (!note) {
        StoreErr(res, logger, note.error());
        return;
    }
    JsonOut(res, 200, SerializeNoteCompact(*note));
}

// ---- the create routes
// -------------------------------------------------------

// The JSON decode cap (OUR contract): 1 MB. httplib buffers the whole
// body before the handler runs, so the cap is a post-buffer size check
// answering the 400 envelope with "request body too large".
constexpr std::size_t kMaxJSONBody = std::size_t{1} << 20;

// The both-forms-failed text (OUR contract): tags must be one of the
// two array shapes ParseTagsValue accepts.
constexpr std::string_view kBadTagsShape =
    "tags must be [\"name\",...] or [{\"name\":...,\"by\":...}]";

// ASCII whitespace trim (OUR contract): the text-required check and tag
// names trim ASCII whitespace only. Names padded exclusively with exotic
// Unicode spaces are not treated as blank.
std::string TrimSpaceAscii(std::string_view s) {
    const auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' ||
               c == '\r';
    };
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && ws(s[b])) {
        ++b;
    }
    while (e > b && ws(s[e - 1])) {
        --e;
    }
    return std::string(s.substr(b, e - b));
}

// createJSONReq (OUR contract): the fields the create route accepts.
// Unknown members are ignored; duplicate keys are last-wins (nlohmann);
// field names match exactly, lowercase. The tags field holds the parsed
// value; ParseTagsValue judges its shape.
struct CreateJsonReq {
    std::optional<std::string> text;
    bool has_tags = false;
    nlohmann::json tags;
    std::optional<std::string> state;
    std::optional<long long> priority;
    std::optional<std::string> remind_at;
    std::optional<std::string> defer_until;
    bool has_url = false;
};

// Field extractors: absent and null read as "not provided"; a wrong
// type answers "<field> must be a <want>".
std::expected<std::optional<std::string>, std::string> GetOptStringField(
    const nlohmann::json& doc, const char* field) {
    const auto it = doc.find(field);
    if (it == doc.end() || it->is_null()) {
        return std::optional<std::string>{std::nullopt};
    }
    if (!it->is_string()) {
        return std::unexpected(std::string(field) + " must be a string");
    }
    return it->get<std::string>();
}

std::expected<std::optional<long long>, std::string> GetOptIntField(
    const nlohmann::json& doc, const char* field) {
    const auto it = doc.find(field);
    if (it == doc.end() || it->is_null()) {
        return std::optional<long long>{std::nullopt};
    }
    if (!it->is_number_integer()) {
        return std::unexpected(std::string(field) + " must be an integer");
    }
    if (it->is_number_unsigned()) {
        const uint64_t wide = it->get<uint64_t>();
        if (wide >
            static_cast<uint64_t>(std::numeric_limits<long long>::max())) {
            return std::unexpected(std::string(field) + " must be an integer");
        }
        return static_cast<long long>(wide);
    }
    return it->get<long long>();
}

// Parses the request body under OUR JSON contract: strict RFC 8259 via
// nlohmann (ill-formed UTF-8, trailing garbage and malformed structures
// all fail), the top level must be an object, fields extract by type.
// Duplicate keys are last-wins; unknown members are ignored.
std::expected<CreateJsonReq, std::string> DecodeCreateJSON(
    std::string_view body) {
    CreateJsonReq req;
    // Depth-budget guard before the unlimited-recursion parser
    // (jsonutil.h): a hostile deep body answers the same blunt 400.
    if (jsonutil::ExceedsNestingBudget(body)) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const nlohmann::json::exception&) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    if (!doc.is_object()) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    auto text = GetOptStringField(doc, "text");
    if (!text)
        return std::unexpected(text.error());
    req.text   = *text;
    auto state = GetOptStringField(doc, "state");
    if (!state)
        return std::unexpected(state.error());
    req.state   = *state;
    auto remind = GetOptStringField(doc, "remind_at");
    if (!remind)
        return std::unexpected(remind.error());
    req.remind_at = *remind;
    auto defer    = GetOptStringField(doc, "defer_until");
    if (!defer)
        return std::unexpected(defer.error());
    req.defer_until = *defer;
    auto priority   = GetOptIntField(doc, "priority");
    if (!priority)
        return std::unexpected(priority.error());
    req.priority = *priority;
    if (const auto it = doc.find("tags"); it != doc.end() && !it->is_null()) {
        req.has_tags = true;
        req.tags     = *it;
    }
    if (const auto it = doc.find("url"); it != doc.end() && !it->is_null()) {
        req.has_url = true;
    }
    return req;
}

// parseTags (OUR contract): the tags value is EITHER an array of strings
// (null elements read as "") or an array of objects with "name"/"by"
// members (null elements are zero tags; null members leave their field
// zeroed; an empty "by" defaults to "human"). Unknown members are
// ignored. Anything else fails with the both-forms text.
std::expected<std::vector<domain::Tag>, std::string> ParseTagsValue(
    const nlohmann::json& v) {
    if (!v.is_array()) {
        return std::unexpected(std::string(kBadTagsShape));
    }
    bool form_one = true;
    for (const auto& el : v) {
        if (!el.is_string() && !el.is_null()) {
            form_one = false;
            break;
        }
    }
    std::vector<domain::Tag> tags;
    tags.reserve(v.size());
    if (form_one) {
        for (const auto& el : v) {
            const std::string name =
                el.is_null() ? std::string() : el.get<std::string>();
            if (TrimSpaceAscii(name).empty()) {
                return std::unexpected(std::string("tag with empty name"));
            }
            tags.push_back(domain::Tag{name, "human"});
        }
        return tags;
    }
    for (const auto& el : v) {
        if (el.is_null()) {
            tags.push_back(domain::Tag{{}, {}});
            continue;
        }
        if (!el.is_object()) {
            return std::unexpected(std::string(kBadTagsShape));
        }
        domain::Tag tag;
        for (const auto& m : el.items()) {
            const std::string& mk = m.key();
            if (mk != "name" && mk != "by") {
                continue;  // unknown members: ignored
            }
            const nlohmann::json& val = m.value();
            if (val.is_null()) {
                continue;  // null leaves the field zeroed
            }
            if (!val.is_string()) {
                return std::unexpected(std::string(kBadTagsShape));
            }
            if (mk == "name") {
                tag.name = val.get<std::string>();
            } else {
                tag.by = val.get<std::string>();
            }
        }
        if (tag.by.empty()) {
            tag.by = "human";
        }
        tags.push_back(tag);
    }
    return tags;
}

// The form-field flavor: empty means absent; anything else is JSON the
// contract must accept (invalid JSON and trailing bytes both fail).
std::expected<std::vector<domain::Tag>, std::string> ParseTagsField(
    std::string_view v) {
    if (v.empty()) {
        return std::vector<domain::Tag>{};
    }
    // Depth-budget guard (jsonutil.h): the same blunt shape error the
    // parse failure answers.
    if (jsonutil::ExceedsNestingBudget(v)) {
        return std::unexpected(std::string(kBadTagsShape));
    }
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(v);
    } catch (const nlohmann::json::exception&) {
        return std::unexpected(std::string(kBadTagsShape));
    }
    return ParseTagsValue(parsed);
}
// parseTimes (OUR contract): each present field parses as RFC 3339
// through the codec's canonical parser (lenient read: fractions
// truncate, offsets honour), remind first then defer.
struct ParsedTimes {
    std::optional<store::Clock::time_point> remind_at;
    std::optional<store::Clock::time_point> defer_until;
};

std::expected<ParsedTimes, std::string> ParseTimesCreate(
    const std::optional<std::string>& remind,
    const std::optional<std::string>& defer_until) {
    ParsedTimes out;
    if (remind) {
        auto t = store::ParseTimestamp(*remind);
        if (!t) {
            return std::unexpected(std::string("remind_at must be ISO 8601"));
        }
        out.remind_at = *t;
    }
    if (defer_until) {
        auto t = store::ParseTimestamp(*defer_until);
        if (!t) {
            return std::unexpected(std::string("defer_until must be ISO 8601"));
        }
        out.defer_until = *t;
    }
    return out;
}

// File extension (OUR contract): scan backwards, stop at a path
// separator, return the suffix from the final dot; "" when there is
// none. Trailing separators are not stripped ("dir/" reads "").
std::string FileExtension(std::string_view filename) {
    for (std::size_t i = filename.size(); i-- > 0;) {
        if (filename[i] == '/') {
            break;
        }
        if (filename[i] == '.') {
            return std::string(filename.substr(i));
        }
    }
    return {};
}

// The upload's normalized extension: one leading dot stripped, then
// ASCII-lowered. SupportedAudioExt does the whitelist check.
std::string NormalizeAudioExt(std::string_view filename) {
    std::string ext = FileExtension(filename);
    if (!ext.empty() && ext.front() == '.') {
        ext.erase(0, 1);
    }
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + 32);
        }
    }
    return ext;
}

// The create route's JSON path (OUR contract): decode, reject url,
// require text, judge tags, parse times, range-check priority, create.
// Validation order is OURS and documented in the fast-path plan.
void CreateJSON(const httplib::Request& req, httplib::Response& res,
                store::Store& store,
                const std::shared_ptr<log::Logger>& logger) {
    if (req.body.size() > kMaxJSONBody) {
        JsonErr(res, 400, "request body too large");
        return;
    }
    auto decoded = DecodeCreateJSON(req.body);
    if (!decoded) {
        JsonErr(res, 400, decoded.error());
        return;
    }
    const CreateJsonReq& jr = *decoded;
    if (jr.has_url) {
        JsonErr(res, 400, "url notes are not supported");
        return;
    }
    if (!jr.text || TrimSpaceAscii(*jr.text).empty()) {
        JsonErr(res, 400, "text is required");
        return;
    }
    std::vector<domain::Tag> tags;
    if (jr.has_tags) {
        auto parsed = ParseTagsValue(jr.tags);
        if (!parsed) {
            JsonErr(res, 400, parsed.error());
            return;
        }
        tags = std::move(*parsed);
    }
    auto times = ParseTimesCreate(jr.remind_at, jr.defer_until);
    if (!times) {
        JsonErr(res, 400, times.error());
        return;
    }
    store::CreateRequest c_req;
    c_req.source_kind = "text";
    c_req.text        = *jr.text;
    c_req.tags        = std::move(tags);
    if (jr.state) {
        c_req.state = *jr.state;
    }
    c_req.remind_at   = times->remind_at;
    c_req.defer_until = times->defer_until;
    if (jr.priority && (*jr.priority < std::numeric_limits<int>::min() ||
                        *jr.priority > std::numeric_limits<int>::max())) {
        JsonErr(res, 400, "priority out of range");
        return;
    }
    if (jr.priority) {
        c_req.priority = static_cast<int>(*jr.priority);
    }
    auto created = store.Create(c_req);
    if (!created) {
        StoreErr(res, logger, created.error());
        return;
    }
    JsonOut(res, 201, R"({"id":)" + JsonQuoted(created->id) + "}");
}

// The create route's multipart path: httplib has already buffered the
// form (an oversize body answers the library's bare 413 before the
// handler, and malformed multipart the library's bare 400 — disclosed).
// OUR contract: the file part named "file" is required, its content is
// checked against max_upload (413), the extension against the audio
// whitelist (415), then the same validation ladder as the JSON path.
void CreateAudio(const httplib::Request& req, httplib::Response& res,
                 store::Store& store, int64_t max_upload,
                 const std::shared_ptr<log::Logger>& logger) {
    const auto file_it = req.form.files.find("file");
    if (file_it == req.form.files.end()) {
        JsonErr(res, 400, "file field is required");
        return;
    }
    const auto& file = file_it->second;
    if (static_cast<int64_t>(file.content.size()) > max_upload) {
        JsonErr(res, 413, "file too large");
        return;
    }
    const std::string ext = NormalizeAudioExt(file.filename);
    if (!store::SupportedAudioExt(ext)) {
        JsonErr(res, 415, "unsupported audio format ." + ext);
        return;
    }
    auto tags = ParseTagsField(req.form.get_field("tags"));
    if (!tags) {
        JsonErr(res, 400, tags.error());
        return;
    }
    store::CreateRequest c_req;
    c_req.source_kind = "audio";
    std::vector<std::byte> audio;
    audio.reserve(file.content.size());
    for (const char c : file.content) {
        audio.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
    }
    c_req.audio             = std::move(audio);
    c_req.audio_ext         = ext;
    c_req.tags              = std::move(*tags);
    const std::string state = req.form.get_field("state");
    if (!state.empty()) {
        c_req.state = state;
    }
    std::optional<long long> priority;
    const std::string priority_s = req.form.get_field("priority");
    if (!priority_s.empty()) {
        long long p = 0;
        if (!ParseInt(priority_s, &p)) {
            JsonErr(res, 400, "priority must be an integer");
            return;
        }
        priority = p;
    }
    const auto opt_if_non_empty =
        [](const std::string& s) -> std::optional<std::string> {
        if (s.empty()) {
            return std::nullopt;
        }
        return s;
    };
    auto times =
        ParseTimesCreate(opt_if_non_empty(req.form.get_field("remind_at")),
                         opt_if_non_empty(req.form.get_field("defer_until")));
    if (!times) {
        JsonErr(res, 400, times.error());
        return;
    }
    c_req.remind_at   = times->remind_at;
    c_req.defer_until = times->defer_until;
    if (priority && (*priority < std::numeric_limits<int>::min() ||
                     *priority > std::numeric_limits<int>::max())) {
        JsonErr(res, 400, "priority out of range");
        return;
    }
    if (priority) {
        c_req.priority = static_cast<int>(*priority);
    }
    auto created = store.Create(c_req);
    if (!created) {
        StoreErr(res, logger, created.error());
        return;
    }
    JsonOut(res, 201, R"({"id":)" + JsonQuoted(created->id) + "}");
}
// server.go:204-214's handleCreate: the Content-Type PREFIX switch.
void HandleCreate(const httplib::Request& req, httplib::Response& res,
                  store::Store& store, int64_t max_upload,
                  const std::shared_ptr<log::Logger>& logger) {
    const std::string ct = req.get_header_value("Content-Type");
    if (ct.rfind("multipart/form-data", 0) == 0) {
        CreateAudio(req, res, store, max_upload, logger);
    } else if (ct.rfind("application/json", 0) == 0) {
        CreateJSON(req, res, store, logger);
    } else {
        JsonErr(res, 415, "application/json or multipart/form-data required");
    }
}

// ---- the mutation routes: append, patch, delete, reindex --------------------
//
// OUR contracts (fast-path plan): the same decode boundary as create
// (strict RFC 8259, unknown members ignored, duplicate keys last-wins),
// the same envelope texts, success answers the FULL note JSON compact.
// A stale patch answers 409 with the full CURRENT note and no envelope
// (DESIGN.md 5.7: the client merges from it).

// Append's JSON decode: only "text" participates (unknown members are
// ignored per the create contract); absent reads as not provided.
std::expected<std::optional<std::string>, std::string> DecodeAppendJSON(
    std::string_view body) {
    // Depth-budget guard (jsonutil.h).
    if (jsonutil::ExceedsNestingBudget(body)) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const nlohmann::json::exception&) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    if (!doc.is_object()) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    return GetOptStringField(doc, "text");
}

// The append route's JSON path: decode, require text, append. The blank
// gate lives in the store (it runs before the note lookup, so a blank
// append to a missing note answers the blank text, matching the store's
// observable order).
void AppendJSON(const httplib::Request& req, httplib::Response& res,
                const std::string& id, store::Store& store,
                const std::shared_ptr<log::Logger>& logger) {
    if (req.body.size() > kMaxJSONBody) {
        JsonErr(res, 400, "request body too large");
        return;
    }
    auto decoded = DecodeAppendJSON(req.body);
    if (!decoded) {
        JsonErr(res, 400, decoded.error());
        return;
    }
    if (!*decoded) {
        JsonErr(res, 400, "text is required");
        return;
    }
    auto appended = store.AppendText(id, **decoded);
    if (!appended) {
        StoreErr(res, logger, appended.error());
        return;
    }
    JsonOut(res, 200, SerializeNoteCompact(*appended));
}

// The append route's multipart path: the file part is required, sized
// against max_upload (413) and extension-whitelisted (415) BEFORE the
// store call — the whitelist gates ahead of the note lookup, so a bad
// extension on a missing note still answers 415 (the AppendText path
// answers 404 there instead; the asymmetry is the store's, pinned by
// the tests).
void AppendAudio(const httplib::Request& req, httplib::Response& res,
                 const std::string& id, store::Store& store, int64_t max_upload,
                 const std::shared_ptr<log::Logger>& logger) {
    const auto file_it = req.form.files.find("file");
    if (file_it == req.form.files.end()) {
        JsonErr(res, 400, "file field is required");
        return;
    }
    const auto& file = file_it->second;
    if (static_cast<int64_t>(file.content.size()) > max_upload) {
        JsonErr(res, 413, "file too large");
        return;
    }
    const std::string ext = NormalizeAudioExt(file.filename);
    if (!store::SupportedAudioExt(ext)) {
        JsonErr(res, 415, "unsupported audio format ." + ext);
        return;
    }
    std::vector<std::byte> audio;
    audio.reserve(file.content.size());
    for (const char c : file.content) {
        audio.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
    }
    auto appended = store.AppendAudio(id, audio, ext);
    if (!appended) {
        StoreErr(res, logger, appended.error());
        return;
    }
    JsonOut(res, 200, SerializeNoteCompact(*appended));
}

// The append route's Content-Type PREFIX switch, same texts as create.
void HandleAppend(const httplib::Request& req, httplib::Response& res,
                  const std::string& id, store::Store& store,
                  int64_t max_upload,
                  const std::shared_ptr<log::Logger>& logger) {
    const std::string ct = req.get_header_value("Content-Type");
    if (ct.rfind("multipart/form-data", 0) == 0) {
        AppendAudio(req, res, id, store, max_upload, logger);
    } else if (ct.rfind("application/json", 0) == 0) {
        AppendJSON(req, res, id, store, logger);
    } else {
        JsonErr(res, 415, "application/json or multipart/form-data required");
    }
}

// patchJSONReq (OUR contract): the patch surface. base_modified is the
// optimistic-concurrency stamp and REQUIRED. The nullable timestamps
// distinguish three states: absent (leave alone), null (clear), string
// (set, parsed later). entry_edit members decode as zero when absent
// (the struct-zero rule), wrong types answer per-field texts.
struct PatchJsonReq {
    std::optional<std::string> base_modified;
    std::optional<std::string> state;
    bool has_tags = false;
    nlohmann::json tags;
    std::optional<long long> priority;
    bool set_remind_at = false;
    std::optional<std::string> remind_at;
    bool set_defer_until = false;
    std::optional<std::string> defer_until;
    bool has_entry_edit     = false;
    long long entry_edit_id = 0;
    std::string entry_edit_text;
};

std::expected<PatchJsonReq, std::string> DecodePatchJSON(
    std::string_view body) {
    PatchJsonReq req;
    // Depth-budget guard (jsonutil.h).
    if (jsonutil::ExceedsNestingBudget(body)) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const nlohmann::json::exception&) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    if (!doc.is_object()) {
        return std::unexpected(std::string("invalid JSON body"));
    }
    auto base = GetOptStringField(doc, "base_modified");
    if (!base)
        return std::unexpected(base.error());
    req.base_modified = *base;
    auto state        = GetOptStringField(doc, "state");
    if (!state)
        return std::unexpected(state.error());
    req.state = *state;
    if (const auto it = doc.find("tags"); it != doc.end() && !it->is_null()) {
        req.has_tags = true;
        req.tags     = *it;
    }
    auto priority = GetOptIntField(doc, "priority");
    if (!priority)
        return std::unexpected(priority.error());
    req.priority = *priority;
    // Nullable timestamps: PRESENT engages the setter; null clears, a
    // string carries the value, anything else is a type fault.
    if (const auto it = doc.find("remind_at"); it != doc.end()) {
        req.set_remind_at = true;
        if (it->is_null()) {
            // Cleared: remind_at stays disengaged.
        } else if (it->is_string()) {
            req.remind_at = it->get<std::string>();
        } else {
            return std::unexpected(
                std::string("remind_at must be a string or null"));
        }
    }
    if (const auto it = doc.find("defer_until"); it != doc.end()) {
        req.set_defer_until = true;
        if (it->is_null()) {
            // Cleared: defer_until stays disengaged.
        } else if (it->is_string()) {
            req.defer_until = it->get<std::string>();
        } else {
            return std::unexpected(
                std::string("defer_until must be a string or null"));
        }
    }
    if (const auto it = doc.find("entry_edit");
        it != doc.end() && !it->is_null()) {
        req.has_entry_edit = true;
        if (!it->is_object()) {
            return std::unexpected(std::string("entry_edit must be an object"));
        }
        // Bare keys inside the inner object; the getters' flat find
        // never matches a dotted name. The qualified label is wrapped
        // back on at the call site so the error texts stay
        // "entry_edit.id must be an integer" / "entry_edit.text must
        // be a string".
        auto eid = GetOptIntField(*it, "id");
        if (!eid) {
            return std::unexpected(std::string("entry_edit.") + eid.error());
        }
        req.entry_edit_id = eid->value_or(0);
        auto etext        = GetOptStringField(*it, "text");
        if (!etext) {
            return std::unexpected(std::string("entry_edit.") + etext.error());
        }
        req.entry_edit_text = etext->value_or(std::string());
    }
    return req;
}

// The patch route: decode, require and parse the base stamp, translate
// the fields into the store's Patch (the priority carrier is int64, so
// out-of-int32 literals travel to the store's range text), then Edit.
// Stale answers 409 with the full current note and a debug line naming
// the loser; other store errors ride storeErr; success answers the note.
void HandlePatch(const httplib::Request& req, httplib::Response& res,
                 const std::string& id, store::Store& store,
                 const std::shared_ptr<log::Logger>& logger) {
    if (req.body.size() > kMaxJSONBody) {
        JsonErr(res, 400, "request body too large");
        return;
    }
    auto decoded = DecodePatchJSON(req.body);
    if (!decoded) {
        JsonErr(res, 400, decoded.error());
        return;
    }
    const PatchJsonReq& jr = *decoded;
    if (!jr.base_modified) {
        JsonErr(res, 400, "base_modified is required");
        return;
    }
    auto base = store::ParseTimestamp(*jr.base_modified);
    if (!base) {
        JsonErr(res, 400, "base_modified must be ISO 8601");
        return;
    }
    store::Patch p;
    if (jr.state) {
        p.state = *jr.state;
    }
    if (jr.has_tags) {
        auto tags = ParseTagsValue(jr.tags);
        if (!tags) {
            JsonErr(res, 400, tags.error());
            return;
        }
        p.tags = std::move(*tags);
    }
    if (jr.priority) {
        p.priority = *jr.priority;
    }
    if (jr.set_remind_at) {
        p.set_remind_at = true;
        if (jr.remind_at) {
            auto t = store::ParseTimestamp(*jr.remind_at);
            if (!t) {
                JsonErr(res, 400, "remind_at must be ISO 8601");
                return;
            }
            p.remind_at = *t;
        }
    }
    if (jr.set_defer_until) {
        p.set_defer_until = true;
        if (jr.defer_until) {
            auto t = store::ParseTimestamp(*jr.defer_until);
            if (!t) {
                JsonErr(res, 400, "defer_until must be ISO 8601");
                return;
            }
            p.defer_until = *t;
        }
    }
    if (jr.has_entry_edit) {
        p.entry_edit = store::EntryEdit{jr.entry_edit_id, jr.entry_edit_text};
    }
    auto edited = store.Edit(id, p, *base);
    if (!edited) {
        const store::StoreError& err = edited.error();
        if (err.kind == store::StoreErrorKind::Stale && err.context) {
            // 409 + the full current note (no envelope): the client
            // merges from it. The debug line names the loser: which
            // note, what base the client claimed, what the store holds.
            logger->Log(log::Level::Debug,
                        "patch conflict id=" + id + " client_base_modified=" +
                            *jr.base_modified + " current_modified=" +
                            store::FormatTimestamp(err.context->modified));
            JsonOut(res, 409, SerializeNoteCompact(*err.context));
            return;
        }
        StoreErr(res, logger, err);
        return;
    }
    JsonOut(res, 200, SerializeNoteCompact(*edited));
}

// The delete route: trash the note, echo the REQUESTED id (the path's
// suffix, not any canonicalisation the store might do).
void HandleDelete(const httplib::Request&, httplib::Response& res,
                  const std::string& id, store::Store& store,
                  const std::shared_ptr<log::Logger>& logger) {
    auto deleted = store.Delete(id);
    if (!deleted) {
        StoreErr(res, logger, deleted.error());
        return;
    }
    JsonOut(res, 200, R"({"id":)" + JsonQuoted(id) + "}");
}

// The admin reindex route: scan the note files, rebuild the index,
// answer the receipt. Unreadable files warn and are skipped (the scan
// continues with what it could read); an index failure answers 500.
void HandleReindex(httplib::Response& res, store::Store& store,
                   index::Index& idx,
                   const std::shared_ptr<log::Logger>& logger) {
    std::vector<domain::Note> notes;
    auto all = store.All();
    if (!all) {
        logger->Log(log::Level::Warn, "reindex skipped unreadable files err=" +
                                          all.error().message);
    } else {
        notes = std::move(all->notes);
        if (!all->errors.empty()) {
            std::string joined;
            for (const auto& e : all->errors) {
                if (!joined.empty()) {
                    joined += "; ";
                }
                joined += e;
            }
            logger->Log(log::Level::Warn,
                        "reindex skipped unreadable files err=" + joined);
        }
    }
    auto n = idx.Reindex(notes);
    if (!n) {
        logger->Log(log::Level::Error, "reindex err=" + n.error().message);
        JsonErr(res, 500, "reindex failed");
        return;
    }
    logger->Log(log::Level::Info,
                "reindex complete scanned=" + std::to_string(notes.size()) +
                    " reindexed=" + std::to_string(*n));
    JsonOut(res, 200, R"({"reindexed":)" + std::to_string(*n) + "}");
}

}  // namespace

struct Server::Impl {
    store::Store* store = nullptr;
    index::Index* idx   = nullptr;
    std::vector<config::Client> clients;
    int64_t max_upload = 0;  // server.go:38's maxUpload
    std::shared_ptr<log::Logger> log;
};

Server::Server(store::Store& s, index::Index& idx, const config::Config& cfg,
               std::shared_ptr<log::Logger> logger)
    : impl_(std::make_unique<Impl>()) {
    impl_->store      = &s;
    impl_->idx        = &idx;
    impl_->clients    = cfg.clients;
    impl_->max_upload = static_cast<int64_t>(cfg.max_upload_mb) << 20;
    // server.go:43-45: nil -> slog.Default().
    impl_->log = logger ? std::move(logger) : log::Default();
}

Server::~Server() = default;

std::unique_ptr<httplib::Server> Server::BuildRouter() const {
    auto svr = std::make_unique<httplib::Server>();
    // main.go:99's ReadHeaderTimeout: 10s. httplib's read deadline
    // bounds the request line and headers as a whole and lifts once the
    // headers parse (the library clears it before the body), the same
    // header-only surface Go guards; the library default is 5s.
    svr->set_read_timeout(10);
    const auto logger  = impl_->log;
    const auto clients = impl_->clients;

    // server.go:125-139's withAccessLog: exactly one DEBUG line per
    // request that reaches a handler, mechanics only. The reason rides
    // res.user_data; the status is the response's final code, defaulting
    // to 200 like Go's statusWriter zero-means-ok rule; remote is the
    // true socket peer (FormatRemote). Auth bounces never reach this
    // wrapper — the pre-request gate below emits their line.
    auto WithAccessLog =
        [logger](
            std::function<void(const httplib::Request&, httplib::Response&)>
                inner) {
            return [logger, inner](const httplib::Request& req,
                                   httplib::Response& res) {
                ReasonSlot slot;
                res.user_data.set<ReasonSlot*>("lucien_reason", &slot);
                const auto start = std::chrono::steady_clock::now();
                inner(req, res);
                const int status = res.status >= 0 ? res.status : 200;
                EmitAccess(logger, req, status,
                           std::chrono::steady_clock::now() - start,
                           slot.reason);
            };
        };

    // server.go:143-173's requireAuth rides httplib's pre-request seam:
    // the library runs it after the route matches and BEFORE the body is
    // read (its own comment cites failed authentication as the motive),
    // so a rejected request never forces buffering a potentially large
    // body. The gate sees every matched request; matched_route carries
    // the REGISTERED pattern string, so the predicate below pins the
    // tier-2 registrations exactly, leaving health and the catch-all
    // ungated. A bounce answers the 401 envelope and emits
    // the access line HERE — the handler wrapper never runs for a
    // handled request — so the two emission sites together preserve one
    // line per request.
    const auto auth_gate = [logger, clients](const httplib::Request& req,
                                             httplib::Response& res) {
        if (req.matched_route != R"(/v1/[\s\S]*)") {
            return httplib::Server::HandlerResponse::Unhandled;
        }
        std::string client;
        const std::string reason = AuthReason(clients, req, &client);
        if (!reason.empty()) {
            logger->Log(log::Level::Warn,
                        "auth rejected reason=" + reason + " method=" +
                            req.method + " path=" + SanitizeLogField(req.path) +
                            " remote=" + FormatRemote(req));
            EmitAccess(logger, req, 401,
                       std::chrono::steady_clock::now() - req.start_time_,
                       "unauthorized");
            JsonErr(res, 401, "unauthorized");
            return httplib::Server::HandlerResponse::Handled;
        }
        logger->Log(log::Level::Debug,
                    "auth accepted client=" + client + " method=" + req.method +
                        " path=" + SanitizeLogField(req.path) +
                        " remote=" + FormatRemote(req));
        return httplib::Server::HandlerResponse::Unhandled;
    };
    svr->set_pre_request_handler(auth_gate);

    // Tier 1 (server.go:59): health, the only route outside auth.
    svr->Get("/v1/health",
             WithAccessLog([](const httplib::Request&, httplib::Response& res) {
                 JsonOut(res, 200, R"({"status":"ok"})");
             }));

    // server.go:78-79's default arm: unknown /v1/ routes answer the
    // JSON 404. The dispatch below carries every arm of the Go switch.
    const auto dispatch_default = [](const httplib::Request&,
                                     httplib::Response& res) {
        JsonErr(res, 404, "not found");
    };

    // server.go:60-82's dispatch: the method+path arms, all nine of
    // them. Dispatch stays UNIFORM — one handler per method tier — so
    // matched_route stays the tier pattern for the auth gate, which
    // keys on it literally.
    store::Store* const store_p = impl_->store;
    index::Index* const idx_p   = impl_->idx;
    const int64_t max_upload    = impl_->max_upload;
    const auto Dispatch         = [logger, store_p, idx_p, max_upload](
                                      const httplib::Request& req,
                                      httplib::Response& res) {
        // server.go:62-63: the FIRST switch case — POST /v1/notes.
        if (req.method == "POST" && req.path == "/v1/notes") {
            HandleCreate(req, res, *store_p, max_upload, logger);
            return;
        }
        // The append arm: POST under /v1/notes/ carrying the
        // /append suffix. The id is the middle; Go's TrimSuffix
        // leaves "append" itself intact when the suffix overlaps
        // the prefix (POST /v1/notes/append -> id "append" -> the
        // store's ULID gate answers 404), and an empty middle stays
        // empty. Mirrored exactly, corner for corner.
        if (req.method == "POST" && req.path.rfind("/v1/notes/", 0) == 0 &&
            req.path.size() >= 7 &&
            req.path.compare(req.path.size() - 7, 7, "/append") == 0) {
            std::string rest = req.path.substr(10);
            if (rest.size() >= 7 &&
                rest.compare(rest.size() - 7, 7, "/append") == 0) {
                rest.resize(rest.size() - 7);
            }
            HandleAppend(req, res, rest, *store_p, max_upload, logger);
            return;
        }
        // The admin reindex route.
        if (req.method == "POST" && req.path == "/v1/admin/reindex") {
            HandleReindex(res, *store_p, *idx_p, logger);
            return;
        }
        if (req.method == "GET") {
            if (req.path == "/v1/notes") {
                HandleList(req, res, *idx_p, *store_p, logger);
                return;
            }
            if (req.path == "/v1/tags") {
                HandleTags(res, *idx_p, logger);
                return;
            }
            // server.go:70-71: HasPrefix "/v1/notes/" -> the id is
            // the suffix (empty suffix included: the store answers
            // NotFound, and traversal ids die on the store's
            // ULID validation exactly as Go's tree dies on them).
            if (req.path.rfind("/v1/notes/", 0) == 0) {
                HandleGet(req.path.substr(10), res, *store_p, logger);
                return;
            }
        }
        // The patch and delete arms: any suffix under /v1/notes/
        // (empty and slashed ids included — the store's ULID gate
        // answers them 404, exactly as the GET arm's does).
        if (req.method == "PATCH" && req.path.rfind("/v1/notes/", 0) == 0) {
            HandlePatch(req, res, req.path.substr(10), *store_p, logger);
            return;
        }
        if (req.method == "DELETE" && req.path.rfind("/v1/notes/", 0) == 0) {
            HandleDelete(req, res, req.path.substr(10), *store_p, logger);
            return;
        }
        JsonErr(res, 404, "not found");
    };

    // Tier 2 (server.go:60-82): the /v1/ subtree under auth. httplib
    // has no middleware, so the subtree registers per method; auth
    // rides the pre-request gate above (matched_route pins these
    // registrations), and each registration runs the access-log wrapper
    // around the dispatch — the same nesting as Go's
    // withAccessLog(mux.Handle("/v1/", auth)). The wildcard spells '.'
    // as the character class [\s\S] because httplib percent-decodes
    // the target into req.path, so an encoded LF/CR ("%0A") lands in
    // the path, and the ECMAScript grammar's '.' excludes line
    // terminators: it would match NO regex route, stripping the
    // envelope, the access line and the gate. [\s\S] matches any
    // character, so such a request routes exactly as Go's mux routes
    // it. (An inline (?s) flag would express the same widening, but
    // the platform's std::regex rejects inline modifier groups under
    // the ECMAScript grammar, and patching the vendored matcher would
    // forfeit the header's byte-identity with upstream.) Unpinned
    // corner: Go's mux 301-redirects "/v1" to "/v1/"; httplib answers
    // the JSON 404 instead.
    auto authed = WithAccessLog(Dispatch);
    svr->Get(R"(/v1/[\s\S]*)", authed);
    svr->Post(R"(/v1/[\s\S]*)", authed);
    svr->Put(R"(/v1/[\s\S]*)", authed);
    svr->Patch(R"(/v1/[\s\S]*)", authed);
    svr->Delete(R"(/v1/[\s\S]*)", authed);
    svr->Options(R"(/v1/[\s\S]*)", authed);

    // Tier 3 (server.go:83-85): the "/" catch-all outside /v1 — no
    // auth, the JSON 404, still access-logged. Same [\s\S] wildcard
    // as tier 2, so encoded control characters route here too.
    auto not_found = WithAccessLog(dispatch_default);
    svr->Get(R"([\s\S]*)", not_found);
    svr->Post(R"([\s\S]*)", not_found);
    svr->Put(R"([\s\S]*)", not_found);
    svr->Patch(R"([\s\S]*)", not_found);
    svr->Delete(R"([\s\S]*)", not_found);
    svr->Options(R"([\s\S]*)", not_found);

    return svr;
}

}  // namespace lucien::api
