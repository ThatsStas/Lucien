// API tests under the FAST-PATH contract (docs/CPP-FAST-PATH-PLAN.md):
// the Go byte-parity regime is retired. Covered: auth rejections (WARN
// with the failure-mode reason, never the credential), auth acceptance
// (the client named at debug), the one-access-line-per-request rule, the
// JSON envelope shapes (compact, trailing newline, application/json),
// the read routes (list with its full query-parameter surface, tags,
// note-get, the storeErr arms), the create routes (JSON + multipart
// audio), and OUR escaping/input contracts (strict RFC 8259: control
// chars escape, HTML set and DEL raw, ill-formed UTF-8 rejected at the
// boundary). The mutation routes ride S2 and extend this suite.
//
// Harness: a REAL httplib server on an ephemeral loopback port, real
// Store+Index in a temp dir, RecordingVcs, and a level-threshold capture
// logger.

#include "api/server.h"

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "config/config.h"
#include "index/index.h"
#include "log/log.h"
#include "store/codec.h"
#include "store/store.h"
#include "third_party/sha256/sha256.h"

#include <gtest/gtest.h>

namespace lucien::api {
namespace {

namespace fs = std::filesystem;

const std::string kToken = "sekrit-token-42";  // api_test.go:27

std::string TokenHash() {
    const std::string bytes = kToken;
    return sha256::LowercaseHex(
        sha256::Compute(std::as_bytes(std::span(bytes))));
}

// CaptureLogger: the goroutine-safe slog capture sink's counterpart
// (api_test.go:31-56). Filters at a minimum level like the Go handler
// options; the level is atomic so the fast-path filter races nothing,
// and the captured lines are mutex-guarded.
class CaptureLogger : public log::Logger {
  public:
    explicit CaptureLogger(log::Level min_level) : min_level_(min_level) {}

    void Log(log::Level level, std::string_view message) override {
        if (level < min_level_.load()) {
            return;
        }
        std::lock_guard lock(mu_);
        lines_.emplace_back(level, std::string(message));
    }

    // Mirrors the Go tests' ability to retune the level mid-env.
    void SetMinLevel(log::Level min_level) { min_level_.store(min_level); }

    std::string Dump() const {
        std::lock_guard lock(mu_);
        std::string out;
        for (const auto& [level, message] : lines_) {
            out += LevelName(level);
            out += " ";
            out += message;
            out += "\n";
        }
        return out;
    }

    std::vector<std::string> LinesContaining(std::string_view substr) const {
        std::lock_guard lock(mu_);
        std::vector<std::string> out;
        for (const auto& [level, message] : lines_) {
            const std::string line = std::string(LevelName(level)) + " " +
                                     message;
            if (line.find(substr) != std::string::npos) {
                out.push_back(line);
            }
        }
        return out;
    }

    void Clear() {
        std::lock_guard lock(mu_);
        lines_.clear();
    }

  private:
    static const char* LevelName(log::Level level) {
        switch (level) {
            case log::Level::Debug:
                return "DEBUG";
            case log::Level::Info:
                return "INFO";
            case log::Level::Warn:
                return "WARN";
            case log::Level::Error:
                return "ERROR";
        }
        return "?";
    }
    std::atomic<log::Level> min_level_;
    mutable std::mutex mu_;
    std::vector<std::pair<log::Level, std::string>> lines_;
};

struct Resp {
    int status = 0;
    std::string body;
    std::string content_type;
};

class ApiTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-api-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
        auto idx = index::Index::Open(dir_ / "index.sqlite");
        ASSERT_TRUE(idx.has_value()) << (idx ? "" : idx.error().message);
        idx_ = std::move(*idx);
        store_ = std::make_unique<store::Store>(dir_, vcs_, *idx_);
        ASSERT_TRUE(store_->Init().has_value());

        config::Config cfg;
        cfg.clients = {config::Client{"phone", TokenHash()}};
        cfg.max_upload_mb = 5;

        logger_ = std::make_shared<CaptureLogger>(log::Level::Info);
        server_ = std::make_unique<Server>(*store_, *idx_, cfg, logger_);
        router_ = server_->BuildRouter();
        port_ = router_->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port_, 0);
        serve_thread_ = std::thread([this] { router_->listen_after_bind(); });
        router_->wait_until_ready();
    }

    void TearDown() override {
        if (serve_thread_.joinable()) {
            router_->stop();
            serve_thread_.join();
        }
        server_.reset();
        store_.reset();
        idx_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // The Go env.req counterpart (api_test.go:91-117): method, path,
    // body, content type and the FULL Authorization header value
    // ("" sends no header at all). port_override aims at a second
    // server spun up inside a test (0 = the fixture's port_).
    Resp Req(const std::string& method, const std::string& path,
             const std::string& body = "", const std::string& ctype = "",
             const std::string& authorization = "", int port_override = 0) {
        httplib::Client cli("127.0.0.1", port_override > 0 ? port_override
                                                           : port_);
        httplib::Headers headers;
        if (!ctype.empty()) {
            headers.emplace("Content-Type", ctype);
        }
        if (!authorization.empty()) {
            headers.emplace("Authorization", authorization);
        }
        httplib::Result result;
        if (method == "GET") {
            result = cli.Get(path, headers);
        } else if (method == "POST") {
            result = cli.Post(path, headers, body, ctype);
        } else if (method == "PATCH") {
            result = cli.Patch(path, headers, body, ctype);
        } else if (method == "DELETE") {
            result = cli.Delete(path, headers);
        } else if (method == "OPTIONS") {
            result = cli.Options(path, headers);
        } else {
            ADD_FAILURE() << "unsupported test method " << method;
            return {};
        }
        if (!result) {
            ADD_FAILURE() << method << " " << path << ": "
                          << httplib::to_string(result.error());
            return {};
        }
        return {result->status, result->body,
                result->get_header_value("Content-Type")};
    }

    std::string Authed() const { return "Bearer " + kToken; }

    // Creates a note THROUGH THE STORE (the Go system suite's createText
    // counterpart minus the HTTP layer): the read-route tests enter
    // through the store directly, the create route lands in 4.3.
    std::string CreateNote(std::string text, std::vector<domain::Tag> tags = {},
                           std::string state = "") {
        // Default-construct + assign (the store tests' pattern): the
        // aggregate's optional fields carry no default member
        // initializers, and -Werror's missing-field-initializers would
        // promote a partial designated initializer to an error.
        store::CreateRequest req;
        req.source_kind = "text";
        req.text = std::move(text);
        req.tags = std::move(tags);
        req.state = std::move(state);
        auto created = store_->Create(req);
        EXPECT_TRUE(created.has_value())
            << (created ? "" : created.error().message);
        return created ? created->id : std::string();
    }

    fs::path dir_;
    static inline int next_tag_ = 0;
    store::RecordingVcs vcs_;
    std::unique_ptr<index::Index> idx_;
    std::unique_ptr<store::Store> store_;
    std::shared_ptr<CaptureLogger> logger_;
    std::unique_ptr<Server> server_;
    std::unique_ptr<httplib::Server> router_;
    int port_ = 0;
    std::thread serve_thread_;
};

// Health is the only route outside auth (server.go:55-59): public, 200,
// the compact JSON envelope with Go's trailing newline.
TEST_F(ApiTest, HealthIsPublicAndJson) {
    auto r = Req("GET", "/v1/health");
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "{\"status\":\"ok\"}\n");
    EXPECT_EQ(r.content_type, "application/json");
}

// TestAuthRejectionsWarnWithReason (api_test.go:159-211): the default
// level shows WHY each bounce happened (missing vs malformed vs
// unknown), with request context, and never echoes the bearer token or
// its hash.
TEST_F(ApiTest, AuthRejectionsWarnWithReason) {
    struct Case {
        const char* name;
        std::string header;
        const char* reason;
    };
    const Case cases[] = {
        {"missing", "", "missing_header"},
        {"malformed", "Token abc123", "malformed_header"},
        {"unknown", "Bearer totally-wrong-token", "unknown_token"},
    };
    for (const auto& tc : cases) {
        logger_->Clear();
        auto r = Req("GET", "/v1/notes?state=inbox", "", "", tc.header);
        EXPECT_EQ(r.status, 401) << tc.name;
        EXPECT_EQ(r.body, "{\"error\":\"unauthorized\"}\n") << tc.name;
        const std::string out = logger_->Dump();
        EXPECT_NE(out.find("WARN auth rejected"), std::string::npos)
            << tc.name << ": expected WARN auth rejected line, got:\n"
            << out;
        for (const std::string& want : {std::string("reason=") + tc.reason,
                                        std::string("method=GET"),
                                        std::string("path=/v1/notes"),
                                        std::string("remote=127.0.0.1:")}) {
            EXPECT_NE(out.find(want), std::string::npos)
                << tc.name << ": auth line missing " << want << ":\n"
                << out;
        }
        // The request carried ?state=inbox: the query must never reach
        // the log (path fields exclude it).
        EXPECT_EQ(out.find("?state=inbox"), std::string::npos)
            << tc.name << ": log leaked the query string:\n" << out;
        // Security: the presented credential (right or wrong) and the
        // stored hash must never hit the log.
        EXPECT_EQ(out.find(kToken), std::string::npos)
            << tc.name << ": log leaked the bearer token";
        EXPECT_EQ(out.find(TokenHash()), std::string::npos)
            << tc.name << ": log leaked the token hash";
    }
}

// TestAuthSuccessNamesClientAtDebug (api_test.go:215-227): at debug
// level an accepted request records WHICH client authenticated. The
// list route (4.2) answers 200, so the probe asserts the full outcome.
TEST_F(ApiTest, AuthAcceptedNamesClientAtDebug) {
    logger_->SetMinLevel(log::Level::Debug);
    auto r = Req("GET", "/v1/notes", "", "", Authed());
    EXPECT_EQ(r.status, 200) << r.body;
    auto lines = logger_->LinesContaining("auth accepted");
    ASSERT_EQ(lines.size(), 1u) << logger_->Dump();
    EXPECT_NE(lines[0].find("client=phone"), std::string::npos)
        << lines[0];
    EXPECT_NE(lines[0].find("remote=127.0.0.1:"), std::string::npos)
        << lines[0];
}

// TestAccessLogEveryRequest (api_test.go:236-297), 4.1 subset: every
// request gets exactly one DEBUG access line carrying method, path,
// status, dur_ms and remote, and bounces carry the server's reason.
// The route-dependent probes (404 note, 400s, 409, 415) ride slices
// 4.2-4.5.
TEST_F(ApiTest, AccessLogCoversEveryOutcome) {
    logger_->SetMinLevel(log::Level::Debug);
    Req("GET", "/v1/health");                          // 200 public
    Req("GET", "/v1/zzz?q=1", "", "", Authed());       // 404 unknown route
    Req("GET", "/v1/notes");                           // 401
    Req("GET", "/zzz");                                // 404 catch-all
    // Over the library's default 256-char regex-route cap: the port's
    // define override keeps the catch-all matching, so the bounce still
    // wears the envelope and earns an access line.
    const std::string long_path = "/" + std::string(300, 'x');
    auto long_r = Req("GET", long_path);               // 404 catch-all
    EXPECT_EQ(long_r.status, 404) << long_r.body;
    EXPECT_EQ(long_r.body, "{\"error\":\"not found\"}\n");
    auto access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 5u) << logger_->Dump();
    std::string joined;
    for (const auto& l : access) {
        for (const std::string& f :
             {std::string("method="), std::string("dur_ms="),
              std::string("remote=127.0.0.1:"), std::string("status=")}) {
            EXPECT_NE(l.find(f), std::string::npos)
                << "access line missing " << f << ": " << l;
        }
        joined += l;
        joined += "\n";
    }
    EXPECT_NE(joined.find("reason=unauthorized"), std::string::npos)
        << joined;
    EXPECT_NE(joined.find("reason=not found"), std::string::npos)
        << joined;
    // The /v1/zzz request carried ?q=1: the query must never reach the
    // log (path fields exclude it).
    EXPECT_EQ(joined.find("q=1"), std::string::npos) << joined;
    bool health_seen = false;
    bool zzz_seen = false;
    for (const auto& l : access) {
        if (l.find("path=/v1/health") != std::string::npos &&
            l.find("status=200") != std::string::npos) {
            health_seen = true;
        }
        if (l.find("path=/v1/zzz") != std::string::npos &&
            l.find("status=404") != std::string::npos) {
            zzz_seen = true;
        }
    }
    EXPECT_TRUE(health_seen) << joined;
    EXPECT_TRUE(zzz_seen) << joined;
}

// Encoded control characters must not defeat routing. httplib
// percent-decodes the target into req.path, and the ECMAScript grammar
// std::regex uses has a '.' that excludes line terminators, so a path
// carrying an encoded LF/CR ("/%0A") would match NO regex route and
// fall to the library's bare 404: no envelope, no access line, and the
// auth gate never runs, leaking which paths are gated. Go's mux routes
// such a path like any other (JSON 404 outside /v1, 401 inside); the
// wildcard patterns spell '.' as the [\s\S] character class to buy that
// parity, and this probe pins it.
TEST_F(ApiTest, EncodedControlCharactersRouteAndLog) {
    logger_->SetMinLevel(log::Level::Debug);

    // Outside /v1: the catch-all answers the JSON 404 with an access
    // line, exactly like any other unmatched path.
    logger_->Clear();
    auto r = Req("GET", "/%0A");
    EXPECT_EQ(r.status, 404) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"not found\"}\n");
    EXPECT_EQ(r.content_type, "application/json");
    auto access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 1u) << logger_->Dump();
    EXPECT_NE(access[0].find("status=404"), std::string::npos)
        << access[0];
    EXPECT_NE(access[0].find("reason=not found"), std::string::npos)
        << access[0];
    // LOG-FORGING GUARD: the decoded LF is percent-encoded in the
    // record, so the message stays ONE physical line — the
    // one-line-per-request invariant holds physically, not just in
    // Log() call counts.
    EXPECT_EQ(access[0].find('\n'), std::string::npos) << access[0];
    EXPECT_NE(access[0].find("path=/%0A"), std::string::npos) << access[0];

    // Inside /v1: the auth gate runs and bounces with the 401
    // envelope, the WARN and the access line. An observer must not be
    // able to tell a gated path from an ungated one by response shape.
    logger_->Clear();
    auto gated = Req("GET", "/v1/%0A");
    EXPECT_EQ(gated.status, 401) << gated.body;
    EXPECT_EQ(gated.body, "{\"error\":\"unauthorized\"}\n");
    EXPECT_NE(logger_->Dump().find("WARN auth rejected reason=missing_header"),
              std::string::npos)
        << logger_->Dump();
    // The WARN line carries the sanitized path too.
    auto warns = logger_->LinesContaining("auth rejected");
    ASSERT_EQ(warns.size(), 1u) << logger_->Dump();
    EXPECT_EQ(warns[0].find('\n'), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("path=/v1/%0A"), std::string::npos) << warns[0];
    access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 1u) << logger_->Dump();
    EXPECT_NE(access[0].find("status=401"), std::string::npos) << access[0];
    EXPECT_EQ(access[0].find('\n'), std::string::npos) << access[0];

    // Authenticated: the gate admits, the dispatch default answers the
    // JSON 404, one access line.
    logger_->Clear();
    auto authed = Req("GET", "/v1/%0A", "", "", Authed());
    EXPECT_EQ(authed.status, 404) << authed.body;
    EXPECT_EQ(authed.body, "{\"error\":\"not found\"}\n");
    access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 1u) << logger_->Dump();
}

// TestAccessLogHiddenAtDefaultLevel (api_test.go:299-306).
TEST_F(ApiTest, AccessLogHiddenAtDefaultLevel) {
    Req("GET", "/v1/health");
    Req("GET", "/v1/notes", "", "", Authed());
    EXPECT_TRUE(logger_->LinesContaining("http request").empty())
        << logger_->Dump();
}

// --- slice 4.2: the read routes -----------------------------------------------

// Parses a list body's "total"; -1 when absent, unparseable or not a
// number (the probes assert the full shape separately). Hardened so a
// wrong-shaped body can never throw inside the probe.
int ListTotal(const std::string& body) {
    const auto obj = nlohmann::ordered_json::parse(body, nullptr, false);
    if (obj.is_discarded() || !obj.is_object() || !obj.contains("total") ||
        !obj["total"].is_number_integer()) {
        return -1;
    }
    return obj["total"].get<int>();
}

// GET /v1/notes happy path: the ListResult envelope (index.go:238-241),
// compact with Go's trailing newline, Summary keys in Go struct order
// (index.go:221-229).
TEST_F(ApiTest, ListHappyPathAndEnvelope) {
    const auto a = CreateNote("buy milk");
    const auto b = CreateNote("fix kernel panic", {domain::Tag{"work", "agent"}});
    auto r = Req("GET", "/v1/notes", "", "", Authed());
    // FATAL status guard: a wrong-status body must never reach the dig
    // below (nlohmann's operator[] and .get<> abort or throw on missing
    // keys and null values, killing the whole binary).
    ASSERT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.content_type, "application/json");
    ASSERT_FALSE(r.body.empty());
    // Compact: exactly one newline, the trailing one.
    EXPECT_EQ(r.body.find('\n'), r.body.size() - 1) << r.body;
    EXPECT_TRUE(r.body.starts_with("{\"notes\":[")) << r.body;
    const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
    ASSERT_FALSE(obj.is_discarded()) << r.body;
    // Structural guards: every dig below is then safe on any body.
    ASSERT_TRUE(obj.contains("total") && obj["total"].is_number_integer())
        << r.body;
    ASSERT_TRUE(obj.contains("notes") && obj["notes"].is_array()) << r.body;
    ASSERT_GE(obj["notes"].size(), 2u) << r.body;
    ASSERT_TRUE(obj["notes"][0].is_object() && obj["notes"][1].is_object())
        << r.body;
    EXPECT_EQ(obj["total"].get<int>(), 2);
    EXPECT_EQ(obj["notes"].size(), 2u);
    const std::vector<std::string> want_keys = {"id",
                                                "state",
                                                "tags",
                                                "priority",
                                                "created",
                                                "modified",
                                                "source",
                                                "processing",
                                                "snippet"};
    std::vector<std::string> got_keys;
    for (const auto& [k, v] : obj["notes"][0].items()) {
        got_keys.push_back(k);
    }
    EXPECT_EQ(got_keys, want_keys);
    ASSERT_TRUE(obj["notes"][0].contains("id") && obj["notes"][1].contains("id"))
        << r.body;
    // Newest first: the index sorts ORDER BY modified DESC, id DESC
    // (index.cc:769, the order the differential gate pins), and the
    // fixture runs on a real clock, so the later-created note leads
    // whether the stamps differ or tie on the id tie-break.
    EXPECT_EQ(obj["notes"][0]["id"].get<std::string>(), b);
    EXPECT_EQ(obj["notes"][1]["id"].get<std::string>(), a);
    ASSERT_TRUE(obj["notes"][0].contains("source") &&
                obj["notes"][0]["source"].is_object() &&
                obj["notes"][0]["source"].contains("kind"))
        << r.body;
    ASSERT_TRUE(obj["notes"][0].contains("processing") &&
                obj["notes"][0]["processing"].is_object() &&
                obj["notes"][0]["processing"].contains("status"))
        << r.body;
    EXPECT_EQ(obj["notes"][0]["source"]["kind"].get<std::string>(), "text");
    EXPECT_EQ(obj["notes"][0]["processing"]["status"].get<std::string>(),
              "pending");
}

// Port of tests/system/api_test.go TestListFilters (:406-465): every
// filter of DESIGN.md 5.4, the AND/OR combination rules, pagination and
// the modified_since boundary.
TEST_F(ApiTest, ListFiltersMatchGoSystemSuite) {
    const auto a = CreateNote("buy milk", {}, "todo");
    CreateNote("buy bread", {domain::Tag{"groceries", "human"}});
    CreateNote("fix kernel panic", {domain::Tag{"work", "agent"}});

    auto total_of = [&](const std::string& q) {
        auto r = Req("GET", "/v1/notes?" + q, "", "", Authed());
        EXPECT_EQ(r.status, 200) << q << ": " << r.body;
        return ListTotal(r.body);
    };
    EXPECT_EQ(total_of("q=milk"), 1);
    EXPECT_EQ(total_of("q=buy"), 2);
    EXPECT_EQ(total_of("tag=work"), 1);
    EXPECT_EQ(total_of("tag=groceries&state=todo"), 0);  // AND-combined
    EXPECT_EQ(total_of("state=todo&state=archived"), 1);  // repeated OR
    EXPECT_EQ(total_of("processing_status=pending"), 3);

    // state=todo singles out the first note.
    auto todo = Req("GET", "/v1/notes?state=todo", "", "", Authed());
    ASSERT_EQ(todo.status, 200) << todo.body;
    const auto todo_obj =
        nlohmann::ordered_json::parse(todo.body, nullptr, false);
    ASSERT_FALSE(todo_obj.is_discarded()) << todo.body;
    ASSERT_TRUE(todo_obj.contains("total") && todo_obj["total"].is_number_integer())
        << todo.body;
    ASSERT_TRUE(todo_obj.contains("notes") && todo_obj["notes"].is_array())
        << todo.body;
    ASSERT_GE(todo_obj["notes"].size(), 1u) << todo.body;
    ASSERT_TRUE(todo_obj["notes"][0].is_object() &&
                todo_obj["notes"][0].contains("id"))
        << todo.body;
    EXPECT_EQ(todo_obj["total"].get<int>(), 1);
    ASSERT_EQ(todo_obj["notes"].size(), 1u);
    EXPECT_EQ(todo_obj["notes"][0]["id"].get<std::string>(), a);

    // limit/offset: total stays the universe count, the page shrinks.
    auto pg = Req("GET", "/v1/notes?limit=1&offset=1", "", "", Authed());
    ASSERT_EQ(pg.status, 200) << pg.body;
    const auto pg_obj = nlohmann::ordered_json::parse(pg.body, nullptr, false);
    ASSERT_FALSE(pg_obj.is_discarded()) << pg.body;
    ASSERT_TRUE(pg_obj.contains("total") && pg_obj["total"].is_number_integer())
        << pg.body;
    ASSERT_TRUE(pg_obj.contains("notes") && pg_obj["notes"].is_array())
        << pg.body;
    EXPECT_EQ(pg_obj["total"].get<int>(), 3);
    EXPECT_EQ(pg_obj["notes"].size(), 1u);

    // modified_since: a future instant empties, an ancient one keeps all.
    const auto future =
        store::FormatTimestamp(store_->Now() + std::chrono::hours(1));
    EXPECT_EQ(total_of("modified_since=" + future), 0);
    EXPECT_EQ(total_of("modified_since=2000-01-01T00:00:00Z"), 3);
}

// The bad-param battery (server.go:300-374): every invalid query value
// answers 400 with the exact echoed envelope.
TEST_F(ApiTest, ListBadParamsAnswer400WithReason) {
    struct Case {
        const char* query;
        const char* body;
    };
    const Case cases[] = {
        {"limit=abc", "{\"error\":\"invalid limit\"}\n"},
        {"limit=--1", "{\"error\":\"invalid limit\"}\n"},
        {"offset=-1", "{\"error\":\"invalid offset\"}\n"},
        {"offset=--1", "{\"error\":\"invalid offset\"}\n"},
        {"state=bogus", "{\"error\":\"invalid state bogus\"}\n"},
        {"min_age=7x", "{\"error\":\"invalid min_age 7x\"}\n"},
        {"min_age=2562047h2562047h",
         "{\"error\":\"invalid min_age 2562047h2562047h\"}\n"},
        // The day multiply's range guard: 2e14 days overflow int64
        // seconds (signed UB without the guard); the parse rejects and
        // the 400 names the value.
        {"min_age=200000000000000d",
         "{\"error\":\"invalid min_age 200000000000000d\"}\n"},
        {"max_age=x", "{\"error\":\"invalid max_age x\"}\n"},
        {"modified_since=noon", "{\"error\":\"invalid modified_since noon\"}\n"},
        {"processing_status=bogus",
         "{\"error\":\"invalid processing_status bogus\"}\n"},
        {"remind_due=yes", "{\"error\":\"invalid remind_due\"}\n"},
        {"defer_due=maybe", "{\"error\":\"invalid defer_due\"}\n"},
    };
    for (const auto& tc : cases) {
        auto r =
            Req("GET", std::string("/v1/notes?") + tc.query, "", "", Authed());
        EXPECT_EQ(r.status, 400) << tc.query << ": " << r.body;
        EXPECT_EQ(r.body, tc.body) << tc.query;
    }
}

// parseAge (server.go:724-733) and parseBool (server.go:735-747) edges:
// day suffixes and Go durations pass, the day path rejects negatives
// while ParseDuration tolerates them, booleans admit true/false only.
TEST_F(ApiTest, AgeAndBoolParsingEdges) {
    for (const char* q :
         {"min_age=7d", "max_age=36h", "min_age=45m", "min_age=-1h",
          "min_age=0s"}) {
        auto r = Req("GET", std::string("/v1/notes?") + q, "", "", Authed());
        EXPECT_EQ(r.status, 200) << q << ": " << r.body;
    }
    auto neg_day = Req("GET", "/v1/notes?min_age=-1d", "", "", Authed());
    EXPECT_EQ(neg_day.status, 400) << neg_day.body;
    EXPECT_EQ(neg_day.body, "{\"error\":\"invalid min_age -1d\"}\n");
    for (const char* q : {"remind_due=true", "remind_due=false",
                          "defer_due=true", "defer_due=false"}) {
        auto r = Req("GET", std::string("/v1/notes?") + q, "", "", Authed());
        EXPECT_EQ(r.status, 200) << q << ": " << r.body;
    }
}

// OUR duration contract's ceiling and the age-window rounding. A duration
// whose nanosecond magnitude fits int64 is LEGAL (even ~292 years) and its
// filter excludes everything; the parser answers 200 with an empty list,
// not a parse error or a wrapped negative. The age window then rounds UP
// (ceil): a note created in second C, queried in second C+1 with
// min_age=1500ms (ceil -> 2s) has cutoff C-1, so the 1-second-young note
// is EXCLUDED. Truncating the age first would include it. The delta=1
// alignment is polled from the wall clock so the assertion is
// deterministic.
TEST_F(ApiTest, NearCeilingDurationsAndAgeWindow) {
    // Near-int64-ceiling nanosecond durations: legal, 200 + empty list.
    for (const char* q : {"min_age=9223372036854775807ns",
                          "min_age=9223372036854775296ns"}) {
        auto r = Req("GET", std::string("/v1/notes?") + q, "", "", Authed());
        ASSERT_EQ(r.status, 200) << q << ": " << r.body;
        const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
        ASSERT_FALSE(obj.is_discarded()) << r.body;
        ASSERT_TRUE(obj.contains("total") && obj["total"].is_number_integer())
            << r.body;
        ASSERT_TRUE(obj.contains("notes") && obj["notes"].is_array())
            << r.body;
        EXPECT_EQ(obj["total"].get<int>(), 0) << q << ": " << r.body;
        EXPECT_EQ(obj["notes"].size(), 0u) << q << ": " << r.body;
    }

    // Sub-second age window: pin delta=1 (note created in second C,
    // query in second C+1), then assert Go's exclusion.
    const auto id = CreateNote("too young to be old");
    ASSERT_FALSE(id.empty());
    long long c_epoch = 0;
    {
        auto r = Req("GET", "/v1/notes/" + id, "", "", Authed());
        ASSERT_EQ(r.status, 200) << r.body;
        const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
        ASSERT_FALSE(obj.is_discarded()) << r.body;
        ASSERT_TRUE(obj.contains("created") && obj["created"].is_string())
            << r.body;
        const std::string stamp = obj["created"].get<std::string>();
        // "YYYY-MM-DDTHH:MM:SSZ" -> epoch seconds via the days-from-
        // civil algorithm (no libc timegm: the build pins ISO -std=c++23).
        int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0;
        ASSERT_EQ(std::sscanf(stamp.c_str(), "%d-%d-%dT%d:%d:%dZ", &y, &mo,
                              &d, &hh, &mi, &ss),
                  6)
            << stamp;
        const long long yy = y - (mo <= 2 ? 1 : 0);
        const long long era = (yy >= 0 ? yy : yy - 399) / 400;
        const long long yoe = yy - era * 400;
        const long long doy =
            (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        c_epoch = (era * 146097LL + doe - 719468) * 86400LL + hh * 3600LL +
                  mi * 60LL + ss;
    }
    // Poll until the wall clock enters second C+1 (bounded; a skewed
    // clock fails loudly instead of silently weakening the assertion).
    bool aligned = false;
    for (int i = 0; i < 300 && !aligned; ++i) {
        const auto now_s =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        aligned = now_s == c_epoch + 1;
        if (!aligned) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    ASSERT_TRUE(aligned) << "wall clock never entered second C+1";
    auto r = Req("GET", "/v1/notes?min_age=1500ms", "", "", Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
    ASSERT_FALSE(obj.is_discarded()) << r.body;
    ASSERT_TRUE(obj.contains("total") && obj["total"].is_number_integer())
        << r.body;
    EXPECT_EQ(obj["total"].get<int>(), 0) << r.body;
}

// Port of tests/api/api_test.go TestTagsEndpoint (:373-405): auth-gated,
// empty index answers {"tags":[]}, populated index orders by count.
TEST_F(ApiTest, TagsEndpointPort) {
    auto unauthed = Req("GET", "/v1/tags");
    EXPECT_EQ(unauthed.status, 401);
    auto empty = Req("GET", "/v1/tags", "", "", Authed());
    EXPECT_EQ(empty.status, 200) << empty.body;
    EXPECT_EQ(empty.body, "{\"tags\":[]}\n");

    CreateNote("kernel oops",
               {domain::Tag{"kernel", "human"}, domain::Tag{"idea", "human"}});
    CreateNote("kernel panic again", {domain::Tag{"kernel", "human"}});
    CreateNote("no tags here");

    auto r = Req("GET", "/v1/tags", "", "", Authed());
    EXPECT_EQ(r.status, 200) << r.body;
    EXPECT_NE(r.body.find("\"tags\":[{\"tag\":\"kernel\",\"count\":2},"
                          "{\"tag\":\"idea\",\"count\":1}]"),
              std::string::npos)
        << r.body;
}

// Port of tests/system/api_test.go TestGetNote (:381-404) plus the
// storeErr NotFound arm: the compact note document, created==modified
// on a fresh note, and 404 for an unknown id.
TEST_F(ApiTest, GetNoteRoundTripAndMisses) {
    const auto id = CreateNote("the whole truth");
    auto r = Req("GET", "/v1/notes/" + id, "", "", Authed());
    // FATAL status guard: a wrong-status body must never reach the dig.
    ASSERT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.content_type, "application/json");
    ASSERT_FALSE(r.body.empty());
    EXPECT_EQ(r.body.find('\n'), r.body.size() - 1) << r.body;  // compact
    EXPECT_TRUE(r.body.starts_with("{\"id\":\"" + id + "\"")) << r.body;
    const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
    ASSERT_FALSE(obj.is_discarded()) << r.body;
    // Structural guards: every dig below is then safe on any body.
    ASSERT_TRUE(obj.contains("id") && obj["id"].is_string()) << r.body;
    ASSERT_TRUE(obj.contains("created") && obj["created"].is_string())
        << r.body;
    ASSERT_TRUE(obj.contains("modified") && obj["modified"].is_string())
        << r.body;
    ASSERT_TRUE(obj.contains("entries") && obj["entries"].is_array())
        << r.body;
    ASSERT_TRUE(obj.contains("dedup") && obj["dedup"].is_object() &&
                obj["dedup"].contains("content_hash") &&
                obj["dedup"]["content_hash"].is_string())
        << r.body;
    ASSERT_TRUE(obj.contains("state") && obj["state"].is_string()) << r.body;
    ASSERT_TRUE(obj.contains("source") && obj["source"].is_object() &&
                obj["source"].contains("kind"))
        << r.body;
    ASSERT_TRUE(obj.contains("processing") && obj["processing"].is_object() &&
                obj["processing"].contains("status"))
        << r.body;
    EXPECT_EQ(obj["id"].get<std::string>(), id);
    EXPECT_EQ(obj["created"].get<std::string>(),
              obj["modified"].get<std::string>());
    EXPECT_EQ(obj["entries"].size(), 1u);
    EXPECT_TRUE(obj["dedup"]["content_hash"]
                    .get<std::string>()
                    .starts_with("sha256:"));
    EXPECT_EQ(obj["state"].get<std::string>(), "inbox");
    EXPECT_EQ(obj["source"]["kind"].get<std::string>(), "text");
    EXPECT_EQ(obj["processing"]["status"].get<std::string>(), "pending");

    auto unknown = Req("GET", "/v1/notes/01NONEXISTENT", "", "", Authed());
    EXPECT_EQ(unknown.status, 404) << unknown.body;
    EXPECT_EQ(unknown.body, "{\"error\":\"note not found\"}\n");
}

// Port of tests/system/api_test.go TestTraversalIDCannotEscapeNotesDir
// (:724-761), simplified: a canary file lives one level ABOVE the notes
// dir under the id the traversal targets; a vulnerable Read would
// surface it, a defended one answers 404 without the canary text.
TEST_F(ApiTest, TraversalIdCannotEscapeNotesDir) {
    const std::string stem = "lucien-api-canary-" + std::to_string(::getpid()) +
                             "-" + std::to_string(next_tag_++);
    const fs::path canary_path = dir_.parent_path() / (stem + ".json");
    {
        std::ofstream f(canary_path);
        f << "{\"id\":\"../" << stem << "\",\"marker\":\"CANARY top secret\"}";
    }
    struct Guard {
        fs::path p;
        ~Guard() {
            std::error_code ec;
            fs::remove(p, ec);
        }
    } guard{canary_path};

    for (const std::string& target :
         std::vector<std::string>{"..%2F" + stem, "%2e%2e%2Fsecret",
                                  "..%2F..%2Fetc%2Fpasswd"}) {
        auto r = Req("GET", "/v1/notes/" + target, "", "", Authed());
        EXPECT_EQ(r.status, 404) << target << ": " << r.body;
        EXPECT_EQ(r.body.find("CANARY"), std::string::npos) << target;
    }
}

// OUR escaping contract on the wire (nlohmann, RFC 8259): the five
// control shortcuts escape (\b \f \n \r \t), other C0 controls escape as
// lowercase-hex \u00XX, the HTML set (< > &) stays RAW, DEL passes raw,
// and U+2028 passes raw (the divergence from Go, which escapes it even
// without the HTML set). All inputs here are VALID UTF-8: ill-formed
// bytes are rejected at the parse boundary (see the next test), so they
// never reach the serializer.
TEST_F(ApiTest, EscapingContractOnWireBytes) {
    // Adjacent-string literals close every \x escape at a literal
    // boundary: C++ hex escapes greedily consume following hex digits,
    // so "\x08e" would misparse as 0x8E and "\xa8b" as an out-of-range
    // value.
    CreateNote("escaping probe",
               {domain::Tag{"kern\x08" "el\x0c" "pan\x01i<c>&x", "human"},
                domain::Tag{"a\xe2\x80\xa8" "b", "human"},
                domain::Tag{"del\x7f" "raw", "human"}});
    auto r = Req("GET", "/v1/notes", "", "", Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    // Control shortcuts + C0 -> \u00XX, HTML set raw.
    EXPECT_NE(r.body.find("\"name\":\"kern\\bel\\fpan\\u0001i<c>&x\""),
              std::string::npos)
        << r.body;
    // U+2028 passes RAW (Go would escape it; our contract does not).
    EXPECT_NE(r.body.find("\"name\":\"a\xe2\x80\xa8" "b\""), std::string::npos)
        << r.body;
    // DEL passes raw.
    EXPECT_NE(r.body.find("\"name\":\"del\x7f" "raw\""), std::string::npos)
        << r.body;
    // The wrong rule (\u0008 for a backspace) must never appear.
    EXPECT_EQ(r.body.find("\\u0008"), std::string::npos) << r.body;
}

// OUR input contract at the boundary: strict RFC 8259 via nlohmann.
// Ill-formed UTF-8 and unpaired surrogate escapes are REJECTED with the
// blunt 400 (Go substituted U+FFFD and answered 201 — retired). Duplicate
// keys resolve last-wins and unknown members are ignored (both 201).
TEST_F(ApiTest, CreateInputContractAtBoundary) {
    // Ill-formed UTF-8 inside a string: rejected (split literal: a hex
    // escape would eat the following 'b').
    auto r = Req("POST", "/v1/notes", "{\"text\":\"a\xff" "b\"}",
                 "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"invalid JSON body\"}\n") << r.body;

    // Unpaired surrogate escape: rejected.
    r = Req("POST", "/v1/notes", "{\"text\":\"\\ud800\"}",
            "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"invalid JSON body\"}\n") << r.body;

    // Trailing garbage after the first value: rejected (nlohmann's strict
    // parse requires the whole input consumed).
    r = Req("POST", "/v1/notes", "{\"text\":\"x\"} trailing",
            "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"invalid JSON body\"}\n") << r.body;

    // Top-level non-object (array): rejected.
    r = Req("POST", "/v1/notes", "[1,2,3]", "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"invalid JSON body\"}\n") << r.body;

    // Duplicate keys: LAST wins (nlohmann merge), so this creates with
    // text "x".
    r = Req("POST", "/v1/notes", "{\"text\":\"\",\"text\":\"x\"}",
            "application/json", Authed());
    ASSERT_EQ(r.status, 201) << r.body;

    // Unknown members: ignored, so this creates.
    r = Req("POST", "/v1/notes", "{\"text\":\"x\",\"bogus\":1}",
            "application/json", Authed());
    ASSERT_EQ(r.status, 201) << r.body;
}

// Depth-budget guard (jsonutil): nlohmann's parser has no recursion
// limit, so a deep hostile body must be rejected BEFORE parsing.
// Over-budget answers the same blunt 400; under-budget nesting inside
// an ignored member still decodes and creates.
TEST_F(ApiTest, DeepNestingBudgetGuard) {
    auto r = Req("POST", "/v1/notes", std::string(20000, '['),
                 "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"invalid JSON body\"}\n") << r.body;

    // Under budget: deep but VALID nesting inside an ignored member
    // decodes and creates (bracket balance verified offline; peak
    // depth 9, far under the 10000 budget).
    r = Req("POST", "/v1/notes",
            "{\"text\":\"x\",\"junk\":[[[[[[[[]]]]]]]]}",
            "application/json", Authed());
    ASSERT_EQ(r.status, 201) << r.body;
}

// storeErr's Corrupt arm (server.go:550-552): 500 envelope plus the
// ERROR log line. The other arms (conflict, 415, default) ride the
// mutation slices 4.3-4.5, where their triggers live.
TEST_F(ApiTest, GetCorruptNoteAnswers500) {
    const auto id = CreateNote("corrupt me");
    {
        std::ofstream f(dir_ / (id + ".json"));
        f << "{bad json";
    }
    auto r = Req("GET", "/v1/notes/" + id, "", "", Authed());
    EXPECT_EQ(r.status, 500) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"note file corrupt\"}\n");
    EXPECT_NE(logger_->Dump().find("ERROR corrupt note file"),
              std::string::npos)
        << logger_->Dump();
}

// ---- slice 4.3: the create routes ------------------------------------------

// Hand-assembled multipart body mirroring Go's multipart.Writer shape
// (system/api_test.go:136-148): the file part carries
// Content-Type: application/octet-stream (CreateFormFile's default),
// field parts carry none, and the closing boundary terminates. Binary
// file content travels inside std::string safely.
struct MpFile {
    std::string filename;
    std::string content;
};

const std::string kMpBoundary = "----lucienboundary42";

// Assembled to match Go's multipart.Writer BYTE FOR BYTE (probe-verified
// against go1.27): the opening "--B\r\n", then each part as
// headers + "\r\n\r\n" + content, consecutive parts separated by
// "\r\n--B\r\n" (the CRLF terminates the previous part's content), and
// the body ends with the closing "\r\n--B--\r\n" whose own CRLF
// terminates the LAST part. A stray "\r\n--B\r\n" delimiter before the
// closing is fatal: httplib's FormDataParser consumes the last real
// delimiter, reads the leftover CRLF as the start of another part, and
// tries to parse "--B--" as a header line (no colon), so is_valid_ goes
// false and the library answers a bare 400 before the handler runs.
std::string MultipartBody(
    const std::optional<MpFile>& file,
    const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string body;
    const auto add_part = [&](const std::string& part) {
        body += (body.empty() ? "--" : "\r\n--") + kMpBoundary + "\r\n";
        body += part;
    };
    if (file) {
        add_part("Content-Disposition: form-data; name=\"file\"; filename=\"" +
                 file->filename + "\"\r\n"
                 "Content-Type: application/octet-stream\r\n\r\n" +
                 file->content);
    }
    for (const auto& [k, v] : fields) {
        add_part("Content-Disposition: form-data; name=\"" + k + "\"\r\n\r\n" +
                 v);
    }
    body += "\r\n--" + kMpBoundary + "--\r\n";
    return body;
}

std::string MpContentType() {
    return "multipart/form-data; boundary=" + kMpBoundary;
}

// Port of TestCreateTextNoteE2E (system/api_test.go:258-310): the JSON
// create writes the note file (state inbox, one text entry id 1), makes
// exactly one commit naming the note (DESIGN.md 10), and surfaces in the
// list projection with the text chain's first step.
TEST_F(ApiTest, CreateTextNoteE2E) {
    auto r = Req("POST", "/v1/notes",
                 "{\"text\":\"buy milk\",\"tags\":[{\"name\":\"errand\",\"by\":\"human\"}]}",
                 "application/json", Authed());
    ASSERT_EQ(r.status, 201) << r.body;
    const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
    ASSERT_FALSE(obj.is_discarded()) << r.body;
    ASSERT_TRUE(obj.contains("id") && obj["id"].is_string()) << r.body;
    const std::string id = obj["id"].get<std::string>();
    ASSERT_FALSE(id.empty()) << r.body;

    // The note file on disk is the truth check (never the API).
    const fs::path note_path = dir_ / (id + ".json");
    ASSERT_TRUE(fs::exists(note_path)) << id;
    std::ifstream f(note_path);
    const auto note = nlohmann::ordered_json::parse(f, nullptr, false);
    ASSERT_FALSE(note.is_discarded());
    ASSERT_TRUE(note.contains("state") && note["state"].is_string());
    EXPECT_EQ(note["state"].get<std::string>(), "inbox");
    ASSERT_TRUE(note.contains("entries") && note["entries"].is_array());
    ASSERT_EQ(note["entries"].size(), 1u);
    ASSERT_TRUE(note["entries"][0].contains("kind") &&
                note["entries"][0]["kind"].is_string());
    ASSERT_TRUE(note["entries"][0].contains("id") &&
                note["entries"][0]["id"].is_number_integer());
    EXPECT_EQ(note["entries"][0]["kind"].get<std::string>(), "text");
    EXPECT_EQ(note["entries"][0]["id"].get<int>(), 1);

    // One commit naming the note (DESIGN.md 10).
    int named = 0;
    for (const auto& c : vcs_.Commits()) {
        if (c.message == "add note " + id) {
            ++named;
        }
    }
    EXPECT_EQ(named, 1);

    // Summary in the list projection (DESIGN.md 5).
    auto lr = Req("GET", "/v1/notes", "", "", Authed());
    ASSERT_EQ(lr.status, 200) << lr.body;
    const auto list = nlohmann::ordered_json::parse(lr.body, nullptr, false);
    ASSERT_FALSE(list.is_discarded()) << lr.body;
    ASSERT_TRUE(list.contains("total") && list["total"].is_number_integer())
        << lr.body;
    EXPECT_EQ(list["total"].get<int>(), 1) << lr.body;
    ASSERT_TRUE(list.contains("notes") && list["notes"].is_array());
    ASSERT_EQ(list["notes"].size(), 1u) << lr.body;
    const auto& sum = list["notes"][0];
    ASSERT_TRUE(sum.contains("id") && sum["id"].is_string());
    ASSERT_TRUE(sum.contains("snippet") && sum["snippet"].is_string());
    ASSERT_TRUE(sum.contains("state") && sum["state"].is_string());
    EXPECT_EQ(sum["id"].get<std::string>(), id);
    EXPECT_EQ(sum["snippet"].get<std::string>(), "buy milk");
    EXPECT_EQ(sum["state"].get<std::string>(), "inbox");
    ASSERT_TRUE(sum.contains("tags") && sum["tags"].is_array());
    ASSERT_EQ(sum["tags"].size(), 1u);
    ASSERT_TRUE(sum["tags"][0].contains("name") &&
                sum["tags"][0]["name"].is_string());
    EXPECT_EQ(sum["tags"][0]["name"].get<std::string>(), "errand");
    ASSERT_TRUE(sum.contains("source") && sum["source"].contains("kind"));
    ASSERT_TRUE(sum.contains("processing") && sum["processing"].is_object());
    ASSERT_TRUE(sum["processing"].contains("step") &&
                sum["processing"]["step"].is_string());
    EXPECT_EQ(sum["processing"]["step"].get<std::string>(), "tag");
}

// OUR validation battery: every case answers 400 with an envelope we own.
// Decode-level faults wear the blunt "invalid JSON body" or a per-field
// type text; product-rule faults wear the store's validation texts through
// storeErr's default arm. The validation ORDER is ours (fast-path plan):
// decode -> url -> text -> tags -> times -> priority carrier range ->
// store. Duplicate-key and unknown-field behaviour is pinned in
// CreateInputContractAtBoundary (both answer 201 under our contract).
TEST_F(ApiTest, CreateValidationBattery) {
    struct Case {
        const char* name;
        const char* body;
        const char* envelope;
    };
    const Case cases[] = {
        {"empty object", "{}", "{\"error\":\"text is required\"}\n"},
        {"blank text", "{\"text\":\"   \"}",
         "{\"error\":\"text is required\"}\n"},
        {"bad state", "{\"text\":\"x\",\"state\":\"bogus\"}",
         "{\"error\":\"invalid state \\\"bogus\\\"\"}\n"},
        {"priority too high", "{\"text\":\"x\",\"priority\":99}",
         "{\"error\":\"priority 99 outside -20..19\"}\n"},
        {"bad tag by",
         "{\"text\":\"x\",\"tags\":[{\"name\":\"a\",\"by\":\"robot\"}]}",
         "{\"error\":\"tag \\\"a\\\" has invalid by \\\"robot\\\"\"}\n"},
        {"bad remind_at", "{\"text\":\"x\",\"remind_at\":\"yesterday\"}",
         "{\"error\":\"remind_at must be ISO 8601\"}\n"},
        {"malformed json", "{\"text\":",
         "{\"error\":\"invalid JSON body\"}\n"},
        {"url rejected", "{\"url\":\"https://example.com\"}",
         "{\"error\":\"url notes are not supported\"}\n"},
        {"priority float", "{\"text\":\"x\",\"priority\":1.5}",
         "{\"error\":\"priority must be an integer\"}\n"},
        {"text wrong type", "{\"text\":5}",
         "{\"error\":\"text must be a string\"}\n"},
        // Compound offender: the priority CARRIER check (int32) fires in
        // the handler before the store ever sees the invalid state, so the
        // priority text surfaces (OUR order, not Go's state-first).
        {"compound state+priority",
         "{\"text\":\"x\",\"state\":\"bogus\",\"priority\":5000000000}",
         "{\"error\":\"priority out of range\"}\n"},
    };
    for (const auto& tc : cases) {
        auto r =
            Req("POST", "/v1/notes", tc.body, "application/json", Authed());
        EXPECT_EQ(r.status, 400) << tc.name << ": " << r.body;
        EXPECT_EQ(r.body, tc.envelope) << tc.name;
    }
    // Foreign content type.
    auto r = Req("POST", "/v1/notes", "text=hi", "text/plain", Authed());
    EXPECT_EQ(r.status, 415) << r.body;
    EXPECT_EQ(
        r.body,
        "{\"error\":\"application/json or multipart/form-data required\"}\n")
        << r.body;
}

// OUR contract: a JSON body over the 1 MB cap answers the 400 envelope
// with our own text (the Go "http: request body too large" decode-error
// disguise is retired). The cap is a post-buffer size check.
TEST_F(ApiTest, CreateOversizeJSONAnswers400Envelope) {
    const std::string body = "{\"text\":\"" + std::string(1100000, 'x') + "\"}";
    auto r = Req("POST", "/v1/notes", body, "application/json", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"request body too large\"}\n") << r.body;
}

// Port of TestCreateAudioNote (system/api_test.go:340-358): the
// multipart create writes the audio buffer beside the note file, parks
// the transcription step as pending, and commits once naming the note.
TEST_F(ApiTest, CreateAudioNote) {
    std::string audio;
    for (int i = 0; i < 64; ++i) {
        audio += static_cast<char>('A' + (i % 26));  // fake audio bytes
    }
    auto r = Req("POST", "/v1/notes",
                 MultipartBody(MpFile{"voice.m4a", audio}, {}),
                 MpContentType(), Authed());
    ASSERT_EQ(r.status, 201) << r.body;
    const auto obj = nlohmann::ordered_json::parse(r.body, nullptr, false);
    ASSERT_FALSE(obj.is_discarded()) << r.body;
    ASSERT_TRUE(obj.contains("id") && obj["id"].is_string()) << r.body;
    const std::string id = obj["id"].get<std::string>();
    ASSERT_FALSE(id.empty());

    ASSERT_TRUE(fs::exists(dir_ / (id + ".1.m4a"))) << "audio buffer missing";
    std::ifstream f(dir_ / (id + ".json"));
    const auto note = nlohmann::ordered_json::parse(f, nullptr, false);
    ASSERT_FALSE(note.is_discarded());
    ASSERT_TRUE(note.contains("processing") && note["processing"].is_object());
    ASSERT_TRUE(note["processing"].contains("step") &&
                note["processing"]["step"].is_string());
    ASSERT_TRUE(note["processing"].contains("status") &&
                note["processing"]["status"].is_string());
    EXPECT_EQ(note["processing"]["step"].get<std::string>(), "transcribe");
    EXPECT_EQ(note["processing"]["status"].get<std::string>(), "pending");

    int named = 0;
    for (const auto& c : vcs_.Commits()) {
        if (c.message == "add note " + id) {
            ++named;
        }
    }
    EXPECT_EQ(named, 1);
}

// Port of TestAudioErrors (system/api_test.go:360-379) against a
// max_upload_mb=1 server, PLUS the port-driven priority pin (Go covers
// the multipart path only indirectly): unsupported extension 415,
// missing file part 400, oversize file 413, no partial state left
// behind, and a non-integer priority field 400 on the main server.
TEST_F(ApiTest, CreateAudioErrors) {
    // A second server sharing the store/index but capped at 1 MB.
    config::Config cfg;
    cfg.clients = {config::Client{"phone", TokenHash()}};
    cfg.max_upload_mb = 1;
    Server srv(*store_, *idx_, cfg, logger_);
    auto rt = srv.BuildRouter();
    const int port2 = rt->bind_to_any_port("127.0.0.1");
    ASSERT_GT(port2, 0);
    std::thread t([&] { rt->listen_after_bind(); });
    rt->wait_until_ready();

    auto Post = [&](const std::optional<MpFile>& file,
                    const std::vector<std::pair<std::string, std::string>>&
                        fields) {
        return Req("POST", "/v1/notes", MultipartBody(file, fields),
                   MpContentType(), Authed(), port2);
    };

    // Unsupported extension.
    auto r = Post(MpFile{"notes.txt", "hello"}, {});
    EXPECT_EQ(r.status, 415) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"unsupported audio format .txt\"}\n")
        << r.body;

    // No file part at all (the Go helper omits it for an empty name).
    r = Post(std::nullopt, {{"state", "inbox"}});
    EXPECT_EQ(r.status, 400) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"file field is required\"}\n") << r.body;

    // Oversize file: 1,250,000 bytes against the 1 MB cap.
    const std::string huge(1250000, 'x');
    r = Post(MpFile{"big.m4a", huge}, {});
    EXPECT_EQ(r.status, 413) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"file too large\"}\n") << r.body;

    // The rejected uploads left no note files behind.
    for (const auto& e : fs::directory_iterator(dir_)) {
        const std::string name = e.path().filename().string();
        EXPECT_FALSE(name.ends_with(".m4a") || name.ends_with(".txt"))
            << "partial state after rejection: " << name;
    }

    rt->stop();
    t.join();

    // Port-driven pin on the main (5 MB) server: a non-integer priority
    // field answers 400 before any note is written.
    const std::string audio(16, 'z');
    auto r2 = Req("POST", "/v1/notes",
                  MultipartBody(MpFile{"voice.m4a", audio},
                                {{"priority", "abc"}}),
                  MpContentType(), Authed());
    EXPECT_EQ(r2.status, 400) << r2.body;
    EXPECT_EQ(r2.body, "{\"error\":\"priority must be an integer\"}\n")
        << r2.body;

    // Compound offender on the audio path: invalid state AND priority
    // outside the int32 carrier. OUR order checks the priority carrier
    // range in the handler before the store sees the state, so the
    // priority text surfaces (not Go's state-first).
    auto r3 = Req("POST", "/v1/notes",
                  MultipartBody(MpFile{"voice.m4a", audio},
                                {{"state", "bogus"},
                                 {"priority", "5000000000"}}),
                  MpContentType(), Authed());
    EXPECT_EQ(r3.status, 400) << r3.body;
    EXPECT_EQ(r3.body, "{\"error\":\"priority out of range\"}\n")
        << r3.body;
}

// ---- S2: the mutation routes (append, patch, delete, reindex) ---------------
//
// OUR contracts (fast-path plan): strict RFC 8259 decode with the same
// envelope texts as create; success answers the FULL note JSON (compact);
// a stale patch answers 409 with the full CURRENT note (no envelope) so
// the client can merge; delete echoes the requested id; reindex answers
// {"reindexed": N}. The priority carrier is int64 end to end (Go's *int
// width), so an out-of-int32 literal reaches the store's range text.

// The note's current modified stamp, read through the GET route. Every
// mutating patch case re-reads it: a successful patch bumps the stamp.
// Each test defines its own CurrentBase lambda (statement expressions
// are a GCC extension; the suite stays portable C++23).

TEST_F(ApiTest, AppendTextRouteE2E) {
    const std::string id = CreateNote("buy milk");

    // Happy path: 200 + the full note JSON with the appended entry.
    auto r = Req("POST", "/v1/notes/" + id + "/append",
                 R"({"text":"buy oat milk"})", "application/json", Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    auto note = nlohmann::json::parse(r.body);
    EXPECT_EQ(note["id"], id) << r.body;
    ASSERT_EQ(note["entries"].size(), 2u) << r.body;
    EXPECT_EQ(note["entries"][1]["text"], "buy oat milk") << r.body;
    EXPECT_EQ(note["entries"][1]["kind"], "text") << r.body;
    // The chain re-entered at embed/pending.
    EXPECT_EQ(note["processing"]["step"], "embed") << r.body;
    EXPECT_EQ(note["processing"]["status"], "pending") << r.body;
    // The GET route reflects the append.
    auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
    ASSERT_EQ(g.status, 200) << g.body;
    EXPECT_EQ(nlohmann::json::parse(g.body)["entries"].size(), 2u) << g.body;

    // Missing note (well-formed ULID, absent): 404.
    auto m = Req("POST", "/v1/notes/01JJJJJJJJJJJJJJJJJJJJJJ/append",
                 R"({"text":"x"})", "application/json", Authed());
    EXPECT_EQ(m.status, 404) << m.body;
    EXPECT_EQ(m.body, "{\"error\":\"note not found\"}\n") << m.body;

    // The dispatcher corner: /v1/notes/append reads id "append", which
    // fails the store's ULID gate as NotFound (Go's TrimSuffix leaves
    // the same id; same observable 404).
    auto c = Req("POST", "/v1/notes/append", R"({"text":"x"})",
                 "application/json", Authed());
    EXPECT_EQ(c.status, 404) << c.body;
    EXPECT_EQ(c.body, "{\"error\":\"note not found\"}\n") << c.body;

    // Missing text: the handler's required-field text.
    auto nt = Req("POST", "/v1/notes/" + id + "/append", R"({"state":"x"})",
                  "application/json", Authed());
    EXPECT_EQ(nt.status, 400) << nt.body;
    EXPECT_EQ(nt.body, "{\"error\":\"text is required\"}\n") << nt.body;

    // Wrong type: the per-field text.
    auto wt = Req("POST", "/v1/notes/" + id + "/append", R"({"text":5})",
                  "application/json", Authed());
    EXPECT_EQ(wt.status, 400) << wt.body;
    EXPECT_EQ(wt.body, "{\"error\":\"text must be a string\"}\n") << wt.body;

    // Blank text: the store's gate (runs before the lookup).
    auto bt = Req("POST", "/v1/notes/" + id + "/append",
                  R"({"text":"   "})", "application/json", Authed());
    EXPECT_EQ(bt.status, 400) << bt.body;
    EXPECT_EQ(bt.body, "{\"error\":\"append requires non-empty text\"}\n")
        << bt.body;

    // Malformed JSON: the blunt decode text.
    auto mj = Req("POST", "/v1/notes/" + id + "/append", R"({"text":)",
                  "application/json", Authed());
    EXPECT_EQ(mj.status, 400) << mj.body;
    EXPECT_EQ(mj.body, "{\"error\":\"invalid JSON body\"}\n") << mj.body;

    // Unknown members: ignored (OUR contract), so this appends.
    auto uk = Req("POST", "/v1/notes/" + id + "/append",
                  R"({"text":"ignored extras","bogus":1})",
                  "application/json", Authed());
    EXPECT_EQ(uk.status, 200) << uk.body;

    // Foreign content type: the same 415 text as create.
    auto ft = Req("POST", "/v1/notes/" + id + "/append", "text=x",
                  "text/plain", Authed());
    EXPECT_EQ(ft.status, 415) << ft.body;
    EXPECT_EQ(
        ft.body,
        "{\"error\":\"application/json or multipart/form-data required\"}\n")
        << ft.body;
}

TEST_F(ApiTest, AppendAudioRouteE2E) {
    const std::string id = CreateNote("voice memo");
    const std::string audio(64, 'q');

    // Happy path: 200, the chain re-enters at transcribe/pending, and
    // the buffer file lands beside the note JSON.
    auto r = Req("POST", "/v1/notes/" + id + "/append",
                 MultipartBody(MpFile{"clip.m4a", audio}, {}),
                 MpContentType(), Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    auto note = nlohmann::json::parse(r.body);
    EXPECT_EQ(note["id"], id) << r.body;
    EXPECT_EQ(note["processing"]["step"], "transcribe") << r.body;
    EXPECT_EQ(note["processing"]["status"], "pending") << r.body;
    int buffers = 0;
    for (const auto& e : fs::directory_iterator(dir_)) {
        const std::string name = e.path().filename().string();
        if (name.rfind(id + ".", 0) == 0 && name.ends_with(".m4a")) {
            ++buffers;
        }
    }
    EXPECT_EQ(buffers, 1) << "audio buffer missing on disk";

    // The transcription gate: entry_edit on a pending note answers 409.
    auto CurrentBase = [&]() {
        auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
        EXPECT_EQ(g.status, 200) << g.body;
        return nlohmann::json::parse(g.body)["modified"].get<std::string>();
    };
    const std::string base = CurrentBase();
    auto ee = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + base +
                      R"(","entry_edit":{"id":1,"text":"x"}})",
                  "application/json", Authed());
    EXPECT_EQ(ee.status, 409) << ee.body;
    EXPECT_EQ(ee.body,
              "{\"error\":\"transcription in flight; retry after it "
              "lands\"}\n")
        << ee.body;

    // The extension asymmetry: the whitelist gates BEFORE the note
    // lookup, so a bad extension on a MISSING note still answers 415
    // (Go's store.go:248 order; AppendText to a missing note answers
    // 404 instead).
    auto bm = Req("POST", "/v1/notes/01JJJJJJJJJJJJJJJJJJJJJJ/append",
                  MultipartBody(MpFile{"clip.txt", audio}, {}),
                  MpContentType(), Authed());
    EXPECT_EQ(bm.status, 415) << bm.body;

    // Bad extension on an existing note: 415 with the whitelisted text.
    auto be = Req("POST", "/v1/notes/" + id + "/append",
                  MultipartBody(MpFile{"clip.txt", audio}, {}),
                  MpContentType(), Authed());
    EXPECT_EQ(be.status, 415) << be.body;
    EXPECT_EQ(be.body, "{\"error\":\"unsupported audio format .txt\"}\n")
        << be.body;

    // Missing file part: the required-field text. The body carries a
    // non-file field part so the multipart framing is valid: a body
    // with NO parts at all is rejected by the library's parser before
    // the handler runs (bare 400, empty body).
    auto mf = Req("POST", "/v1/notes/" + id + "/append",
                  MultipartBody(std::nullopt, {{"noop", "1"}}),
                  MpContentType(), Authed());
    EXPECT_EQ(mf.status, 400) << mf.body;
    EXPECT_EQ(mf.body, "{\"error\":\"file field is required\"}\n") << mf.body;

    // Oversize upload: 413 with our text (fixture cap: 5 MB; the check
    // is strict greater-than, so the probe is one byte over).
    const std::string big((5u << 20) + 1, 'x');
    auto ob = Req("POST", "/v1/notes/" + id + "/append",
                  MultipartBody(MpFile{"big.m4a", big}, {}), MpContentType(),
                  Authed());
    EXPECT_EQ(ob.status, 413) << ob.body;
    EXPECT_EQ(ob.body, "{\"error\":\"file too large\"}\n") << ob.body;
}

TEST_F(ApiTest, PatchFieldsBattery) {
    const std::string id = CreateNote("buy milk");
    auto CurrentBase = [&]() {
        auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
        EXPECT_EQ(g.status, 200) << g.body;
        return nlohmann::json::parse(g.body)["modified"].get<std::string>();
    };

    // Missing base_modified: the required-field text.
    auto nb = Req("PATCH", "/v1/notes/" + id, "{}", "application/json",
                  Authed());
    EXPECT_EQ(nb.status, 400) << nb.body;
    EXPECT_EQ(nb.body, "{\"error\":\"base_modified is required\"}\n")
        << nb.body;

    // Wrong type and unparseable stamps.
    auto wb = Req("PATCH", "/v1/notes/" + id, R"({"base_modified":5})",
                  "application/json", Authed());
    EXPECT_EQ(wb.status, 400) << wb.body;
    EXPECT_EQ(wb.body, "{\"error\":\"base_modified must be a string\"}\n")
        << wb.body;
    auto ib = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":"yesterday"})", "application/json",
                  Authed());
    EXPECT_EQ(ib.status, 400) << ib.body;
    EXPECT_EQ(ib.body, "{\"error\":\"base_modified must be ISO 8601\"}\n")
        << ib.body;

    // Malformed JSON and a top-level non-object.
    auto mj = Req("PATCH", "/v1/notes/" + id, R"({"base_",)",
                  "application/json", Authed());
    EXPECT_EQ(mj.status, 400) << mj.body;
    EXPECT_EQ(mj.body, "{\"error\":\"invalid JSON body\"}\n") << mj.body;
    auto ta = Req("PATCH", "/v1/notes/" + id, "[1]", "application/json",
                  Authed());
    EXPECT_EQ(ta.status, 400) << ta.body;
    EXPECT_EQ(ta.body, "{\"error\":\"invalid JSON body\"}\n") << ta.body;

    // State change: 200 + the stamped note.
    auto st = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","state":"todo"})",
                  "application/json", Authed());
    ASSERT_EQ(st.status, 200) << st.body;
    EXPECT_EQ(nlohmann::json::parse(st.body)["state"], "todo") << st.body;

    // Invalid state: the store's text through the default arm.
    auto bs = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","state":"bogus"})",
                  "application/json", Authed());
    EXPECT_EQ(bs.status, 400) << bs.body;
    EXPECT_EQ(bs.body, "{\"error\":\"invalid state \\\"bogus\\\"\"}\n")
        << bs.body;

    // Tags: whole-list replace; form-one defaults by to "human".
    auto tg = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","tags":["work"]})",
                  "application/json", Authed());
    ASSERT_EQ(tg.status, 200) << tg.body;
    auto tn = nlohmann::json::parse(tg.body);
    ASSERT_EQ(tn["tags"].size(), 1u) << tg.body;
    EXPECT_EQ(tn["tags"][0]["name"], "work") << tg.body;
    EXPECT_EQ(tn["tags"][0]["by"], "human") << tg.body;

    // Invalid tag: the store's struct-format text.
    auto gt = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","tags":[{"name":"x","by":"robot"}]})",
                  "application/json", Authed());
    EXPECT_EQ(gt.status, 400) << gt.body;
    EXPECT_EQ(gt.body,
              "{\"error\":\"invalid tag {Name:x By:robot}\"}\n")
        << gt.body;

    // Bad tags shape: the both-forms text.
    auto bt = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","tags":"work"})",
                  "application/json", Authed());
    EXPECT_EQ(bt.status, 400) << bt.body;
    EXPECT_EQ(bt.body,
              "{\"error\":\"tags must be [\\\"name\\\",...] or "
              "[{\\\"name\\\":...,\\\"by\\\":...}]\"}\n")
        << bt.body;

    // Priority: the int64 carrier reaches the store's range text for
    // out-of-int32 literals (Go's *int width; the C++ Patch carrier was
    // widened to match).
    auto p5 = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","priority":5})",
                  "application/json", Authed());
    ASSERT_EQ(p5.status, 200) << p5.body;
    EXPECT_EQ(nlohmann::json::parse(p5.body)["priority"], 5) << p5.body;
    auto p99 = Req("PATCH", "/v1/notes/" + id,
                   R"({"base_modified":")" + CurrentBase() +
                       R"(","priority":99})",
                   "application/json", Authed());
    EXPECT_EQ(p99.status, 400) << p99.body;
    EXPECT_EQ(p99.body, "{\"error\":\"priority 99 outside -20..19\"}\n")
        << p99.body;
    auto pbig = Req("PATCH", "/v1/notes/" + id,
                    R"({"base_modified":")" + CurrentBase() +
                        R"(","priority":5000000000})",
                    "application/json", Authed());
    EXPECT_EQ(pbig.status, 400) << pbig.body;
    EXPECT_EQ(pbig.body,
              "{\"error\":\"priority 5000000000 outside -20..19\"}\n")
        << pbig.body;
    auto pfl = Req("PATCH", "/v1/notes/" + id,
                   R"({"base_modified":")" + CurrentBase() +
                       R"(","priority":1.5})",
                   "application/json", Authed());
    EXPECT_EQ(pfl.status, 400) << pfl.body;
    EXPECT_EQ(pfl.body, "{\"error\":\"priority must be an integer\"}\n")
        << pfl.body;

    // remind_at: set, then CLEAR with null; bad stamp and wrong type.
    auto rs = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","remind_at":"2026-12-10T09:00:00Z"})",
                  "application/json", Authed());
    ASSERT_EQ(rs.status, 200) << rs.body;
    EXPECT_EQ(nlohmann::json::parse(rs.body)["remind_at"],
              "2026-12-10T09:00:00Z")
        << rs.body;
    auto rc = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","remind_at":null})",
                  "application/json", Authed());
    ASSERT_EQ(rc.status, 200) << rc.body;
    EXPECT_EQ(nlohmann::json::parse(rc.body)["remind_at"], nullptr)
        << rc.body;
    auto rb = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","remind_at":"yesterday"})",
                  "application/json", Authed());
    EXPECT_EQ(rb.status, 400) << rb.body;
    EXPECT_EQ(rb.body, "{\"error\":\"remind_at must be ISO 8601\"}\n")
        << rb.body;
    auto rt = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","remind_at":5})",
                  "application/json", Authed());
    EXPECT_EQ(rt.status, 400) << rt.body;
    EXPECT_EQ(rt.body,
              "{\"error\":\"remind_at must be a string or null\"}\n")
        << rt.body;

    // defer_until shares the nullable contract (one spot check).
    auto df = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","defer_until":true})",
                  "application/json", Authed());
    EXPECT_EQ(df.status, 400) << df.body;
    EXPECT_EQ(df.body,
              "{\"error\":\"defer_until must be a string or null\"}\n")
        << df.body;

    // entry_edit: rewrite entry 1; unknown id answers the store's text.
    auto e1 = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{"id":1,"text":"rewritten"}})",
                  "application/json", Authed());
    ASSERT_EQ(e1.status, 200) << e1.body;
    auto en = nlohmann::json::parse(e1.body);
    EXPECT_EQ(en["entries"][0]["text"], "rewritten") << e1.body;
    auto e9 = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{"id":99,"text":"x"}})",
                  "application/json", Authed());
    EXPECT_EQ(e9.status, 400) << e9.body;
    EXPECT_EQ(e9.body, "{\"error\":\"entry id not found: 99\"}\n") << e9.body;
    auto eo = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":5})",
                  "application/json", Authed());
    EXPECT_EQ(eo.status, 400) << eo.body;
    EXPECT_EQ(eo.body, "{\"error\":\"entry_edit must be an object\"}\n")
        << eo.body;
    // Member type faults wear the QUALIFIED label (the decode wraps
    // the getters' flat text at the call site).
    auto ew = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{"id":"x"}})",
                  "application/json", Authed());
    EXPECT_EQ(ew.status, 400) << ew.body;
    EXPECT_EQ(ew.body,
              "{\"error\":\"entry_edit.id must be an integer\"}\n")
        << ew.body;
    auto es = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{"text":7}})",
                  "application/json", Authed());
    EXPECT_EQ(es.status, 400) << es.body;
    EXPECT_EQ(es.body,
              "{\"error\":\"entry_edit.text must be a string\"}\n")
        << es.body;
}

TEST_F(ApiTest, PatchConflictCarriesCurrentNote) {
    const std::string id = CreateNote("buy milk");
    auto CurrentBase = [&]() {
        auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
        EXPECT_EQ(g.status, 200) << g.body;
        return nlohmann::json::parse(g.body)["modified"].get<std::string>();
    };

    // A stale base_modified answers 409 WITH THE FULL CURRENT NOTE (no
    // error envelope): the client merges from it (DESIGN.md 5.7).
    auto r = Req("PATCH", "/v1/notes/" + id,
                 R"({"base_modified":"2020-01-01T00:00:00Z","state":"todo"})",
                 "application/json", Authed());
    ASSERT_EQ(r.status, 409) << r.body;
    auto note = nlohmann::json::parse(r.body);  // throws if enveloped
    EXPECT_EQ(note["id"], id) << r.body;
    EXPECT_EQ(note["state"], "inbox") << r.body;
    EXPECT_EQ(note.contains("error"), false) << r.body;

    // The correct base then succeeds: the conflict was the stamp, not
    // the note.
    auto ok = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","state":"todo"})",
                  "application/json", Authed());
    EXPECT_EQ(ok.status, 200) << ok.body;
    EXPECT_EQ(nlohmann::json::parse(ok.body)["state"], "todo") << ok.body;
}

TEST_F(ApiTest, DeleteRouteE2E) {
    const std::string id = CreateNote("gone soon");

    // Happy path: 200 echoing the REQUESTED id.
    auto r = Req("DELETE", "/v1/notes/" + id, "", "", Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.body, "{\"id\":\"" + id + "\"}\n") << r.body;
    EXPECT_FALSE(fs::exists(dir_ / (id + ".json")));

    // The note is gone: GET and a second DELETE both answer 404.
    auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
    EXPECT_EQ(g.status, 404) << g.body;
    auto d2 = Req("DELETE", "/v1/notes/" + id, "", "", Authed());
    EXPECT_EQ(d2.status, 404) << d2.body;
    EXPECT_EQ(d2.body, "{\"error\":\"note not found\"}\n") << d2.body;
}

TEST_F(ApiTest, ReindexRouteE2E) {
    const std::string a = CreateNote("alpha");
    CreateNote("beta");

    // The receipt counts the note files on disk.
    auto r = Req("POST", "/v1/admin/reindex", "", "", Authed());
    ASSERT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.body, "{\"reindexed\":2}\n") << r.body;

    // Remove one note file underneath the store: the scan sees one.
    ASSERT_TRUE(fs::remove(dir_ / (a + ".json")));
    auto r2 = Req("POST", "/v1/admin/reindex", "", "", Authed());
    EXPECT_EQ(r2.status, 200) << r2.body;
    EXPECT_EQ(r2.body, "{\"reindexed\":1}\n") << r2.body;
}

TEST_F(ApiTest, MutationRoutesBehindAuth) {
    // Every mutation rides the tier-2 auth gate: no header, 401 before
    // the handler runs.
    const std::string id = CreateNote("locked");
    struct Case {
        const char* name;
        std::string method;
        std::string path;
    };
    const Case cases[] = {
        {"append", "POST", "/v1/notes/" + id + "/append"},
        {"patch", "PATCH", "/v1/notes/" + id},
        {"delete", "DELETE", "/v1/notes/" + id},
        {"reindex", "POST", "/v1/admin/reindex"},
    };
    for (const auto& tc : cases) {
        auto r = Req(tc.method, tc.path, "{}", "application/json", "");
        EXPECT_EQ(r.status, 401) << tc.name << ": " << r.body;
        EXPECT_EQ(r.body, "{\"error\":\"unauthorized\"}\n") << tc.name;
    }
    // The note survived the bounced delete.
    auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
    EXPECT_EQ(g.status, 200) << g.body;
}

// The taxonomy declares Io a SERVER error (store/errors.h): a failing
// git executor must not dress as a client fault. The knob fails every
// CommitPaths with an Io error; Create persists the file, then the
// commit fails, and the route answers 500 with OUR text — the
// assembled internal message stays in the log, out of the envelope.
TEST_F(ApiTest, StoreIoErrorsAnswer500) {
    vcs_.SetCommitFailure(true);
    auto r = Req("POST", "/v1/notes", R"({"text":"x"})", "application/json",
                 Authed());
    EXPECT_EQ(r.status, 500) << r.body;
    EXPECT_EQ(r.body, "{\"error\":\"storage failure\"}\n") << r.body;
    // The internal text leaked nowhere in the response.
    EXPECT_EQ(r.body.find("simulated failure"), std::string::npos) << r.body;
}

// The oversize envelope on the MUTATION routes (create's twin is pinned
// in CreateOversizeJSONAnswers400Envelope) and the exact-cap boundary:
// the check is strict greater-than, so a body of exactly 1 MB is
// ACCEPTED.
TEST_F(ApiTest, OversizeMutationBodies) {
    const std::string id = CreateNote("cap probe");

    // Append over the cap: 400 with the envelope text.
    const std::string fat_append =
        R"({"text":")" + std::string(1100000, 'x') + R"("})";
    auto ra = Req("POST", "/v1/notes/" + id + "/append", fat_append,
                  "application/json", Authed());
    EXPECT_EQ(ra.status, 400) << ra.body;
    EXPECT_EQ(ra.body, "{\"error\":\"request body too large\"}\n") << ra.body;

    // Patch over the cap: same.
    const std::string fat_patch =
        R"({"base_modified":"2026-12-09T00:00:00Z","state":")" +
        std::string(1100000, 'x') + R"("})";
    auto rp = Req("PATCH", "/v1/notes/" + id, fat_patch, "application/json",
                  Authed());
    EXPECT_EQ(rp.status, 400) << rp.body;
    EXPECT_EQ(rp.body, "{\"error\":\"request body too large\"}\n") << rp.body;

    // Exactly 1 MB: accepted (the check is >, not >=). The padding is
    // DERIVED from the framing sizes, not a hardcoded constant.
    const std::size_t cap = std::size_t{1} << 20;
    const std::string prefix = R"({"text":")";
    const std::string suffix = R"("})";
    const std::string exact = prefix +
                              std::string(cap - prefix.size() - suffix.size(),
                                          'x') +
                              suffix;
    ASSERT_EQ(exact.size(), cap);
    auto re = Req("POST", "/v1/notes", exact, "application/json", Authed());
    EXPECT_EQ(re.status, 201) << re.body;
}

// The nullable-tags distinction: tags ABSENT or null LEAVES the list
// alone; an EMPTY ARRAY CLEARS it. (Absent is pinned implicitly by the
// other patch cases; null and [] are pinned here.)
TEST_F(ApiTest, PatchNullableTags) {
    const std::string id =
        CreateNote("tagged", {domain::Tag{"work", "human"}});
    auto CurrentBase = [&]() {
        auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
        EXPECT_EQ(g.status, 200) << g.body;
        return nlohmann::json::parse(g.body)["modified"].get<std::string>();
    };

    // null: leave alone.
    auto rn = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","tags":null})",
                  "application/json", Authed());
    ASSERT_EQ(rn.status, 200) << rn.body;
    auto nn = nlohmann::json::parse(rn.body);
    ASSERT_EQ(nn["tags"].size(), 1u) << rn.body;
    EXPECT_EQ(nn["tags"][0]["name"], "work") << rn.body;

    // []: clear the whole list.
    auto rc = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","tags":[]})",
                  "application/json", Authed());
    ASSERT_EQ(rc.status, 200) << rc.body;
    EXPECT_EQ(nlohmann::json::parse(rc.body)["tags"].size(), 0u) << rc.body;
}

// The reason field is sanitized like the path: reason texts can echo
// attacker-controlled query values ("invalid state <v>") or multipart
// filenames, and a decoded CR/LF must not split the record into two
// physical lines.
TEST_F(ApiTest, ReasonFieldSanitizedInAccessLog) {
    logger_->SetMinLevel(log::Level::Debug);
    logger_->Clear();
    auto r = Req("GET", "/v1/notes?state=%0Aforged", "", "", Authed());
    EXPECT_EQ(r.status, 400) << r.body;
    auto access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 1u) << logger_->Dump();
    EXPECT_EQ(access[0].find('\n'), std::string::npos) << access[0];
    EXPECT_NE(access[0].find("reason=invalid state %0Aforged"),
              std::string::npos)
        << access[0];
}

// A junk .json file in the notes dir: All() collects the per-file
// error, the scan continues with the healthy notes, and the WARN names
// the file. The receipt counts only what parsed.
TEST_F(ApiTest, ReindexSurvivesUnreadableFiles) {
    CreateNote("healthy");
    {
        std::ofstream junk(dir_ / "junk.json");
        junk << "{not json";
    }
    auto r = Req("POST", "/v1/admin/reindex", "", "", Authed());
    EXPECT_EQ(r.status, 200) << r.body;
    EXPECT_EQ(r.body, "{\"reindexed\":1}\n") << r.body;
    auto warns = logger_->LinesContaining("reindex skipped unreadable files");
    ASSERT_EQ(warns.size(), 1u) << logger_->Dump();
    EXPECT_NE(warns[0].find("junk.json"), std::string::npos) << warns[0];
}

// The API boundary honours the codec's LENIENT timestamp read: a
// fractional modified_since truncates, a numeric offset is honoured —
// both answer 200 where a strict parser would 400. The same parser
// serves base_modified: a fractional stamp there truncates to whole
// seconds and satisfies the concurrency check.
TEST_F(ApiTest, LenientTimestampReadAtApiBoundary) {
    auto f = Req("GET", "/v1/notes?modified_since=2026-12-09T00:00:00.500Z",
                 "", "", Authed());
    EXPECT_EQ(f.status, 200) << f.body;
    auto o = Req(
        "GET",
        "/v1/notes?modified_since=2026-12-09T02:00:00%2B02:00", "", "",
        Authed());
    EXPECT_EQ(o.status, 200) << o.body;

    const std::string id = CreateNote("stamp probe");
    auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
    ASSERT_EQ(g.status, 200) << g.body;
    const std::string mod =
        nlohmann::json::parse(g.body)["modified"].get<std::string>();
    // The whole-second stamp with a fraction spliced in before the Z.
    const std::string frac_base = mod.substr(0, mod.size() - 1) + ".500Z";
    auto p = Req("PATCH", "/v1/notes/" + id,
                 R"({"base_modified":")" + frac_base +
                     R"(","state":"todo"})",
                 "application/json", Authed());
    EXPECT_EQ(p.status, 200) << p.body;
    EXPECT_EQ(nlohmann::json::parse(p.body)["state"], "todo") << p.body;
}

// The multipart tags FORM FIELD rides its own decode branch
// (ParseTagsField: form string -> nlohmann -> ParseTagsValue): a valid
// JSON-array field applies to the created note; a malformed one
// answers the both-forms text.
TEST_F(ApiTest, CreateAudioTagsFormField) {
    const std::string audio(16, 'z');
    auto ok = Req("POST", "/v1/notes",
                  MultipartBody(MpFile{"voice.m4a", audio},
                                {{"tags", "[\"work\"]"}}),
                  MpContentType(), Authed());
    ASSERT_EQ(ok.status, 201) << ok.body;
    const std::string id =
        nlohmann::json::parse(ok.body)["id"].get<std::string>();
    auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
    ASSERT_EQ(g.status, 200) << g.body;
    auto tags = nlohmann::json::parse(g.body)["tags"];
    ASSERT_EQ(tags.size(), 1u) << g.body;
    EXPECT_EQ(tags[0]["name"], "work") << g.body;
    EXPECT_EQ(tags[0]["by"], "human") << g.body;

    auto bad = Req("POST", "/v1/notes",
                   MultipartBody(MpFile{"voice.m4a", audio},
                                 {{"tags", "not json"}}),
                   MpContentType(), Authed());
    EXPECT_EQ(bad.status, 400) << bad.body;
    EXPECT_EQ(bad.body,
              "{\"error\":\"tags must be [\\\"name\\\",...] or "
              "[{\\\"name\\\":...,\\\"by\\\":...}]\"}\n")
        << bad.body;
}

// The entry_edit STRUCT-ZERO rule: absent members decode as zero (the
// struct-zero behavior), so an empty object or null members target
// entry id 0 — which no note carries — and answer the store's
// not-found text.
TEST_F(ApiTest, PatchEntryEditStructZeroRule) {
    const std::string id = CreateNote("zero probe");
    auto CurrentBase = [&]() {
        auto g = Req("GET", "/v1/notes/" + id, "", "", Authed());
        EXPECT_EQ(g.status, 200) << g.body;
        return nlohmann::json::parse(g.body)["modified"].get<std::string>();
    };
    auto e0 = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{}})",
                  "application/json", Authed());
    EXPECT_EQ(e0.status, 400) << e0.body;
    EXPECT_EQ(e0.body, "{\"error\":\"entry id not found: 0\"}\n") << e0.body;
    auto en = Req("PATCH", "/v1/notes/" + id,
                  R"({"base_modified":")" + CurrentBase() +
                      R"(","entry_edit":{"id":null,"text":null}})",
                  "application/json", Authed());
    EXPECT_EQ(en.status, 400) << en.body;
    EXPECT_EQ(en.body, "{\"error\":\"entry id not found: 0\"}\n") << en.body;
}

// The dispatch corners the comments settle: empty middles and empty
// suffixes reach the store's ULID gate as empty ids and answer 404.
// PATCH decodes its body FIRST, so the corner probe carries a valid
// stamp — a decode fault would answer 400 before the id mattered.
TEST_F(ApiTest, DispatchEmptyIdCorners) {
    auto ap = Req("POST", "/v1/notes//append", R"({"text":"x"})",
                  "application/json", Authed());
    EXPECT_EQ(ap.status, 404) << ap.body;
    EXPECT_EQ(ap.body, "{\"error\":\"note not found\"}\n") << ap.body;
    auto g = Req("GET", "/v1/notes/", "", "", Authed());
    EXPECT_EQ(g.status, 404) << g.body;
    EXPECT_EQ(g.body, "{\"error\":\"note not found\"}\n") << g.body;
    auto d = Req("DELETE", "/v1/notes/", "", "", Authed());
    EXPECT_EQ(d.status, 404) << d.body;
    EXPECT_EQ(d.body, "{\"error\":\"note not found\"}\n") << d.body;
    auto p = Req("PATCH", "/v1/notes/",
                 R"({"base_modified":"2026-12-09T00:00:00Z"})",
                 "application/json", Authed());
    EXPECT_EQ(p.status, 404) << p.body;
    EXPECT_EQ(p.body, "{\"error\":\"note not found\"}\n") << p.body;
}

}  // namespace
}  // namespace lucien::api
