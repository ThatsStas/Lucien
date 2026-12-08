// API foundation tests: the slice-4.1 portion of tests/api/api_test.go's
// logging story — auth rejections (WARN with the failure-mode reason,
// never the credential), auth acceptance (the client named at debug),
// the one-access-line-per-request rule, and the JSON envelope shapes
// (compact, Go's trailing newline, application/json). The route-
// dependent probes (list/create/patch outcomes) ride slices 4.2-4.5 and
// extend this suite.
//
// Harness: a REAL httplib server on an ephemeral loopback port (the Go
// suite's httptest.NewServer counterpart), real Store+Index in a temp
// dir, RecordingVcs, and a level-threshold capture logger mirroring
// slog's HandlerOptions{Level}.

#include "api/server.h"

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>

#include "config/config.h"
#include "index/index.h"
#include "log/log.h"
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
    // ("" sends no header at all).
    Resp Req(const std::string& method, const std::string& path,
             const std::string& body = "", const std::string& ctype = "",
             const std::string& authorization = "") {
        httplib::Client cli("127.0.0.1", port_);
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
// level an accepted request records WHICH client authenticated. The Go
// probe expects 200 from the list route; slice 4.1 lands no routes
// yet, so the probe asserts auth PASSED (not 401) — 4.2 tightens it to
// 200 when the list route exists.
TEST_F(ApiTest, AuthAcceptedNamesClientAtDebug) {
    logger_->SetMinLevel(log::Level::Debug);
    auto r = Req("GET", "/v1/notes", "", "", Authed());
    EXPECT_NE(r.status, 401);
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
    access = logger_->LinesContaining("http request");
    ASSERT_EQ(access.size(), 1u) << logger_->Dump();
    EXPECT_NE(access[0].find("status=401"), std::string::npos) << access[0];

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

}  // namespace
}  // namespace lucien::api
