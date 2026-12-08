// The HTTP layer (DESIGN.md 5), counterpart of internal/api/server.go.
// Slice 4.1 landed the chassis (envelope, auth gate, access log, health,
// 404 shapes); slice 4.2 adds the read routes (GET /v1/notes with the
// full query-parameter surface, GET /v1/tags, GET /v1/notes/:id, the
// storeErr mapper). The remaining arms grow slices 4.3-4.5; the
// dispatch default is server.go:78-79's arm until then.

#include "api/server.h"

#include <httplib.h>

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

}  // namespace

struct Server::Impl {
    store::Store* store = nullptr;   // consumed by slices 4.2-4.5
    index::Index* idx = nullptr;     // consumed by slices 4.2-4.5
    std::vector<config::Client> clients;
    int64_t max_upload = 0;          // consumed by slice 4.3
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
    const auto Dispatch =
        [logger, store_p, idx_p](const httplib::Request& req,
                                 httplib::Response& res) {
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
