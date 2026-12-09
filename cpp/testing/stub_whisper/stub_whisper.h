// stub_whisper: the phase-1 stand-in for the Whisper Turbo service
// (DESIGN.md 7.1), counterpart of tests/stubs/stub_whisper/main.go.
//
// Fidelity notes — where the stub differs from the real service and
// from the Go stub, per the framework rule that every simplification is
// documented:
//   - No transcription happens. Success mode returns a fixed
//     {"text": <transcript>}.
//   - GET /v1/audio/health returns {"status":"ok","model":"stub"}; the
//     real service also returns device info. Same status code.
//   - 422 bodies are simplified: the real FastAPI service answers
//     {"detail": [...]}, the stub answers {"detail": "reason"}. Status
//     codes match.
//   - "refuse" mode ANSWERS 503 instead of closing the connection
//     without a response (the Go stub hijacks and closes; httplib offers
//     no connection-close shortcut). Both classify as retryable at the
//     adapter; the true transport-error path is tested against a dead
//     port instead.
//   - A MALFORMED multipart body never reaches the handler: httplib's
//     parser rejects it with a bare 400 before routing (the Go stub
//     answers 422 "malformed multipart form"). Disclosed.
//   - "garbage" mode (NEW, not in the Go stub) answers 200 with a
//     non-JSON body: the adapter's malformed-2xx retryable path needs
//     an injector.
//   - response_format and temperature are accepted and recorded but
//     always behave as response_format=json.
//   - Timestamps are whole-second RFC3339 (the Go stub writes
//     RFC3339Nano; our contract writes whole seconds).

#ifndef LUCIEN_TESTING_STUB_WHISPER_STUB_WHISPER_H
#define LUCIEN_TESTING_STUB_WHISPER_STUB_WHISPER_H

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace httplib {
class Request;
class Response;
}  // namespace httplib

namespace lucien::testing::stub_whisper {

enum class Mode {
    Ok,        // 200 {"text": <transcript>}
    Error500,  // 500 {"detail": "stub internal error"}
    Error422,  // 422 {"detail": "stub unprocessable"}
    Garbage,   // 200 with a non-JSON body (adapter malformed-2xx path)
    Refuse,    // 503 (connection-close analogue; see the header note)
    Delay,     // sleep(delay), then the Ok response
    Binary,    // 500 with invalid-UTF-8 bytes mixed with valid ones
    Huge,      // 200 with a 2MB body (oversize-response path)
    Deepnest,  // 200 with ~50k nested "[" (depth-budget guard path)
};

// Parses a mode name (ok|error500|error422|garbage|refuse|delay|binary|
// huge|deepnest).
bool ModeFromString(std::string_view s, Mode& out);
std::string_view ModeName(Mode m);

// One recorded transcription attempt.
struct RecordedRequest {
    std::string ts;
    std::string filename;
    std::size_t size = 0;
    std::string sha256;  // lowercase hex of the file content
    std::map<std::string, std::string> fields;  // non-file form fields
};

// The in-process stub server: starts on 127.0.0.1:0 (ephemeral), serves
// the whisper surface, records every transcription request, and can
// switch behavior at runtime (SetMode) and append NDJSON records.
class StubWhisper {
  public:
    explicit StubWhisper(std::string transcript = "stub transcript");
    ~StubWhisper();

    StubWhisper(const StubWhisper&) = delete;
    StubWhisper& operator=(const StubWhisper&) = delete;

    // Launches the listener thread on 127.0.0.1 (port 0 = ephemeral).
    // Returns the bound port, 0 on failure. Stop() shuts the listener
    // down and joins.
    int Start(int port = 0);
    void Stop();

    int port() const { return port_; }
    // The adapter-ready URL: http://127.0.0.1:<port>.
    std::string url() const;

    void SetMode(Mode m);
    Mode mode() const;
    void SetDelay(std::chrono::milliseconds d);
    // Test affordance: swap the success-mode transcript at runtime
    // (the Go stub takes it as a flag only).
    void SetTranscript(std::string t);

    // Every request ever received, in arrival order.
    std::vector<RecordedRequest> Requests() const;

    // When set, every recorded request is appended to this file as one
    // NDJSON line (the Go stub's --record counterpart).
    void SetRecordFile(std::string path);

  private:
    void HandleTranscribe(const httplib::Request& req,
                          httplib::Response& res);
    void Record(const RecordedRequest& rec);

    std::string transcript_;
    std::atomic<Mode> mode_{Mode::Ok};
    std::atomic<long long> delay_ms_{0};
    std::string record_file_;

    mutable std::mutex mu_;
    std::vector<RecordedRequest> requests_;

    int port_ = 0;
    std::thread serve_thread_;
    class Impl;  // httplib server pimpl: the header stays httplib-free
    std::unique_ptr<Impl> impl_;
};

}  // namespace lucien::testing::stub_whisper

#endif  // LUCIEN_TESTING_STUB_WHISPER_STUB_WHISPER_H