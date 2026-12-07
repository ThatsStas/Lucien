// Git executor + logging tests: the counterpart of git_test.go (301
// lines). The VCS seam is tested against a REAL git repository, one
// fresh repo per test (git_test.go:15-17), plus the store's log lines
// that land with the executor (the deferral ruling lifts here).
//
// The frozen clock is 2026-02-01T09:00:00Z (git_test.go's `now`),
// advanced a minute between mutations so every commit carries distinct
// file content.

#include "store/git.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "domain/note.h"
#include "log/log.h"
#include "store/store.h"

#include <gtest/gtest.h>

namespace lucien::store {
namespace {

namespace fs = std::filesystem;
using domain::Note;
using Clock = std::chrono::system_clock;
using log::Level;

// 2026-02-01T09:00:00Z, verified against GNU date.
constexpr std::int64_t kGitEpochSec = 1769936400;

// SpyLogger: the logCap counterpart (git_test.go:191-226) — a
// thread-safe sink capturing (level, message) pairs.
class SpyLogger final : public log::Logger {
  public:
    void Log(Level level, std::string_view message) override {
        std::lock_guard lock(mu_);
        lines_.emplace_back(level, std::string(message));
    }
    std::vector<std::pair<Level, std::string>> Containing(
        std::string_view sub) const {
        std::lock_guard lock(mu_);
        std::vector<std::pair<Level, std::string>> out;
        for (const auto& entry : lines_) {
            if (entry.second.find(sub) != std::string::npos) {
                out.push_back(entry);
            }
        }
        return out;
    }
    int CountLevel(Level lvl) const {
        std::lock_guard lock(mu_);
        int n = 0;
        for (const auto& entry : lines_) {
            if (entry.first == lvl) ++n;
        }
        return n;
    }
    void Clear() {
        std::lock_guard lock(mu_);
        lines_.clear();
    }

  private:
    mutable std::mutex mu_;
    std::vector<std::pair<Level, std::string>> lines_;
};

void WriteFile(const fs::path& p, std::string_view content) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::vector<std::byte> Bytes(std::string_view s) {
    std::vector<std::byte> v(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        v[i] = static_cast<std::byte>(static_cast<unsigned char>(s[i]));
    }
    return v;
}

std::vector<std::string> SplitLines(const std::string& s) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    size_t pos = 0;
    while (true) {
        const auto nl = s.find('\n', pos);
        if (nl == std::string::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        out.push_back(s.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return out;
}

std::string Trimmed(std::string s) {
    const char* ws = " \t\n\v\f\r";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

// gitOut (git_test.go:30-38): run git for ASSERTIONS, fail the test on
// a git error. Popover-free: the fixture dirs never carry spaces.
// (ASSERT macros are banned in non-void functions, so the popen failure
// is an EXPECT plus a graceful empty return.)
std::string GitOut(const fs::path& dir,
                   const std::vector<std::string>& args) {
    std::string cmd = "git -C " + dir.string();
    for (const auto& a : args) cmd += " " + a;
    cmd += " 2>&1";
    std::string out;
    FILE* f = ::popen(cmd.c_str(), "r");
    EXPECT_TRUE(f != nullptr) << cmd;
    if (f == nullptr) return "";
    char buf[4096];
    while (::fgets(buf, sizeof buf, f) != nullptr) {
        out.append(buf);
    }
    const int rc = ::pclose(f);
    EXPECT_EQ(rc, 0) << cmd << " failed: " << out;
    return Trimmed(out);
}

// subjects (git_test.go:40-47): commit subjects, newest first.
std::vector<std::string> Subjects(const fs::path& dir) {
    return SplitLines(GitOut(dir, {"log", "--format=%s"}));
}

class GitTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-git-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // gitStore (git_test.go:18-28): a Store backed by a REAL git repo
    // with the frozen clock. The spy logger is optional (some tests
    // drive the default logger).
    void Build(bool with_spy = true) {
        now_ = Clock::time_point(std::chrono::seconds(kGitEpochSec));
        if (with_spy) {
            spy_ = std::make_shared<SpyLogger>();
            auto as_logger = std::static_pointer_cast<log::Logger>(spy_);
            git_ = std::make_shared<Git>(dir_, as_logger);
            store_ = std::make_unique<Store>(dir_, *git_, idx_, as_logger);
        } else {
            git_ = std::make_shared<Git>(dir_, nullptr);
            store_ = std::make_unique<Store>(dir_, *git_, idx_, nullptr);
        }
        store_->SetClock([this] { return now_; });
        EXPECT_TRUE(store_->Init().has_value());
    }

    void Advance(long long secs) {
        now_ += std::chrono::seconds(secs);
    }

    CreateRequest TextReq(std::string text) {
        CreateRequest req;
        req.source_kind = "text";
        req.text = std::move(text);
        return req;
    }

    fs::path dir_;
    RecordingIndex idx_;
    std::shared_ptr<SpyLogger> spy_;
    std::shared_ptr<Git> git_;
    std::unique_ptr<Store> store_;
    Clock::time_point now_{};

  private:
    static inline std::size_t next_tag_ = 0;
};

TEST_F(GitTest, InitCreatesRepoOnMainAndReinitKeepsHistory) {
    Build();
    EXPECT_EQ(GitOut(dir_, {"symbolic-ref", "--short", "HEAD"}), "main");
    const auto n = store_->Create(TextReq("kept"));
    ASSERT_TRUE(n.has_value()) << (n ? "" : n.error().message);

    // Second Init (backend restart) must not re-init or wipe history.
    Git git2(dir_, nullptr);
    RecordingIndex idx2;
    Store s2(dir_, git2, idx2, nullptr);
    EXPECT_TRUE(s2.Init().has_value());
    EXPECT_EQ(Subjects(dir_),
              (std::vector<std::string>{"add note " + n->id}));
}

TEST_F(GitTest, CommitPerMutationAndLogGrep) {
    Build();
    const auto n1 = store_->Create(TextReq("first note"));
    ASSERT_TRUE(n1.has_value()) << (n1 ? "" : n1.error().message);
    Advance(60);
    const auto n2 = store_->Create(TextReq("second note"));
    ASSERT_TRUE(n2.has_value()) << (n2 ? "" : n2.error().message);

    const std::vector<std::string> want{
        "add note " + n2->id, "add note " + n1->id};
    EXPECT_EQ(Subjects(dir_), want);

    // DESIGN 10: git log --grep <id> reconstructs one note's life.
    EXPECT_TRUE(store_->AppendText(n1->id, "more").has_value());
    const auto cur = store_->Read(n1->id);
    ASSERT_TRUE(cur.has_value()) << (cur ? "" : cur.error().message);
    Advance(60);
    Patch p;
    p.state = "todo";
    EXPECT_TRUE(store_->Edit(n1->id, p, cur->modified).has_value());
    EXPECT_TRUE(store_->Delete(n2->id).has_value());

    const std::string grep =
        GitOut(dir_, {"log", "--format=%s", "--grep", n1->id});
    const std::string want_n1 = "state " + n1->id + " todo\nappend " +
                                n1->id + "\nadd note " + n1->id;
    EXPECT_EQ(grep, want_n1);
}

TEST_F(GitTest, ClaimAndFailureProduceNoCommitsContentCommitsDo) {
    Build();
    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("A");
    req.audio_ext = "m4a";
    const auto n = store_->Create(req);
    ASSERT_TRUE(n.has_value()) << (n ? "" : n.error().message);
    const auto before = Subjects(dir_);

    // Claim: file changed on disk, but NOT committed (DESIGN 10: claims
    // ride along into the next content commit).
    EXPECT_TRUE(store_->Claim(n->id).has_value());
    EXPECT_EQ(Subjects(dir_), before);

    // Retry bookkeeping likewise stays out of history (DESIGN 10).
    Advance(60);
    const auto failed = store_->FailStep(
        n->id, "transcribe", 1,
        now_ + std::chrono::minutes(1), "endpoint down");
    ASSERT_TRUE(failed.has_value())
        << (failed ? "" : failed.error().message);
    EXPECT_EQ(Subjects(dir_), before);

    // The content mutation commits, and the claim plus bookkeeping ride
    // along into it: working tree ends clean.
    EXPECT_TRUE(store_->Claim(n->id).has_value());
    const auto done = store_->CompleteStep(
        n->id, "transcribe",
        [](Note& nn) {
            nn.entries.push_back(
                domain::Entry{1, {}, "transcript", "hello"});
        },
        "transcribe " + n->id);
    ASSERT_TRUE(done.has_value())
        << (done ? "" : done.error().message);
    const auto subs = Subjects(dir_);
    ASSERT_FALSE(subs.empty());
    EXPECT_EQ(subs[0], "transcribe " + n->id);
    EXPECT_EQ(GitOut(dir_, {"status", "--porcelain"}), "");
}

TEST_F(GitTest, DeleteStagesBothSidesOfMove) {
    Build();
    const auto n = store_->Create(TextReq("doomed"));
    ASSERT_TRUE(n.has_value()) << (n ? "" : n.error().message);
    EXPECT_TRUE(store_->Delete(n->id).has_value());

    const std::string files = GitOut(dir_, {"ls-files"});
    EXPECT_NE(files.find(".trash/" + n->id + ".json"),
              std::string::npos)
        << "trash copy not tracked:\n" << files;
    for (const auto& line : SplitLines(files)) {
        EXPECT_NE(line, n->id + ".json")
            << "original still tracked:\n" << files;
    }
    EXPECT_EQ(GitOut(dir_, {"status", "--porcelain"}), "");
}

TEST_F(GitTest, NoOpEditCreatesNoCommit) {
    Build();
    const auto n = store_->Create(TextReq("x"));
    ASSERT_TRUE(n.has_value()) << (n ? "" : n.error().message);
    const auto before = Subjects(dir_);

    // Same value back: accepted, but history stays content history (10).
    Patch p;
    p.priority = 0;
    EXPECT_TRUE(store_->Edit(n->id, p, n->modified).has_value());
    EXPECT_EQ(Subjects(dir_), before);

    // And the file on disk kept its modified stamp (no silent bump).
    const auto after = store_->Read(n->id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->modified, n->modified);
}

TEST_F(GitTest, InitLoggedExactlyOnceOnCreation) {
    // A fresh dir without .git: creation logs ONE INFO line; a restart
    // over the existing repo stays silent (nothing was created).
    auto spy = std::make_shared<SpyLogger>();
    Git g(dir_, spy);
    EXPECT_TRUE(g.Init().has_value());
    auto lines = spy->Containing("notes repo initialized");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].first, Level::Info);
    EXPECT_TRUE(g.Init().has_value());
    EXPECT_EQ(spy->Containing("notes repo initialized").size(), 1u);
}

TEST_F(GitTest, InitFailureLoggedAsError) {
    // git init over a PLAIN FILE fails: one ERROR line, the error out.
    const fs::path blocked = dir_ / "blocked";
    WriteFile(blocked, "not a dir");
    auto spy = std::make_shared<SpyLogger>();
    Git g(blocked, spy);
    EXPECT_FALSE(g.Init().has_value());
    auto lines = spy->Containing("git init failed");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].first, Level::Error);
}

TEST_F(GitTest, InitProceedsPastUnstatableDirsLikeGoOsStat) {
    // git.go:44-47 parity: ANY os.Stat error means "not a repo,
    // proceed to init". Here the error is EACCES: the parent directory
    // is chmod-000, so stat-ing <notes>/.git cannot even traverse.
    // fs::exists' error_code overload must swallow it (the throwing
    // overload raises filesystem_error out of an expected-speaking
    // Init). Pin: no exception escapes, git init is attempted, fails
    // loud with exactly one ERROR line. EXPECT-only throughout so the
    // chmod restoration below always runs for TearDown.
    const fs::path outer = dir_ / "outer";
    const fs::path notes = outer / "notes";
    fs::create_directories(notes);
    EXPECT_EQ(::chmod(outer.c_str(), 0), 0);

    auto spy = std::make_shared<SpyLogger>();
    Git g(notes, spy);
    const auto r = g.Init();  // must NOT throw
    EXPECT_FALSE(r.has_value());
    auto lines = spy->Containing("git init failed");
    EXPECT_EQ(lines.size(), 1u);
    if (!lines.empty()) {
        EXPECT_EQ(lines[0].first, Level::Error);
    }

    // Restore access so TearDown can remove the tree.
    EXPECT_EQ(::chmod(outer.c_str(), 0755), 0);
}

TEST_F(GitTest, CommitFailureNoOpAndMechanics) {
    auto spy = std::make_shared<SpyLogger>();
    Git g(dir_, spy);
    ASSERT_TRUE(g.Init().has_value());
    WriteFile(dir_ / "a.json", "{\"id\":\"a\"}");
    ASSERT_TRUE(g.CommitPaths({"a.json"}, "add a").has_value());

    // Success mechanics are debug-only: the git invocation is visible,
    // no ERROR anywhere.
    EXPECT_FALSE(spy->Containing("git command").empty());
    EXPECT_EQ(spy->CountLevel(Level::Error), 0);

    // No-op commit: skipped quietly (debug), never an ERROR.
    spy->Clear();
    ASSERT_TRUE(g.CommitPaths({"a.json"}, "add a").has_value());
    auto skipped = spy->Containing("git commit skipped");
    ASSERT_EQ(skipped.size(), 1u);
    EXPECT_EQ(skipped[0].first, Level::Debug);
    EXPECT_EQ(spy->CountLevel(Level::Error), 0);

    // Real failure: staging a path outside the repo fails LOUD.
    spy->Clear();
    EXPECT_FALSE(g.CommitPaths({"../escape"}, "bad").has_value());
    auto add_lines = spy->Containing("git add failed");
    ASSERT_EQ(add_lines.size(), 1u);
    EXPECT_EQ(add_lines[0].first, Level::Error);
}

TEST_F(GitTest, StoreLogLinesMirrorTheGoOriginals) {
    // No real repo needed: the store's log lines fire on persist's
    // commit path regardless of the VCS implementation.
    auto spy = std::make_shared<SpyLogger>();
    RecordingVcs vcs;
    now_ = Clock::time_point(std::chrono::seconds(kGitEpochSec));
    Store s(dir_, vcs, idx_, spy);
    s.SetClock([this] { return now_; });

    const auto n = s.Create(TextReq("hello"));
    ASSERT_TRUE(n.has_value()) << (n ? "" : n.error().message);

    // "note committed" fires via persist's commit path (store.go:680).
    auto committed = spy->Containing("note committed");
    ASSERT_EQ(committed.size(), 1u);
    EXPECT_EQ(committed[0].first, Level::Info);
    EXPECT_NE(committed[0].second.find("id=" + n->id),
              std::string::npos);
    EXPECT_NE(committed[0].second.find("commit=add note " + n->id),
              std::string::npos);

    // Claim logs "note claimed" (store.go:441).
    spy->Clear();
    EXPECT_TRUE(s.Claim(n->id).has_value());
    auto claimed = spy->Containing("note claimed");
    ASSERT_EQ(claimed.size(), 1u);
    EXPECT_EQ(claimed[0].first, Level::Info);
    EXPECT_NE(claimed[0].second.find("step=tag"), std::string::npos);

    // ResetToPending logs "note re-armed after boot" (store.go:617).
    // Done HERE, while the note is running: after the permanent fail
    // below the note is FAILED, and Claim legitimately rejects it (the
    // pending-only gate), so a later re-claim is illegal.
    spy->Clear();
    const auto rearmed = s.ResetToPending(n->id);
    ASSERT_TRUE(rearmed.has_value())
        << (rearmed ? "" : rearmed.error().message);
    auto boot = spy->Containing("note re-armed after boot");
    ASSERT_EQ(boot.size(), 1u);
    EXPECT_EQ(boot[0].first, Level::Info);

    // FailStep demands running: re-claim after the reset.
    EXPECT_TRUE(s.Claim(n->id).has_value());

    // FailStep with a retry time: Info "step failed, retry scheduled"
    // (store.go:506-507), attempt/next_retry_at/err all present.
    spy->Clear();
    const auto sched = s.FailStep(n->id, "tag", 2,
                                  now_ + std::chrono::minutes(5),
                                  "endpoint down");
    ASSERT_TRUE(sched.has_value())
        << (sched ? "" : sched.error().message);
    auto scheduled = spy->Containing("step failed, retry scheduled");
    ASSERT_EQ(scheduled.size(), 1u);
    EXPECT_EQ(scheduled[0].first, Level::Info);
    EXPECT_NE(scheduled[0].second.find("attempt=2"), std::string::npos);
    EXPECT_NE(scheduled[0].second.find("next_retry_at="),
              std::string::npos);
    EXPECT_NE(scheduled[0].second.find("err=endpoint down"),
              std::string::npos);

    // FailStep permanent: Warn "step failed permanently" (store.go:
    // 509-510) — note Go's attribute RENAMES attempt to attempts.
    EXPECT_TRUE(s.Claim(n->id).has_value());
    spy->Clear();
    const auto perm = s.FailStep(n->id, "tag", 3, std::nullopt, "dead");
    ASSERT_TRUE(perm.has_value()) << (perm ? "" : perm.error().message);
    auto permanent = spy->Containing("step failed permanently");
    ASSERT_EQ(permanent.size(), 1u);
    EXPECT_EQ(permanent[0].first, Level::Warn);
    EXPECT_NE(permanent[0].second.find("attempts=3"), std::string::npos);
    EXPECT_EQ(permanent[0].second.find("attempt=3"), std::string::npos)
        << "the permanent branch says attempts, not attempt";

    // Delete commits VIA THE VCS DIRECTLY, bypassing persist: no
    // "note committed" line for it (store.go:418). Same for
    // DeleteBuffers (store.go:596).
    spy->Clear();
    EXPECT_TRUE(s.Delete(n->id).has_value());
    EXPECT_TRUE(spy->Containing("note committed").empty());
}

TEST(DefaultLoggerSmoke, DefaultLoggerExists) {
    // The nullptr-logger path resolves to the spdlog-backed default;
    // constructing through it must not throw or crash.
    EXPECT_NE(log::Default(), nullptr);
}

}  // namespace
}  // namespace lucien::store