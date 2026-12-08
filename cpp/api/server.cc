// The HTTP layer (DESIGN.md 5), counterpart of internal/api/server.go.
// Slice 4.1 lands the chassis: the envelope, the auth gate, the
// access log, the health route and the 404 shapes. The route table
// grows slice by slice (4.2-4.5); the dispatch default below is
// server.go:78-79's arm until then.

#include "api/server.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "third_party/sha256/sha256.h"

namespace lucien::api {
namespace {

using json = nlohmann::ordered_json;  // insertion order = Go struct order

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
// compact encoding, and Go's Encoder.Encode trailing newline.
// nlohmann's dump() neither HTML-escapes nor spaces: that is
// SetEscapeHTML(false) parity.
void JsonOut(httplib::Response& res, int status, const json& v) {
    res.status = status;
    res.set_content(v.dump() + "\n", "application/json");
}

// server.go:760-764's jsonErr: the {"error": msg} envelope, and the
// reason rides the per-request slot so the access line can state it.
void JsonErr(httplib::Response& res, int status, const std::string& msg) {
    if (auto pp = res.user_data.get<ReasonSlot*>("lucien_reason")) {
        (*pp)->reason = msg;
    }
    JsonOut(res, status, json{{"error", msg}});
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
                 JsonOut(res, 200, json{{"status", "ok"}});
             }));

    // server.go:78-79's default arm: unknown /v1/ routes answer the
    // JSON 404. Slices 4.2-4.5 grow this into the route table.
    const auto dispatch_default =
        [](const httplib::Request&, httplib::Response& res) {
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
    auto authed = WithAccessLog(dispatch_default);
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
