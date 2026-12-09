// stub_whisper implementation: httplib server behind a pimpl, the
// whisper surface routes, request recording with sha256, NDJSON mirror.

#include "testing/stub_whisper/stub_whisper.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

#include "third_party/sha256/sha256.h"

namespace lucien::testing::stub_whisper {
namespace {

// Whole-second RFC3339 UTC (OUR contract; the Go stub writes nanos).
std::string FormatTs(std::chrono::system_clock::time_point tp) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string JsonLine(const nlohmann::json& doc) {
    return doc.dump() + "\n";
}

}  // namespace

bool ModeFromString(std::string_view s, Mode& out) {
    if (s == "ok") {
        out = Mode::Ok;
        return true;
    }
    if (s == "error500") {
        out = Mode::Error500;
        return true;
    }
    if (s == "error422") {
        out = Mode::Error422;
        return true;
    }
    if (s == "garbage") {
        out = Mode::Garbage;
        return true;
    }
    if (s == "refuse") {
        out = Mode::Refuse;
        return true;
    }
    if (s == "delay") {
        out = Mode::Delay;
        return true;
    }
    if (s == "binary") {
        out = Mode::Binary;
        return true;
    }
    if (s == "huge") {
        out = Mode::Huge;
        return true;
    }
    if (s == "deepnest") {
        out = Mode::Deepnest;
        return true;
    }
    return false;
}

std::string_view ModeName(Mode m) {
    switch (m) {
        case Mode::Ok:
            return "ok";
        case Mode::Error500:
            return "error500";
        case Mode::Error422:
            return "error422";
        case Mode::Garbage:
            return "garbage";
        case Mode::Refuse:
            return "refuse";
        case Mode::Delay:
            return "delay";
        case Mode::Binary:
            return "binary";
        case Mode::Huge:
            return "huge";
        case Mode::Deepnest:
            return "deepnest";
    }
    return "?";
}

// The server pimpl: owns the httplib::Server and the route table.
class StubWhisper::Impl {
  public:
    explicit Impl(StubWhisper& owner) : owner_(owner) {
        svr_.Get("/v1/audio/health", [this](const httplib::Request&,
                                            httplib::Response& res) {
            Respond(res, 200,
                    nlohmann::json{{"status", "ok"}, {"model", "stub"}});
        });
        svr_.Get("/v1/audio/transcriptions/health",
                 [this](const httplib::Request&, httplib::Response& res) {
                     Respond(res, 200, nlohmann::json{
                                           {"status", "ok"},
                                           {"model", "stub"},
                                       });
                 });
        svr_.Get("/__requests", [this](const httplib::Request&,
                                       httplib::Response& res) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& rec : owner_.Requests()) {
                arr.push_back(JsonOf(rec));
            }
            Respond(res, 200, arr);
        });
        svr_.Post("/__mode", [this](const httplib::Request& req,
                                    httplib::Response& res) {
            nlohmann::json doc;
            try {
                doc = nlohmann::json::parse(req.body);
            } catch (const nlohmann::json::exception&) {
                Respond(res, 400, nlohmann::json{
                                      {"detail",
                                       "mode must be ok|error500|error422|"
                                       "garbage|refuse|delay|binary|"
                                       "huge|deepnest"},
                                  });
                return;
            }
            const auto it = doc.find("mode");
            std::string name;
            if (!doc.is_object() || it == doc.end() || !it->is_string()) {
                Respond(res, 400, nlohmann::json{
                                      {"detail",
                                       "mode must be ok|error500|error422|"
                                       "garbage|refuse|delay|binary|"
                                       "huge|deepnest"},
                                  });
                return;
            }
            name = it->get<std::string>();
            Mode m;
            if (!ModeFromString(name, m)) {
                Respond(res, 400, nlohmann::json{
                                      {"detail",
                                       "mode must be ok|error500|error422|"
                                       "garbage|refuse|delay|binary|"
                                       "huge|deepnest"},
                                  });
                return;
            }
            owner_.SetMode(m);
            Respond(res, 200, nlohmann::json{{"mode", name}});
        });
        svr_.Post("/v1/audio/transcriptions",
                  [this](const httplib::Request& req,
                         httplib::Response& res) {
                      owner_.HandleTranscribe(req, res);
                  });
        svr_.set_exception_handler(
            [](const httplib::Request&, httplib::Response& res,
               std::exception_ptr) { res.status = 500; });
    }

    bool Listen(int port) {
        if (port > 0) {
            if (!svr_.bind_to_port("127.0.0.1", port)) {
                return false;
            }
            port_bound_ = port;
        } else {
            port_bound_ = svr_.bind_to_any_port("127.0.0.1");
            if (port_bound_ <= 0) {
                return false;
            }
        }
        return true;
    }
    // Blocks serving until StopListening(). Called on the stub's
    // thread by StubWhisper::Start.
    void Serve() { svr_.listen_after_bind(); }
    int bound_port() const { return port_bound_; }
    void StopListening() { svr_.stop(); }

    static nlohmann::json JsonOf(const RecordedRequest& rec) {
        nlohmann::json fields = nlohmann::json::object();
        for (const auto& [k, v] : rec.fields) {
            fields[k] = v;
        }
        return nlohmann::json{{"ts", rec.ts},
                              {"filename", rec.filename},
                              {"size", rec.size},
                              {"sha256", rec.sha256},
                              {"fields", fields}};
    }

    static void Respond(httplib::Response& res, int status,
                        const nlohmann::json& doc) {
        res.status = status;
        res.set_content(JsonLine(doc), "application/json");
    }

  private:
    StubWhisper& owner_;
    httplib::Server svr_;
    int port_bound_ = 0;
};

StubWhisper::StubWhisper(std::string transcript)
    : transcript_(std::move(transcript)), impl_(std::make_unique<Impl>(*this)) {}

StubWhisper::~StubWhisper() { Stop(); }

int StubWhisper::Start(int port) {
    if (!impl_->Listen(port)) {
        return 0;
    }
    port_ = impl_->bound_port();
    serve_thread_ = std::thread([this] { impl_->Serve(); });
    return port_;
}

void StubWhisper::Stop() {
    if (serve_thread_.joinable()) {
        impl_->StopListening();
        serve_thread_.join();
    }
}

std::string StubWhisper::url() const {
    // The FULL endpoint URL: whisper_url is the complete transcription
    // endpoint (ACCEPTANCE-PHASE1 contract), and the adapter posts to
    // the configured URL verbatim. A bare base would 404.
    return "http://127.0.0.1:" + std::to_string(port_) +
           "/v1/audio/transcriptions";
}

void StubWhisper::SetMode(Mode m) { mode_.store(m); }

Mode StubWhisper::mode() const { return mode_.load(); }

void StubWhisper::SetDelay(std::chrono::milliseconds d) {
    delay_ms_.store(d.count());
}

void StubWhisper::SetTranscript(std::string t) {
    std::lock_guard lock(mu_);
    transcript_ = std::move(t);
}

std::vector<RecordedRequest> StubWhisper::Requests() const {
    std::lock_guard lock(mu_);
    return requests_;
}

void StubWhisper::SetRecordFile(std::string path) {
    std::lock_guard lock(mu_);
    record_file_ = std::move(path);
}

void StubWhisper::Record(const RecordedRequest& rec) {
    std::lock_guard lock(mu_);
    requests_.push_back(rec);
    if (!record_file_.empty()) {
        std::ofstream f(record_file_, std::ios::app);
        if (f) {
            f << Impl::JsonOf(rec).dump() << "\n";
        }
    }
}

void StubWhisper::HandleTranscribe(const httplib::Request& req,
                                   httplib::Response& res) {
    const Mode m = mode_.load();
    if (m == Mode::Refuse) {
        // The connection-close analogue (see the header note): both
        // classify retryable at the adapter.
        Impl::Respond(res, 503,
                      nlohmann::json{{"detail", "stub refuse mode"}});
        return;
    }

    RecordedRequest rec;
    rec.ts = FormatTs(std::chrono::system_clock::now());
    // Snapshot the transcript under the mutex (SetTranscript swaps it).
    std::string transcript_snapshot;
    {
        std::lock_guard lock(mu_);
        transcript_snapshot = transcript_;
    }

    const auto file_it = req.form.files.find("file");
    if (file_it == req.form.files.end()) {
        Record(rec);
        Impl::Respond(res, 422,
                      nlohmann::json{{"detail", "file field required"}});
        return;
    }
    const auto& file = file_it->second;
    rec.filename = file.filename;
    rec.size = file.content.size();
    const std::span<const std::byte> bytes(
        reinterpret_cast<const std::byte*>(file.content.data()),
        file.content.size());
    rec.sha256 = sha256::LowercaseHex(sha256::Compute(bytes));
    for (const auto& [k, v] : req.form.fields) {
        if (k != "file" && !v.content.empty()) {
            rec.fields[k] = v.content;
        }
    }
    Record(rec);

    switch (m) {
        case Mode::Error500:
            Impl::Respond(res, 500,
                          nlohmann::json{{"detail", "stub internal error"}});
            return;
        case Mode::Error422:
            Impl::Respond(res, 422,
                          nlohmann::json{{"detail", "stub unprocessable"}});
            return;
        case Mode::Garbage:
            res.status = 200;
            res.set_content("not json", "application/json");
            return;
        case Mode::Binary: {
            // Invalid UTF-8 (0xFF, 0xFE lead bytes, a lone 0x80
            // continuation) interleaved with valid multi-byte text
            // ("grüße"): the adapter's sanitizer must keep the valid
            // glyphs and drop the rest without breaking persistence.
            const std::string body =
                std::string("\xff\xfe") + "gr\xC3\xBC" "ze\x80!";
            res.status = 500;
            res.set_content(body, "application/octet-stream");
            return;
        }
        case Mode::Huge: {
            // Twice the adapter's 1MB cap: the client's stream-level
            // payload limit must reject this during transfer.
            res.status = 200;
            res.set_content(std::string(2u << 20, 'A'), "application/json");
            return;
        }
        case Mode::Deepnest: {
            // Far past the adapter's nesting budget: the depth guard
            // must reject this BEFORE the parser's unlimited recursion.
            res.status = 200;
            res.set_content(std::string(50000, '['), "application/json");
            return;
        }
        case Mode::Delay: {
            const auto ms = delay_ms_.load();
            if (ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            [[fallthrough]];
        }
        case Mode::Ok:
            Impl::Respond(res, 200,
                          nlohmann::json{{"text", transcript_snapshot}});
            return;
        default:
            // Refuse answered above; unreachable here.
            break;
    }
}

}  // namespace lucien::testing::stub_whisper