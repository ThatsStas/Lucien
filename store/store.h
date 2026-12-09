// Note store: the counterpart of internal/notestore.Store (store.go). Owns
// the notes directory; every public operation is serialized by one mutex.
//
// DISCLOSED HARDENING: the Go store has no mutex and shares a bare
// oklog MonotonicEntropy, which oklog documents as unsafe for concurrent
// use (a latent race on concurrent Create). Plan phase 2: "The store
// mutex lands here." This port serializes all public operations with one
// std::mutex; contention is nil on a homelab and the invariant is cheap.
//
// Slice 2.2 scope: Init, Create, Read, All, the persist side-effect order
// (DESIGN.md 2), the Vcs/Index seams with recording doubles, and the
// clock/wake hooks; slice 2.3 added the append family (AppendText /
// AppendAudio); slice 2.4 added Edit/Patch; slice 2.5 added Delete (the
// trash move; retention GC is phase 4); slice 2.6 added the worker
// transitions (Claim/CompleteStep/FailStep); slice 2.7 added the buffer
// helpers (AudioBuffers/ReadBuffer/DeleteBuffers), ResetToPending and
// SupportedAudioExt. Slice 2.8 landed the git executor (cpp/store/git)
// and the LOGGING: the deferred Go log lines ("note committed", "note
// claimed", "step failed ...", "note re-armed after boot") fire through
// the log::Logger seam injected here (nullptr -> log::Default()).
//
// Carried disclosures: the Read gate uses the STRICT ulid::Parse (recorded
// in ulid.h and the plan); IO error text is the flattened errno reason
// (writer.h and errors.h).

#ifndef LUCIEN_STORE_STORE_H
#define LUCIEN_STORE_STORE_H

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "domain/note.h"
#include "log/log.h"
#include "store/errors.h"
#include "ulid/ulid.h"

namespace lucien::store {

using Clock = std::chrono::system_clock;

// VCS abstracts versioning of the notes directory (store.go:35-38).
// RecordingVcs records calls; Git (git.h) is the production
// implementation.
class Vcs {
  public:
    virtual ~Vcs() = default;
    virtual std::expected<void, StoreError> Init() = 0;
    virtual std::expected<void, StoreError> CommitPaths(
        const std::vector<std::string>& paths, const std::string& message) = 0;
};

// Index receives every mutation so query state stays current with the
// files (store.go:43-46). Derived state: a failed update heals via
// POST /v1/admin/reindex.
class Index {
  public:
    virtual ~Index() = default;
    virtual std::expected<void, StoreError> Upsert(const domain::Note& n) = 0;
    virtual std::expected<void, StoreError> Remove(const std::string& id) = 0;
};

// Recording doubles mirroring vcs_null.go's NullVCS/NullIndex: they record
// calls instead of performing them, so store tests assert the contract
// (which paths, which message) without a repository. Thread-safe via an
// internal mutex, like the Go originals.
struct RecordedCommit {
    std::vector<std::string> paths;
    std::string message;
};

class RecordingVcs final : public Vcs {
  public:
    std::expected<void, StoreError> Init() override;
    std::expected<void, StoreError> CommitPaths(
        const std::vector<std::string>& paths, const std::string& message) override;
    int Inits() const;
    std::vector<RecordedCommit> Commits() const;

    // Test knob: when set, CommitPaths fails with an Io error (the
    // git-executor failure mode), so layers above the store can pin
    // their server-error mappings end to end.
    void SetCommitFailure(bool fail);

  private:
    mutable std::mutex mu_;
    int inits_ = 0;
    bool commit_failure_ = false;
    std::vector<RecordedCommit> commits_;
};

class RecordingIndex final : public Index {
  public:
    std::expected<void, StoreError> Upsert(const domain::Note& n) override;
    std::expected<void, StoreError> Remove(const std::string& id) override;
    std::vector<domain::Note> Upserts() const;
    std::vector<std::string> Removals() const;

  private:
    mutable std::mutex mu_;
    std::vector<domain::Note> upserts_;
    std::vector<std::string> removals_;
};

// CreateRequest mirrors store.go:103-113. Audio is binary-safe: Go hands
// writeAtomic an io.Reader, C++ takes the bytes.
struct CreateRequest {
    std::string source_kind;  // phase-1 API uses "text" and "audio"
    std::string text;         // body for text notes
    std::optional<std::vector<std::byte>> audio;
    std::string audio_ext;  // "m4a" (leading dot optional); validated
    std::vector<domain::Tag> tags;
    std::string state;  // empty means inbox
    int priority = 0;
    std::optional<Clock::time_point> remind_at;
    std::optional<Clock::time_point> defer_until;
};

// All()'s payload. Go joins the per-file errors into one error value;
// C++ collects them per file ("<filename>: <wrapped msg>") so no
// joined-string invention is needed. A directory-level failure (unreadable
// notes dir) surfaces as the expected's unexpected instead.
struct AllResult {
    std::vector<domain::Note> notes;
    std::vector<std::string> errors;
};

// EntryEdit mirrors store.go:279-282: rewrite one entry's text in place.
// The id carrier is int64 (Go's int width); entry ids themselves are
// small ints, and a wider literal simply matches nothing.
struct EntryEdit {
    int64_t id = 0;
    std::string text;
};

// Patch carries the mutable fields of PATCH /v1/notes/:id (DESIGN.md 5.7,
// store.go:287-296). A disengaged optional means "leave alone"; the
// Set* flags distinguish "clear to null" from "absent" for the nullable
// timestamps.
struct Patch {
    std::optional<std::string> state;
    std::optional<std::vector<domain::Tag>> tags;
    // int64 carrier (Go's *int width): an out-of-int32 literal travels
    // to the store and dies on the -20..19 range check with its full
    // value in the text. The note field stays int32; the assignment
    // below runs only after the range check passed.
    std::optional<int64_t> priority;
    bool set_remind_at = false;
    std::optional<Clock::time_point> remind_at;
    bool set_defer_until = false;
    std::optional<Clock::time_point> defer_until;
    std::optional<EntryEdit> entry_edit;
};

// Reports whether an extension (no dot required, any case) is a storable
// audio format. Used by the API layer for 415 decisions (store.go:773).
// The normalization mirrors NormExt: ASCII-space trim, leading-dot
// strip, byte-wise lowering — disclosure 3 applies (exotic-Unicode
// whitespace padding fails here where Go accepts).
bool SupportedAudioExt(std::string_view ext);

class Store {
  public:
    // logger nullptr -> log::Default() (store.go:62-65's nil ->
    // slog.Default()). Call before concurrent use, like the setters.
    Store(std::filesystem::path dir, Vcs& vcs, Index& idx,
          std::shared_ptr<log::Logger> logger = nullptr);

    // Setters mirror store.go:77-81. Call before concurrent use. The
    // clock and the wake hook run UNDER the store mutex (Create holds it
    // across persist); neither may call back into Store — a synchronous
    // re-entry would self-deadlock the non-recursive mutex.
    void SetClock(std::function<Clock::time_point()> clock);
    void SetWorkerWake(std::function<void()> wake);

    // The store's canonical timestamp: second precision, so files serialize
    // without fractional digits (store.go:85).
    Clock::time_point Now();

    // Prepares the notes directory (and .trash) and the VCS. Safe to call
    // on an existing tree: the backend runs it at every boot (store.go:89).
    std::expected<void, StoreError> Init();

    // Writes a new note per DESIGN.md 5.1: assign id, write the audio
    // buffer if any, write the JSON, update the index, one commit
    // "add note <id>" (store.go:117).
    std::expected<domain::Note, StoreError> Create(const CreateRequest& req);

    // Appends a text entry and re-enters the chain at embed (store.go:221).
    // Blank text is rejected before the note is even looked up.
    std::expected<domain::Note, StoreError> AppendText(
        const std::string& id, std::string_view text);

    // Stores an extra buffer <id>.<n>.<ext> and re-enters the chain at
    // transcribe (DESIGN.md 5.3, store.go:248). The extension is
    // normalized and gated BEFORE the note is looked up.
    std::expected<domain::Note, StoreError> AppendAudio(
        const std::string& id, std::span<const std::byte> audio,
        std::string_view ext);

    // Applies a patch after the base_modified concurrency check
    // (DESIGN.md 5.7, store.go:302). On mismatch the error carries the
    // FULL current note in StoreError::context so the API can answer 409
    // with it. A content-equal patch is a no-op: no persist, no commit,
    // no wake. Edits never fire the worker wake hook.
    std::expected<domain::Note, StoreError> Edit(
        const std::string& id, const Patch& p,
        Clock::time_point base_modified);

    // Moves the note JSON and every buffer file to .trash/ and commits
    // both sides of the move so git history retains the content
    // (DESIGN.md 5.10, 10; store.go:389-422). Gates on readability only:
    // any state may be deleted. NO rollback: a failed rename leaves the
    // already-moved files in trash and skips the index/commit steps
    // (Go carries the same partial-move exposure). Trash GC is phase 4.
    std::expected<void, StoreError> Delete(const std::string& id);

    // Worker-facing transitions (store.go:429-513). Claim flips a
    // PENDING note to running and persists WITHOUT commit or wake
    // (DESIGN.md 10: claims ride along into the next content commit);
    // only a pending note can be claimed, which serializes claims per
    // note. The "note claimed" log line fires after a successful
    // persist (store.go:441).
    std::expected<domain::Note, StoreError> Claim(const std::string& id);

    // CompleteStep applies the step's content changes via `apply`,
    // advances the chain to the next step (retry bookkeeping reset) and
    // commits with the caller's DESIGN.md 10 message ("transcribe <id>"
    // etc). The running claim rides along into this commit (store.go:449).
    // `apply` runs UNDER the store mutex and must not call back into
    // Store (ruling 11).
    std::expected<domain::Note, StoreError> CompleteStep(
        const std::string& id, const std::string& step,
        const std::function<void(domain::Note&)>& apply,
        const std::string& commit_msg);

    // FailStep records retry bookkeeping WITHOUT a commit (DESIGN.md 10:
    // "Not committed: retry bookkeeping"; store.go:483). next_retry
    // engaged keeps the note pending for retry; disengaged marks it
    // permanently failed. The worker owns the backoff computation; the
    // store just persists what it is told. Unlike Claim, FailStep FIRES
    // the worker wake hook (store.go:502). The Info/Warn log lines fire
    // after a successful persist (store.go:505-511).
    std::expected<domain::Note, StoreError> FailStep(
        const std::string& id, const std::string& step, int retry_count,
        std::optional<Clock::time_point> next_retry,
        std::string last_err);

    // Lists the note's audio buffer files ordered by BUFFER NUMBER
    // (capture order), so a multi-buffer transcription replays them in
    // sequence (store.go:545). Unnumbered or foreign files are ignored.
    // No existence gate and no ULID gate: the id never reaches a path,
    // only the directory listing's own names are examined (Go carries
    // the same shape).
    std::expected<std::vector<std::string>, StoreError> AudioBuffers(
        const std::string& id);

    // Reads one audio buffer's bytes. A name that does not belong to
    // the note or is not a numbered audio buffer is rejected with the
    // "notestore: %q is not an audio buffer of %s" shape (store.go:573).
    // filepath.Base semantics apply to the name: directory components
    // are stripped before the ownership check and the path join.
    std::expected<std::vector<std::byte>, StoreError> ReadBuffer(
        const std::string& id, const std::string& name);

    // Removes audio buffer files and, when commit_msg is set, commits
    // the deletions (DESIGN.md 10 transcribe cleanup; store.go:584).
    // Every name is validated BEFORE any removal (mixed lists abort
    // whole). Already-deleted buffers are NOT an error: re-running a
    // crashed step must be indistinguishable from running it once
    // (DESIGN.md 4). The index and the wake hook are not involved.
    std::expected<void, StoreError> DeleteBuffers(
        const std::string& id, const std::vector<std::string>& names,
        const std::string& commit_msg);

    // Boot recovery (DESIGN.md 6 rule 3; store.go:605): flips a claimed
    // (running) note back to pending. Bookkeeping only: modified is
    // untouched, nothing commits, no wake, no clock sample. A no-op for
    // notes in any other status. The "note re-armed after boot" log
    // line fires after a successful persist (store.go:617).
    std::expected<domain::Note, StoreError> ResetToPending(
        const std::string& id);

    // Discovery-occupancy fix (worker seam): DiscoverDue selects pending
    // notes whose step is not 'none' (LIMIT 32, ordered by created). A
    // note whose step has NO registered pipeline (text notes born at
    // tag, audio notes advanced past transcribe) would occupy a
    // discovery slot forever: once 32 accumulate, newer real work is
    // never discovered and transcription halts silently. This flips the
    // step to the domain's no-step value, dropping the note from
    // discovery. Bookkeeping only, ResetToPending's shape: no clock
    // sample, no commit, no wake. A no-op for notes already at 'none'.
    std::expected<domain::Note, StoreError> RetireFromDiscovery(
        const std::string& id);

    // Loads a note by id. The ULID gate is the single traversal guard:
    // anything that is not a well-formed ULID can never name a note and
    // must not reach the path join (store.go:193).
    std::expected<domain::Note, StoreError> Read(const std::string& id);

    // Lists every note in the directory, sorted by name (Go's ReadDir
    // order); per-file failures collect into AllResult::errors and the
    // healthy notes still return (store.go:627).
    std::expected<AllResult, StoreError> All();

  private:
    std::string newID();
    std::expected<void, StoreError> persist(const domain::Note& n,
                                            const std::vector<std::string>& paths,
                                            const std::string& msg, bool commit,
                                            bool wake);
    // Read's body, for callers already holding mu_ (All iterates under
    // one lock acquisition).
    std::expected<domain::Note, StoreError> read_locked(const std::string& id);
    // Now()'s body, for callers already holding mu_ (Create).
    Clock::time_point now_locked();
    std::filesystem::path note_path(const std::string& id) const;
    // Highest existing buffer number for (id, ext) plus one
    // (store.go:733-751); enumeration failure fails open with 1.
    long long next_buffer(const std::string& id,
                          const std::string& ext) const;

    std::filesystem::path dir_;
    Vcs& vcs_;
    Index& idx_;
    std::shared_ptr<log::Logger> log_;
    std::function<Clock::time_point()> clock_;
    std::function<void()> on_mutation_;
    // Declaration order matters: the entropy source outlives the
    // monotonic generator that borrows it.
    ulid::RandomSource entropy_source_;
    ulid::MonotonicEntropy monotonic_;
    std::mutex mu_;
};

}  // namespace lucien::store

#endif  // LUCIEN_STORE_STORE_H
