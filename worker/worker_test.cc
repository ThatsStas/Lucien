// Worker pipeline tests (fast-path S3): the chain runner, the whisper
// adapter's failure classification, backoff, boot recovery and the
// event-driven loop, all against the REAL store+index in a temp dir and
// the in-process stub whisper. Pass() is the deterministic door (the
// loop is the production caller); one test exercises the wake path
// end to end.

#include "worker/worker.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "config/config.h"
#include "domain/note.h"
#include "index/index.h"
#include "log/log.h"
#include "store/codec.h"
#include "store/store.h"
#include "testing/stub_whisper/stub_whisper.h"

namespace lucien::worker {
namespace {

namespace fs = std::filesystem;
using testing::stub_whisper::Mode;
using testing::stub_whisper::StubWhisper;

// Hands back a genuinely dead TCP port: the kernel assigns an ephemeral
// loopback port, then the socket closes, so nothing listens and connect()
// is refused at once. A scoped httplib::Server does NOT achieve this:
// bind_to_any_port also calls listen(), and ~Server leaves the listening
// socket open, so connects succeed and requests vanish into the accept
// backlog (the client then blocks on its read timeout).
int DeadPort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;  // kernel-chosen ephemeral port
    socklen_t alen       = sizeof(addr);
    const bool ok =
        ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) ==
            0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0;
    const int port = ok ? ntohs(addr.sin_port) : 0;
    ::close(fd);
    return port;
}

class WorkerTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-worker-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
        auto idx = index::Index::Open(dir_ / "index.sqlite");
        ASSERT_TRUE(idx.has_value()) << (idx ? "" : idx.error().message);
        idx_   = std::move(*idx);
        store_ = std::make_unique<store::Store>(dir_, vcs_, *idx_);
        ASSERT_TRUE(store_->Init().has_value());

        stub_          = std::make_unique<StubWhisper>();
        const int port = stub_->Start();
        ASSERT_GT(port, 0);

        cfg_                          = config::Config{};
        cfg_.notes_dir                = dir_.string();
        cfg_.index_path               = (dir_ / "index.sqlite").string();
        cfg_.whisper_url              = stub_->url();
        cfg_.whisper_language         = "auto";
        cfg_.backoff_base_seconds     = 1;
        cfg_.backoff_factor           = 2;
        cfg_.backoff_cap_seconds      = 8;
        cfg_.max_retries              = 3;
        cfg_.worker_idle_poll_seconds = 1;
        cfg_.max_upload_mb            = 5;

        // Quiet during tests: only real errors surface.
        logger_ = log::Stderr(log::Level::Error);
        worker_ = std::make_unique<Worker>(*store_, *idx_, cfg_, logger_);
    }

    void TearDown() override {
        worker_.reset();  // the destructor stops and joins the loop
        if (stub_) {
            stub_->Stop();
            stub_.reset();
        }
        store_.reset();
        idx_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // Creates an AUDIO note through the store: the buffer lands on disk
    // and the chain sits at transcribe/pending.
    std::string CreateAudioNote(const std::string& content = "fake audio") {
        store::CreateRequest req;
        req.source_kind = "audio";
        std::vector<std::byte> audio;
        audio.reserve(content.size());
        for (const char c : content) {
            audio.push_back(
                static_cast<std::byte>(static_cast<unsigned char>(c)));
        }
        req.audio     = std::move(audio);
        req.audio_ext = "m4a";
        auto created  = store_->Create(req);
        EXPECT_TRUE(created.has_value())
            << (created ? "" : created.error().message);
        return created ? created->id : std::string();
    }

    domain::Note ReadNote(const std::string& id) {
        auto n = store_->Read(id);
        EXPECT_TRUE(n.has_value()) << (n ? "" : n.error().message);
        return n ? std::move(*n) : domain::Note{};
    }

    fs::path dir_;
    static inline int next_tag_ = 0;
    store::RecordingVcs vcs_;
    std::unique_ptr<index::Index> idx_;
    std::unique_ptr<store::Store> store_;
    std::unique_ptr<StubWhisper> stub_;
    config::Config cfg_;
    std::shared_ptr<log::Logger> logger_;
    std::unique_ptr<Worker> worker_;
};

// The happy path: one Pass transcribes the buffer, appends the
// transcript entry, advances the chain (audio: transcribe -> tag),
// deletes the buffers with their commit, and the stub records the
// request (filename, size, sha256, response_format; language OMITTED
// because "auto" omits the field).
TEST_F(WorkerTest, PassTranscribesAudioNote) {
    const std::string id = CreateAudioNote("fake audio");
    auto before          = ReadNote(id);
    ASSERT_EQ(before.processing.step, domain::StepTranscribe);
    ASSERT_EQ(before.processing.status, domain::StatusPending);

    EXPECT_EQ(worker_->Pass(), 1);

    auto after = ReadNote(id);
    ASSERT_EQ(after.entries.size(), 1u);
    EXPECT_EQ(after.entries[0].kind, "transcript");
    EXPECT_EQ(after.entries[0].text, "stub transcript");
    EXPECT_EQ(after.processing.step, domain::StepTag);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 0);

    // Buffers gone.
    auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value());
    EXPECT_TRUE(bufs->empty());

    // The stub's record.
    auto reqs = stub_->Requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].filename, id + ".1.m4a");
    EXPECT_EQ(reqs[0].size, std::string("fake audio").size());
    EXPECT_EQ(reqs[0].sha256.size(), 64u);
    EXPECT_EQ(reqs[0].fields.at("response_format"), "json");
    EXPECT_EQ(reqs[0].fields.count("language"), 0u);
}

// Silence (blank transcript) produces no entry; the chain still
// advances and the buffers still go.
TEST_F(WorkerTest, SilenceProducesNoEntry) {
    stub_->SetTranscript("   ");
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_TRUE(after.entries.empty());
    EXPECT_EQ(after.processing.step, domain::StepTag);
}

// A retryable 5xx books keeping WITHOUT a commit: the note stays
// pending with the retry scheduled and the error text; the buffers are
// KEPT (retry is a later phase).
TEST_F(WorkerTest, Retryable500BooksKeeping) {
    stub_->SetMode(Mode::Error500);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.next_retry_at.has_value());
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("status 500"),
              std::string::npos)
        << *after.processing.last_error;
    auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value());
    EXPECT_FALSE(bufs->empty());
}

// A 4xx is PERMANENT: no retry scheduled, the note goes terminal
// failed, the error text carries the status and the snippet.
TEST_F(WorkerTest, Permanent422MarksFailed) {
    stub_->SetMode(Mode::Error422);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusFailed);
    EXPECT_EQ(after.processing.retry_count, 1);
    EXPECT_FALSE(after.processing.next_retry_at.has_value());
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("status 422"),
              std::string::npos)
        << *after.processing.last_error;
}

// The retry cap: with max_retries=1, the first failure schedules the
// retry (1 <= 1), the second exceeds it (2 > 1) and terminalizes. The
// backoff floor is one second, so the test waits it out.
TEST_F(WorkerTest, RetryCapTerminalizes) {
    stub_->SetMode(Mode::Error500);
    const std::string id = CreateAudioNote();
    config::Config cfg2  = cfg_;
    cfg2.max_retries     = 1;
    Worker w(*store_, *idx_, cfg2, logger_);

    EXPECT_EQ(w.Pass(), 1);
    auto n1 = ReadNote(id);
    EXPECT_EQ(n1.processing.retry_count, 1);
    ASSERT_TRUE(n1.processing.next_retry_at.has_value());

    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    EXPECT_EQ(w.Pass(), 1);
    auto n2 = ReadNote(id);
    EXPECT_EQ(n2.processing.retry_count, 2);
    EXPECT_FALSE(n2.processing.next_retry_at.has_value());
    EXPECT_EQ(n2.processing.status, domain::StatusFailed);
}

// A 2xx that is not {"text": ...} is a contract break that RETRIES
// (more likely a transient gateway glitch than a permanent defect).
TEST_F(WorkerTest, Malformed2xxRetries) {
    stub_->SetMode(Mode::Garbage);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.next_retry_at.has_value());
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("malformed response"),
              std::string::npos)
        << *after.processing.last_error;
}

// A 5xx body of invalid UTF-8: the sanitizer keeps the valid multi-byte
// glyphs, drops the hostile bytes, and the flow completes. (Persistence
// safety follows from the sanitizer's valid-output-by-construction:
// nlohmann never sees an invalid byte in last_error.)
TEST_F(WorkerTest, HostileBodySanitizedIntoLastError) {
    stub_->SetMode(Mode::Binary);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("gr\xC3\xBCze!"),
              std::string::npos)
        << *after.processing.last_error;
    EXPECT_EQ(after.processing.last_error->find('\xff'), std::string::npos)
        << *after.processing.last_error;
}

// The language field rides when configured (complement of the "auto"
// omission pin in PassTranscribesAudioNote).
TEST_F(WorkerTest, LanguageFieldEmittedWhenConfigured) {
    config::Config cfg2   = cfg_;
    cfg2.whisper_language = "de";
    Worker w(*store_, *idx_, cfg2, logger_);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(w.Pass(), 1);
    auto reqs = stub_->Requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].fields.at("language"), "de");
}

// A 2xx body past the 1MB cap: the client's stream-level payload limit
// rejects it during transfer, so the attempt books keeping retryable.
TEST_F(WorkerTest, OversizedBodyBookedRetryable) {
    stub_->SetMode(Mode::Huge);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.next_retry_at.has_value());
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("whisper:"), std::string::npos)
        << *after.processing.last_error;
}

// A 2xx body whose nesting blows the depth budget: the guard rejects
// it BEFORE the parser's unlimited recursion (otherwise a hostile deep
// body would SIGSEGV the process). Retryable malformed, like any other
// contract break.
TEST_F(WorkerTest, DeepNestingBodyBookedRetryable) {
    stub_->SetMode(Mode::Deepnest);
    const std::string id = CreateAudioNote();
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("malformed response"),
              std::string::npos)
        << *after.processing.last_error;
}

// A buffer that is listed but unreadable (synthesized with a dangling
// symlink under the buffer name) is PERMANENT: terminal failed, no
// retry (DESIGN 7.1).
TEST_F(WorkerTest, UnreadableBufferIsPermanent) {
    const std::string id = CreateAudioNote();
    std::filesystem::remove(dir_ / (id + ".1.m4a"));
    std::filesystem::create_symlink(dir_ / "gone.m4a", dir_ / (id + ".1.m4a"));
    EXPECT_EQ(worker_->Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusFailed);
    EXPECT_FALSE(after.processing.next_retry_at.has_value());
}

// A transport failure (dead port) is retryable: the note books keeping
// with the whisper error text.
TEST_F(WorkerTest, TransportErrorRetryable) {
    const int dead_port = DeadPort();
    ASSERT_GT(dead_port, 0);
    config::Config cfg2 = cfg_;
    cfg2.whisper_url    = "http://127.0.0.1:" + std::to_string(dead_port);
    Worker w(*store_, *idx_, cfg2, logger_);

    const std::string id = CreateAudioNote();
    EXPECT_EQ(w.Pass(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 1);
    ASSERT_TRUE(after.processing.next_retry_at.has_value());
    ASSERT_TRUE(after.processing.last_error.has_value());
    EXPECT_NE(after.processing.last_error->find("whisper:"), std::string::npos)
        << *after.processing.last_error;
}

// Multi-buffer ordering: a note past transcribe holding numbered
// buffers (the crash-leftover shape — AppendAudio is gated while
// transcription is pending, so the second buffer is planted on disk)
// transcribes in BUFFER-NUMBER order, one entry per buffer.
TEST_F(WorkerTest, MultiBufferOrder) {
    const std::string id = CreateAudioNote("first buffer");
    {
        std::ofstream f(dir_ / (id + ".2.m4a"));
        f << "second buffer";
    }
    EXPECT_EQ(worker_->Pass(), 1);
    auto reqs = stub_->Requests();
    ASSERT_EQ(reqs.size(), 2u);
    EXPECT_EQ(reqs[0].filename, id + ".1.m4a");
    EXPECT_EQ(reqs[1].filename, id + ".2.m4a");
    auto after = ReadNote(id);
    ASSERT_EQ(after.entries.size(), 2u);
    EXPECT_EQ(after.entries[0].text, "stub transcript");
    EXPECT_EQ(after.entries[1].text, "stub transcript");
    EXPECT_EQ(after.entries[0].id, 1);
    EXPECT_EQ(after.entries[1].id, 2);
}

// A note whose step has NO registered pipeline (text notes sit at
// tag/embed) is retired from discovery: the step flips to 'none'
// (bookkeeping, no commit) so the note stops occupying a discovery
// slot. Its content is untouched.
TEST_F(WorkerTest, NoPipelineNoteIsRetiredFromDiscovery) {
    store::CreateRequest req;
    req.source_kind = "text";
    req.text        = "hello";
    auto created    = store_->Create(req);
    ASSERT_TRUE(created.has_value());
    const std::string id = created->id;

    EXPECT_EQ(worker_->Pass(), 0);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.step, std::string(domain::StepNone));
    EXPECT_EQ(after.processing.status, domain::StatusPending);
    EXPECT_EQ(after.processing.retry_count, 0);
    ASSERT_EQ(after.entries.size(), 1u);
    EXPECT_EQ(after.entries[0].text, "hello");

    // A second retirement takes the already-'none' branch: idempotent,
    // and it reconciles the index row (self-healing a partial persist
    // failure that left the file retired but the index stale).
    auto again = store_->RetireFromDiscovery(id);
    EXPECT_TRUE(again.has_value()) << (again ? "" : again.error().message);
    if (again) {
        EXPECT_EQ(again->processing.step, std::string(domain::StepNone));
    }
}

// Divergence pin: persist writes the note file BEFORE the index
// upsert, and the two storage targets can fail independently. A
// failure between them leaves the file retired ('none') while the
// index row keeps the old step, so the note keeps surfacing in
// discovery and burns a slot. The already-'none' branch of
// RetireFromDiscovery reconciles the row: after one call, discovery
// no longer sees the note. The divergence is simulated by rewriting
// the file directly (the store never sees the intermediate state);
// against code that skips the reconcile the stale row survives the
// call and this test fails.
TEST_F(WorkerTest, RetirementHealsStaleIndexRow) {
    store::CreateRequest req;
    req.source_kind = "text";
    req.text        = "stale row";
    auto created    = store_->Create(req);
    ASSERT_TRUE(created.has_value());
    const std::string id = created->id;

    // Crash-window shape: the file says 'none', the index row still
    // says 'tag'. Serialize a mutated copy straight over the file.
    domain::Note diverged    = *created;
    diverged.processing.step = std::string(domain::StepNone);
    std::ofstream out(dir_ / (id + ".json"), std::ios::trunc);
    ASSERT_TRUE(out.good());
    out << store::SerializeNote(diverged);
    out.close();

    // Sanity: the stale index row still surfaces the note.
    auto due = idx_->DiscoverDue(std::chrono::system_clock::now(), 32);
    ASSERT_TRUE(due.has_value()) << (due ? "" : due.error().message);
    EXPECT_NE(std::find(due->begin(), due->end(), id), due->end());

    // The heal: one retirement call reconciles the row from the file.
    auto healed = store_->RetireFromDiscovery(id);
    ASSERT_TRUE(healed.has_value()) << (healed ? "" : healed.error().message);
    if (healed) {
        EXPECT_EQ(healed->processing.step, std::string(domain::StepNone));
    }

    // The row no longer surfaces the note.
    due = idx_->DiscoverDue(std::chrono::system_clock::now(), 32);
    ASSERT_TRUE(due.has_value()) << (due ? "" : due.error().message);
    EXPECT_EQ(std::find(due->begin(), due->end(), id), due->end());
}

// The starvation pin: the discovery batch is LIMIT 32 ordered by
// created. Thirty-three parked text notes plus one audio note overflow
// the batch; without retirement the parked notes would crowd it
// permanently and the audio note would NEVER be discovered. With
// retirement the parked notes drop out and the audio note transcribes.
TEST_F(WorkerTest, ParkedNotesDoNotStarveDiscovery) {
    for (int i = 0; i < 33; ++i) {
        store::CreateRequest req;
        req.source_kind = "text";
        req.text        = "parked " + std::to_string(i);
        auto created    = store_->Create(req);
        ASSERT_TRUE(created.has_value());
    }
    const std::string audio = CreateAudioNote();

    // Pass 1 discovers the 32 oldest (all parked text) and retires
    // them; pass 2 finds the 33rd text note and the audio note.
    EXPECT_EQ(worker_->Pass(), 0);
    EXPECT_EQ(worker_->Pass(), 1);

    auto after = ReadNote(audio);
    ASSERT_EQ(after.entries.size(), 1u);
    EXPECT_EQ(after.entries[0].text, "stub transcript");
}

// Boot recovery, re-arm half: a running note (claimed by a dead
// process) goes back to pending.
TEST_F(WorkerTest, BootRecoveryResetsRunning) {
    const std::string id = CreateAudioNote();
    auto claimed         = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value());
    ASSERT_EQ(claimed->processing.status, domain::StatusRunning);

    EXPECT_EQ(worker_->ResetRunning(), 1);
    auto after = ReadNote(id);
    EXPECT_EQ(after.processing.status, domain::StatusPending);
}

// Boot recovery, sweep half: a note PAST transcribe still holding
// numbered buffers (crash between the step commit and cleanup) has
// them swept with their deletion committed.
TEST_F(WorkerTest, BootRecoverySweepsStrayBuffers) {
    store::CreateRequest req;
    req.source_kind = "text";
    req.text        = "x";
    auto created    = store_->Create(req);
    ASSERT_TRUE(created.has_value());
    const std::string id = created->id;
    {
        std::ofstream f(dir_ / (id + ".1.m4a"));
        f << "stray";
    }
    auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value());
    ASSERT_EQ(bufs->size(), 1u);

    EXPECT_EQ(worker_->ResetRunning(), 0);  // nothing running
    auto after_bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(after_bufs.has_value());
    EXPECT_TRUE(after_bufs->empty());
}

// The event-driven loop end to end: Start(), create the note (the
// store mutation fires the wake hook), poll for the transcript, Stop().
TEST_F(WorkerTest, LoopWakeProcessesNewNote) {
    worker_->Start();
    const std::string id = CreateAudioNote();

    bool done = false;
    for (int i = 0; i < 100 && !done; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        auto n = store_->Read(id);
        done   = n.has_value() && !n->entries.empty();
    }
    worker_->Stop();
    ASSERT_TRUE(done) << "the loop never processed the wake";
    auto after = ReadNote(id);
    ASSERT_EQ(after.entries.size(), 1u);
    EXPECT_EQ(after.entries[0].text, "stub transcript");
}

// The backoff math: min(base * factor^n, cap), floored at one second.
TEST_F(WorkerTest, BackoffMath) {
    EXPECT_EQ(worker_->BackoffSeconds(0), std::chrono::seconds(1));
    EXPECT_EQ(worker_->BackoffSeconds(1), std::chrono::seconds(2));
    EXPECT_EQ(worker_->BackoffSeconds(2), std::chrono::seconds(4));
    EXPECT_EQ(worker_->BackoffSeconds(3), std::chrono::seconds(8));
    EXPECT_EQ(worker_->BackoffSeconds(10), std::chrono::seconds(8));

    config::Config cfg2       = cfg_;
    cfg2.backoff_base_seconds = 0;
    Worker w(*store_, *idx_, cfg2, logger_);
    // A misconfigured zero base can never hot-loop the runner.
    EXPECT_EQ(w.BackoffSeconds(0), std::chrono::seconds(1));
}

}  // namespace
}  // namespace lucien::worker