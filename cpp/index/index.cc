#include "index/index.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace lucien::index {
namespace {

namespace fs = std::filesystem;
using store::StoreError;
using store::StoreErrorKind;

// Replica of store.cc's CreatePrivateChain (that copy lives in its
// translation unit's anonymous namespace): creates `leaf` and every
// MISSING ancestor at 0700, pinning each level it creates to
// owner-only afterwards; existing levels keep their modes. Mirrors
// index.go:35's os.MkdirAll(filepath.Dir(path), 0o700).
[[nodiscard]] std::expected<void, std::string> CreatePrivateChain(
    const fs::path& leaf) {
    std::vector<fs::path> missing;  // deepest first
    for (fs::path p = leaf; !p.empty(); p = p.parent_path()) {
        std::error_code eec;
        const bool present = fs::exists(p, eec);
        if (eec) {
            return std::unexpected(eec.message());
        }
        if (present) {
            break;
        }
        missing.push_back(p);
    }
    // Create shallowest first so each level's parent exists by then.
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        std::error_code mec;
        if (!fs::create_directory(*it, mec)) {
            if (mec && mec != std::errc::file_exists) {
                return std::unexpected(mec.message());
            }
            continue;  // raced with another creator: leave it alone
        }
        std::error_code pec;
        fs::permissions(*it, fs::perms::owner_all,
                        fs::perm_options::replace, pec);
        if (pec) {
            return std::unexpected(pec.message());
        }
    }
    return {};
}

// FmtDbTime: index.go:475's fmtTime — UTC, RFC3339 with the fraction
// DROPPED (time.RFC3339 has no fractional field). floor<> keeps
// pre-epoch instants on Go's calendar-second footing: Go's Format
// emits the calendar second and discards the fraction, while a
// truncate-toward-zero cast would roll a negative fraction UP.
std::string FmtDbTime(std::chrono::system_clock::time_point tp) {
    const auto floored =
        std::chrono::floor<std::chrono::seconds>(tp.time_since_epoch());
    const std::chrono::system_clock::time_point sec_tp{floored};
    const std::time_t tt = std::chrono::system_clock::to_time_t(sec_tp);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    // 80 bytes: GCC's format-truncation analysis bounds the widest
    // conceivable tm expansion (multi-digit era years included) at 73.
    char buf[80];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// fmtTimePtr (index.go:477-482): NULL for an unset instant.
std::optional<std::string> FmtDbTimeOpt(
    const std::optional<std::chrono::system_clock::time_point>& tp) {
    if (!tp) {
        return std::nullopt;
    }
    return FmtDbTime(*tp);
}

// A bound statement argument: text, integer or SQL NULL.
struct Bound {
    enum Kind { kText, kInt, kNull };
    Kind kind;
    std::string text;
    int iv = 0;

    static Bound Text(std::string s) { return {kText, std::move(s), 0}; }
    static Bound Int(int v) { return {kInt, "", v}; }
    static Bound Null() { return {kNull, "", 0}; }
};

// Prepares, binds and steps a statement expecting immediate DONE;
// returns the engine's own message on any failure (Go surfaces driver
// errors raw on the write side, index.go:110-186).
[[nodiscard]] std::expected<void, std::string> RunBound(
    sqlite3* db, const char* sql, std::initializer_list<Bound> args) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    int i = 1;
    for (const auto& a : args) {
        switch (a.kind) {
            case Bound::kText:
                // Length-explicit bind: an embedded NUL survives into
                // the stored value (Go's length-aware driver binding),
                // where a -1 bind would truncate at the first NUL.
                sqlite3_bind_text(st, i, a.text.data(),
                                  static_cast<int>(a.text.size()),
                                  SQLITE_TRANSIENT);
                break;
            case Bound::kInt:
                sqlite3_bind_int(st, i, a.iv);
                break;
            case Bound::kNull:
                sqlite3_bind_null(st, i);
                break;
        }
        ++i;
    }
    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    return {};
}

// The unbound variant for pragmas, transactions and table wipes.
// ROW is tolerated: the journal_mode/busy_timeout pragmas answer with
// a result row, and stepping those is the point.
[[nodiscard]] std::expected<void, std::string> Run(
    sqlite3* db, const char* sql) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    return {};
}

// Best-effort ROLLBACK, mirroring Go's `defer tx.Rollback()`: the
// error is deliberately dropped (rolling back after a commit is a
// no-op error in both worlds).
void RollbackQuiet(sqlite3* db) { (void)Run(db, "ROLLBACK"); }

// The DESIGN.md 9 schema, verbatim from index.go:66-97.
constexpr const char* kSchema[] = {
    R"(CREATE TABLE IF NOT EXISTS notes(
        id TEXT PRIMARY KEY,
        state TEXT NOT NULL,
        created TEXT NOT NULL,
        modified TEXT NOT NULL,
        priority INTEGER NOT NULL,
        source_kind TEXT NOT NULL,
        url_hash TEXT,
        content_hash TEXT,
        processing_step TEXT NOT NULL,
        processing_status TEXT NOT NULL,
        next_retry_at TEXT,
        remind_at TEXT,
        defer_until TEXT
    ))",
    "CREATE INDEX IF NOT EXISTS idx_notes_status_retry "
    "ON notes(processing_status, next_retry_at)",
    "CREATE INDEX IF NOT EXISTS idx_notes_state ON notes(state)",
    "CREATE INDEX IF NOT EXISTS idx_notes_modified ON notes(modified)",
    "CREATE INDEX IF NOT EXISTS idx_notes_remind ON notes(remind_at)",
    "CREATE INDEX IF NOT EXISTS idx_notes_defer ON notes(defer_until)",
    "CREATE TABLE IF NOT EXISTS tags(note_id TEXT NOT NULL, tag TEXT NOT NULL, "
    "tag_by TEXT NOT NULL)",
    "CREATE INDEX IF NOT EXISTS idx_tags_note ON tags(note_id)",
    "CREATE INDEX IF NOT EXISTS idx_tags_tag ON tags(tag)",
    "CREATE VIRTUAL TABLE IF NOT EXISTS entries_fts USING "
    "fts5(note_id UNINDEXED, entry_id UNINDEXED, text)",
    R"(CREATE TABLE IF NOT EXISTS embeddings(
        note_id TEXT PRIMARY KEY,
        vector BLOB,
        model TEXT,
        updated_at TEXT
    ))",
};

// upsertIn (index.go:122-159): drop the note's tags and entry texts,
// INSERT OR REPLACE the filter row, re-insert tags and entries.
std::expected<void, std::string> UpsertIn(sqlite3* db,
                                          const domain::Note& n) {
    if (auto r = RunBound(db, "DELETE FROM tags WHERE note_id=?",
                          {Bound::Text(n.id)});
        !r) {
        return r;
    }
    if (auto r = RunBound(db, "DELETE FROM entries_fts WHERE note_id=?",
                          {Bound::Text(n.id)});
        !r) {
        return r;
    }
    // index.go:129-135: an EMPTY-STRING url_hash stores NULL (the
    // dereference guard), an empty content_hash stores NULL.
    std::optional<std::string> url_hash;
    if (n.dedup.url_hash && !n.dedup.url_hash->empty()) {
        url_hash = n.dedup.url_hash;
    }
    std::optional<std::string> content_hash;
    if (!n.dedup.content_hash.empty()) {
        content_hash = n.dedup.content_hash;
    }
    if (auto r = RunBound(
            db,
            "INSERT OR REPLACE INTO notes("
            "id,state,created,modified,priority,source_kind,url_hash,"
            "content_hash,processing_step,processing_status,next_retry_at,"
            "remind_at,defer_until) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {Bound::Text(n.id),
             Bound::Text(n.state),
             Bound::Text(FmtDbTime(n.created)),
             Bound::Text(FmtDbTime(n.modified)),
             Bound::Int(n.priority),
             Bound::Text(n.source.kind),
             url_hash ? Bound::Text(*url_hash) : Bound::Null(),
             content_hash ? Bound::Text(*content_hash) : Bound::Null(),
             Bound::Text(n.processing.step),
             Bound::Text(n.processing.status),
             FmtDbTimeOpt(n.processing.next_retry_at)
                 ? Bound::Text(*FmtDbTimeOpt(n.processing.next_retry_at))
                 : Bound::Null(),
             FmtDbTimeOpt(n.remind_at)
                 ? Bound::Text(*FmtDbTimeOpt(n.remind_at))
                 : Bound::Null(),
             FmtDbTimeOpt(n.defer_until)
                 ? Bound::Text(*FmtDbTimeOpt(n.defer_until))
                 : Bound::Null()});
        !r) {
        return r;
    }
    for (const auto& t : n.tags) {
        if (auto r = RunBound(db,
                              "INSERT INTO tags(note_id,tag,tag_by) "
                              "VALUES(?,?,?)",
                              {Bound::Text(n.id), Bound::Text(t.name),
                               Bound::Text(t.by)});
            !r) {
            return r;
        }
    }
    for (const auto& e : n.entries) {
        // index.go:153-154: fmt.Sprint(e.ID) — the decimal text of the
        // entry id; the read side casts it back for ordering.
        if (auto r = RunBound(db,
                              "INSERT INTO entries_fts(note_id,entry_id,text) "
                              "VALUES(?,?,?)",
                              {Bound::Text(n.id),
                               Bound::Text(std::to_string(e.id)),
                               Bound::Text(e.text)});
            !r) {
            return r;
        }
    }
    return {};
}

// removeIn (index.go:174-186): every table's rows for the id, in Go's
// order. Unknown ids are a no-op (DELETE matches nothing).
std::expected<void, std::string> RemoveIn(sqlite3* db,
                                          const std::string& id) {
    for (const char* q : {"DELETE FROM notes WHERE id=?",
                          "DELETE FROM tags WHERE note_id=?",
                          "DELETE FROM entries_fts WHERE note_id=?",
                          "DELETE FROM embeddings WHERE note_id=?"}) {
        if (auto r = RunBound(db, q, {Bound::Text(id)}); !r) {
            return r;
        }
    }
    return {};
}

}  // namespace

struct Index::Impl {
    sqlite3* db = nullptr;
    mutable std::mutex mu;
};

Index::Index(std::filesystem::path path)
    : impl_(std::make_unique<Impl>()), path_(std::move(path)) {}

Index::~Index() { Close(); }

std::expected<std::unique_ptr<Index>, StoreError> Index::Open(
    const fs::path& path) {
    // index.go:34-37: the parent directory, created privately.
    if (auto r = CreatePrivateChain(path.parent_path()); !r) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index dir: " + r.error()});
    }
    auto x = std::unique_ptr<Index>(new Index(path));
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(
        path.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        // index.go:37-40: "index open: %w". A failed open may still
        // hand back a handle; close it.
        std::string msg = db ? sqlite3_errmsg(db) : "open failed";
        if (db) {
            sqlite3_close(db);
        }
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index open: " + msg});
    }
    x->impl_->db = db;
    // index.go:42-54: one connection serializes writers for free; the
    // index is derived, so NORMAL synchronous is enough (a torn file
    // heals via reindex). The plan's phase-3 pin adds foreign_keys=ON
    // (a no-op over the FK-free schema; pinning keeps the capability
    // surface deterministic across engines).
    for (const char* p : {"PRAGMA journal_mode=WAL",
                          "PRAGMA synchronous=NORMAL",
                          "PRAGMA busy_timeout=5000",
                          "PRAGMA foreign_keys=ON"}) {
        if (auto r = Run(db, p); !r) {
            // Close THROUGH the Index so impl_->db is nulled: a raw
            // close here would leave the destructor's Close() shutting
            // the same dangling handle down a second time.
            x->Close();
            return std::unexpected(StoreError{
                StoreErrorKind::Io, "index pragma: " + r.error()});
        }
    }
    // index.go:56-59: the schema, idempotent.
    for (const char* s : kSchema) {
        if (auto r = Run(db, s); !r) {
            x->Close();  // same null-through discipline as above
            return std::unexpected(StoreError{
                StoreErrorKind::Io, "index schema: " + r.error()});
        }
    }
    return std::unique_ptr<Index>(std::move(x));
}

void Index::Close() {
    std::lock_guard lock(impl_->mu);
    if (impl_->db) {
        sqlite3_close(impl_->db);
        impl_->db = nullptr;
    }
}

std::expected<void, StoreError> Index::Upsert(const domain::Note& n) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:111-120: BEGIN / defer Rollback / upsertIn / Commit.
    if (auto r = Run(impl_->db, "BEGIN"); !r) {
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    if (auto r = UpsertIn(impl_->db, n); !r) {
        RollbackQuiet(impl_->db);  // best effort, mirrors the defer
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    if (auto r = Run(impl_->db, "COMMIT"); !r) {
        RollbackQuiet(impl_->db);
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    return {};
}

std::expected<void, StoreError> Index::Remove(const std::string& id) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    if (auto r = Run(impl_->db, "BEGIN"); !r) {
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    if (auto r = RemoveIn(impl_->db, id); !r) {
        RollbackQuiet(impl_->db);
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    if (auto r = Run(impl_->db, "COMMIT"); !r) {
        RollbackQuiet(impl_->db);
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    return {};
}

std::expected<int, StoreError> Index::Reindex(
    std::span<const domain::Note> notes) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:191-212: one transaction wiping every table, then the
    // full rebuild.
    if (auto r = Run(impl_->db, "BEGIN"); !r) {
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    for (const char* q : {"DELETE FROM notes", "DELETE FROM tags",
                          "DELETE FROM entries_fts",
                          "DELETE FROM embeddings"}) {
        if (auto rr = Run(impl_->db, q); !rr) {
            RollbackQuiet(impl_->db);
            return std::unexpected(
                StoreError{StoreErrorKind::Io, rr.error()});
        }
    }
    for (const auto& n : notes) {
        if (auto rr = UpsertIn(impl_->db, n); !rr) {
            RollbackQuiet(impl_->db);
            return std::unexpected(
                StoreError{StoreErrorKind::Io, rr.error()});
        }
    }
    if (auto r = Run(impl_->db, "COMMIT"); !r) {
        RollbackQuiet(impl_->db);
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    return static_cast<int>(notes.size());
}

std::string Index::PragmaValue(std::string_view name) {
    // Whitelist guard: the name is interpolated into the statement, so
    // only the charset the pinned pragma names use is admitted.
    for (const char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_')) {
            return "";
        }
    }
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return "";
    }
    std::string sql = "PRAGMA ";
    sql += name;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql.c_str(), -1, &st, nullptr) !=
        SQLITE_OK) {
        return "";
    }
    std::string out;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const auto* txt = sqlite3_column_text(st, 0);
        out = txt ? reinterpret_cast<const char*>(txt) : "";
    }
    sqlite3_finalize(st);
    return out;
}

}  // namespace lucien::index