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

#include "store/codec.h"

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

// A prepared, bound statement the caller steps and finalizes. Move-only.
class StmtHandle {
  public:
    StmtHandle() = default;
    explicit StmtHandle(sqlite3_stmt* st) : st_(st) {}
    ~StmtHandle() { reset(); }
    StmtHandle(StmtHandle&& o) noexcept : st_(o.st_) { o.st_ = nullptr; }
    StmtHandle& operator=(StmtHandle&& o) noexcept {
        if (this != &o) {
            reset();
            st_ = o.st_;
            o.st_ = nullptr;
        }
        return *this;
    }
    StmtHandle(const StmtHandle&) = delete;
    StmtHandle& operator=(const StmtHandle&) = delete;

    sqlite3_stmt* get() const { return st_; }
    void reset() {
        if (st_) {
            sqlite3_finalize(st_);
            st_ = nullptr;
        }
    }

  private:
    sqlite3_stmt* st_ = nullptr;
};

// Binds args to positions 1..n.
void BindAll(sqlite3_stmt* st, std::span<const Bound> args) {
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
}

// Prepares + binds a statement; the CALLER steps it (queries) or expects
// immediate DONE (handled by RunBound below).
[[nodiscard]] std::expected<StmtHandle, std::string> PrepareBound(
    sqlite3* db, const std::string& sql, std::span<const Bound> args) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    BindAll(st, args);
    return StmtHandle(st);
}

// Prepares, binds and steps a statement expecting immediate DONE;
// returns the engine's own message on any failure (Go surfaces driver
// errors raw on the write side, index.go:110-186).
[[nodiscard]] std::expected<void, std::string> RunBound(
    sqlite3* db, const char* sql, std::initializer_list<Bound> args) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return std::unexpected(std::string(sqlite3_errmsg(db)));
    }
    BindAll(st, args);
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

// index.go:261-265.
constexpr int kDefaultLimit = 100;
constexpr int kMaxLimit = 1000;
constexpr int kSnippetRunes = 200;

std::string ColText(sqlite3_stmt* st, int col) {
    const auto* txt = sqlite3_column_text(st, col);
    return txt ? reinterpret_cast<const char*>(txt) : "";
}

// Makes LIKE metacharacters literal in a user-supplied q
// (index.go:484-488): backslash first, then % and _.
std::string EscapeLike(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c == '\\' || c == '%' || c == '_') {
            out += '\\';
        }
        out += c;
    }
    return out;
}

std::string JoinConds(const std::vector<std::string>& conds) {
    std::string out;
    for (std::size_t i = 0; i < conds.size(); ++i) {
        if (i > 0) out += " AND ";
        out += conds[i];
    }
    return out;
}

// Decodes one UTF-8 sequence the way Go's utf8.DecodeRune does: returns
// the code point and advances *i past the sequence. Any invalid encoding
// (overlong, surrogate, out-of-range, truncated, bad continuation)
// yields 0xFFFD and advances ONE byte, exactly as Go's []rune conversion
// sanitises per byte.
unsigned DecodeRune(const std::string& s, std::size_t* i) {
    const std::size_t n = s.size();
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const unsigned char c = p[*i];
    if (c < 0x80) {
        *i += 1;
        return c;
    }
    unsigned extra = 0;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        extra = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
        extra = 2;
        if (c == 0xE0) lo = 0xA0;  // excludes overlongs
        if (c == 0xED) hi = 0x9F;  // excludes surrogates
    } else if (c >= 0xF0 && c <= 0xF4) {
        extra = 3;
        if (c == 0xF0) lo = 0x90;  // excludes overlongs
        if (c == 0xF4) hi = 0x8F;  // excludes > U+10FFFF
    } else {
        *i += 1;  // continuation byte or invalid lead
        return 0xFFFD;
    }
    if (*i + extra >= n) {
        *i += 1;  // truncated sequence
        return 0xFFFD;
    }
    unsigned cp = c & (0x7Fu >> (extra + 1));
    for (std::size_t k = 1; k <= extra; ++k) {
        const unsigned char ck = p[*i + k];
        const unsigned char klo = (k == 1) ? lo : 0x80;
        const unsigned char khi = (k == 1) ? hi : 0xBF;
        if (ck < klo || ck > khi) {
            *i += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (ck & 0x3F);
    }
    *i += extra + 1;
    return cp;
}

// Counts UNICODE CODE POINTS the way Go's []rune conversion does: each
// invalid byte is one replacement rune.
int CountRunes(const std::string& s) {
    int n = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        (void)DecodeRune(s, &i);
        ++n;
    }
    return n;
}

// Truncates s to at most max_runes code points. CALLED ONLY WHEN
// TRUNCATION ENGAGES (index.go:418-422 returns the ORIGINAL bytes
// whenever the text fits): invalid bytes became U+FFFD runes in Go's
// []rune conversion there, and the truncated string re-emits them as
// EF BF BD — this re-encodes every decoded code point, so both shapes
// round-trip identically INSIDE the branch.
std::string TruncateRunes(const std::string& s, int max_runes) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    int runes = 0;
    while (i < s.size() && runes < max_runes) {
        const unsigned cp = DecodeRune(s, &i);
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        ++runes;
    }
    return out;
}

// tagsOf (index.go:387-406): the note's tags in insertion order (the
// read replays them by rowid). Never nil: the API serializes [] not
// null.
[[nodiscard]] std::expected<std::vector<domain::Tag>, std::string> TagsOf(
    sqlite3* db, const std::string& id) {
    const std::vector<Bound> arg{Bound::Text(id)};
    auto p = PrepareBound(db,
                          "SELECT tag, tag_by FROM tags WHERE note_id=? "
                          "ORDER BY rowid",
                          arg);
    if (!p) {
        return std::unexpected(p.error());
    }
    StmtHandle st = std::move(*p);
    std::vector<domain::Tag> tags;
    for (;;) {
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_ROW) {
            tags.push_back({ColText(st.get(), 0), ColText(st.get(), 1)});
        } else if (rc == SQLITE_DONE) {
            break;
        } else {
            return std::unexpected(std::string(sqlite3_errmsg(db)));
        }
    }
    return tags;
}

// snippetOf (index.go:408-423): the first entry by NUMERIC id (the
// CAST ordering, not insertion order); no rows -> "" (the sql.ErrNoRows
// mirror); the text truncates to 200 runes.
[[nodiscard]] std::expected<std::string, std::string> SnippetOf(
    sqlite3* db, const std::string& id) {
    const std::vector<Bound> arg{Bound::Text(id)};
    auto p = PrepareBound(
        db,
        "SELECT text FROM entries_fts WHERE note_id=? "
        "ORDER BY CAST(entry_id AS INTEGER) LIMIT 1",
        arg);
    if (!p) {
        return std::unexpected(p.error());
    }
    StmtHandle st = std::move(*p);
    const int rc = sqlite3_step(st.get());
    if (rc == SQLITE_ROW) {
        const std::string text = ColText(st.get(), 0);
        // index.go:418-422: the ORIGINAL bytes pass through whenever
        // the text fits in 200 runes; sanitization engages only inside
        // the truncation branch (Go returns `text`, not `string(r)`).
        if (CountRunes(text) <= kSnippetRunes) {
            return text;
        }
        return TruncateRunes(text, kSnippetRunes);
    }
    if (rc == SQLITE_DONE) {
        return "";
    }
    return std::unexpected(std::string(sqlite3_errmsg(db)));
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

std::expected<ListResult, StoreError> Index::Query(const Filters& f) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:270-280: limit clamps into [1, 1000] via the defaults;
    // a negative offset reads as 0.
    int limit = f.limit;
    if (limit <= 0) {
        limit = kDefaultLimit;
    }
    if (limit > kMaxLimit) {
        limit = kMaxLimit;
    }
    const int offset = f.offset < 0 ? 0 : f.offset;

    // index.go:282-326: the condition builder.
    std::vector<std::string> conds;
    std::vector<Bound> args;
    if (!f.states.empty()) {
        std::string ph;
        for (std::size_t i = 0; i < f.states.size(); ++i) {
            if (i > 0) ph += ",";
            ph += "?";
        }
        conds.push_back("state IN (" + ph + ")");
        for (const auto& s : f.states) {
            args.push_back(Bound::Text(s));
        }
    }
    for (const auto& t : f.tags) {
        conds.push_back("id IN (SELECT note_id FROM tags WHERE tag=?)");
        args.push_back(Bound::Text(t));
    }
    if (!f.q.empty()) {
        conds.push_back("id IN (SELECT DISTINCT note_id FROM entries_fts "
                        "WHERE text LIKE ? ESCAPE '\\')");
        args.push_back(Bound::Text("%" + EscapeLike(f.q) + "%"));
    }
    if (f.min_age > std::chrono::seconds(0)) {
        conds.push_back("created <= ?");
        args.push_back(Bound::Text(FmtDbTime(f.now - f.min_age)));
    }
    if (f.max_age > std::chrono::seconds(0)) {
        conds.push_back("created >= ?");
        args.push_back(Bound::Text(FmtDbTime(f.now - f.max_age)));
    }
    if (f.modified_since) {
        conds.push_back("modified >= ?");  // inclusive sync-cursor bound
        args.push_back(Bound::Text(FmtDbTime(*f.modified_since)));
    }
    if (f.remind_due) {
        conds.push_back("remind_at IS NOT NULL AND remind_at <= ? "
                        "AND state NOT IN ('done','archived')");
        args.push_back(Bound::Text(FmtDbTime(f.now)));
    }
    if (f.defer_due) {
        conds.push_back("defer_until IS NOT NULL AND defer_until <= ?");
        args.push_back(Bound::Text(FmtDbTime(f.now)));
    }
    if (!f.processing_status.empty()) {
        conds.push_back("processing_status = ?");
        args.push_back(Bound::Text(f.processing_status));
    }
    const std::string where =
        conds.empty() ? "" : " WHERE " + JoinConds(conds);

    // index.go:328-331: the total match count, before limit/offset.
    auto total_p =
        PrepareBound(impl_->db, "SELECT count(*) FROM notes" + where, args);
    if (!total_p) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, total_p.error()});
    }
    int total = 0;
    {
        StmtHandle st = std::move(*total_p);
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_ROW) {
            total = sqlite3_column_int(st.get(), 0);
        } else if (rc != SQLITE_DONE) {
            return std::unexpected(StoreError{
                StoreErrorKind::Io, sqlite3_errmsg(impl_->db)});
        }
    }

    // index.go:333-335: the page.
    std::vector<Bound> page_args = args;
    page_args.push_back(Bound::Int(limit));
    page_args.push_back(Bound::Int(offset));
    auto page_p = PrepareBound(
        impl_->db,
        "SELECT id,state,priority,created,modified,source_kind,"
        "processing_step,processing_status FROM notes" + where +
            " ORDER BY modified DESC, id DESC LIMIT ? OFFSET ?",
        page_args);
    if (!page_p) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, page_p.error()});
    }

    // Materialize the page first (index.go:339-341): the per-row
    // tag/snippet reads must not run while the page cursor is open.
    struct RawRow {
        std::string id, state, created, modified, kind, step, status;
        int priority = 0;
    };
    std::vector<RawRow> raw;
    {
        StmtHandle st = std::move(*page_p);
        for (;;) {
            const int rc = sqlite3_step(st.get());
            if (rc == SQLITE_ROW) {
                RawRow r;
                r.id = ColText(st.get(), 0);
                r.state = ColText(st.get(), 1);
                r.priority = sqlite3_column_int(st.get(), 2);
                r.created = ColText(st.get(), 3);
                r.modified = ColText(st.get(), 4);
                r.kind = ColText(st.get(), 5);
                r.step = ColText(st.get(), 6);
                r.status = ColText(st.get(), 7);
                raw.push_back(std::move(r));
            } else if (rc == SQLITE_DONE) {
                break;
            } else {
                return std::unexpected(StoreError{
                    StoreErrorKind::Io, sqlite3_errmsg(impl_->db)});
            }
        }
    }

    ListResult out;
    out.total = total;
    out.notes.reserve(raw.size());
    for (const auto& r : raw) {
        Summary s;
        s.id = r.id;
        s.state = r.state;
        s.priority = r.priority;
        s.source.kind = r.kind;
        s.proc.step = r.step;
        s.proc.status = r.status;
        // index.go:370-375: the corrupt-cell wrap. The inner text is
        // the codec's parse message (Go carries time.Parse's).
        auto pc = store::ParseTimestamp(r.created);
        if (!pc) {
            return std::unexpected(StoreError{
                StoreErrorKind::Io,
                "index corrupt created \"" + r.created + "\": " +
                    pc.error()});
        }
        s.created = *pc;
        auto pm = store::ParseTimestamp(r.modified);
        if (!pm) {
            return std::unexpected(StoreError{
                StoreErrorKind::Io,
                "index corrupt modified \"" + r.modified + "\": " +
                    pm.error()});
        }
        s.modified = *pm;
        auto tg = TagsOf(impl_->db, s.id);
        if (!tg) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, tg.error()});
        }
        s.tags = std::move(*tg);
        auto sn = SnippetOf(impl_->db, s.id);
        if (!sn) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, sn.error()});
        }
        s.snippet = std::move(*sn);
        out.notes.push_back(std::move(s));
    }
    return out;
}

std::expected<std::vector<std::string>, StoreError> Index::DiscoverDue(
    std::chrono::system_clock::time_point now, int limit) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:428-430: a non-positive limit reads as the worker default.
    if (limit <= 0) {
        limit = 32;
    }
    // index.go:431-434: the discovery query, verbatim.
    std::vector<Bound> args{Bound::Text(FmtDbTime(now)), Bound::Int(limit)};
    auto p = PrepareBound(
        impl_->db,
        "SELECT id FROM notes WHERE processing_status = 'pending' "
        "AND (next_retry_at IS NULL OR next_retry_at <= ?) "
        "AND processing_step != 'none' ORDER BY created LIMIT ?",
        args);
    if (!p) {
        return std::unexpected(StoreError{StoreErrorKind::Io, p.error()});
    }
    std::vector<std::string> ids;
    StmtHandle st = std::move(*p);
    for (;;) {
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_ROW) {
            ids.push_back(ColText(st.get(), 0));
        } else if (rc == SQLITE_DONE) {
            break;
        } else {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, sqlite3_errmsg(impl_->db)});
        }
    }
    return ids;
}

std::expected<std::optional<std::chrono::system_clock::time_point>,
              StoreError>
Index::EarliestRetry(std::chrono::system_clock::time_point now) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:455-458: the soonest future timer among discoverables.
    std::vector<Bound> args{Bound::Text(FmtDbTime(now))};
    auto p = PrepareBound(
        impl_->db,
        "SELECT next_retry_at FROM notes WHERE processing_status = 'pending'"
        " AND next_retry_at IS NOT NULL AND next_retry_at > ?"
        " AND processing_step != 'none' ORDER BY next_retry_at LIMIT 1",
        args);
    if (!p) {
        return std::unexpected(StoreError{StoreErrorKind::Io, p.error()});
    }
    StmtHandle st = std::move(*p);
    const int rc = sqlite3_step(st.get());
    if (rc == SQLITE_DONE) {
        // index.go:459-461: no rows means no timer, not an error.
        return std::optional<std::chrono::system_clock::time_point>{
            std::nullopt};
    }
    if (rc != SQLITE_ROW) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, sqlite3_errmsg(impl_->db)});
    }
    const std::string raw = ColText(st.get(), 0);
    // index.go:465-468: parse, wrapping as Go's 'index: bad
    // next_retry_at %q: %w'. The inner text is the codec's parse
    // message (Go carries time.Parse's); the quoted raw cell follows
    // the house "index corrupt ..." quoting shape.
    auto pt = store::ParseTimestamp(raw);
    if (!pt) {
        return std::unexpected(StoreError{
            StoreErrorKind::Io,
            "index: bad next_retry_at \"" + raw + "\": " + pt.error()});
    }
    return std::optional<std::chrono::system_clock::time_point>{*pt};
}

std::expected<std::vector<TagCount>, StoreError> Index::Tags() {
    std::lock_guard lock(impl_->mu);
    if (!impl_->db) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "index: database closed"});
    }
    // index.go:500-502: distinct tags, per-note counts, stable order.
    const std::vector<Bound> no_args;
    auto p = PrepareBound(
        impl_->db,
        "SELECT tag, COUNT(DISTINCT note_id) FROM tags GROUP BY tag "
        "ORDER BY COUNT(DISTINCT note_id) DESC, tag ASC",
        no_args);
    if (!p) {
        return std::unexpected(StoreError{StoreErrorKind::Io, p.error()});
    }
    std::vector<TagCount> out;  // index.go:507: never nil
    StmtHandle st = std::move(*p);
    for (;;) {
        const int rc = sqlite3_step(st.get());
        if (rc == SQLITE_ROW) {
            out.push_back(TagCount{ColText(st.get(), 0),
                                   sqlite3_column_int(st.get(), 1)});
        } else if (rc == SQLITE_DONE) {
            break;
        } else {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, sqlite3_errmsg(impl_->db)});
        }
    }
    return out;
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