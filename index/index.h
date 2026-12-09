// The derived SQLite query state (DESIGN.md 9), counterpart of
// internal/index/index.go. A cache, not truth: everything rebuilds
// from the note files via Reindex. The Note Store calls Upsert/Remove
// transactionally with every file write; the API reads lists from here
// (slice 3.2) and the worker discovers due notes here (slice 3.3).
//
// One connection, serialized by an internal mutex (mirrors index.go:44's
// SetMaxOpenConns(1)); the vendored engine compiles in serialized
// threading mode as defence in depth.

#ifndef LUCIEN_INDEX_INDEX_H
#define LUCIEN_INDEX_INDEX_H

#include <chrono>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "domain/note.h"
#include "store/errors.h"
#include "store/store.h"

namespace lucien::index {

// The processing projection of a summary (index.go:232-235).
struct ProcBrief {
    std::string step;
    std::string status;
};

// Summary is the list projection of DESIGN.md 5 (index.go:220-230): id,
// state, tags, priority, created, modified, source.kind, processing
// step/status, and the first-entry snippet truncated to 200 runes.
struct Summary {
    std::string id;
    std::string state;
    std::vector<domain::Tag> tags;
    int priority = 0;
    std::chrono::system_clock::time_point created{};
    std::chrono::system_clock::time_point modified{};
    domain::Source source;
    ProcBrief proc;
    std::string snippet;
};

// ListResult is the 200 body of GET /v1/notes (DESIGN.md 5.4,
// index.go:238-241).
struct ListResult {
    std::vector<Summary> notes;
    int total = 0;
};

// Filters carries every query parameter of DESIGN.md 5.4, all optional
// and AND-combined (index.go:246-259). Zero values mean "no filter"
// except now, which the caller must pass (the store's canonical clock)
// for the age and due comparisons. Ages are WHOLE SECONDS: the index's
// timestamps are second-granularity, so a sub-second age component
// could not move any boundary (Go truncates it at fmtTime anyway).
struct Filters {
    std::chrono::system_clock::time_point now{};
    std::vector<std::string> states{};  // OR-combined within the param
    std::vector<std::string> tags{};    // AND-combined
    std::string q{};                    // plain LIKE over entry text
    std::chrono::seconds min_age{0};
    std::chrono::seconds max_age{0};
    std::optional<std::chrono::system_clock::time_point> modified_since{};
    bool remind_due = false;
    bool defer_due  = false;
    std::string processing_status{};
    int limit  = 0;  // <=0 -> 100; >1000 -> 1000
    int offset = 0;  // <0 -> 0
};

// TagCount is one distinct tag and how many notes carry it
// (index.go:491-494).
struct TagCount {
    std::string tag;
    int count = 0;
};

class Index final : public store::Index {
   public:
    // Opens (creating if needed) the index database at path. The parent
    // directory is created PRIVATELY (index.go:35's MkdirAll 0o700:
    // every created level pinned owner-only). Pragmas pinned at open:
    // journal_mode=WAL, synchronous=NORMAL, busy_timeout=5000 (the Go
    // set, index.go:45-49) plus foreign_keys=ON (plan phase-3 pin; a
    // no-op over the FK-free DESIGN.md 9 schema). The schema applies
    // idempotently (CREATE ... IF NOT EXISTS).
    static std::expected<std::unique_ptr<Index>, store::StoreError> Open(
        const std::filesystem::path& path);

    // Closes the database. Idempotent; the destructor calls it.
    // Operations after Close report the C++-side coinage "index:
    // database closed" (Go's analogue is database/sql's "sql: database
    // is closed").
    void Close();

    ~Index() override;

    Index(const Index&)            = delete;
    Index& operator=(const Index&) = delete;

    // --- store::Index seam (index.go:110-186) ---------------------------
    // Replaces the note's index rows: the filter row, its tags and its
    // entry texts. Idempotent, so re-running a mutation is harmless.
    // Errors carry the engine's own message text (Go surfaces driver
    // errors raw on the write side).
    std::expected<void, store::StoreError> Upsert(
        const domain::Note& n) override;

    // Drops every index row for a note. Unknown ids are a no-op.
    std::expected<void, store::StoreError> Remove(
        const std::string& id) override;

    // Reindex drops and rebuilds all tables from the given notes
    // (index.go:190-213; DESIGN.md 9: "reindex drops and rebuilds").
    // Returns the row count.
    std::expected<int, store::StoreError> Reindex(
        std::span<const domain::Note> notes);

    // Runs a filtered list and returns the summary projection plus the
    // total match count (before limit/offset) (index.go:269-385). The
    // page materializes before the per-row tag/snippet reads, mirroring
    // the single-connection cursor discipline. Timestamps read back
    // through the codec's RFC3339 parser; a corrupt cell fails the
    // query with the "index corrupt ..." wrap (index.go:370-375).
    std::expected<ListResult, store::StoreError> Query(const Filters& f);

    // The worker's discovery query (index.go:427-448, DESIGN.md 6):
    // pending notes whose retry time has arrived, oldest first. A
    // non-positive limit reads as the worker default 32. An empty
    // result is an empty vector (Go's nil slice has no C++
    // counterpart).
    std::expected<std::vector<std::string>, store::StoreError> DiscoverDue(
        std::chrono::system_clock::time_point now, int limit);

    // The soonest FUTURE next_retry_at among pending, discoverable
    // notes — the worker's next wake-up deadline (DESIGN.md 6 rule 2,
    // index.go:453-471) — or nullopt when no pending note carries a
    // timer. The cell parses through the codec's RFC3339 parser; a
    // corrupt cell fails with the "index: bad next_retry_at ..." wrap
    // (Go: 'index: bad next_retry_at %q: %w').
    std::expected<std::optional<std::chrono::system_clock::time_point>,
                  store::StoreError>
    EarliestRetry(std::chrono::system_clock::time_point now);

    // Lists distinct tags with per-note counts, count descending then
    // tag ascending for a stable order (index.go:499-516). Never nil:
    // an empty database yields an empty vector (the API serializes []
    // not null). Removed notes drop out via Remove's tag cleanup.
    std::expected<std::vector<TagCount>, store::StoreError> Tags();

    // Diagnostics: reads a pragma on the Index's OWN connection. The
    // per-connection pragmas Open pins (busy_timeout, foreign_keys,
    // synchronous) are invisible to other connections; this is the
    // only way to observe them. Names are whitelisted to letters and
    // underscores; anything else reads back "".
    std::string PragmaValue(std::string_view name);

    const std::filesystem::path& path() const { return path_; }

   private:
    struct Impl;
    explicit Index(std::filesystem::path path);

    std::unique_ptr<Impl> impl_;
    std::filesystem::path path_;
};

}  // namespace lucien::index

#endif  // LUCIEN_INDEX_INDEX_H