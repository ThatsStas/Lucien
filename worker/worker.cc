// The async pipeline runner (DESIGN.md 6), counterpart of
// internal/worker/worker.go under OUR contracts. Layout: the helpers and
// the whisper adapter first (file-local), then the Worker methods in
// declaration order. Failure classification is the adapter's; the runner
// owns claims, the chain table, backoff and retry bookkeeping.

#include "worker/worker.h"

#include <httplib.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jsonutil/jsonutil.h"
#include "store/codec.h"  // FormatTimestamp: the idle-sleep next_due line

namespace lucien::worker {
namespace {

// DESIGN.md 6 rule 1: the per-pass discovery limit.
constexpr int kDiscoverBatch = 32;

// One transcription request's timeout budget (DESIGN.md 7.1: large-v3 on
// a phone recording is seconds; minutes mean the endpoint is stuck). Go
// carries a single 10-minute CLIENT timeout; httplib times the phases
// separately, so each phase gets the full budget — a disclosed
// approximation (a pathological drip-feed could outlast Go's total).
constexpr std::time_t kWhisperTimeoutSeconds = 600;

// The response-body cap: Go LimitReaders at 1 MB. httplib buffers the
// whole response, so the cap is applied after the fact by truncation —
// the observable outcome (a truncated body fails the JSON parse and
// retries) matches.
constexpr std::size_t kMaxWhisperPayload = std::size_t{1} << 20;

// ASCII whitespace trim (the API layer's rule, reused): the silence
// check and the snippet trim.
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

// Conservative UTF-8 sanitizer (RFC 3629): every lead byte claims a
// fixed number of continuation bytes; a sequence that is truncated,
// over-long, contains a non-continuation byte, encodes a surrogate, an
// over-long form or a code point above U+10FFFF is DROPPED from its
// lead byte. Printables and valid sequences pass through.
//
// WHY this exists: error snippets ride into the note's last_error and
// are serialized by nlohmann, which THROWS on invalid UTF-8. A hostile
// or broken whisper endpoint answering 5xx with binary garbage must not
// be able to crash the store's persist or an API response.
std::string SanitizeUtf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t need = 0;
        unsigned int cp  = 0;
        if ((c & 0xE0) == 0xC0) {
            need = 1;
            cp   = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
            cp   = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
            cp   = c & 0x07u;
        }
        if (need == 0) {
            ++i;  // stray continuation byte, 0xFE or 0xFF
            continue;
        }
        if (i + need >= s.size()) {
            ++i;  // truncated at the end
            continue;
        }
        bool ok          = true;
        unsigned int acc = cp;
        for (std::size_t k = 1; k <= need; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            acc = (acc << 6) | (cc & 0x3Fu);
        }
        if (!ok) {
            ++i;
            continue;
        }
        if ((acc >= 0xD800 && acc <= 0xDFFF) || (need == 1 && acc < 0x80) ||
            (need == 2 && acc < 0x800) || (need == 3 && acc < 0x10000) ||
            acc > 0x10FFFF) {
            ++i;  // surrogate, over-long, or out of range
            continue;
        }
        out.append(s, i, need + 1);
        i += need + 1;
    }
    return out;
}

// The error-snippet extractor (OUR contract): trim, cap at 200 bytes,
// then sanitize. The cap may split a multi-byte sequence; the sanitizer
// drops the fragment, so the result is always valid UTF-8. Go trims
// Unicode whitespace and appends U+2026; ours trims ASCII and appends
// three dots — the text is ours.
std::string SnippetOf(std::string_view b) {
    std::string s = TrimSpaceAscii(b);
    if (s.size() > 200) {
        s.resize(200);
    }
    s = SanitizeUtf8(s);
    if (s.size() > 200) {
        s.resize(200);
    }
    return s + "...";
}

// The whisper URL's parts. v1 speaks plain http (DESIGN 12: TLS unused,
// the VPN provides transport security); an https or malformed URL is
// invalid and every call fails retryable. IPv6 bracketed literals are
// not parsed (homelab v1: hostnames and IPv4).
struct WhisperUrl {
    bool valid       = false;
    std::string host = "127.0.0.1";
    int port         = 1;  // an invalid URL's placeholder: connect fails fast
    std::string path = "/";
};

WhisperUrl ParseWhisperUrl(const std::string& url) {
    WhisperUrl out;
    const auto sep = url.find("://");
    if (sep == std::string::npos || sep == 0) {
        return out;
    }
    if (url.substr(0, sep) != "http") {
        return out;
    }
    const std::string rest = url.substr(sep + 3);
    if (rest.empty()) {
        return out;
    }
    const auto slash = rest.find('/');
    const std::string hostport =
        (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out.path =
        (slash == std::string::npos) ? std::string("/") : rest.substr(slash);
    const auto colon = hostport.rfind(':');
    if (colon == std::string::npos) {
        out.host = hostport;
        out.port = 80;
    } else {
        out.host                 = hostport.substr(0, colon);
        const std::string port_s = hostport.substr(colon + 1);
        if (port_s.empty()) {
            return out;
        }
        long p = 0;
        try {
            p = std::stol(port_s);
        } catch (const std::exception&) {
            return out;
        }
        if (p <= 0 || p > 65535) {
            return out;
        }
        out.port = static_cast<int>(p);
    }
    if (out.host.empty()) {
        return out;
    }
    out.valid = true;
    return out;
}

}  // namespace

// The whisper adapter: speaks the OpenAI-compatible transcription
// contract (multipart POST: the file part, the language field when set
// to something other than "" or "auto", response_format=json). Failure
// classification per DESIGN.md 7.1: transport errors and 5xx are
// retryable plain failures; 4xx is permanent; a 2xx that is not
// {"text": ...} is a contract break but retries until the cap (more
// likely a transient gateway glitch than a permanent note defect).
// Every failure is WARNed with the mode and the retryable flag; the
// response BODY is never logged — only its size (the snippet rides
// through the note's last_error, not the log).
class WhisperClient final {
   public:
    struct Failure {
        std::string text;
        bool permanent = false;
    };

    WhisperClient(const std::string& url, const std::string& language,
                  const std::shared_ptr<log::Logger>& log)
        : url_(url), language_(language), log_(log) {
        const WhisperUrl parsed = ParseWhisperUrl(url);
        valid_                  = parsed.valid;
        if (parsed.valid) {
            path_ = parsed.path;
            cli_.emplace(parsed.host, parsed.port);
            cli_->set_connection_timeout(kWhisperTimeoutSeconds);
            cli_->set_read_timeout(kWhisperTimeoutSeconds);
            cli_->set_write_timeout(kWhisperTimeoutSeconds);
            // Stream-level cap: httplib buffers responses up to its
            // own 100MB default; without this a broken or hostile
            // endpoint could make one attempt allocate that much
            // before the post-hoc truncation below. Enforced during
            // streaming, the oversize body fails the Post retryable.
            cli_->set_payload_max_length(kMaxWhisperPayload);
        } else {
            log_->Log(log::Level::Warn, "whisper: unusable endpoint URL url=" +
                                            url + " (calls fail retryable)");
        }
    }

    std::expected<std::string, Failure> Transcribe(
        const std::string& filename, const std::vector<std::byte>& data) {
        if (!cli_) {
            return std::unexpected(
                Failure{"whisper: unusable endpoint URL", false});
        }
        const auto start = std::chrono::steady_clock::now();
        // "" and "auto" BOTH omit the field: OpenAI-compatible servers
        // auto-detect only when language is absent (a literal "auto" is
        // rejected, e.g. HTTP 500 "Unsupported language").
        const std::string sent =
            (language_.empty() || language_ == "auto") ? "omit" : language_;
        log_->Log(log::Level::Debug,
                  "whisper request url=" + url_ + " file=" + filename +
                      " bytes=" + std::to_string(data.size()) +
                      " language=" + sent);
        auto dur_ms = [&]() -> long long {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                .count();
        };

        httplib::MultipartFormDataWriter mw;
        httplib::UploadFormDataItems items;
        httplib::UploadFormData file_part;
        file_part.name     = "file";
        file_part.filename = filename;
        file_part.content.assign(reinterpret_cast<const char*>(data.data()),
                                 data.size());
        items.push_back(file_part);
        if (!language_.empty() && language_ != "auto") {
            items.push_back(
                httplib::UploadFormData{"language", language_, "", ""});
        }
        items.push_back(
            httplib::UploadFormData{"response_format", "json", "", ""});
        std::string body;
        try {
            body = mw.serialize(items);
        } catch (const std::exception& e) {
            return std::unexpected(Failure{
                std::string("whisper: multipart assembly failed: ") + e.what(),
                false});
        }

        auto res = cli_->Post(path_, {}, body, mw.content_type());
        if (!res) {
            // Connection errors and timeouts land here: retryable.
            const std::string err = httplib::to_string(res.error());
            log_->Log(log::Level::Warn,
                      "whisper call failed url=" + url_ + " file=" + filename +
                          " status=0 retryable=true dur_ms=" +
                          std::to_string(dur_ms()) + " err=" + err);
            return std::unexpected(Failure{"whisper: " + err, false});
        }
        std::string payload = res->body;
        if (payload.size() > kMaxWhisperPayload) {
            payload.resize(kMaxWhisperPayload);
        }
        const int status = res->status;
        log_->Log(log::Level::Debug,
                  "whisper response url=" + url_ +
                      " status=" + std::to_string(status) +
                      " bytes=" + std::to_string(payload.size()) +
                      " dur_ms=" + std::to_string(dur_ms()));

        auto malformed = [&](const std::string& why) {
            log_->Log(log::Level::Warn,
                      "whisper call failed url=" + url_ + " file=" + filename +
                          " status=" + std::to_string(status) +
                          " bytes=" + std::to_string(payload.size()) +
                          " retryable=true dur_ms=" + std::to_string(dur_ms()) +
                          " malformed=true");
            return std::unexpected(Failure{"whisper: malformed response (" +
                                               std::to_string(payload.size()) +
                                               " bytes): " + why,
                                           false});
        };

        if (status >= 500) {
            log_->Log(log::Level::Warn,
                      "whisper call failed url=" + url_ + " file=" + filename +
                          " status=" + std::to_string(status) +
                          " bytes=" + std::to_string(payload.size()) +
                          " retryable=true dur_ms=" + std::to_string(dur_ms()));
            return std::unexpected(Failure{"whisper: status " +
                                               std::to_string(status) + ": " +
                                               SnippetOf(payload),
                                           false});
        }
        if (status >= 400) {
            log_->Log(
                log::Level::Warn,
                "whisper call failed url=" + url_ + " file=" + filename +
                    " status=" + std::to_string(status) +
                    " bytes=" + std::to_string(payload.size()) +
                    " retryable=false dur_ms=" + std::to_string(dur_ms()));
            return std::unexpected(Failure{"whisper: status " +
                                               std::to_string(status) + ": " +
                                               SnippetOf(payload),
                                           true});
        }

        // Depth-budget guard (jsonutil.h): nlohmann's parser has no
        // recursion limit, so a hostile deep 2xx body would kill the
        // process. Bail to the same retryable malformed path.
        if (jsonutil::ExceedsNestingBudget(payload)) {
            return malformed("nesting depth over budget");
        }
        nlohmann::json doc;
        try {
            doc = nlohmann::json::parse(payload);
        } catch (const nlohmann::json::exception& e) {
            return malformed(e.what());
        }
        if (!doc.is_object()) {
            return malformed("not a JSON object");
        }
        std::string text;
        const auto it = doc.find("text");
        if (it != doc.end() && !it->is_null()) {
            if (!it->is_string()) {
                return malformed("text is not a string");
            }
            text = it->get<std::string>();
        }
        // Missing or null "text": the empty string (the struct-zero
        // rule; silence produces no transcript entry downstream).
        return text;
    }

   private:
    std::string url_;
    std::string path_ = "/";
    std::string language_;
    std::shared_ptr<log::Logger> log_;
    std::optional<httplib::Client> cli_;
    bool valid_ = false;
};

// ---- Worker
// ------------------------------------------------------------------

Worker::Worker(store::Store& store, index::Index& idx,
               const config::Config& cfg, std::shared_ptr<log::Logger> logger)
    : store_(store),
      idx_(idx),
      cfg_(cfg),
      log_(logger ? std::move(logger) : log::Default()),
      whisper_(std::make_unique<WhisperClient>(cfg.whisper_url,
                                               cfg.whisper_language, log_)) {
    // The transcribe pipeline only: tag/embed stay unregistered and
    // their notes are skipped (the design gap the DoD report names).
    steps_[std::string(domain::StepTranscribe)] =
        [this](const domain::Note& n) { return StepTranscribe(n); };
    // One wake signal per store mutation that arms a pending note: the
    // buffered-(1) channel's counterpart is the flag plus the notify.
    // The callback runs UNDER the store's mutex; it takes the worker
    // mutex briefly and never the other way round (no lock cycle).
    store_.SetWorkerWake([this] {
        {
            std::lock_guard lock(mu_);
            wake_pending_ = true;
        }
        cv_.notify_one();
    });
}

Worker::~Worker() {
    Stop();
    // Detach the store's wake hook: its lambda captures this. Every
    // shipped wiring tears down in a safe order (listener, then
    // worker, then store), but detaching removes the dangling-capture
    // trap from any future reorder.
    store_.SetWorkerWake(nullptr);
}

void Worker::Register(const std::string& step, StepFunc fn) {
    std::lock_guard lock(mu_);
    steps_[step] = std::move(fn);
}

int Worker::ResetRunning() {
    std::vector<domain::Note> notes;
    auto all = store_.All();
    if (!all) {
        log_->Log(log::Level::Warn,
                  "worker: boot scan skipped unreadable notes err=" +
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
            log_->Log(
                log::Level::Warn,
                "worker: boot scan skipped unreadable notes err=" + joined);
        }
    }
    int reset = 0;
    int swept = 0;
    for (const auto& n : notes) {
        if (n.processing.status == domain::StatusRunning) {
            auto r = store_.ResetToPending(n.id);
            if (!r) {
                log_->Log(log::Level::Error,
                          "worker: boot reset failed id=" + n.id +
                              " err=" + r.error().message);
                continue;
            }
            ++reset;
        }
        // Stray buffers: a note past transcribe still holding numbered
        // audio means the previous process died between the step commit
        // and cleanup. Notes AT transcribe keep their buffers (pending
        // work); failed notes keep them too.
        if (n.processing.step != domain::StepTranscribe) {
            auto bufs = store_.AudioBuffers(n.id);
            if (!bufs) {
                log_->Log(log::Level::Warn,
                          "worker: buffer sweep scan failed id=" + n.id +
                              " err=" + bufs.error().message);
                continue;
            }
            if (!bufs->empty()) {
                auto d =
                    store_.DeleteBuffers(n.id, *bufs, "transcribe " + n.id);
                if (!d) {
                    log_->Log(log::Level::Warn,
                              "worker: buffer sweep failed id=" + n.id +
                                  " err=" + d.error().message);
                } else {
                    swept += static_cast<int>(bufs->size());
                }
            }
        }
    }
    if (reset > 0 || swept > 0) {
        log_->Log(log::Level::Info,
                  "worker: boot recovery re_armed=" + std::to_string(reset) +
                      " stray_buffers_swept=" + std::to_string(swept));
    }
    return reset;
}

int Worker::Pass() {
    auto ids = idx_.DiscoverDue(store_.Now(), kDiscoverBatch);
    if (!ids) {
        log_->Log(log::Level::Error,
                  "worker: discovery failed err=" + ids.error().message);
        return 0;
    }
    int ran = 0;
    for (const auto& id : *ids) {
        if (StopRequested()) {
            break;
        }
        auto n = store_.Read(id);
        if (!n) {
            log_->Log(log::Level::Warn, "worker: skipping unreadable note id=" +
                                            id + " err=" + n.error().message);
            continue;
        }
        StepFunc step;
        {
            std::lock_guard lock(mu_);
            const auto it = steps_.find(n->processing.step);
            if (it != steps_.end()) {
                step = it->second;
            }
        }
        if (!step) {
            // No registered pipeline for this step: retire the note
            // from discovery (bookkeeping flip to step 'none', no
            // commit/clock/wake). Left alone it would occupy a
            // discovery slot forever: the batch is LIMIT 32 ordered
            // by created, so 32 accumulated parked notes (text notes
            // born at tag, audio notes past transcribe) would starve
            // every newer note of discovery and transcription would
            // halt silently. See Store::RetireFromDiscovery.
            auto retired = store_.RetireFromDiscovery(id);
            if (!retired) {
                log_->Log(log::Level::Warn,
                          "worker retire failed id=" + id +
                              " err=" + retired.error().message);
            } else {
                log_->Log(log::Level::Debug,
                          "worker retire id=" + id +
                              " reason=no_pipeline step=" + n->processing.step);
            }
            continue;
        }
        if (n->processing.status != domain::StatusPending) {
            log_->Log(log::Level::Debug,
                      "worker skip id=" + id +
                          " reason=not_pending status=" + n->processing.status);
            continue;
        }
        auto claimed = store_.Claim(id);
        if (!claimed) {
            // Lost the race (another worker claimed it) or the chain
            // moved: silent skips; anything else is a real failure.
            const auto kind = claimed.error().kind;
            if (kind != store::StoreErrorKind::NotFound &&
                kind != store::StoreErrorKind::StepMismatch) {
                log_->Log(log::Level::Error,
                          "worker: claim failed id=" + id +
                              " err=" + claimed.error().message);
            }
            continue;
        }
        RunStep(*claimed, step);
        ++ran;
    }
    log_->Log(log::Level::Debug,
              "worker pass discovered=" + std::to_string(ids->size()) +
                  " ran=" + std::to_string(ran));
    return ran;
}

void Worker::RunStep(const domain::Note& n, const StepFunc& step) {
    StepOutcome outcome;
    try {
        outcome = step(n);
    } catch (const std::exception& e) {
        // Go recovers panics into retryable failures; the C++
        // counterpart catches exceptions (OUR text).
        log_->Log(log::Level::Error, "worker: pipeline threw id=" + n.id +
                                         " step=" + n.processing.step +
                                         " exc=" + e.what());
        outcome.error_text = std::string("pipeline exception: ") + e.what();
    } catch (...) {
        log_->Log(log::Level::Error, "worker: pipeline threw id=" + n.id +
                                         " step=" + n.processing.step +
                                         " exc=unknown");
        outcome.error_text = "pipeline exception: unknown";
    }
    if (outcome.ok) {
        return;
    }
    // Failure bookkeeping: a scheduled retry (retryable, within cap) or
    // a terminal failed state (permanent, or the cap is exceeded).
    // Bookkeeping never commits (DESIGN.md 10).
    const int next_count = n.processing.retry_count + 1;
    std::optional<store::Clock::time_point> next_retry;
    if (!outcome.permanent && next_count <= cfg_.max_retries) {
        next_retry = store_.Now() + BackoffSeconds(n.processing.retry_count);
    }
    auto f = store_.FailStep(n.id, n.processing.step, next_count, next_retry,
                             outcome.error_text);
    if (!f) {
        const auto kind = f.error().kind;
        if (kind != store::StoreErrorKind::NotFound &&
            kind != store::StoreErrorKind::StepMismatch) {
            log_->Log(log::Level::Error,
                      "worker: failure bookkeeping lost id=" + n.id +
                          " err=" + f.error().message);
        }
    }
}

StepOutcome Worker::StepTranscribe(const domain::Note& n) {
    auto buffers = store_.AudioBuffers(n.id);
    if (!buffers) {
        return {false, "list buffers: " + buffers.error().message, false};
    }
    std::vector<std::string> texts;
    texts.reserve(buffers->size());
    for (const auto& name : *buffers) {
        if (StopRequested()) {
            return {false, "worker: stopped mid-step", false};
        }
        auto data = store_.ReadBuffer(n.id, name);
        if (!data) {
            // Unreadable audio: permanent (DESIGN 7.1).
            return {false, data.error().message, true};
        }
        auto text = whisper_->Transcribe(name, *data);
        if (!text) {
            return {false, text.error().text, text.error().permanent};
        }
        texts.push_back(std::move(*text));
    }
    // The transcript is durable BEFORE the buffers disappear: a crash
    // between the two re-runs the step cleanly (DESIGN.md 4) and never
    // loses audio. Silence (blank text) produces no entry.
    auto done = store_.CompleteStep(
        n.id, std::string(domain::StepTranscribe),
        [&texts](domain::Note& note) {
            int id = 0;
            for (const auto& e : note.entries) {
                if (e.id > id) {
                    id = e.id;
                }
            }
            for (const auto& t : texts) {
                if (TrimSpaceAscii(t).empty()) {
                    continue;
                }
                ++id;
                domain::Entry e;
                e.id   = id;
                e.kind = "transcript";
                e.text = t;
                // ts stays the default epoch: the Go zero-time mapping
                // is retired (S1), and new writes carry our stamps.
                note.entries.push_back(std::move(e));
            }
        },
        "transcribe " + n.id);
    if (!done) {
        return {false, done.error().message, false};
    }
    auto del = store_.DeleteBuffers(n.id, *buffers, "transcribe " + n.id);
    if (!del) {
        // The transcript is durable; ResetRunning sweeps the rest later.
        log_->Log(log::Level::Warn, "worker: buffer cleanup deferred id=" +
                                        n.id + " err=" + del.error().message);
    }
    return {true, "", false};
}

std::chrono::seconds Worker::BackoffSeconds(int retry_count) const {
    const double base   = static_cast<double>(cfg_.backoff_base_seconds);
    const double factor = static_cast<double>(cfg_.backoff_factor);
    const double cap_s  = static_cast<double>(cfg_.backoff_cap_seconds);
    double d = base * std::pow(factor, static_cast<double>(retry_count));
    if (d > cap_s) {
        d = cap_s;
    }
    if (d < 1) {
        d = 1;  // a misconfigured zero base can never hot-loop the runner
    }
    return std::chrono::seconds(static_cast<long long>(d));
}

void Worker::LoopMain() {
    while (true) {
        if (StopRequested()) {
            return;
        }
        if (Pass() > 0) {
            continue;  // something moved: there may be more, check again
        }
        // DESIGN.md 6 rule 2: sleep until the earliest retry deadline,
        // a store wake-up, or the idle-poll ceiling (the lost-signal
        // safety net: a missed signal degrades to a delayed retry,
        // never a stuck note).
        auto delay = std::chrono::seconds(cfg_.worker_idle_poll_seconds);
        std::optional<store::Clock::time_point> next;
        auto due = idx_.EarliestRetry(store_.Now());
        if (!due) {
            log_->Log(log::Level::Error,
                      "worker: retry deadline query failed err=" +
                          due.error().message);
        } else {
            next = *due;
        }
        if (next) {
            const auto d = std::chrono::duration_cast<std::chrono::seconds>(
                *next - store_.Now());
            if (d < delay) {
                delay = d;
            }
        }
        if (delay.count() < 0) {
            delay = std::chrono::seconds(0);
        }
        std::string sleep_line =
            "worker idle sleep delay_ms=" +
            std::to_string(
                std::chrono::duration_cast<std::chrono::milliseconds>(delay)
                    .count());
        if (next) {
            sleep_line += " next_due=" + store::FormatTimestamp(*next);
        }
        log_->Log(log::Level::Debug, sleep_line);
        {
            std::unique_lock lock(mu_);
            if (!wake_pending_ && !stop_requested_) {
                cv_.wait_for(lock, delay, [this] {
                    return wake_pending_ || stop_requested_;
                });
            }
            if (stop_requested_) {
                log_->Log(log::Level::Debug,
                          "worker loop stop reason=shutdown");
                return;
            }
            if (wake_pending_) {
                wake_pending_ = false;
                log_->Log(log::Level::Debug, "worker wake reason=wake");
            } else {
                log_->Log(log::Level::Debug, "worker wake reason=idle_timer");
            }
        }
    }
}

void Worker::Start() {
    {
        std::lock_guard lock(mu_);
        stop_requested_ = false;
    }
    loop_thread_ = std::thread([this] { LoopMain(); });
}

void Worker::Stop() {
    {
        std::lock_guard lock(mu_);
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (loop_thread_.joinable()) {
        loop_thread_.join();
    }
}

bool Worker::StopRequested() const {
    std::lock_guard lock(mu_);
    return stop_requested_;
}

}  // namespace lucien::worker