// The async pipeline runner (DESIGN.md 6), counterpart of
// internal/worker/worker.go under OUR contracts (docs/CPP-FAST-PATH-PLAN.md):
// one loop that discovers due notes via the index, claims them through the
// Note Store, executes registered step pipelines, and sleeps event-driven
// between wake-ups. The whisper adapter lives beside the runner and
// classifies its own failures; the runner owns claims, the chain table,
// backoff and retry bookkeeping (DESIGN.md 4).
//
// Threading: Start() launches the loop thread; Stop() requests shutdown and
// JOINS it. The store's wake hook (registered in the constructor) signals
// the loop's condition variable from whichever thread mutated a note. An
// in-flight whisper request cannot be cancelled mid-call (httplib offers no
// per-request cancellation); Stop() therefore waits for it. The bound is
// the adapter's PER-PHASE timeouts (connection, read, write, each 10
// minutes), so a pathological stalled attempt spans up to ~30 minutes —
// disclosed.

#ifndef LUCIEN_WORKER_WORKER_H
#define LUCIEN_WORKER_WORKER_H

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "config/config.h"
#include "domain/note.h"
#include "index/index.h"
#include "log/log.h"
#include "store/store.h"

namespace lucien::worker {

// The whisper adapter (HTTP multipart, 10-minute timeout, 4xx permanent
// / 5xx retryable). Defined in worker.cc; the header only forward-declares
// it so httplib stays out of every includer.
class WhisperClient;

// One step execution's outcome: success, or a failure carrying the text
// for the note's last_error and the permanence flag. OUR taxonomy
// (DESIGN.md 7.1): 4xx responses and unreadable audio are PERMANENT
// (retries cannot fix them); transport errors, timeouts, 5xx and
// malformed 2xx bodies are retryable.
struct StepOutcome {
    bool ok = false;
    std::string error_text;
    bool permanent = false;
};

// A chain step: receives the freshly CLAIMED note and applies its result
// as a single atomic store mutation (CompleteStep) before returning.
// Registered pipelines run on the loop thread only.
using StepFunc = std::function<StepOutcome(const domain::Note& n)>;

class Worker {
   public:
    Worker(store::Store& store, index::Index& idx, const config::Config& cfg,
           std::shared_ptr<log::Logger> logger = nullptr);
    ~Worker();

    Worker(const Worker&)            = delete;
    Worker& operator=(const Worker&) = delete;

    // Adds or replaces a step pipeline (DESIGN.md 4 extensibility: a new
    // pipeline is one registration, no core changes). The constructor
    // registers the transcribe pipeline; tag/embed stay unregistered and
    // their notes are skipped (the design gap the DoD report names).
    void Register(const std::string& step, StepFunc fn);

    // Boot recovery (DESIGN.md 6 rule 3): every running note was claimed
    // by a dead process and goes back to pending; audio buffers orphaned
    // by a crash between a step's commit and its cleanup are swept with
    // their deletion committed. Runs before the loop and before serving.
    // Returns the number of re-armed notes.
    int ResetRunning();

    // One discovery-and-execute round; returns the number of notes
    // worked. Exported for deterministic tests; the loop is the
    // production caller.
    int Pass();

    // Launches the event loop (one thread). Stop() requests shutdown and
    // joins. Calling Start() twice without Stop() between is a bug.
    void Start();
    void Stop();

    // DESIGN.md 4 backoff: min(base * factor^retry_count, cap), floored
    // at one second so a misconfigured zero base can never hot-loop the
    // runner. Public for the unit test.
    std::chrono::seconds BackoffSeconds(int retry_count) const;

   private:
    void LoopMain();
    void RunStep(const domain::Note& n, const StepFunc& step);
    StepOutcome StepTranscribe(const domain::Note& n);
    bool StopRequested() const;

    store::Store& store_;
    index::Index& idx_;
    config::Config cfg_;  // value copy: the config outlives nothing promised
    std::shared_ptr<log::Logger> log_;

    mutable std::mutex mu_;
    std::map<std::string, StepFunc> steps_;
    std::condition_variable cv_;
    bool wake_pending_   = false;  // the buffered-(1) channel's counterpart
    bool stop_requested_ = false;

    std::thread loop_thread_;

    std::unique_ptr<WhisperClient> whisper_;
};

}  // namespace lucien::worker

#endif  // LUCIEN_WORKER_WORKER_H