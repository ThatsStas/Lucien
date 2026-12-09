// Index tests: the counterpart of internal/index/index_test.go (572
// lines). Slice 3.1 covers the WRITE SIDE: Open (private parent chain,
// pinned pragmas), the DESIGN.md 9 schema, Upsert, Remove and Reindex.
// The read side (Query/DiscoverDue/EarliestRetry/Tags) lands with
// slices 3.2/3.3 and re-pins the overlap scenarios through it.
//
// Assertions run through a SECOND sqlite3 handle, mirroring the Go
// tests' habit of opening the same file with sql.Open again
// (index_test.go:56). The base clock is 2026-01-01T12:00:00Z
// (index_test.go:22).

#include "index/index.h"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "domain/note.h"
#include "store/content_hash.h"

namespace lucien::index {
namespace {

namespace fs = std::filesystem;
using Clock  = std::chrono::system_clock;

// 2026-01-01T12:00:00Z, verified against GNU date (index_test.go:22).
constexpr std::int64_t kBaseEpochSec = 1767268800;
const Clock::time_point kBase{std::chrono::seconds(kBaseEpochSec)};

// ScalarSql: a probe handle on the same file; returns the first column
// of the first row as text ("" when the query yields no rows). A probe
// failure is a test failure, never a silent pass.
std::string ScalarSql(const fs::path& db, const std::string& q) {
    sqlite3* h = nullptr;
    if (sqlite3_open(db.c_str(), &h) != SQLITE_OK) {
        ADD_FAILURE() << "probe open failed: " << db;
        if (h)
            sqlite3_close(h);
        return "";
    }
    std::string out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, q.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            const auto* txt = sqlite3_column_text(st, 0);
            out             = txt ? reinterpret_cast<const char*>(txt) : "";
        }
        sqlite3_finalize(st);
    } else {
        ADD_FAILURE() << "probe prepare failed: " << sqlite3_errmsg(h)
                      << " for: " << q;
    }
    sqlite3_close(h);
    return out;
}

// mkNote (index_test.go:25-42): a valid inbox note with one text entry
// per supplied string, the content hash computed for real.
domain::Note MkNote(const std::string& id, long created_offset,
                    std::vector<std::string> entries) {
    domain::Note n;
    n.id                = id;
    n.created           = kBase + std::chrono::seconds(created_offset);
    n.modified          = n.created;
    n.state             = "inbox";
    n.state_changed_at  = kBase;
    n.source.kind       = "text";
    n.processing.step   = std::string(domain::StepTag);
    n.processing.status = std::string(domain::StatusPending);
    int i               = 0;
    for (const auto& e : entries) {
        n.entries.push_back(domain::Entry{++i, n.created, "text", e});
    }
    n.dedup.content_hash = store::ContentHash(n.entries);
    return n;
}

class IndexTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-index-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::unique_ptr<Index> OpenIndex() {
        auto x = Index::Open(dir_ / "index.sqlite");
        EXPECT_TRUE(x.has_value()) << (x ? "" : x.error().message);
        return x ? std::move(*x) : nullptr;
    }
    fs::path DbPath() const { return dir_ / "index.sqlite"; }

    fs::path dir_;
    static inline int next_tag_ = 0;
};

// TestOpenCreatesSchema (index_test.go:54-77) plus the plan's pragma
// pins: all four DESIGN.md 9 tables, >=5 indexes on notes, and the
// pragmas Index::Open promises (WAL, NORMAL sync, 5s busy timeout,
// foreign keys on).
TEST_F(IndexTest, OpenCreatesSchemaAndPinsPragmas) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    for (const char* want : {"notes", "tags", "entries_fts", "embeddings"}) {
        EXPECT_EQ(
            ScalarSql(
                DbPath(),
                std::string("SELECT name FROM sqlite_master WHERE name = '") +
                    want + "'"),
            want)
            << "table " << want << " missing";
    }
    EXPECT_GE(std::stoi(ScalarSql(
                  DbPath(),
                  "SELECT count(*) FROM sqlite_master WHERE type='index' "
                  "AND tbl_name='notes'")),
              5);
    // journal_mode is PERSISTENT (stored in the file header), so a
    // second connection observes it.
    EXPECT_EQ(ScalarSql(DbPath(), "PRAGMA journal_mode"), "wal");
    // The other three pins are PER-CONNECTION: invisible to the probe
    // handle, observed through the Index's own connection.
    EXPECT_EQ(x->PragmaValue("busy_timeout"), "5000");
    EXPECT_EQ(x->PragmaValue("foreign_keys"), "1");
    EXPECT_EQ(x->PragmaValue("synchronous"), "1");  // NORMAL
}

// The filter row, its tags and its entry texts all land, with the Go
// column set verbatim (index.go:136-157): nullable timestamps NULL,
// hashes carried, tags in insertion order, entry ids as decimal text.
TEST_F(IndexTest, UpsertWritesFilterRowTagsAndEntries) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    // 250 runes of "a-umlaut" (UTF-8 C3 A4), the Go fixture's long entry.
    std::string long_entry;
    for (int i = 0; i < 250; ++i)
        long_entry += "\xc3\xa4";
    auto n           = MkNote("01A", 0, {long_entry, "second entry"});
    n.state          = "todo";
    n.priority       = 3;
    n.tags           = {{"kernel", "agent"}, {"idea", "human"}};
    n.dedup.url_hash = "uh1";
    EXPECT_TRUE(x->Upsert(n).has_value());

    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM notes"), "1");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT id FROM notes"), "01A");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT state FROM notes"), "todo");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT created FROM notes"),
              "2026-01-01T12:00:00Z");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT modified FROM notes"),
              "2026-01-01T12:00:00Z");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT priority FROM notes"), "3");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT source_kind FROM notes"), "text");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT url_hash FROM notes"), "uh1");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT content_hash FROM notes"),
              n.dedup.content_hash);
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT processing_step FROM notes"), "tag");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT processing_status FROM notes"),
              "pending");
    EXPECT_EQ(
        ScalarSql(DbPath(),
                  "SELECT count(*) FROM notes WHERE next_retry_at IS NULL "
                  "AND remind_at IS NULL AND defer_until IS NULL"),
        "1");
    // Tags in insertion order (the read side replays them by rowid).
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM tags"), "2");
    EXPECT_EQ(
        ScalarSql(
            DbPath(),
            "SELECT tag FROM tags WHERE rowid = (SELECT MIN(rowid) FROM tags)"),
        "kernel");
    EXPECT_EQ(ScalarSql(DbPath(),
                        "SELECT tag_by FROM tags WHERE rowid = (SELECT "
                        "MAX(rowid) FROM tags)"),
              "human");
    // Entries: decimal entry ids, both texts present.
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM entries_fts"), "2");
    EXPECT_EQ(ScalarSql(DbPath(),
                        "SELECT entry_id FROM entries_fts WHERE rowid = "
                        "(SELECT MIN(rowid) FROM entries_fts)"),
              "1");
    EXPECT_EQ(
        ScalarSql(
            DbPath(),
            "SELECT count(*) FROM entries_fts WHERE text LIKE '%second entry'"),
        "1");
}

// index.go:130-132: an EMPTY-STRING url_hash stores NULL, a set one
// stores its value. Both arms pinned.
TEST_F(IndexTest, UpsertEmptyUrlHashStoresNull) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto n           = MkNote("01A", 0, {"alpha"});
    n.dedup.url_hash = "";
    EXPECT_TRUE(x->Upsert(n).has_value());
    EXPECT_EQ(ScalarSql(DbPath(),
                        "SELECT count(*) FROM notes WHERE url_hash IS NULL"),
              "1");
    n.dedup.url_hash = "uh2";
    EXPECT_TRUE(x->Upsert(n).has_value());
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT url_hash FROM notes"), "uh2");
}

// TestUpsertReplacesPriorRows (index_test.go:117-152): the second
// upsert REPLACES the note's rows; nothing stale survives, in any of
// the four tables.
TEST_F(IndexTest, UpsertReplacesPriorRows) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto n = MkNote("01A", 0, {"alpha", "beta"});
    n.tags = {{"old", "human"}};
    EXPECT_TRUE(x->Upsert(n).has_value());
    n.state              = "done";
    n.tags               = {{"new", "agent"}};
    n.entries            = {domain::Entry{1, n.created, "text", "gamma only"}};
    n.dedup.content_hash = store::ContentHash(n.entries);
    EXPECT_TRUE(x->Upsert(n).has_value());

    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM notes"), "1");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT state FROM notes"), "done");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM tags"), "1");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT tag FROM tags"), "new");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM entries_fts"), "1");
    EXPECT_EQ(
        ScalarSql(DbPath(),
                  "SELECT count(*) FROM entries_fts WHERE text LIKE 'alpha%'"),
        "0");
    EXPECT_EQ(
        ScalarSql(DbPath(),
                  "SELECT count(*) FROM entries_fts WHERE text = 'gamma only'"),
        "1");
}

// TestRemove (index_test.go:154-172) extended to pin removeIn's fourth
// DELETE (index.go:179): embeddings rows for the id go too. Unknown ids
// are a no-op.
TEST_F(IndexTest, RemoveDropsEveryTableAndIsIdempotent) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    EXPECT_TRUE(x->Upsert(MkNote("01A", 0, {"one"})).has_value());
    EXPECT_TRUE(x->Upsert(MkNote("01B", 0, {"two"})).has_value());
    // Plant an embeddings row for 01A by hand (the feature that writes
    // it lands later; Remove must still clean it).
    {
        sqlite3* h = nullptr;
        ASSERT_EQ(sqlite3_open(DbPath().c_str(), &h), SQLITE_OK);
        const char* ins =
            "INSERT INTO embeddings(note_id, vector, model, updated_at) "
            "VALUES('01A', x'00', 'm', '2026-01-01T12:00:00Z')";
        ASSERT_EQ(sqlite3_exec(h, ins, nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(h);
    }
    EXPECT_TRUE(x->Remove("01A").has_value());
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM notes"), "1");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT id FROM notes"), "01B");
    EXPECT_EQ(
        ScalarSql(DbPath(), "SELECT count(*) FROM tags WHERE note_id='01A'"),
        "0");
    EXPECT_EQ(ScalarSql(DbPath(),
                        "SELECT count(*) FROM entries_fts WHERE note_id='01A'"),
              "0");
    EXPECT_EQ(ScalarSql(DbPath(),
                        "SELECT count(*) FROM embeddings WHERE note_id='01A'"),
              "0");
    // Idempotent: removing an unknown id succeeds.
    EXPECT_TRUE(x->Remove("01A").has_value());
    EXPECT_TRUE(x->Remove("GHOST").has_value());
}

// TestReindexRebuilds (index_test.go:356-389): reindex wipes every
// table and rebuilds from the supplied notes; ghosts die, stale rows
// are replaced, the return value is the row count.
TEST_F(IndexTest, ReindexDropsGhostsAndRebuilds) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(x->Upsert(MkNote("N" + std::to_string(i), i,
                                     {"text " + std::to_string(i)}))
                        .has_value());
    }
    EXPECT_TRUE(x->Upsert(MkNote("GHOST", 0, {"phantom"})).has_value());
    std::vector<domain::Note> notes;
    for (int i = 0; i < 3; ++i) {
        auto n =
            MkNote("N" + std::to_string(i), i, {"text " + std::to_string(i)});
        if (i == 2)
            n.state = "done";  // changed on disk since upsert
        notes.push_back(std::move(n));
    }
    auto rc = x->Reindex(notes);
    ASSERT_TRUE(rc.has_value()) << (rc ? "" : rc.error().message);
    EXPECT_EQ(*rc, 3);
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT count(*) FROM notes"), "3");
    EXPECT_EQ(
        ScalarSql(DbPath(), "SELECT count(*) FROM notes WHERE id='GHOST'"),
        "0");
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT state FROM notes WHERE id='N2'"),
              "done");
    EXPECT_EQ(
        ScalarSql(
            DbPath(),
            "SELECT count(*) FROM entries_fts WHERE text LIKE 'phantom%'"),
        "0");
}

// Open creates the parent chain privately (index.go:35: MkdirAll 0700):
// every CREATED level holds owner-only under any umask.
TEST_F(IndexTest, OpenCreatesParentChainAt0700) {
    const fs::path deep = dir_ / "deep" / "nested";
    auto x              = Index::Open(deep / "index.sqlite");
    ASSERT_TRUE(x.has_value()) << (x ? "" : x.error().message);
    for (const fs::path& p : {dir_ / "deep", deep}) {
        const auto perms = fs::status(p).permissions();
        EXPECT_EQ(perms, fs::perms::owner_all) << p << " not owner-only";
    }
}

// A stray non-database file at the index path: sqlite3_open_v2 succeeds
// lazily, the first pragma fails ("file is not a database"), and Open
// must fail with the "index pragma:" prefix WITHOUT double-closing the
// handle (the destructor's Close must see a null). ASan-sensitive: the
// failure branches close THROUGH the Index so impl_->db is nulled.
TEST_F(IndexTest, OpenJunkFileFailsCleanlyWithoutDoubleClose) {
    {
        std::ofstream f(DbPath(), std::ios::binary | std::ios::trunc);
        f << "this is not a sqlite database";
    }
    auto x = Index::Open(DbPath());
    ASSERT_FALSE(x.has_value());
    EXPECT_EQ(x.error().message.rfind("index pragma: ", 0), 0u)
        << x.error().message;
}

// FmtDbTime's two tricky corners, pinned through Upsert: the fraction
// is DROPPED (time.RFC3339 has no fractional field), and a pre-epoch
// instant floors DOWN to the calendar second (Go's Format emits the
// calendar second; a truncate-toward-zero cast would roll it up).
TEST_F(IndexTest, DbTimestampsDropFractionsAndFloorPreEpoch) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto frac     = MkNote("FRAC", 0, {"a"});
    frac.created  = kBase + std::chrono::microseconds(500000);
    frac.modified = frac.created;
    EXPECT_TRUE(x->Upsert(frac).has_value());
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT created FROM notes WHERE id='FRAC'"),
              "2026-01-01T12:00:00Z");
    auto pre     = MkNote("PRE", 0, {"b"});
    pre.created  = Clock::time_point{std::chrono::microseconds(-500000)};
    pre.modified = pre.created;
    EXPECT_TRUE(x->Upsert(pre).has_value());
    EXPECT_EQ(ScalarSql(DbPath(), "SELECT created FROM notes WHERE id='PRE'"),
              "1969-12-31T23:59:59Z");
}

// Operations after Close report the disclosed coinage; Close itself is
// idempotent (the destructor's second call is a no-op).
TEST_F(IndexTest, OperationsAfterCloseReportClosedDatabase) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    x->Close();
    const auto u = x->Upsert(MkNote("01A", 0, {"a"}));
    ASSERT_FALSE(u.has_value());
    EXPECT_EQ(u.error().message, "index: database closed");
    const auto r = x->Remove("01A");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().message, "index: database closed");
    const auto ri = x->Reindex({});
    ASSERT_FALSE(ri.has_value());
    EXPECT_EQ(ri.error().message, "index: database closed");
    const auto q = x->Query(Filters{.now = kBase});
    ASSERT_FALSE(q.has_value());
    EXPECT_EQ(q.error().message, "index: database closed");
    x->Close();  // idempotent
}

// A corrupt timestamp cell fails the query with the disclosed wrap;
// the inner text is the codec's parse message (Go carries time.Parse's).
TEST_F(IndexTest, QueryCorruptCellFailsWithTheWrap) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    EXPECT_TRUE(x->Upsert(MkNote("01A", 0, {"alpha"})).has_value());
    {
        sqlite3* h = nullptr;
        ASSERT_EQ(sqlite3_open(DbPath().c_str(), &h), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(h,
                               "UPDATE notes SET created='not a timestamp' "
                               "WHERE id='01A'",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(h);
    }
    const auto res = x->Query(Filters{.now = kBase});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().message.rfind(
                  "index corrupt created \"not a timestamp\": ", 0),
              0u)
        << res.error().message;
}

// PragmaValue interpolates its argument into the statement, so the
// whitelist admits only letters and underscores; anything else reads
// back "" without touching the engine.
TEST_F(IndexTest, PragmaValueRejectsNonWhitelistedNames) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    EXPECT_EQ(x->PragmaValue("journal_mode"), "wal");
    EXPECT_EQ(x->PragmaValue("bad;name"), "");
    EXPECT_EQ(x->PragmaValue("journal_mode=delete"), "");
    EXPECT_EQ(x->PragmaValue("busy_timeout"), "5000");
}

// --- Slice 3.2: the read side (Query) ------------------------------------

// Counts UNICODE CODE POINTS by lead byte; the fixtures are valid
// UTF-8, so this is exact (the production truncation uses the strict
// Go-faithful decoder).
int CountRunes(const std::string& s) {
    int n = 0;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t adv       = 1;
        if (c >= 0xF0) {
            adv = 4;
        } else if (c >= 0xE0) {
            adv = 3;
        } else if (c >= 0xC0) {
            adv = 2;
        }
        i += adv;
        ++n;
    }
    return n;
}

std::string Ae250() {
    std::string s;
    for (int i = 0; i < 250; ++i)
        s += "\xc3\xa4";
    return s;
}

// TestUpsertQuerySummary (index_test.go:79-115): the summary
// projection carries every DESIGN.md 5 field, tags in insertion order,
// and the snippet truncated to 200 RUNES from the first entry.
TEST_F(IndexTest, QuerySummarizesUpsertedNote) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto n     = MkNote("01A", 0, {Ae250(), "second entry"});
    n.state    = "todo";
    n.priority = 3;
    n.tags     = {{"kernel", "agent"}, {"idea", "human"}};
    EXPECT_TRUE(x->Upsert(n).has_value());

    auto res = x->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value()) << (res ? "" : res.error().message);
    ASSERT_EQ(res->total, 1);
    ASSERT_EQ(res->notes.size(), 1u);
    const auto& s = res->notes[0];
    EXPECT_EQ(s.id, "01A");
    EXPECT_EQ(s.state, "todo");
    EXPECT_EQ(s.priority, 3);
    EXPECT_EQ(s.source.kind, "text");
    EXPECT_EQ(s.proc.step, "tag");
    EXPECT_EQ(s.proc.status, "pending");
    ASSERT_EQ(s.tags.size(), 2u);
    EXPECT_EQ(s.tags[0].name, "kernel");
    EXPECT_EQ(s.tags[0].by, "agent");
    EXPECT_EQ(s.tags[1].name, "idea");
    EXPECT_EQ(s.tags[1].by, "human");
    EXPECT_EQ(CountRunes(s.snippet), 200);
    EXPECT_EQ(s.snippet.compare(0, 2, "\xc3\xa4"), 0)
        << "snippet not from first entry";
    EXPECT_EQ(s.created, n.created);
    EXPECT_EQ(s.modified, n.modified);
}

// TestUpsertReplacesPriorRows seen THROUGH Query (index_test.go:117-152):
// the replacement leaves no stale row, tag or entry text.
TEST_F(IndexTest, QuerySeesReplacementNotStaleRows) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto n = MkNote("01A", 0, {"alpha", "beta"});
    n.tags = {{"old", "human"}};
    EXPECT_TRUE(x->Upsert(n).has_value());
    n.state   = "done";
    n.tags    = {{"new", "agent"}};
    n.entries = {domain::Entry{1, n.created, "text", "gamma only"}};
    EXPECT_TRUE(x->Upsert(n).has_value());

    auto res = x->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 1);
    ASSERT_EQ(res->notes.size(), 1u);
    EXPECT_EQ(res->notes[0].state, "done");
    EXPECT_EQ(res->notes[0].snippet, "gamma only");
    ASSERT_EQ(res->notes[0].tags.size(), 1u);
    EXPECT_EQ(res->notes[0].tags[0].name, "new");

    auto stale = x->Query(Filters{.now = kBase, .q = "alpha"});
    ASSERT_TRUE(stale.has_value());
    EXPECT_EQ(stale->total, 0) << "stale entry text still searchable";
}

// The snippet picks the LOWEST NUMERIC entry id, not the first inserted
// row (CAST(entry_id AS INTEGER) ordering, index.go:411); a note with
// no entries snippets to "". The ids 10/9 in INSERTION order {10, 9}
// make all three orderings disagree: insertion order picks "zzz", TEXT
// order picks "10" ("10" < "9" lexicographically), and only the CAST
// picks 9 -> "aaa".
TEST_F(IndexTest, SnippetOrdersByIdNumericallyNotInsertion) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto ord    = MkNote("ORD", 0, {});
    ord.entries = {{10, ord.created, "text", "zzz"},
                   {9, ord.created, "text", "aaa"}};
    EXPECT_TRUE(x->Upsert(ord).has_value());
    auto none = MkNote("NONE", 0, {});
    EXPECT_TRUE(x->Upsert(none).has_value());

    auto res = x->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->notes.size(), 2u);
    for (const auto& s : res->notes) {
        if (s.id == "ORD") {
            EXPECT_EQ(s.snippet, "aaa");
        } else {
            EXPECT_EQ(s.snippet, "");
        }
    }
}

// The LIKE metacharacter arms of the q filter, with DECOYS the ported
// matrix lacks: an unescaped % or _ would match the decoys and fail
// these pins (the five-note fixture's texts hide the difference).
TEST_F(IndexTest, QueryQEcapapesMetacharactersLiterally) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    EXPECT_TRUE(
        x->Upsert(MkNote("LIT1", 0, {"literal 100% sure inside"})).has_value());
    EXPECT_TRUE(
        x->Upsert(MkNote("DEC1", 0, {"decoy 100X sure inside"})).has_value());
    EXPECT_TRUE(x->Upsert(MkNote("LIT2", 1, {"under a_b here"})).has_value());
    EXPECT_TRUE(x->Upsert(MkNote("DEC2", 1, {"decoy aXb here"})).has_value());

    auto r1 = x->Query(Filters{.now = kBase, .q = "100% sure"});
    ASSERT_TRUE(r1.has_value());
    ASSERT_EQ(r1->total, 1);
    ASSERT_EQ(r1->notes.size(), 1u);
    EXPECT_EQ(r1->notes[0].id, "LIT1");

    auto r2 = x->Query(Filters{.now = kBase, .q = "a_b"});
    ASSERT_TRUE(r2.has_value());
    ASSERT_EQ(r2->total, 1);
    ASSERT_EQ(r2->notes.size(), 1u);
    EXPECT_EQ(r2->notes[0].id, "LIT2");
}

// TestFilters (index_test.go:174-273): the full filter matrix over five
// fixture notes, every assertion ported verbatim.
TEST_F(IndexTest, QueryFiltersMatchTheGoMatrix) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    // A: inbox, tag work, old, pending
    auto a = MkNote("A", -48 * 3600, {"buy milk", "more milk"});
    a.tags = {{"work", "human"}, {"urgent", "agent"}};
    // B: todo, tags work+home, mid, running
    auto b              = MkNote("B", -10 * 3600, {"fix kernel panic"});
    b.state             = "todo";
    b.tags              = {{"work", "human"}, {"home", "human"}};
    b.processing.step   = std::string(domain::StepTranscribe);
    b.processing.status = std::string(domain::StatusRunning);
    // C: inbox, fresh, failed, reminder in the past (not done/archived,
    // so remind_due surfaces it)
    auto c              = MkNote("C", -3600, {"annual report final"});
    c.state             = "inbox";
    c.processing.step   = std::string(domain::StepEmbed);
    c.processing.status = std::string(domain::StatusFailed);
    c.remind_at         = kBase - std::chrono::seconds(1);
    // D: archived with a past reminder and past defer
    auto d        = MkNote("D", -60, {"deferred thing 100% sure"});
    d.state       = "archived";
    d.remind_at   = kBase - std::chrono::seconds(1);
    d.defer_until = kBase - std::chrono::seconds(1);
    // E: inbox with future reminder/defer
    auto e        = MkNote("E", 0, {"later"});
    e.remind_at   = kBase + std::chrono::hours(1);
    e.defer_until = kBase + std::chrono::hours(1);
    for (const auto* n : {&a, &b, &c, &d, &e}) {
        EXPECT_TRUE(x->Upsert(*n).has_value());
    }

    auto ids = [&](Filters f) -> std::string {
        f.now    = kBase;
        auto res = x->Query(f);
        EXPECT_TRUE(res.has_value()) << (res ? "" : res.error().message);
        std::string out;
        if (res) {
            for (std::size_t i = 0; i < res->notes.size(); ++i) {
                if (i > 0)
                    out += ",";
                out += res->notes[i].id;
            }
        }
        return out;
    };
    auto count = [&](Filters f) -> int {
        f.now    = kBase;
        auto res = x->Query(f);
        EXPECT_TRUE(res.has_value());
        return res ? res->total : -1;
    };

    EXPECT_EQ(ids(Filters{.states = {"inbox", "todo"}}), "E,C,B,A");
    EXPECT_EQ(ids(Filters{.tags = {"work"}}), "B,A");
    EXPECT_EQ(ids(Filters{.tags = {"work", "home"}}), "B");
    EXPECT_EQ(ids(Filters{.q = "milk"}), "A");
    EXPECT_EQ(ids(Filters{.q = "100% sure"}), "D");  // LIKE metas literal
    EXPECT_EQ(ids(Filters{.q = "a_b"}), "");         // '_' not a wildcard
    EXPECT_EQ(ids(Filters{.min_age = std::chrono::hours(12)}), "A");
    EXPECT_EQ(ids(Filters{.max_age = std::chrono::hours(2)}), "E,D,C");
    EXPECT_EQ(ids(Filters{.min_age = std::chrono::hours(8),
                          .max_age = std::chrono::hours(40)}),
              "B");
    EXPECT_EQ(ids(Filters{.modified_since = kBase - std::chrono::hours(2)}),
              "E,D,C");
    EXPECT_EQ(ids(Filters{.remind_due = true}), "C");  // D excluded: archived
    EXPECT_EQ(ids(Filters{.defer_due = true}), "D");
    EXPECT_EQ(ids(Filters{.processing_status = "failed"}), "C");
    EXPECT_EQ(ids(Filters{.processing_status = "running"}), "B");
    EXPECT_EQ(count(Filters{.states = {"inbox", "todo", "done", "archived"}}),
              5);
}

// TestLimitOffsetTotal (index_test.go:275-308): the default order is
// modified DESC then id DESC; limit clamps into [1, 1000]; offset past
// the end empties the page without touching the total.
TEST_F(IndexTest, QueryLimitOffsetAndClamp) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(
            x->Upsert(MkNote("N" + std::to_string(i), i, {"t"})).has_value());
    }
    auto res = x->Query(Filters{.now = kBase, .limit = 2});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 5);
    ASSERT_EQ(res->notes.size(), 2u);
    EXPECT_EQ(res->notes[0].id, "N4");  // modified DESC default
    res = x->Query(Filters{.now = kBase, .limit = 2, .offset = 4});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->notes.size(), 1u);
    EXPECT_EQ(res->notes[0].id, "N0");
    res = x->Query(Filters{.now = kBase, .limit = 2, .offset = 9});
    ASSERT_TRUE(res.has_value());
    EXPECT_TRUE(res->notes.empty());
    EXPECT_EQ(res->total, 5);
    res = x->Query(Filters{.now = kBase, .limit = 100000});  // clamped
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->total, 5);
    EXPECT_LE(res->notes.size(), 1000u);
}

// --- slice 3.3: discovery + tag aggregation --------------------------------

// Joins discovered ids with commas, the Go tests' strings.Join idiom.
std::string JoinedIds(const std::vector<std::string>& ids) {
    std::string out;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (i > 0)
            out += ",";
        out += ids[i];
    }
    return out;
}

// TestDiscoverDue (index_test.go:310-354) fixture-for-fixture: pending
// notes whose retry time has arrived, oldest first; running/failed/rest
// states stay undiscovered; a flipped retry timer brings LATER into the
// set; the limit trims from the oldest end.
TEST_F(IndexTest, DiscoverDueReturnsOldestPendingFirst) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto old_note                  = MkNote("OLD", -100, {"alpha"});
    auto mid                       = MkNote("MID", -50, {"beta"});
    auto later                     = MkNote("LATER", 0, {"gamma"});
    later.processing.next_retry_at = kBase + std::chrono::seconds(3600);
    auto run                       = MkNote("RUN", 0, {"delta"});
    run.processing.status          = std::string(domain::StatusRunning);
    auto fail                      = MkNote("FAIL", 0, {"epsilon"});
    fail.processing.status         = std::string(domain::StatusFailed);
    auto rest                      = MkNote("REST", 0, {"zeta"});
    rest.processing.step           = std::string(domain::StepNone);
    for (const auto* n : {&old_note, &mid, &later, &run, &fail, &rest}) {
        ASSERT_TRUE(x->Upsert(*n).has_value());
    }
    auto got = x->DiscoverDue(kBase, 32);
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    EXPECT_EQ(JoinedIds(*got), "OLD,MID");
    // When its retry time arrives, LATER becomes due.
    later.processing.next_retry_at = kBase - std::chrono::seconds(1);
    ASSERT_TRUE(x->Upsert(later).has_value());
    got = x->DiscoverDue(kBase, 32);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(JoinedIds(*got), "OLD,MID,LATER");
    got = x->DiscoverDue(kBase, 1);
    ASSERT_TRUE(got.has_value());
    ASSERT_EQ(got->size(), 1u);
    EXPECT_EQ((*got)[0], "OLD");
}

// A non-positive limit reads as the worker default 32 (index.go:428-430);
// forty due notes prove the clamp bites from both sides. Which 32 win is
// unspecified (equal created stamps), so only the count is asserted.
TEST_F(IndexTest, DiscoverDueClampsNonPositiveLimit) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(
            x->Upsert(MkNote("N" + std::to_string(i), 0, {"t"})).has_value());
    }
    auto got = x->DiscoverDue(kBase, 0);
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    EXPECT_EQ(got->size(), 32u);
    got = x->DiscoverDue(kBase, -5);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->size(), 32u);
}

// An empty database discovers nothing without erroring.
TEST_F(IndexTest, DiscoverDueEmptyDatabaseSucceedsWithEmptyList) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto got = x->DiscoverDue(kBase, 32);
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    EXPECT_TRUE(got->empty());
}

// TestEarliestRetry (index_test.go:499-536): the soonest FUTURE timer
// among pending discoverables wins; past-due, untimered, non-pending and
// rest-state notes contribute nothing; removing the timer notes empties
// the wakeup (nullopt, not an error).
TEST_F(IndexTest, EarliestRetryPicksSoonestFutureTimer) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto put = [&](const std::string& id, const std::string& step,
                   const std::string& status, long retry_off, bool with_timer) {
        auto n              = MkNote(id, 0, {"t"});
        n.processing.step   = step;
        n.processing.status = status;
        if (with_timer) {
            n.processing.next_retry_at =
                kBase + std::chrono::seconds(retry_off);
        }
        ASSERT_TRUE(x->Upsert(n).has_value());
    };
    put("SOON", std::string(domain::StepTag),
        std::string(domain::StatusPending), 5, true);
    put("LATE", std::string(domain::StepTag),
        std::string(domain::StatusPending), 60, true);
    put("PASTDUE", std::string(domain::StepTag),
        std::string(domain::StatusPending), -5, true);  // due: next pass
    put("NULLR", std::string(domain::StepTag),
        std::string(domain::StatusPending), 0, false);  // no timer
    put("RUNT", std::string(domain::StepTag),
        std::string(domain::StatusRunning), 10, true);  // not pending
    put("FAILT", std::string(domain::StepTag),
        std::string(domain::StatusFailed), 10, true);
    put("RESTT", std::string(domain::StepNone),
        std::string(domain::StatusPending), 10, true);  // rest state

    auto got = x->EarliestRetry(kBase);
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    ASSERT_TRUE(got->has_value());
    EXPECT_EQ(**got, kBase + std::chrono::seconds(5));

    // With the pending timer notes gone no wakeup remains: NULLR has no
    // timer, RUNT/FAILT are not pending, RESTT is the rest state.
    ASSERT_TRUE(x->Remove("SOON").has_value());
    ASSERT_TRUE(x->Remove("LATE").has_value());
    ASSERT_TRUE(x->Remove("PASTDUE").has_value());
    got = x->EarliestRetry(kBase);
    ASSERT_TRUE(got.has_value());
    EXPECT_FALSE(got->has_value());
}

// A corrupt retry cell fails with the Go-shaped wrap (index.go:465-468
// carries time.Parse's inner text; here the codec's). The garbage sorts
// lexicographically ABOVE the bound ('n' > '2'), so the SQL filter lets
// it through to the parser.
TEST_F(IndexTest, EarliestRetryCorruptCellWrapsWithCodecInner) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    ASSERT_TRUE(x->Upsert(MkNote("01A", 0, {"alpha"})).has_value());
    {
        sqlite3* h = nullptr;
        ASSERT_EQ(sqlite3_open(DbPath().c_str(), &h), SQLITE_OK);
        ASSERT_EQ(
            sqlite3_exec(h,
                         "UPDATE notes SET next_retry_at='not a timestamp' "
                         "WHERE id='01A'",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
        sqlite3_close(h);
    }
    auto got = x->EarliestRetry(kBase);
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().message.rfind(
                  "index: bad next_retry_at \"not a timestamp\": ", 0),
              0u)
        << got.error().message;
}

// TestTagsAggregation (index_test.go:541-572): distinct tag to number of
// indexed notes carrying it, count desc then tag asc; Remove drops a
// note's contribution (the index is the only source, no file IO).
TEST_F(IndexTest, TagsAggregateCountDescThenTagAsc) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto a = MkNote("01A", 0, {"alpha"});
    a.tags = {{"kernel", "agent"}, {"idea", "human"}};
    auto b = MkNote("01B", 1, {"beta"});
    b.tags = {{"kernel", "human"}};
    auto c = MkNote("01C", 2, {"gamma"});  // no tags at all
    ASSERT_TRUE(x->Upsert(a).has_value());
    ASSERT_TRUE(x->Upsert(b).has_value());
    ASSERT_TRUE(x->Upsert(c).has_value());
    auto got = x->Tags();
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    ASSERT_EQ(got->size(), 2u);
    EXPECT_EQ((*got)[0].tag, "kernel");
    EXPECT_EQ((*got)[0].count, 2);
    EXPECT_EQ((*got)[1].tag, "idea");
    EXPECT_EQ((*got)[1].count, 1);
    ASSERT_TRUE(x->Remove("01A").has_value());
    got = x->Tags();
    ASSERT_TRUE(got.has_value());
    ASSERT_EQ(got->size(), 1u);
    EXPECT_EQ((*got)[0].tag, "kernel");
    EXPECT_EQ((*got)[0].count, 1);
}

// Equal counts order alphabetically (index.go:502's tag ASC tie-break).
TEST_F(IndexTest, TagsTieBreaksAlphabetically) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto n = MkNote("01A", 0, {"t"});
    n.tags = {{"zebra", "agent"}, {"apple", "agent"}, {"mango", "agent"}};
    ASSERT_TRUE(x->Upsert(n).has_value());
    auto got = x->Tags();
    ASSERT_TRUE(got.has_value());
    ASSERT_EQ(got->size(), 3u);
    EXPECT_EQ((*got)[0].tag, "apple");
    EXPECT_EQ((*got)[1].tag, "mango");
    EXPECT_EQ((*got)[2].tag, "zebra");
}

// An empty database yields an EMPTY VECTOR, never a failure: the API
// serializes [] not null (index.go:507's never-nil promise).
TEST_F(IndexTest, TagsEmptyDatabaseSucceedsWithEmptyVector) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    auto got = x->Tags();
    ASSERT_TRUE(got.has_value()) << (got ? "" : got.error().message);
    EXPECT_TRUE(got->empty());
}

// The closed-database coinage covers the discovery surface too.
TEST_F(IndexTest, DiscoveryMethodsAfterCloseCoinage) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    x->Close();
    auto d = x->DiscoverDue(kBase, 32);
    ASSERT_FALSE(d.has_value());
    EXPECT_EQ(d.error().message, "index: database closed");
    auto e = x->EarliestRetry(kBase);
    ASSERT_FALSE(e.has_value());
    EXPECT_EQ(e.error().message, "index: database closed");
    auto t = x->Tags();
    ASSERT_FALSE(t.has_value());
    EXPECT_EQ(t.error().message, "index: database closed");
}

// --- 3.2-R2 informational folds ---------------------------------------------

// The backslash LIKE arm, end to end (3.2-R2 INF-2): EscapeLike doubles
// backslashes, so with ESCAPE '\' the pattern %\\%% demands a literal
// backslash and the decoy note holding a raw '%' stays out. A dropped
// escape would INVERT the result (the pattern would demand a literal
// '%'), which is what makes the pair discriminating.
TEST_F(IndexTest, QLikeBackslashDecoyDiscriminatesTheEscapeArm) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    ASSERT_TRUE(x->Upsert(MkNote("BSH", 0, {"a\\b"})).has_value());
    ASSERT_TRUE(x->Upsert(MkNote("PCNT", 0, {"100% cotton"})).has_value());
    auto res = x->Query(Filters{.now = kBase, .q = "\\"});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->total, 1);
    ASSERT_EQ(res->notes.size(), 1u);
    EXPECT_EQ(res->notes[0].id, "BSH");
}

// The passthrough side and the exact 200/201 flip (3.2-R2 INF-3): at or
// under 200 decoded runes the ORIGINAL bytes survive (invalid included,
// no U+FFFD substitution); at 201 the truncation branch engages and the
// 201st rune is cut before any sanitization sees it.
TEST_F(IndexTest, SnippetPassthroughSideAndFlipBoundary) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    std::string raw;  // 150 ASCII + one invalid byte = 151 runes
    raw.reserve(151);
    for (int i = 0; i < 150; ++i)
        raw += "a";
    raw += "\xff";
    ASSERT_TRUE(x->Upsert(MkNote("PASS", 0, {raw})).has_value());
    std::string exact;  // 199 ASCII + one invalid byte = 200 runes
    exact.reserve(200);
    for (int i = 0; i < 199; ++i)
        exact += "b";
    exact += "\xff";
    ASSERT_TRUE(x->Upsert(MkNote("EXACT", 1, {exact})).has_value());
    std::string over;  // 200 ASCII + one invalid byte = 201 runes
    over.reserve(201);
    for (int i = 0; i < 200; ++i)
        over += "c";
    over += "\xff";
    ASSERT_TRUE(x->Upsert(MkNote("OVER", 2, {over})).has_value());
    auto res = x->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 3);
    for (const auto& s : res->notes) {
        if (s.id == "PASS") {
            EXPECT_EQ(s.snippet, raw);
        }
        if (s.id == "EXACT") {
            EXPECT_EQ(s.snippet, exact);
        }
        if (s.id == "OVER") {
            EXPECT_EQ(s.snippet, std::string(200, 'c'));
        }
    }
}

// Inside the truncation branch a damaged rune re-encodes as U+FFFD
// (3.2-R2 INF-3 companion): 250 decoded runes with an invalid byte at
// position 10 cut to 9 'd' + EF BF BD + 190 'e'.
TEST_F(IndexTest, SnippetTruncationReEncodesDamagedRunes) {
    auto x = OpenIndex();
    ASSERT_TRUE(x != nullptr);
    std::string dmg;
    dmg += std::string(9, 'd');
    dmg += "\xff";  // rune #10, damaged
    dmg += std::string(240, 'e');
    ASSERT_TRUE(x->Upsert(MkNote("DMG", 0, {dmg})).has_value());
    auto res = x->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 1);
    ASSERT_EQ(res->notes.size(), 1u);
    std::string want;
    want += std::string(9, 'd');
    want += "\xef\xbf\xbd";  // U+FFFD
    want += std::string(190, 'e');
    EXPECT_EQ(res->notes[0].snippet, want);
}

}  // namespace
}  // namespace lucien::index