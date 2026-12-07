// Store tests: the vertical slice of internal/notestore.Store this port
// lands in phase 2 slice 2.2 (store.go ground truth): Init, Create, Read,
// All, the persist side-effect order, the recording doubles, and the
// mutex hardening under concurrent Creates. Ids are NOT deterministic
// (the store draws real entropy like Go's crand.Reader); the tests pin
// structure, ordering and byte contracts instead, the way the Go suite does.

#include "store.h"

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "codec.h"
#include "content_hash.h"
#include "domain/note.h"
#include "ulid/ulid.h"

#include <gtest/gtest.h>

namespace lucien::store {
namespace {

namespace fs = std::filesystem;
using domain::Note;
using Clock = std::chrono::system_clock;

// The frozen clock: 2026-12-06T15:30:44.789Z (the golden-corpus instant
// plus a sub-second fraction, so truncation is observable).
constexpr std::int64_t kFakeEpochSec = 1796571044;

Clock::time_point FakeInstant() {
    return Clock::time_point(
        std::chrono::nanoseconds(kFakeEpochSec * 1000000000LL + 789000000LL));
}

// Truncated fake now: 2026-12-06T15:30:44Z exactly.
Clock::time_point FakeNow() {
    return Clock::time_point(std::chrono::nanoseconds(kFakeEpochSec * 1000000000LL));
}

// Hand-built valid ULIDs for corrupt-file scenarios (26 Crockford chars).
constexpr const char* kUlidA = "01TEST00000000000000000001";
constexpr const char* kUlidB = "01TEST00000000000000000002";
constexpr const char* kUlidC = "01TEST00000000000000000003";

std::vector<std::byte> Bytes(std::string_view s) {
    std::vector<std::byte> v(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        v[i] = static_cast<std::byte>(static_cast<unsigned char>(s[i]));
    }
    return v;
}

void WriteFile(const fs::path& p, std::string_view content) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f),
                       std::istreambuf_iterator<char>());
}

// A schema-valid note with the given id, for hand-placing files.
Note BaseNote(std::string id) {
    Note n;
    n.id = std::move(id);
    n.created = n.modified = n.state_changed_at = FakeNow();
    n.state = "inbox";
    n.source.kind = "text";
    n.processing.step = std::string(domain::StepTag);
    n.processing.status = std::string(domain::StatusPending);
    return n;
}

class StoreTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("lucien-store-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        fs::create_directories(dir_);
        store_ = std::make_unique<Store>(dir_, vcs_, idx_);
        store_->SetClock(FakeInstant);
    }

    void TearDown() override {
        store_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    CreateRequest TextReq(std::string text) {
        CreateRequest req;
        req.source_kind = "text";
        req.text = std::move(text);
        return req;
    }

    fs::path dir_;
    RecordingVcs vcs_;
    RecordingIndex idx_;
    std::unique_ptr<Store> store_;

  private:
    static inline std::size_t next_tag_ = 0;
};

TEST_F(StoreTest, InitCreatesDirsAt0700AndCallsVcs) {
    ASSERT_TRUE(store_->Init().has_value());
    auto perms_of = [](const fs::path& p) {
        return fs::status(p).permissions();
    };
    auto is_private = [](fs::perms p) {
        return (p & fs::perms::owner_all) == fs::perms::owner_all &&
               (p & (fs::perms::group_read | fs::perms::group_write |
                     fs::perms::group_exec | fs::perms::others_read |
                     fs::perms::others_write | fs::perms::others_exec)) ==
                   fs::perms::none;
    };
    EXPECT_TRUE(is_private(perms_of(dir_)));
    EXPECT_TRUE(is_private(perms_of(dir_ / ".trash")));
    EXPECT_EQ(vcs_.Inits(), 1);
    // Disclosure 7's reset half: a LOOSENED pre-existing mode is
    // re-pinned by the next Init (Go's MkdirAll would preserve it).
    std::filesystem::permissions(
        dir_,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
            std::filesystem::perms::owner_exec | std::filesystem::perms::group_read,
        std::filesystem::perm_options::replace);
    // Idempotent re-Init, like the Go boot path.
    ASSERT_TRUE(store_->Init().has_value());
    EXPECT_EQ(vcs_.Inits(), 2);
    EXPECT_TRUE(is_private(perms_of(dir_)));
}

TEST_F(StoreTest, InitCreatesMissingAncestorsAt0700LikeMkdirAll) {
    // Go's MkdirAll(0o700) creates the leaf AND every missing ancestor
    // at 0o700; std's create_directories gives intermediate levels the
    // process-default mode instead, leaking the chain above the notes
    // directory. Pin the whole chain, and leave existing levels alone
    // (MkdirAll does not touch them; only the leaf pin is the disclosed
    // hardening, and it applies to the notes/trash directories only).
    const auto root_perms_before = fs::status(dir_).permissions();
    const auto deep = dir_ / "anc-one" / "anc-two" / "notes";
    RecordingVcs vcs2;
    RecordingIndex idx2;
    Store deep_store(deep, vcs2, idx2);
    deep_store.SetClock(FakeInstant);
    ASSERT_TRUE(deep_store.Init().has_value());
    auto is_private = [](fs::perms p) {
        return (p & fs::perms::owner_all) == fs::perms::owner_all &&
               (p & (fs::perms::group_read | fs::perms::group_write |
                     fs::perms::group_exec | fs::perms::others_read |
                     fs::perms::others_write | fs::perms::others_exec)) ==
                   fs::perms::none;
    };
    EXPECT_TRUE(is_private(fs::status(dir_ / "anc-one").permissions()))
        << "ancestor one must be owner-only";
    EXPECT_TRUE(
        is_private(fs::status(dir_ / "anc-one" / "anc-two").permissions()))
        << "ancestor two must be owner-only";
    EXPECT_TRUE(is_private(fs::status(deep).permissions()));
    EXPECT_TRUE(is_private(fs::status(deep / ".trash").permissions()));
    EXPECT_EQ(vcs2.Inits(), 1);
    EXPECT_EQ(fs::status(dir_).permissions(), root_perms_before)
        << "existing levels keep their modes, as MkdirAll leaves them";
}

TEST_F(StoreTest, CreateTextWritesFileMatchingSerialization) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto created = store_->Create(TextReq("hello store"));
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const auto id = ulid::Parse(created->id);
    ASSERT_TRUE(id.has_value()) << "returned id is not a valid ULID";
    const auto path = dir_ / (created->id + ".json");
    ASSERT_TRUE(fs::exists(path));
    EXPECT_EQ(ReadFile(path), SerializeNote(*created));
}

TEST_F(StoreTest, CreatePopulatesFieldsPerStoreGo) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto created = store_->Create(TextReq("populate me"));
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const Note& n = *created;
    EXPECT_EQ(n.created, FakeNow());
    EXPECT_EQ(n.modified, FakeNow());
    EXPECT_EQ(n.state_changed_at, FakeNow());
    EXPECT_EQ(n.state, "inbox");
    ASSERT_EQ(n.entries.size(), 1u);
    EXPECT_EQ(n.entries[0].id, 1);
    EXPECT_EQ(n.entries[0].ts, FakeNow());
    EXPECT_EQ(n.entries[0].kind, "text");
    EXPECT_EQ(n.entries[0].text, "populate me");
    EXPECT_EQ(n.processing.step, domain::FirstStep("text"));
    EXPECT_EQ(n.processing.step, "tag");
    EXPECT_EQ(n.processing.status, "pending");
    EXPECT_EQ(n.processing.retry_count, 0);
    EXPECT_FALSE(n.processing.next_retry_at.has_value());
    EXPECT_FALSE(n.processing.last_error.has_value());
    EXPECT_EQ(n.dedup.content_hash, ContentHash(n.entries));
    EXPECT_TRUE(n.dedup.resaved.empty());
    EXPECT_FALSE(n.remind_at.has_value());
    EXPECT_FALSE(n.defer_until.has_value());
    // The frozen clock's sub-second fraction never reaches the file.
    const std::string file = ReadFile(dir_ / (n.id + ".json"));
    EXPECT_NE(file.find("\"created\": \"2026-12-06T15:30:44Z\""), std::string::npos);
    EXPECT_EQ(file.find('.'), std::string::npos);  // no fraction anywhere
}

TEST_F(StoreTest, MonotonicIdsWithinFrozenMilliseconds) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto first = store_->Create(TextReq("first"));
    const auto second = store_->Create(TextReq("second"));
    ASSERT_TRUE(first.has_value()) << (first ? "" : first.error().message);
    ASSERT_TRUE(second.has_value()) << (second ? "" : second.error().message);
    // Same frozen millisecond: monotonic entropy forces id2 > id1.
    EXPECT_GT(second->id, first->id);
}

TEST_F(StoreTest, ValidationGatesMirrorGoMessages) {
    ASSERT_TRUE(store_->Init().has_value());

    auto req = TextReq("x");
    req.priority = 20;
    auto r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "priority 20 outside -20..19");

    req = TextReq("x");
    req.state = "bogus";
    r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid state \"bogus\"");

    req = TextReq("x");
    req.source_kind = "bogus";
    r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid source kind \"bogus\"");

    req = TextReq("   ");
    r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "text note requires non-empty text");
}

TEST_F(StoreTest, AudioFlowWritesBufferBeforeJsonAndRecordsCommit) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("RIFF....fake-audio-payload");
    req.audio_ext = ".M4A";
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const Note& n = *created;
    EXPECT_EQ(n.source.kind, "audio");
    EXPECT_EQ(n.processing.step, "transcribe");
    EXPECT_TRUE(n.entries.empty());
    EXPECT_EQ(n.dedup.content_hash, ContentHash(n.entries));
    // Normalised extension, buffer written with the exact bytes.
    const auto buf = dir_ / (n.id + ".1.m4a");
    ASSERT_TRUE(fs::exists(buf));
    EXPECT_EQ(ReadFile(buf), "RIFF....fake-audio-payload");
    // Commit contract: both paths, "add note <id>".
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 1u);
    EXPECT_EQ(commits[0].message, "add note " + n.id);
    ASSERT_EQ(commits[0].paths.size(), 2u);
    EXPECT_EQ(commits[0].paths[0], n.id + ".json");
    EXPECT_EQ(commits[0].paths[1], n.id + ".1.m4a");
}

TEST_F(StoreTest, AudioExtensionNormalizationAndGates) {
    ASSERT_TRUE(store_->Init().has_value());

    // Uppercase, no dot: normalised to "flac".
    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("x");
    req.audio_ext = "FLAC";
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (created->id + ".1.flac")));

    // Bad extension: UnsupportedAudio with the normalised ext quoted.
    req = CreateRequest{};
    req.source_kind = "audio";
    req.audio = Bytes("x");
    req.audio_ext = "txt";
    auto r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::UnsupportedAudio);
    EXPECT_EQ(r.error().message, "unsupported audio format: \"txt\"");

    // Missing audio data: Validation.
    req = CreateRequest{};
    req.source_kind = "audio";
    req.audio_ext = "m4a";
    r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "audio note requires audio data");

    // The inverse of the disclosed trim divergence: an NBSP-padded
    // extension is rejected HERE, where Go's Unicode-aware trim would
    // normalise it to "m4a" and accept (store.cc discloses).
    req = CreateRequest{};
    req.source_kind = "audio";
    req.audio = Bytes("x");
    req.audio_ext = "m4a\xc2\xa0";
    r = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::UnsupportedAudio);
}

TEST_F(StoreTest, ExoticWhitespaceTextIsAcceptedPerDisclosure) {
    // Pins the disclosed ruling-3 behaviour: the ASCII-only trim accepts
    // a text consisting solely of non-ASCII Unicode whitespace, where
    // Go's strings.TrimSpace would reject it (store.cc discloses).
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "text";
    req.text = "\xc2\xa0\xc2\xa0";  // two NBSPs
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    EXPECT_EQ(created->entries[0].text, req.text);
}

TEST_F(StoreTest, AllReportsDirectoryLevelFailureAsUnexpected) {
    // Ruling 6's other half: an unreadable notes dir surfaces as the
    // expected's unexpected, not as a collected per-file error.
    Store ghost(dir_ / "does-not-exist", vcs_, idx_);
    const auto result = ghost.All();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, StoreErrorKind::Io);
}

TEST_F(StoreTest, ReadRoundTripsCreatedNote) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto created = store_->Create(TextReq("round trip"));
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const auto back = store_->Read(created->id);
    ASSERT_TRUE(back.has_value()) << (back ? "" : back.error().message);
    EXPECT_EQ(back->id, created->id);
    EXPECT_EQ(SerializeNote(*back), SerializeNote(*created));
}

TEST_F(StoreTest, ReadRejectsTraversalIds) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto r = store_->Read("../../etc/passwd");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(r.error().message, "note not found: ../../etc/passwd");
}

TEST_F(StoreTest, ReadMissingButValidUlidIsNotFound) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto r = store_->Read(kUlidC);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(r.error().message, std::string("note not found: ") + kUlidC);
}

TEST_F(StoreTest, ReadFlagsCorruptFilesInGoShapedWay) {
    ASSERT_TRUE(store_->Init().has_value());

    // Garbage JSON.
    WriteFile(dir_ / (std::string(kUlidA) + ".json"), "{bad json");
    auto r = store_->Read(kUlidA);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Corrupt);
    EXPECT_EQ(r.error().message.rfind(
                  std::string("corrupt note file: ") + kUlidA + ": codec: parse:", 0),
              0u);

    // Valid document whose id field disagrees with the filename.
    Note mismatched = BaseNote(kUlidB);
    WriteFile(dir_ / (std::string(kUlidA) + ".json"), SerializeNote(mismatched));
    r = store_->Read(kUlidA);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Corrupt);
    EXPECT_EQ(r.error().message,
              std::string("corrupt note file: ") + kUlidA +
                  ": id field is \"" + kUlidB + "\"");

    // Schema-violating value (priority outside -20..19).
    Note bad_priority = BaseNote(kUlidA);
    bad_priority.priority = 99;
    WriteFile(dir_ / (std::string(kUlidA) + ".json"), SerializeNote(bad_priority));
    r = store_->Read(kUlidA);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Corrupt);
    EXPECT_EQ(r.error().message,
              std::string("corrupt note file: ") + kUlidA +
                  ": priority 99 outside -20..19");
}

TEST_F(StoreTest, AllReturnsSortedNotesAndCollectsPerFileErrors) {
    ASSERT_TRUE(store_->Init().has_value());
    std::vector<std::string> ids;
    for (const char* text : {"alpha", "bravo", "charlie"}) {
        const auto created = store_->Create(TextReq(text));
        ASSERT_TRUE(created.has_value())
            << (created ? "" : created.error().message);
        ids.push_back(created->id);
    }
    // One corrupt note, one dotfile, one directory, one non-json file.
    WriteFile(dir_ / (std::string(kUlidB) + ".json"), "{broken");
    WriteFile(dir_ / ".hidden.json", "{}");
    fs::create_directories(dir_ / "subdir.json");
    WriteFile(dir_ / "readme.txt", "not a note");

    const auto result = store_->All();
    ASSERT_TRUE(result.has_value()) << (result ? "" : result.error().message);
    ASSERT_EQ(result->notes.size(), 3u);
    // Creation order == ULID order (monotonic ids under a frozen clock).
    EXPECT_EQ(result->notes[0].id, ids[0]);
    EXPECT_EQ(result->notes[1].id, ids[1]);
    EXPECT_EQ(result->notes[2].id, ids[2]);
    ASSERT_EQ(result->errors.size(), 1u);
    EXPECT_EQ(result->errors[0].rfind(
                  std::string(kUlidB) + ".json: corrupt note file:", 0),
              0u);
}

TEST_F(StoreTest, WorkerWakeFiresOncePerCreate) {
    ASSERT_TRUE(store_->Init().has_value());
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });
    const auto created = store_->Create(TextReq("wake me"));
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    EXPECT_EQ(wakes, 1);
}

TEST_F(StoreTest, RecordingDoublesCaptureThePersistContract) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto created = store_->Create(TextReq("contract"));
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const auto& upserts = idx_.Upserts();
    ASSERT_EQ(upserts.size(), 1u);
    EXPECT_EQ(SerializeNote(upserts[0]), SerializeNote(*created));
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 1u);
    ASSERT_EQ(commits[0].paths.size(), 1u);
    EXPECT_EQ(commits[0].paths[0], created->id + ".json");
    EXPECT_EQ(commits[0].message, "add note " + created->id);
}

// A double whose Upsert always fails: pins the persist failure branches
// the happy-path doubles cannot observe — the "index upsert: " wrap, the
// error propagation, and the audio rollback removes.
class FaultIndex final : public Index {
  public:
    std::expected<void, StoreError> Upsert(const domain::Note&) override {
        return std::unexpected(StoreError{StoreErrorKind::Io, "simulated"});
    }
    std::expected<void, StoreError> Remove(const std::string&) override {
        return std::unexpected(StoreError{StoreErrorKind::Io, "simulated"});
    }
};

TEST_F(StoreTest, PersistFailureWrapsPropagatesAndRollsBackAudio) {
    ASSERT_TRUE(store_->Init().has_value());
    FaultIndex faulty;
    Store failing(dir_, vcs_, faulty);
    failing.SetClock(FakeInstant);

    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("payload");
    req.audio_ext = "m4a";
    const auto created = failing.Create(req);
    ASSERT_FALSE(created.has_value());
    // The wrap mirrors store.go:674's "index upsert: %w".
    EXPECT_EQ(created.error().message, "index upsert: simulated");

    // Dual rollback (store.go:178-181): buffer AND note file both gone.
    for (auto& e : fs::directory_iterator(dir_)) {
        const auto name = e.path().filename().string();
        EXPECT_FALSE(name.ends_with(".json")) << name;
        EXPECT_FALSE(name.ends_with(".1.m4a")) << name;
    }
    // The commit never ran: persist failed before the vcs step.
    EXPECT_EQ(vcs_.Commits().size(), 0u);
}

TEST_F(StoreTest, ConcurrentCreatesStayDistinctAndReadable) {
    ASSERT_TRUE(store_->Init().has_value());
    constexpr int kThreads = 8;
    constexpr int kPerThread = 5;
    std::vector<std::thread> pool;
    std::vector<std::vector<std::string>> per_thread(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([&per_thread, t, this] {
            for (int i = 0; i < kPerThread; ++i) {
                auto created =
                    store_->Create(TextReq("thread " + std::to_string(t) +
                                           " iteration " + std::to_string(i)));
                EXPECT_TRUE(created.has_value())
                    << (created ? "" : created.error().message);
                if (created.has_value()) {
                    per_thread[t].push_back(created->id);
                }
            }
        });
    }
    for (auto& th : pool) th.join();

    std::set<std::string> all_ids;
    for (auto& ids : per_thread) {
        for (const auto& id : ids) all_ids.insert(id);
    }
    EXPECT_EQ(all_ids.size(), static_cast<std::size_t>(kThreads * kPerThread));
    for (const auto& id : all_ids) {
        EXPECT_TRUE(fs::exists(dir_ / (id + ".json"))) << id;
        const auto back = store_->Read(id);
        EXPECT_TRUE(back.has_value()) << (back ? "" : back.error().message);
    }
}

TEST_F(StoreTest, RemindAtTruncatesToWholeSeconds) {
    ASSERT_TRUE(store_->Init().has_value());
    auto req = TextReq("remind me");
    // Fake now + 500ms == 15:30:45.289Z; truncation floors to 15:30:45Z.
    req.remind_at = FakeInstant() + std::chrono::milliseconds(500);
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    ASSERT_TRUE(created->remind_at.has_value());
    EXPECT_EQ(*created->remind_at, FakeNow() + std::chrono::seconds(1));
    const std::string file = ReadFile(dir_ / (created->id + ".json"));
    EXPECT_NE(file.find("\"remind_at\": \"2026-12-06T15:30:45Z\""),
              std::string::npos);
}

}  // namespace
}  // namespace lucien::store
