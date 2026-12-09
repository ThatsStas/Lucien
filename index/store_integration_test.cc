// Store-integration tests: the counterparts of internal/index/index_test.go's
// TestStoreMutationPath (:393-439) and TestStoreAll (:451-497) — the two Go
// scenarios that wire a REAL store to a REAL index (NullVCS + frozen clock
// in Go; RecordingVcs + frozen clock here) and assert the derived query
// state tracks every mutation. Slice 3.4 is phase 3's integration proof;
// the differential gate vs Go queries is slice 3.5.
//
// The base clock is 2026-01-01T12:00:00Z (index_test.go:22), the same
// instant the index suite pins.

#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "domain/note.h"
#include "index/index.h"
#include "store/store.h"

namespace lucien::index {
namespace {

namespace fs = std::filesystem;
using Clock  = std::chrono::system_clock;

// 2026-01-01T12:00:00Z, verified against GNU date (index_test.go:22).
constexpr std::int64_t kBaseEpochSec = 1767268800;
const Clock::time_point kBase{std::chrono::seconds(kBaseEpochSec)};

class StoreIntegrationTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-index-it-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    fs::path dir_;
    static inline int next_tag_ = 0;
};

// TestStoreMutationPath (index_test.go:393-439) fixture-for-fixture: a
// real Store mutating through a real Index — create, append, edit,
// delete — each step visible through Query. The clock dances exactly as
// Go's: frozen at base, +1m per mutation, and Edit's base_modified
// pointing at the pre-edit stamp so the concurrency check passes.
TEST_F(StoreIntegrationTest, MutationPathTracksTheRealIndex) {
    auto x = Index::Open(dir_ / "index.sqlite");
    ASSERT_TRUE(x.has_value()) << (x ? "" : x.error().message);
    store::RecordingVcs vcs;
    store::Store s(dir_, vcs, **x);
    Clock::time_point clock = kBase;
    s.SetClock([&clock] { return clock; });
    ASSERT_TRUE(s.Init().has_value());

    store::CreateRequest req;
    req.source_kind = "text";
    req.text        = "hello world";
    req.tags        = {{"greet", "human"}};
    auto created    = s.Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);

    auto res = (*x)->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 1);
    ASSERT_EQ(res->notes.size(), 1u);
    EXPECT_EQ(res->notes[0].id, created->id);
    EXPECT_EQ(res->notes[0].snippet, "hello world");

    clock += std::chrono::minutes(1);
    auto appended = s.AppendText(created->id, "more text");
    ASSERT_TRUE(appended.has_value());
    res = (*x)->Query(Filters{.now = kBase, .q = "more"});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->total, 1);

    clock += std::chrono::minutes(1);
    store::Patch patch;
    patch.state = "todo";
    auto edited = s.Edit(created->id, patch, clock - std::chrono::minutes(1));
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    res = (*x)->Query(Filters{.now = kBase, .states = {"todo"}});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 1);
    EXPECT_NE(res->notes[0].modified, kBase);  // the edit stamped

    ASSERT_TRUE(s.Delete(created->id).has_value());
    res = (*x)->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->total, 0);
}

// TestStoreAll (index_test.go:451-497): All feeds Reindex from files —
// trashed notes stay gone — and a corrupt file is REPORTED without
// blocking the healthy rebuild. Go joins the per-file errors into one
// error value; the C++ AllResult collects them per file ("<filename>:
// <msg>"), so the corruption assertion checks the collected list.
TEST_F(StoreIntegrationTest, AllFeedsReindexAndReportsCorruptFiles) {
    auto x = Index::Open(dir_ / "index.sqlite");
    ASSERT_TRUE(x.has_value()) << (x ? "" : x.error().message);
    store::RecordingVcs vcs;
    store::Store s(dir_, vcs, **x);
    Clock::time_point clock = kBase;
    s.SetClock([&clock] { return clock; });
    ASSERT_TRUE(s.Init().has_value());

    store::CreateRequest one;
    one.source_kind = "text";
    one.text        = "one";
    auto n1         = s.Create(one);
    ASSERT_TRUE(n1.has_value());
    clock += std::chrono::minutes(1);
    store::CreateRequest two;
    two.source_kind = "text";
    two.text        = "two";
    auto n2         = s.Create(two);
    ASSERT_TRUE(n2.has_value());

    // A trashed note must not come back through All.
    ASSERT_TRUE(s.Delete(n2->id).has_value());
    auto all = s.All();
    ASSERT_TRUE(all.has_value());
    ASSERT_TRUE(all->errors.empty());
    ASSERT_EQ(all->notes.size(), 1u);
    EXPECT_EQ(all->notes[0].id, n1->id);

    ASSERT_TRUE((*x)->Reindex(all->notes).has_value());
    auto res = (*x)->Query(Filters{.now = kBase});
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->total, 1);
    EXPECT_EQ(res->notes[0].id, n1->id);

    // A corrupt file must not block the rebuild: All reports it, healthy
    // notes still come through.
    {
        std::ofstream bad(dir_ / "01BAD.json");
        bad << "{not json";
    }
    all = s.All();
    ASSERT_TRUE(all.has_value());
    bool reported = false;
    for (const auto& e : all->errors) {
        if (e.find("01BAD.json") != std::string::npos) {
            reported = true;
        }
    }
    EXPECT_TRUE(reported) << "corrupt file not reported";
    ASSERT_EQ(all->notes.size(), 1u);
    EXPECT_EQ(all->notes[0].id, n1->id);
}

}  // namespace
}  // namespace lucien::index