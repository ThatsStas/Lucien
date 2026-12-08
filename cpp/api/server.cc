// The HTTP layer (DESIGN.md 5), counterpart of internal/api/server.go.
// Slice 4.1 landed the chassis (envelope, auth gate, access log, health,
// 404 shapes); slice 4.2 added the read routes (GET /v1/notes with the
// full query-parameter surface, GET /v1/tags, GET /v1/notes/:id, the
// storeErr mapper); slice 4.3 adds the create routes (POST /v1/notes:
// the JSON decode with Go's DisallowUnknownFields semantics and the
// multipart audio upload). The remaining arms grow slices 4.4-4.5; the
// dispatch default is server.go:78-79's arm until then.

#include "api/server.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api/json.h"
#include "domain/note.h"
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
    logger->Log(log::Level::Debug,
                "http request method=" + req.method + " path=" + req.path +
                    " status=" + std::to_string(status) +
                    " dur_ms=" + std::to_string(dur_ms) + " remote=" +
                    FormatRemote(req) + " reason=" + reason);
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
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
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
    const auto sum =
        sha256::Compute(std::as_bytes(std::span<const char>(token.data(), token.size())));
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
    const std::string h = req.get_header_value("Authorization");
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

// ---- slice 4.2: the read routes --------------------------------------------

// Go's time.ParseDuration replica (go1.27 time/format.go:1634-1731,
// probe-verified), translated operation-for-operation in INTEGER
// arithmetic: uint64 accumulation; leadingInt's two-stage overflow
// checks cap the integer part at exactly 2^63 (so 292-year nanosecond
// durations are legal); leadingFraction's sticky overflow freezes the
// accumulator and the scale while still consuming digits; the unit is
// the MAXIMAL run of non-digit, non-dot characters, looked up whole
// (ns/us/µs/μs/ms/s/m/h); per-term v > 2^63/unit and cumulative
// d > 2^63 checks; the final gate is asymmetric (a positive result
// must fit 2^63-1, a negative one wraps and admits MinInt64). Decimal
// magnitudes are legal ("1.5h"); unknown units ("7x") answer nullopt.
std::optional<std::chrono::nanoseconds> ParseDurationGo(std::string_view s) {
    constexpr uint64_t k2p63 = uint64_t{1} << 63;
    constexpr uint64_t k2p63_over_10 = k2p63 / 10;
    constexpr uint64_t kMaxPositive = k2p63 - 1;

    bool neg = false;
    if (!s.empty() && (s.front() == '-' || s.front() == '+')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s == "0") {
        return std::chrono::nanoseconds(0);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    uint64_t d = 0;
    while (!s.empty()) {
        // Go: the next character must be [0-9.].
        if (!(s.front() == '.' || (s.front() >= '0' && s.front() <= '9'))) {
            return std::nullopt;
        }
        // leadingInt: consume [0-9]*, rejecting anything above 2^63.
        const std::size_t pre_len = s.size();
        uint64_t v = 0;
        while (!s.empty() && s.front() >= '0' && s.front() <= '9') {
            if (v > k2p63_over_10) {
                return std::nullopt;
            }
            v = v * 10 + static_cast<uint64_t>(s.front() - '0');
            if (v > k2p63) {
                return std::nullopt;
            }
            s.remove_prefix(1);
        }
        const bool pre = pre_len != s.size();

        // leadingFraction: consume "."[0-9]*. On overflow Go freezes
        // the accumulator and the scale but keeps consuming digits.
        uint64_t f = 0;
        double scale = 1.0;
        bool post = false;
        if (!s.empty() && s.front() == '.') {
            s.remove_prefix(1);
            const std::size_t frac_len = s.size();
            bool frozen = false;
            while (!s.empty() && s.front() >= '0' && s.front() <= '9') {
                if (frozen) {
                    // Sticky overflow: consume, accumulate nothing.
                } else if (f > (k2p63 - 1) / 10) {
                    frozen = true;
                } else {
                    const uint64_t y =
                        f * 10 + static_cast<uint64_t>(s.front() - '0');
                    if (y > k2p63) {
                        frozen = true;
                    } else {
                        f = y;
                        scale *= 10.0;
                    }
                }
                s.remove_prefix(1);
            }
            post = frac_len != s.size();
        }
        if (!pre && !post) {
            // No digits at all (e.g. ".s" or "-.s").
            return std::nullopt;
        }

        // Unit: the maximal run of characters that are neither digits
        // nor '.', looked up as a whole.
        std::size_t run = 0;
        while (run < s.size() && s[run] != '.' &&
               !(s[run] >= '0' && s[run] <= '9')) {
            ++run;
        }
        if (run == 0) {
            return std::nullopt;  // missing unit
        }
        const std::string_view u = s.substr(0, run);
        s.remove_prefix(run);
        uint64_t unit = 0;
        if (u == "ns") {
            unit = 1;
        } else if (u == "us") {
            unit = 1000;
        } else if (u == "\xc2\xb5s") {  // U+00B5 MICRO SIGN
            unit = 1000;
        } else if (u == "\xce\xbcs") {  // U+03BC GREEK SMALL LETTER MU
            unit = 1000;
        } else if (u == "ms") {
            unit = 1000000;
        } else if (u == "s") {
            unit = 1000000000;
        } else if (u == "m") {
            unit = 60000000000;
        } else if (u == "h") {
            unit = 3600000000000;
        } else {
            return std::nullopt;  // unknown unit
        }

        if (v > k2p63 / unit) {
            return std::nullopt;
        }
        v *= unit;
        if (f > 0) {
            // Go: v += uint64(float64(f) * (float64(unit) / scale)).
            // Identical IEEE-754 double operations in the same order,
            // so the summand is bit-identical; f/scale < 1 keeps the
            // product near unit (at most 3.6e12), far inside uint64.
            v += static_cast<uint64_t>(static_cast<double>(f) *
                                       (static_cast<double>(unit) / scale));
            if (v > k2p63) {
                return std::nullopt;
            }
        }
        d += v;
        if (d > k2p63) {
            return std::nullopt;
        }
    }
    if (neg) {
        // gc's -Duration(d) is a modular negation: d == 2^63 yields
        // MinInt64 (probe: "-9223372036854775808ns" is valid).
        return std::chrono::nanoseconds(static_cast<int64_t>(uint64_t{0} - d));
    }
    if (d > kMaxPositive) {
        return std::nullopt;
    }
    return std::chrono::nanoseconds(static_cast<int64_t>(d));
}

// Go's strconv.Atoi replica: from_chars parses the OPTIONAL SIGN
// ITSELF and rejects a doubled sign ("--1", "++1", "+-1" are all
// invalid syntax in Go, probe-verified), so the ORIGINAL string goes
// to from_chars with no manual sign stripping. Out-of-range inputs
// answer out_of_range, matching Go's range error.
bool AtoiGo(std::string_view s, long long* out) {
    if (s.empty()) {
        return false;
    }
    long long v = 0;
    const char* first = s.data();
    const char* last = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(first, last, v);
    if (ec != std::errc{} || ptr != last) {
        return false;
    }
    *out = v;
    return true;
}

// server.go:724-733's parseAge: day suffixes ("7d") take an integer
// path rejecting negatives; everything else is a Go duration. Go's
// index cutoff is fmtTime(Now.Add(-age)) and both clocks are whole
// seconds, so the cutoff equals Now - ceil(age): floor(T - x) =
// T - ceil(x) for whole-second T. Rounding UP (never truncating)
// reproduces Go for every positive and negative duration; whole-
// second ages are untouched, and the index's "> 0" disable guard
// keeps its meaning (ceil maps (-1s, 0] to 0, matching Go's
// non-positive skip).
std::optional<std::chrono::seconds> ParseAge(std::string_view v) {
    if (v.ends_with("d")) {
        long long n = 0;
        if (!AtoiGo(v.substr(0, v.size() - 1), &n) || n < 0) {
            return std::nullopt;
        }
        return std::chrono::seconds(n) * 86400;
    }
    const auto d = ParseDurationGo(v);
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

// server.go:300-382's handleList: every query parameter of DESIGN.md
// 5.4, validated in Go's order, then the index query. modified_since
// rides the codec's canonical RFC3339 parser, which is STRICTER than
// Go's time.Parse(RFC3339) on two exotica (comma fractions, +24:00
// zones): disclosed in the plan's 4.2 paragraph.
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
    f.q = FirstParam(req.params, "q");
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
    const std::string modified_since =
        FirstParam(req.params, "modified_since");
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
        if (!AtoiGo(limit_s, &n) || n < 0) {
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
        if (!AtoiGo(offset_s, &n) || n < 0) {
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

// ---- slice 4.3: the create routes -------------------------------------------

// server.go:28's maxJSONBody: the decode cap. Go enforces it with
// http.MaxBytesReader(nil, ...) under the decoder, so an oversize body
// surfaces as a DECODE error ("http: request body too large") wearing
// the 400 envelope, not the library's bare 413 (probe-verified against
// go1.27). The port buffers first (httplib streams the whole body into
// the request before the handler runs), so the cap is a post-buffer
// size check with the same observable answer. Disclosed corner: Go's
// streaming decoder may accept a small first value trailed by oversize
// bytes it never reads; the port caps the whole body.
constexpr std::size_t kMaxJSONBody = std::size_t{1} << 20;

// server.go:654's both-forms-failed text.
constexpr std::string_view kBadTagsShape =
    "tags must be [\"name\",...] or [{\"name\":...,\"by\":...}]";

// Go's strings.TrimSpace trimmed to ASCII whitespace. Go trims the
// unicode.White_Space set (adding U+0085, U+00A0, U+1680, U+2000-200A,
// U+2028/9, U+202F, U+205F, U+3000); a name padded exclusively with one
// of those exotic spaces passes here where Go calls it empty. Disclosed.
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

// Go's encoding/json matches object keys to struct fields exactly
// first, then case-insensitively (unicode fold; ASCII covers every
// field name involved). The port mirrors exact-then-ASCII-fold.
bool AsciiIEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca + 32);
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb + 32);
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

// Go's UnmarshalTypeError kind words (probe-verified: booleans read as
// "bool", not "boolean").
const char* JsonKindWord(const nlohmann::ordered_json& v) {
    if (v.is_boolean()) {
        return "bool";
    }
    if (v.is_number()) {
        return "number";
    }
    if (v.is_string()) {
        return "string";
    }
    if (v.is_array()) {
        return "array";
    }
    if (v.is_object()) {
        return "object";
    }
    return "null";
}

// An integer that fits Go's int (int64 on this platform). nlohmann
// stores overlarge unsigned literals as doubles, which never satisfy
// either integer branch.
std::optional<long long> Int64OrNull(const nlohmann::ordered_json& v) {
    if (v.type() == nlohmann::detail::value_t::number_integer) {
        return v.get<long long>();
    }
    if (v.type() == nlohmann::detail::value_t::number_unsigned) {
        const auto u = v.get<unsigned long long>();
        if (u <= static_cast<unsigned long long>(
                     std::numeric_limits<long long>::max())) {
            return static_cast<long long>(u);
        }
    }
    return std::nullopt;
}

// The SOURCE literal of a priority number, for Go's
// "cannot unmarshal number <literal>" text. The body holds the key as a
// JSON string; locating its quoted form and scanning the value's
// numeric run reproduces the literal byte-for-byte ("1.50" stays
// "1.50", an overlarge integer keeps every digit). Exotic keys escaped
// in the body defeat the search and fall back to the re-dumped value.
std::string RawNumericLiteral(std::string_view body, std::string_view key,
                              const nlohmann::ordered_json& v) {
    const std::string needle = std::string(1, '"') + std::string(key) + "\"";
    std::size_t pos = body.find(needle);
    if (pos == std::string::npos) {
        return v.dump();
    }
    pos += needle.size();
    const auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    };
    while (pos < body.size() && ws(body[pos])) {
        ++pos;
    }
    if (pos >= body.size() || body[pos] != ':') {
        return v.dump();
    }
    ++pos;
    while (pos < body.size() && ws(body[pos])) {
        ++pos;
    }
    const std::size_t start = pos;
    while (pos < body.size() &&
           (body[pos] == '-' || body[pos] == '+' || body[pos] == '.' ||
            body[pos] == 'e' || body[pos] == 'E' ||
            (body[pos] >= '0' && body[pos] <= '9'))) {
        ++pos;
    }
    if (pos == start) {
        return v.dump();
    }
    return std::string(body.substr(start, pos - start));
}

// Go json.Decoder.Decode's "one value, trailing ignored" semantics:
// scan the FIRST value's extent, leaving everything after it
// unconsumed (probe: '{"text":"x"} trailing junk' decodes clean).
// Error texts are Go's own: an empty or whitespace-only body reads
// "EOF" (io.EOF, not "unexpected EOF"); truncation anywhere reads
// "unexpected EOF"; a bad leading character and a mistyped literal wear
// Go's scanner texts (probe-verified). Interior garbage (certified
// extent, ill-formed JSON like "{,}") is nlohmann's to reject;
// DecodeCreateJSON maps that to a blunt "invalid JSON" where Go's
// scanner emits detailed text. Disclosed.
constexpr bool IsJsonWs(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Scans ONE JSON value starting at pos, bounded by limit (limit acts as
// end-of-input). Returns the value's extent [pos, end). The member walk
// calls this per occurrence; ScanFirstValue calls it once.
std::expected<std::pair<std::size_t, std::size_t>, std::string> ScanValueExtent(
    std::string_view body, std::size_t pos, std::size_t limit) {
    std::size_t i = pos;
    if (i >= limit) {
        return std::unexpected(std::string("unexpected EOF"));
    }
    const char c0 = body[i];

    // Containers: track depth, skipping strings whole (escapes included)
    // so braces inside strings cannot fool the count.
    if (c0 == '{' || c0 == '[') {
        std::size_t depth = 1;
        ++i;
        while (true) {
            if (i >= limit) {
                return std::unexpected(std::string("unexpected EOF"));
            }
            const char c = body[i];
            if (c == '"') {
                ++i;
                bool closed = false;
                while (i < limit) {
                    if (body[i] == '\\') {
                        if (i + 1 >= limit) {
                            return std::unexpected(
                                std::string("unexpected EOF"));
                        }
                        i += 2;
                        continue;
                    }
                    if (body[i] == '"') {
                        ++i;
                        closed = true;
                        break;
                    }
                    ++i;
                }
                if (!closed) {
                    return std::unexpected(std::string("unexpected EOF"));
                }
                continue;
            }
            if (c == '{' || c == '[') {
                ++depth;
                ++i;
                continue;
            }
            if (c == '}' || c == ']') {
                --depth;
                ++i;
                if (depth == 0) {
                    return std::make_pair(pos, i);
                }
                continue;
            }
            ++i;  // interior garbage: nlohmann's jurisdiction
        }
    }

    // Strings.
    if (c0 == '"') {
        ++i;
        while (i < limit) {
            if (body[i] == '\\') {
                if (i + 1 >= limit) {
                    return std::unexpected(std::string("unexpected EOF"));
                }
                i += 2;
                continue;
            }
            if (body[i] == '"') {
                return std::make_pair(pos, i + 1);
            }
            ++i;
        }
        return std::unexpected(std::string("unexpected EOF"));
    }

    // Literals: character-exact match; Go's mismatch text names the
    // literal and the next expected character (probe: "trux" ->
    // "invalid character 'x' in literal true (expecting 'e')").
    if (c0 == 't' || c0 == 'f' || c0 == 'n') {
        const std::string_view lit =
            c0 == 't' ? "true" : (c0 == 'f' ? "false" : "null");
        std::size_t k = 0;
        while (k < lit.size()) {
            if (i >= limit) {
                return std::unexpected(std::string("unexpected EOF"));
            }
            if (body[i] != lit[k]) {
                return std::unexpected(std::string("invalid character '") +
                                       body[i] + "' in literal " +
                                       std::string(lit) + " (expecting '" +
                                       lit[k] + "')");
            }
            ++i;
            ++k;
        }
        return std::make_pair(pos, i);
    }

    // Numbers: consume the JSON numeric character run; nlohmann judges
    // the grammar.
    if (c0 == '-' || (c0 >= '0' && c0 <= '9')) {
        while (i < limit &&
               (body[i] == '-' || body[i] == '+' || body[i] == '.' ||
                body[i] == 'e' || body[i] == 'E' ||
                (body[i] >= '0' && body[i] <= '9'))) {
            ++i;
        }
        return std::make_pair(pos, i);
    }

    return std::unexpected(std::string("invalid character '") + c0 +
                           "' looking for beginning of value");
}

std::expected<std::pair<std::size_t, std::size_t>, std::string> ScanFirstValue(
    std::string_view body) {
    std::size_t i = 0;
    while (i < body.size() && IsJsonWs(body[i])) {
        ++i;
    }
    if (i == body.size()) {
        return std::unexpected(std::string("EOF"));
    }
    return ScanValueExtent(body, i, body.size());
}

// ---- lax-input repair -------------------------------------------------------

// Go's decoder accepts two input classes the nlohmann lexer rejects:
// ill-formed UTF-8 inside strings (Go substitutes one U+FFFD per invalid
// byte — probe-verified against go1.27: truncated sequences, overlong
// forms, surrogate encodings and out-of-range leads all contribute one
// replacement per byte; valid sequences pass through) and unpaired
// surrogate escapes (Go substitutes U+FFFD; a high surrogate paired with
// a following low surrogate combines, greedily left-to-right). The
// sanitizer repairs both classes inside string regions BEFORE parsing,
// so the parser only ever sees well-formed UTF-8 and paired surrogates.
// Structural bytes pass through untouched; ill-formed structure stays
// nlohmann's to reject (the blunt-text class). Unpaired \udXXX escapes
// are rewritten to \ufffd (six bytes for six bytes).

int HexDigitVal(char c) {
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

// Parses four hex digits at body[pos..pos+4); -1 when any is non-hex.
int ParseHex4At(std::string_view body, std::size_t pos) {
    int cp = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        const int hv = HexDigitVal(body[pos + k]);
        if (hv < 0) {
            return -1;
        }
        cp = cp * 16 + hv;
    }
    return cp;
}

void AppendUtf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string SanitizeJsonBody(std::string_view body) {
    std::string out;
    out.reserve(body.size());
    bool in_string = false;
    std::size_t i = 0;
    while (i < body.size()) {
        const char c = body[i];
        if (!in_string) {
            out += c;
            if (c == '"') {
                in_string = true;
            }
            ++i;
            continue;
        }
        if (c == '"') {
            out += c;
            in_string = false;
            ++i;
            continue;
        }
        if (c == '\\') {
            if (i + 1 >= body.size()) {
                out += c;  // truncated tail; the scanner reports EOF
                ++i;
                continue;
            }
            const char e = body[i + 1];
            if (e == 'u' && i + 5 < body.size()) {
                const int cp = ParseHex4At(body, i + 2);
                if (cp >= 0) {
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        // A paired low surrogate following?
                        if (i + 11 < body.size() && body[i + 6] == '\\' &&
                            body[i + 7] == 'u') {
                            const int cp2 = ParseHex4At(body, i + 8);
                            if (cp2 >= 0xDC00 && cp2 <= 0xDFFF) {
                                out.append(body, i, 12);  // valid pair
                                i += 12;
                                continue;
                            }
                        }
                        out += "\\ufffd";  // unpaired high
                        i += 6;
                        continue;
                    }
                    if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        out += "\\ufffd";  // lone low
                        i += 6;
                        continue;
                    }
                    out.append(body, i, 6);  // ordinary \uXXXX
                    i += 6;
                    continue;
                }
                // Non-hex after \u: pass through; the parser rejects.
                out += "\\u";
                i += 2;
                continue;
            }
            // Any other escape pair (or a truncated \u): pass through.
            out += c;
            out += e;
            i += 2;
            continue;
        }
        // Raw byte: validate the UTF-8 sequence.
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x80) {
            out += c;
            ++i;
            continue;
        }
        int need = 0;
        unsigned int cp = 0;
        if ((uc & 0xE0) == 0xC0) {
            need = 1;
            cp = uc & 0x1F;
        } else if ((uc & 0xF0) == 0xE0) {
            need = 2;
            cp = uc & 0x0F;
        } else if ((uc & 0xF8) == 0xF0) {
            need = 3;
            cp = uc & 0x07;
        }
        bool ok = need != 0 &&
                  i + static_cast<std::size_t>(need) < body.size();
        if (ok) {
            for (int k = 1; k <= need; ++k) {
                const unsigned char ck =
                    static_cast<unsigned char>(body[i + k]);
                if ((ck & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
                cp = (cp << 6) | (ck & 0x3F);
            }
        }
        if (ok && ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) ||
                   (need == 3 && cp < 0x10000) ||
                   (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)) {
            ok = false;  // overlong, surrogate, or out of range
        }
        if (ok) {
            out.append(body, i, static_cast<std::size_t>(need) + 1);
            i += static_cast<std::size_t>(need) + 1;
        } else {
            out += "\xef\xbf\xbd";  // one U+FFFD per invalid byte
            ++i;
        }
    }
    return out;
}

// ---- member-occurrence walk -------------------------------------------------

// Decodes a JSON string span's escapes (the sanitizer has already
// repaired the raw bytes and rewritten unpaired surrogates, so only
// valid pairs and simple escapes remain; the surrogate branches are
// defense in depth). An invalid escape answers the blunt text: Go
// rejects those too ("invalid escape sequence ..." texts differ; the
// blunt class covers it).
std::expected<std::string, std::string> UnescapeJsonString(
    std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c != '\\') {
            out += c;
            ++i;
            continue;
        }
        if (i + 1 >= s.size()) {
            return std::unexpected(std::string("invalid JSON"));
        }
        const char e = s[i + 1];
        switch (e) {
            case '"':
                out += '"';
                i += 2;
                break;
            case '\\':
                out += '\\';
                i += 2;
                break;
            case '/':
                out += '/';
                i += 2;
                break;
            case 'b':
                out += '\b';
                i += 2;
                break;
            case 'f':
                out += '\f';
                i += 2;
                break;
            case 'n':
                out += '\n';
                i += 2;
                break;
            case 'r':
                out += '\r';
                i += 2;
                break;
            case 't':
                out += '\t';
                i += 2;
                break;
            case 'u': {
                if (i + 5 >= s.size()) {
                    return std::unexpected(std::string("invalid JSON"));
                }
                int cp = 0;
                bool hex_ok = true;
                for (int k = 0; k < 4; ++k) {
                    const int hv = HexDigitVal(s[i + 2 + k]);
                    if (hv < 0) {
                        hex_ok = false;
                        break;
                    }
                    cp = cp * 16 + hv;
                }
                if (!hex_ok) {
                    return std::unexpected(std::string("invalid JSON"));
                }
                i += 6;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // Combine a following low pair when present.
                    if (i + 5 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        int cp2 = 0;
                        bool ok2 = true;
                        for (int k = 0; k < 4; ++k) {
                            const int hv = HexDigitVal(s[i + 2 + k]);
                            if (hv < 0) {
                                ok2 = false;
                                break;
                            }
                            cp2 = cp2 * 16 + hv;
                        }
                        if (ok2 && cp2 >= 0xDC00 && cp2 <= 0xDFFF) {
                            cp = 0x10000 + (cp - 0xD800) * 0x400 +
                                 (cp2 - 0xDC00);
                            i += 6;
                        }
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        cp = 0xFFFD;  // defense: unpaired high
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;  // defense: lone low
                }
                AppendUtf8(out, static_cast<unsigned int>(cp));
                break;
            }
            default:
                return std::unexpected(std::string("invalid JSON"));
        }
    }
    return out;
}

// One top-level object member occurrence: the DECODED key and the
// value's extent in the sanitized body.
struct MemberOccurrence {
    std::string key;
    std::size_t value_begin = 0;
    std::size_t value_end = 0;
};

// Tokenizes the certified top-level object extent into member
// OCCURRENCES in document order — duplicates INCLUDED, because Go's
// decoder is sequential and nlohmann's ordered_json would merge
// duplicate members at parse time (first position, last value),
// swallowing first-offender errors. Malformed member structure answers
// the blunt text; ScanValueExtent's own errors (Go scanner texts)
// propagate.
std::expected<std::vector<MemberOccurrence>, std::string> ScanObjectMembers(
    std::string_view body, std::size_t start, std::size_t end) {
    std::vector<MemberOccurrence> members;
    std::size_t i = start + 1;  // past '{'
    while (i < end && IsJsonWs(body[i])) {
        ++i;
    }
    if (i < end && body[i] == '}') {
        return members;  // empty object
    }
    while (true) {
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        if (i >= end || body[i] != '"') {
            return std::unexpected(std::string("invalid JSON"));
        }
        // Key string span, escape-aware.
        std::size_t j = i + 1;
        bool closed = false;
        while (j < end) {
            if (body[j] == '\\') {
                if (j + 1 >= end) {
                    return std::unexpected(std::string("invalid JSON"));
                }
                j += 2;
                continue;
            }
            if (body[j] == '"') {
                closed = true;
                break;
            }
            ++j;
        }
        if (!closed) {
            return std::unexpected(std::string("invalid JSON"));
        }
        auto key = UnescapeJsonString(body.substr(i + 1, j - i - 1));
        if (!key) {
            return std::unexpected(key.error());
        }
        i = j + 1;  // past the closing quote
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        if (i >= end || body[i] != ':') {
            return std::unexpected(std::string("invalid JSON"));
        }
        ++i;
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        auto vend = ScanValueExtent(body, i, end);
        if (!vend) {
            return std::unexpected(vend.error());
        }
        members.push_back(MemberOccurrence{*key, i, vend->second});
        i = vend->second;
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        if (i >= end) {
            return std::unexpected(std::string("invalid JSON"));
        }
        if (body[i] == ',') {
            ++i;
            continue;
        }
        if (body[i] == '}') {
            break;
        }
        return std::unexpected(std::string("invalid JSON"));
    }
    return members;
}

// Tokenizes a certified array extent into ELEMENT value spans (the
// brackets excluded), in document order. Malformed structure answers
// the blunt text; ScanValueExtent's own errors (Go scanner texts)
// propagate. The tags path maps every error to the both-forms text.
std::expected<std::vector<std::pair<std::size_t, std::size_t>>, std::string>
ScanArrayElements(std::string_view body, std::size_t start,
                  std::size_t end) {
    std::vector<std::pair<std::size_t, std::size_t>> elems;
    std::size_t i = start + 1;  // past '['
    while (i < end && IsJsonWs(body[i])) {
        ++i;
    }
    if (i < end && body[i] == ']') {
        return elems;  // empty array
    }
    while (true) {
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        if (i >= end) {
            return std::unexpected(std::string("invalid JSON"));
        }
        auto vend = ScanValueExtent(body, i, end);
        if (!vend) {
            return std::unexpected(vend.error());
        }
        elems.push_back(std::make_pair(i, vend->second));
        i = vend->second;
        while (i < end && IsJsonWs(body[i])) {
            ++i;
        }
        if (i >= end) {
            return std::unexpected(std::string("invalid JSON"));
        }
        if (body[i] == ',') {
            ++i;
            continue;
        }
        if (body[i] == ']') {
            break;
        }
        return std::unexpected(std::string("invalid JSON"));
    }
    return elems;
}

// createJSONReq (server.go:216-224). The tags field IS Go's
// *json.RawMessage: the raw bytes of the value span, because parseTags
// feeds raw bytes to two json.Unmarshal passes. Tokenizing the raw span
// (rather than a parsed value) evaluates duplicate members inside tag
// objects occurrence-by-occurrence, exactly as Go's sequential decoder
// does — the parse-time merge class never arises.
struct CreateJsonReq {
    std::optional<std::string> text;
    std::optional<std::string> tags_raw;
    std::optional<std::string> state;
    std::optional<long long> priority;
    std::optional<std::string> remind_at;
    std::optional<std::string> defer_until;
    std::optional<std::string> url;
};

enum class JsonField {
    None,
    Text,
    Tags,
    State,
    Priority,
    RemindAt,
    DeferUntil,
    Url
};

// server.go:216-224's field names, in struct order (Go's fold match
// takes the first struct-order match).
JsonField MatchJsonField(std::string_view key) {
    static constexpr std::pair<std::string_view, JsonField> kFields[] = {
        {"text", JsonField::Text},
        {"tags", JsonField::Tags},
        {"state", JsonField::State},
        {"priority", JsonField::Priority},
        {"remind_at", JsonField::RemindAt},
        {"defer_until", JsonField::DeferUntil},
        {"url", JsonField::Url},
    };
    for (const auto& [name, field] : kFields) {
        if (key == name) {
            return field;
        }
    }
    for (const auto& [name, field] : kFields) {
        if (AsciiIEqual(key, name)) {
            return field;
        }
    }
    return JsonField::None;
}

// Evaluates ONE member occurrence exactly as Go's sequential decoder
// would: match the decoded key, reject unknown fields, type-check the
// value, assign or null-reset. The value span parses INDIVIDUALLY:
// nlohmann's ordered_json merges duplicate members at parse time (first
// position, last value), which would swallow first-offender errors, so
// the merge must never happen — each occurrence is judged on its own.
std::expected<void, std::string> StepCreateMember(CreateJsonReq& req,
                                                  const MemberOccurrence& m,
                                                  std::string_view body) {
    nlohmann::ordered_json value;
    try {
        value = nlohmann::ordered_json::parse(
            body.substr(m.value_begin, m.value_end - m.value_begin));
    } catch (const nlohmann::detail::exception&) {
        // The extent scanner certified the span; a throw here means
        // interior garbage (e.g. an invalid escape), where Go's scanner
        // emits detailed text. The port answers bluntly. Disclosed.
        return std::unexpected(std::string("invalid JSON"));
    }
    switch (MatchJsonField(m.key)) {
        case JsonField::None:
            return std::unexpected(std::string("json: unknown field ") +
                                   domain::QuoteGo(m.key));
        case JsonField::Text: {
            if (value.is_null()) {
                req.text.reset();
            } else if (value.is_string()) {
                req.text = value.get<std::string>();
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.text of type "
                    "string");
            }
            break;
        }
        case JsonField::Tags: {
            if (value.is_null()) {
                req.tags_raw.reset();
            } else {
                req.tags_raw = std::string(
                    body.substr(m.value_begin, m.value_end - m.value_begin));
            }
            break;
        }
        case JsonField::State: {
            if (value.is_null()) {
                req.state.reset();
            } else if (value.is_string()) {
                req.state = value.get<std::string>();
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.state of type "
                    "string");
            }
            break;
        }
        case JsonField::Priority: {
            if (value.is_null()) {
                req.priority.reset();
            } else if (value.is_number()) {
                const auto p = Int64OrNull(value);
                if (p) {
                    req.priority = *p;
                } else {
                    return std::unexpected(std::string(
                        "json: cannot unmarshal number ") +
                        RawNumericLiteral(body, m.key, value) +
                        " into Go struct field createJSONReq.priority of "
                        "type int");
                }
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.priority of type "
                    "int");
            }
            break;
        }
        case JsonField::RemindAt: {
            if (value.is_null()) {
                req.remind_at.reset();
            } else if (value.is_string()) {
                req.remind_at = value.get<std::string>();
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.remind_at of "
                    "type string");
            }
            break;
        }
        case JsonField::DeferUntil: {
            if (value.is_null()) {
                req.defer_until.reset();
            } else if (value.is_string()) {
                req.defer_until = value.get<std::string>();
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.defer_until of "
                    "type string");
            }
            break;
        }
        case JsonField::Url: {
            if (value.is_null()) {
                req.url.reset();
            } else if (value.is_string()) {
                req.url = value.get<std::string>();
            } else {
                return std::unexpected(std::string(
                    "json: cannot unmarshal ") +
                    JsonKindWord(value) +
                    " into Go struct field createJSONReq.url of type "
                    "string");
            }
            break;
        }
    }
    return {};
}

// server.go:625-633's decodeJSON: the 1 MB cap, DisallowUnknownFields,
// and the one-value stream semantics, with Go's error texts (all
// probe-verified against go1.27). The body is first repaired for the
// lax-input classes (SanitizeJsonBody), then a top-level object walks
// member OCCURRENCES in document order, so the first offending member
// wins exactly as Go's sequential decoder does and duplicate keys are
// never merged. Null assigns "unset" onto every pointer field (Go: null
// into a pointer zeroes it, resetting an earlier value — probe-verified).
std::expected<CreateJsonReq, std::string> DecodeCreateJSON(
    std::string_view body) {
    if (body.size() > kMaxJSONBody) {
        return std::unexpected(std::string("http: request body too large"));
    }
    const std::string sanitized = SanitizeJsonBody(body);
    auto scanned = ScanFirstValue(sanitized);
    if (!scanned) {
        return std::unexpected(scanned.error());
    }
    const std::size_t begin = scanned->first;
    const std::size_t end = scanned->second;

    if (sanitized[begin] == '{') {
        auto members = ScanObjectMembers(sanitized, begin, end);
        if (!members) {
            return std::unexpected(members.error());
        }
        CreateJsonReq req;
        for (const auto& m : *members) {
            auto stepped = StepCreateMember(req, m, sanitized);
            if (!stepped) {
                return std::unexpected(stepped.error());
            }
        }
        return req;
    }

    // Non-object top levels parse as a whole.
    nlohmann::ordered_json parsed;
    try {
        parsed =
            nlohmann::ordered_json::parse(sanitized.substr(begin, end - begin));
    } catch (const nlohmann::detail::exception&) {
        // The scanner certified the extent; a throw here means interior
        // garbage (e.g. "{,}"), where Go's scanner emits detailed text
        // ("invalid character ',' looking for beginning of object key
        // string" and kin). The port answers bluntly. Disclosed.
        return std::unexpected(std::string("invalid JSON"));
    }
    if (parsed.is_null()) {
        // Go: top-level null is a no-op; the struct stays zeroed.
        return CreateJsonReq{};
    }
    if (parsed.is_object()) {
        // Unreachable: an object top level starts with '{' and took the
        // member-walk path above.
        return CreateJsonReq{};
    }
    return std::unexpected(std::string("json: cannot unmarshal ") +
                           JsonKindWord(parsed) +
                           " into Go value of type api.createJSONReq");
}

// server.go:637-669's parseTags/parseTagsField over the RAW SPAN. Go
// feeds the raw bytes to two json.Unmarshal passes; the port tokenizes
// the span itself (no nlohmann in this path), so duplicate members
// inside tag objects are evaluated occurrence-by-occurrence exactly as
// Go's sequential decoder does — the parse-time merge class that
// ordered_json would introduce never arises. Any malformed input fails
// both Unmarshal passes in Go and answers the both-forms text here;
// trailing bytes fail Unmarshal (unlike Decode) and are rejected.

enum class TagMember { None, Name, By };

// Go's struct-tag matching for the Tag fields: exact first, then
// case-insensitive (struct order Name, By).
TagMember MatchTagMember(std::string_view key) {
    if (key == "name") {
        return TagMember::Name;
    }
    if (key == "by") {
        return TagMember::By;
    }
    if (AsciiIEqual(key, "name")) {
        return TagMember::Name;
    }
    if (AsciiIEqual(key, "by")) {
        return TagMember::By;
    }
    return TagMember::None;
}

// The span [b, e) is exactly the four-byte null literal.
bool IsNullSpan(std::string_view s, std::size_t b, std::size_t e) {
    return e - b == 4 && s.compare(b, 4, "null") == 0;
}

std::expected<std::vector<domain::Tag>, std::string> ParseTagsFromRaw(
    const std::optional<std::string>& raw) {
    if (!raw) {
        return std::vector<domain::Tag>{};
    }
    const std::string& s = *raw;
    auto scanned = ScanFirstValue(s);
    if (!scanned) {
        return std::unexpected(std::string(kBadTagsShape));
    }
    const std::size_t begin = scanned->first;
    const std::size_t end = scanned->second;
    // Go's Unmarshal rejects trailing bytes after the value.
    for (std::size_t i = end; i < s.size(); ++i) {
        if (!IsJsonWs(s[i])) {
            return std::unexpected(std::string(kBadTagsShape));
        }
    }
    if (s[begin] != '[') {
        return std::unexpected(std::string(kBadTagsShape));
    }
    auto elems = ScanArrayElements(s, begin, end);
    if (!elems) {
        return std::unexpected(std::string(kBadTagsShape));
    }
    // Form one: every element a string or null (null reads as ""
    // exactly as Go's Unmarshal into []string leaves it zeroed —
    // probe-verified), each name whitespace-checked.
    bool form_one = true;
    for (const auto& el : *elems) {
        const std::size_t eb = el.first;
        const std::size_t ee = el.second;
        if (s[eb] != '"' && !IsNullSpan(s, eb, ee)) {
            form_one = false;
            break;
        }
    }
    if (form_one) {
        std::vector<domain::Tag> tags;
        tags.reserve(elems->size());
        for (const auto& el : *elems) {
            const std::size_t eb = el.first;
            const std::size_t ee = el.second;
            std::string name;
            if (s[eb] == '"') {
                auto un = UnescapeJsonString(s.substr(eb + 1, ee - eb - 2));
                if (!un) {
                    return std::unexpected(std::string(kBadTagsShape));
                }
                name = std::move(*un);
            }
            if (TrimSpaceAscii(name).empty()) {
                return std::unexpected(std::string("tag with empty name"));
            }
            tags.push_back(domain::Tag{name, "human"});
        }
        return tags;
    }
    // Form two: object elements (null elements are zero tags); members
    // evaluated occurrence-by-occurrence in document order, so a
    // type-offending earlier duplicate errors exactly where Go's
    // sequential Unmarshal errors.
    std::vector<domain::Tag> tags;
    tags.reserve(elems->size());
    for (const auto& el : *elems) {
        const std::size_t eb = el.first;
        const std::size_t ee = el.second;
        if (IsNullSpan(s, eb, ee)) {
            tags.push_back(domain::Tag{{}, {}});
            continue;
        }
        if (s[eb] != '{') {
            return std::unexpected(std::string(kBadTagsShape));
        }
        auto members = ScanObjectMembers(s, eb, ee);
        if (!members) {
            return std::unexpected(std::string(kBadTagsShape));
        }
        domain::Tag tag;
        for (const auto& m : *members) {
            const TagMember tm = MatchTagMember(m.key);
            if (tm == TagMember::None) {
                continue;  // unknown members: ignored, as Go's Unmarshal
            }
            // s.substr returns a TEMPORARY std::string; binding it to a
            // string_view local would dangle the moment the declaration
            // ends. Take the substring off a string_view OF s instead.
            const std::string_view vb =
                std::string_view(s).substr(m.value_begin,
                                           m.value_end - m.value_begin);
            if (IsNullSpan(vb, 0, vb.size())) {
                continue;  // Go: null into a string field leaves it zeroed
            }
            if (vb.empty() || vb[0] != '"') {
                return std::unexpected(std::string(kBadTagsShape));
            }
            auto un = UnescapeJsonString(vb.substr(1, vb.size() - 2));
            if (!un) {
                return std::unexpected(std::string(kBadTagsShape));
            }
            if (tm == TagMember::Name) {
                tag.name = std::move(*un);
            } else {
                tag.by = std::move(*un);
            }
        }
        if (tag.by.empty()) {
            tag.by = "human";
        }
        tags.push_back(tag);
    }
    return tags;
}

// server.go:664-669's field form: the empty string means absent.
std::expected<std::vector<domain::Tag>, std::string> ParseTagsField(
    std::string_view v) {
    if (v.empty()) {
        return std::vector<domain::Tag>{};
    }
    return ParseTagsFromRaw(std::string(v));
}

// server.go:679-697's parseTimes: each present field parses as RFC 3339
// through the codec's canonical parser (stricter than Go's time.Parse
// on comma fractions and +24:00 — the same disclosed delta as
// modified_since), remind first then defer.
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
            return std::unexpected(
                std::string("defer_until must be ISO 8601"));
        }
        out.defer_until = *t;
    }
    return out;
}

// go1.27 path/filepath.Ext: scan backwards, stop at a path separator,
// return the suffix from the final dot; "" when there is none. Unlike
// Base it does NOT strip trailing separators ("dir/" reads "").
std::string GoFilenameExt(std::string_view filename) {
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

// server.go:610's ext derivation: filepath.Ext, one leading dot
// stripped, then lowered. Go lowers per Unicode; the port lowers ASCII
// (the same disclosed narrowing SupportedAudioExt's own normalization
// carries).
std::string NormalizeAudioExt(std::string_view filename) {
    std::string ext = GoFilenameExt(filename);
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

// The priority gate shared by both create paths. Go's int is 64 bits
// wide here; CreateRequest.priority is the port's 32-bit carrier (slice
// 2.2's audited shape). A priority outside int's range reaches Go's
// store, which rejects it with "priority <value> outside -20..19"
// (domain validation); the port answers the identical text here,
// because casting first would truncate — and a truncated value
// congruent to a legal one modulo 2^32 would CREATE a note Go rejects.
// The gate fires ONLY where Go's store would have reached the priority
// check: the store validates state BEFORE priority (note.go:139-151),
// so a compound offender (invalid state AND priority outside int32)
// must surface the state text from Create, not the priority one. Empty
// state normalizes to inbox (store.cc:519), which is valid.
bool PriorityOutsideIntRange(long long p) {
    return p < std::numeric_limits<int>::min() ||
           p > std::numeric_limits<int>::max();
}

std::string PriorityOutOfRangeText(long long p) {
    return "priority " + std::to_string(p) + " outside -20..19";
}

// server.go:226-262's createJSON.
void CreateJSON(const httplib::Request& req, httplib::Response& res,
                store::Store& store,
                const std::shared_ptr<log::Logger>& logger) {
    auto decoded = DecodeCreateJSON(req.body);
    if (!decoded) {
        JsonErr(res, 400, "invalid JSON body: " + decoded.error());
        return;
    }
    const CreateJsonReq& jr = *decoded;
    if (jr.url) {
        JsonErr(res, 400, "url notes arrive with the link pipeline (phase 2)");
        return;
    }
    if (!jr.text || TrimSpaceAscii(*jr.text).empty()) {
        JsonErr(res, 400, "text is required");
        return;
    }
    auto tags = ParseTagsFromRaw(jr.tags_raw);
    if (!tags) {
        JsonErr(res, 400, tags.error());
        return;
    }
    store::CreateRequest c_req;
    c_req.source_kind = "text";
    c_req.text = *jr.text;
    c_req.tags = *tags;
    if (jr.state) {
        c_req.state = *jr.state;
    }
    auto times = ParseTimesCreate(jr.remind_at, jr.defer_until);
    if (!times) {
        JsonErr(res, 400, times.error());
        return;
    }
    c_req.remind_at = times->remind_at;
    c_req.defer_until = times->defer_until;
    if (jr.priority && PriorityOutsideIntRange(*jr.priority) &&
        domain::IsValidState(c_req.state.empty() ? "inbox" : c_req.state)) {
        JsonErr(res, 400, PriorityOutOfRangeText(*jr.priority));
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

// server.go:264-297's createAudio over httplib's pre-parsed form. Go's
// readUpload seams dissolve differently here and are disclosed: the
// library has already streamed the whole multipart body into req.form
// under its own 100 MB cap (an oversize body answers the library's bare
// 413, no envelope), malformed multipart answers the library's bare 400
// before the handler (Go: 400 "malformed multipart form"), and the
// maxUpload+1MB framing slack has no analogue — the file CONTENT is
// checked against maxUpload directly.
void CreateAudio(const httplib::Request& req, httplib::Response& res,
                 store::Store& store, int64_t max_upload,
                 const std::shared_ptr<log::Logger>& logger) {
    // r.FormFile("file"): the FIRST file part named "file"; the
    // insertion-ordered multimap's find yields insertion order.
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
    // get_field reads the FIRST value of a key: Go's map build keeps
    // vs[0], first-value-wins.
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
    c_req.audio = std::move(audio);
    c_req.audio_ext = ext;
    c_req.tags = *tags;
    const std::string state = req.form.get_field("state");
    if (!state.empty()) {
        c_req.state = state;
    }
    std::optional<long long> priority;
    const std::string priority_s = req.form.get_field("priority");
    if (!priority_s.empty()) {
        long long p = 0;
        if (!AtoiGo(priority_s, &p)) {
            JsonErr(res, 400, "priority must be an integer");
            return;
        }
        priority = p;
    }
    // server.go:672-677's optField: present AND non-empty.
    const auto opt_if_non_empty = [](const std::string& s)
        -> std::optional<std::string> {
        if (s.empty()) {
            return std::nullopt;
        }
        return s;
    };
    auto times = ParseTimesCreate(opt_if_non_empty(req.form.get_field("remind_at")),
                                  opt_if_non_empty(req.form.get_field("defer_until")));
    if (!times) {
        JsonErr(res, 400, times.error());
        return;
    }
    c_req.remind_at = times->remind_at;
    c_req.defer_until = times->defer_until;
    if (priority && PriorityOutsideIntRange(*priority) &&
        domain::IsValidState(c_req.state.empty() ? "inbox" : c_req.state)) {
        JsonErr(res, 400, PriorityOutOfRangeText(*priority));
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

}  // namespace

struct Server::Impl {
    store::Store* store = nullptr;   // consumed by slices 4.2-4.5
    index::Index* idx = nullptr;     // consumed by slices 4.2-4.5
    std::vector<config::Client> clients;
    int64_t max_upload = 0;          // server.go:38's maxUpload
    std::shared_ptr<log::Logger> log;
};

Server::Server(store::Store& s, index::Index& idx, const config::Config& cfg,
               std::shared_ptr<log::Logger> logger)
    : impl_(std::make_unique<Impl>()) {
    impl_->store = &s;
    impl_->idx = &idx;
    impl_->clients = cfg.clients;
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
    const auto logger = impl_->log;
    const auto clients = impl_->clients;

    // server.go:125-139's withAccessLog: exactly one DEBUG line per
    // request that reaches a handler, mechanics only. The reason rides
    // res.user_data; the status is the response's final code, defaulting
    // to 200 like Go's statusWriter zero-means-ok rule; remote is the
    // true socket peer (FormatRemote). Auth bounces never reach this
    // wrapper — the pre-request gate below emits their line.
    auto WithAccessLog =
        [logger](std::function<void(const httplib::Request&,
                                    httplib::Response&)> inner) {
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
                            req.method + " path=" + req.path + " remote=" +
                            FormatRemote(req));
            EmitAccess(logger, req, 401,
                       std::chrono::steady_clock::now() - req.start_time_,
                       "unauthorized");
            JsonErr(res, 401, "unauthorized");
            return httplib::Server::HandlerResponse::Handled;
        }
        logger->Log(log::Level::Debug,
                    "auth accepted client=" + client + " method=" +
                        req.method + " path=" + req.path + " remote=" +
                        FormatRemote(req));
        return httplib::Server::HandlerResponse::Unhandled;
    };
    svr->set_pre_request_handler(auth_gate);

    // Tier 1 (server.go:59): health, the only route outside auth.
    svr->Get("/v1/health",
             WithAccessLog([](const httplib::Request&,
                              httplib::Response& res) {
                 JsonOut(res, 200, R"({"status":"ok"})");
             }));

    // server.go:78-79's default arm: unknown /v1/ routes answer the
    // JSON 404. Slices 4.3-4.5 grow the dispatch into the remaining
    // arms (create, append, patch, delete, reindex).
    const auto dispatch_default =
        [](const httplib::Request&, httplib::Response& res) {
            JsonErr(res, 404, "not found");
        };

    // server.go:60-82's dispatch: the method+path arms, grown slice by
    // slice (4.2 lands the read routes). Dispatch stays UNIFORM — one
    // handler per method tier — so matched_route stays the tier pattern
    // for the auth gate, which keys on it literally.
    store::Store* const store_p = impl_->store;
    index::Index* const idx_p = impl_->idx;
    const int64_t max_upload = impl_->max_upload;
    const auto Dispatch =
        [logger, store_p, idx_p, max_upload](const httplib::Request& req,
                                             httplib::Response& res) {
            // server.go:62-63: the FIRST switch case — POST /v1/notes.
            if (req.method == "POST" && req.path == "/v1/notes") {
                HandleCreate(req, res, *store_p, max_upload, logger);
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
