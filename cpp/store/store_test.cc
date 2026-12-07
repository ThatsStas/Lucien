// Store tests: the vertical slices of internal/notestore.Store this port
// lands in phase 2 (store.go ground truth): slice 2.2 brought Init, Create,
// Read, All, the persist side-effect order, the recording doubles, and the
// mutex hardening under concurrent Creates; slice 2.3 adds the append
// family (AppendText/AppendAudio, buffer numbering, the transcription
// gate). Ids are NOT deterministic (the store draws real entropy like Go's
// crand.Reader); the tests pin structure, ordering and byte contracts
// instead, the way the Go suite does.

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

// ---------------------------------------------------------------------------
// Slice 2.3: the append family (store.go:221-275, 733-751, 753-761,
// 788-794). Frozen clock throughout, so "modified == FakeNow()" pins the
// stamp rather than measuring elapsed time.
// ---------------------------------------------------------------------------

TEST_F(StoreTest, AppendTextAddsEntryResetProcessingToEmbedPendingAndPinsCommitContract) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    const auto appended = store_->AppendText(id, "second");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    const Note& n = *appended;

    // Entry appended with the next id, frozen ts, kind text (store.go:233).
    ASSERT_EQ(n.entries.size(), 2u);
    EXPECT_EQ(n.entries[1].id, 2);
    EXPECT_EQ(n.entries[1].ts, FakeNow());
    EXPECT_EQ(n.entries[1].kind, "text");
    EXPECT_EQ(n.entries[1].text, "second");

    // Chain re-entry at embed/pending, unconditional reset (store.go:234).
    EXPECT_EQ(n.processing.step, std::string(domain::StepEmbed));
    EXPECT_EQ(n.processing.status, std::string(domain::StatusPending));

    // Hash recomputed over ALL entries (store.go:235); modified bumps while
    // created/state_changed_at stay (store.go:236).
    EXPECT_EQ(n.dedup.content_hash, ContentHash(n.entries));
    EXPECT_EQ(n.modified, FakeNow());
    EXPECT_EQ(n.created, seed->created);
    EXPECT_EQ(n.state_changed_at, seed->state_changed_at);

    // Persist contract: one commit "append <id>" over the JSON only.
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "append " + id);
    ASSERT_EQ(commits[1].paths.size(), 1u);
    EXPECT_EQ(commits[1].paths[0], id + ".json");
    const auto& upserts = idx_.Upserts();
    ASSERT_EQ(upserts.size(), 2u);
    EXPECT_EQ(SerializeNote(upserts[1]), SerializeNote(n));
    EXPECT_EQ(wakes, 1);

    // And the file on disk is the appended note.
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), SerializeNote(n));
}

TEST_F(StoreTest, AppendTextGateOrderBlankTextBeatsMissingNote) {
    ASSERT_TRUE(store_->Init().has_value());
    // The blank-text gate runs BEFORE the lookup (store.go:222-225): an
    // unknown id still yields the text error, not NotFound.
    const auto blank = store_->AppendText(kUlidA, "   ");
    ASSERT_FALSE(blank.has_value());
    EXPECT_EQ(blank.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(blank.error().message, "append requires non-empty text");

    // Disclosure 3's direction on the third trim call site: exotic
    // Unicode whitespace only is ACCEPTED here, rejected by Go.
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const auto nbsp = store_->AppendText(seed->id, "\xc2\xa0\xc2\xa0");
    ASSERT_TRUE(nbsp.has_value())
        << (nbsp ? "" : nbsp.error().message);
    EXPECT_EQ(nbsp->entries.size(), 2u);
}

TEST_F(StoreTest, AppendTextBlockedWhileTranscriptionPending) {
    ASSERT_TRUE(store_->Init().has_value());
    // An audio note boots at transcribe/pending (store.go FirstStep).
    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("voice memo");
    req.audio_ext = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Both appends refuse while transcription is in flight
    // (store.go:229, 257 -> 788-794).
    const auto t = store_->AppendText(id, "nope");
    ASSERT_FALSE(t.has_value());
    EXPECT_EQ(t.error().kind, StoreErrorKind::PendingTranscription);
    EXPECT_EQ(t.error().message,
              "entry_edit blocked while transcription pending: " + id);
    const auto a = store_->AppendAudio(id, Bytes("nope"), "m4a");
    ASSERT_FALSE(a.has_value());
    EXPECT_EQ(a.error().kind, StoreErrorKind::PendingTranscription);
    EXPECT_EQ(a.error().message,
              "entry_edit blocked while transcription pending: " + id);

    // Flip the file to embed/pending by hand; appends unblock.
    auto on_disk = DeserializeNote(ReadFile(dir_ / (id + ".json")));
    ASSERT_TRUE(on_disk.has_value()) << on_disk.error();
    on_disk->processing.step = std::string(domain::StepEmbed);
    on_disk->processing.status = std::string(domain::StatusPending);
    WriteFile(dir_ / (id + ".json"), SerializeNote(*on_disk));

    const auto after = store_->AppendText(id, "now it works");
    ASSERT_TRUE(after.has_value())
        << (after ? "" : after.error().message);
    // The audio note had no entries; the first append takes id 1.
    ASSERT_EQ(after->entries.size(), 1u);
    EXPECT_EQ(after->entries[0].id, 1);
}

TEST_F(StoreTest, AppendTextOnUnknownIdSurfacesReadErrors) {
    ASSERT_TRUE(store_->Init().has_value());
    // A well-formed but missing ULID: Read's NotFound passes through.
    const auto missing = store_->AppendText(kUlidA, "ghost");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(missing.error().message, "note not found: " + std::string(kUlidA));
    // A traversal attempt: Read's strict-ULID gate rejects it as
    // NotFound-with-the-standard-message, the same indistinguishable
    // posture Read pins (ReadRejectsTraversalIds, ruling 8).
    const auto evil = store_->AppendText("../evil", "x");
    ASSERT_FALSE(evil.has_value());
    EXPECT_EQ(evil.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(evil.error().message, "note not found: ../evil");
}

TEST_F(StoreTest, AppendAudioWritesNextNumberedBufferReEntersTranscribe) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto appended =
        store_->AppendAudio(id, Bytes("voice memo"), "m4a");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    const Note& n = *appended;

    // Buffer <id>.1.m4a with the exact bytes (store.go:260-263).
    const auto buf = dir_ / (id + ".1.m4a");
    ASSERT_TRUE(fs::exists(buf));
    EXPECT_EQ(ReadFile(buf), "voice memo");

    // Chain re-entry at transcribe/pending EVEN THOUGH the text chain is
    // {tag, embed}: validate() checks the GLOBAL step set, not the chain
    // (note.go:168-173); the chains map is advisory (note.go:83-85).
    EXPECT_EQ(n.processing.step, std::string(domain::StepTranscribe));
    EXPECT_EQ(n.processing.status, std::string(domain::StatusPending));
    EXPECT_EQ(n.modified, FakeNow());
    EXPECT_EQ(n.created, seed->created);

    // Persist carries both paths, one "append <id>" commit.
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "append " + id);
    ASSERT_EQ(commits[1].paths.size(), 2u);
    EXPECT_EQ(commits[1].paths[0], id + ".json");
    EXPECT_EQ(commits[1].paths[1], id + ".1.m4a");
}

TEST_F(StoreTest, AppendAudioNumbersAfterExistingBuffers) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Hand-place buffers and decoys (store.go:738-749): two real m4a
    // buffers, a foreign-extension buffer, a junk-middle name, the JSON
    // itself, and a DIRECTORY wearing the buffer shape (dirent skip).
    WriteFile(dir_ / (id + ".1.m4a"), "one");
    WriteFile(dir_ / (id + ".3.m4a"), "three");
    WriteFile(dir_ / (id + ".2.mp3"), "two");
    WriteFile(dir_ / (id + ".junk.m4a"), "junk");
    EXPECT_TRUE(fs::create_directory(dir_ / (id + ".5.m4a")));

    const auto appended =
        store_->AppendAudio(id, Bytes("four"), "m4a");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".4.m4a")));
    EXPECT_EQ(ReadFile(dir_ / (id + ".4.m4a")), "four");
}

TEST_F(StoreTest, NextBufferMirrorsGoAtoiAndDirentSemantics) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // strconv.Atoi corners (store.go:746): "+2" parses as 2 and counts,
    // "-1" parses but loses to max=0, "007" counts as 7. A SYMLINK named
    // like a buffer counts too: Go's DirEntry.IsDir is dirent-based, so a
    // symlink-to-dir is NOT skipped by the dir rule (ruling 6 parity).
    WriteFile(dir_ / (id + ".+2.m4a"), "plus");
    WriteFile(dir_ / (id + ".-1.m4a"), "minus");
    WriteFile(dir_ / (id + ".007.m4a"), "seven");
    const auto target = dir_ / "symlink-target-do-not-count-as-content";
    EXPECT_TRUE(fs::create_directory(target));
    std::error_code slec;
    fs::create_symlink(target, dir_ / (id + ".20.m4a"), slec);
    EXPECT_FALSE(slec) << slec.message();

    const auto appended =
        store_->AppendAudio(id, Bytes("twenty-one"), "m4a");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".21.m4a")));
}

TEST_F(StoreTest, AppendAudioNormalizesExtensionBeforeTouchingAnything) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Pad-and-upper extension normalizes (store.go:249 -> 763-769).
    const auto ok = store_->AppendAudio(id, Bytes("wav bytes"), " WAV ");
    ASSERT_TRUE(ok.has_value()) << (ok ? "" : ok.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".1.wav")));

    // Unsupported extension: the %q-quoted rejection, note untouched.
    const auto bad = store_->AppendAudio(id, Bytes("x"), "xyz");
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().kind, StoreErrorKind::UnsupportedAudio);
    EXPECT_EQ(bad.error().message, "unsupported audio format: \"xyz\"");
    EXPECT_FALSE(fs::exists(dir_ / (id + ".1.xyz")));

    // Gate order: the extension is normalized BEFORE the lookup, so an
    // unknown id with a bad extension yields UnsupportedAudio, not
    // NotFound (store.go:249-252 runs first).
    const auto ghost = store_->AppendAudio(kUlidB, Bytes("x"), "xyz");
    ASSERT_FALSE(ghost.has_value());
    EXPECT_EQ(ghost.error().kind, StoreErrorKind::UnsupportedAudio);
}

TEST_F(StoreTest, AppendAudioPersistFailureRemovesBufferButLeavesJsonModified) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    FaultIndex faulty;
    Store failing(dir_, vcs_, faulty);
    failing.SetClock(FakeInstant);

    const auto appended =
        failing.AppendAudio(id, Bytes(" doomed "), "m4a");
    ASSERT_FALSE(appended.has_value());
    // The wrap mirrors store.go:674's "index upsert: %w", kind preserved.
    EXPECT_EQ(appended.error().message, "index upsert: simulated");

    // THE QUIRK (store.go:270-273): the rollback removes the BUFFER ONLY.
    // The JSON was already written by persist and stays MODIFIED on disk,
    // unlike Create's dual rollback (store.go:178-181).
    EXPECT_FALSE(fs::exists(dir_ / (id + ".1.m4a")));
    const std::string on_disk = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(on_disk.find("\"step\": \"transcribe\""), std::string::npos)
        << "the appended JSON must remain on disk";
    // The commit never ran: persist failed before the vcs step.
    EXPECT_EQ(vcs_.Commits().size(), 1u);  // only the seed's "add note"
}

TEST_F(StoreTest, AppendUpdatesHashOverAllEntriesAndKeepsCreatedStamp) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto a1 = store_->AppendText(id, "second");
    ASSERT_TRUE(a1.has_value()) << (a1 ? "" : a1.error().message);
    const auto a2 = store_->AppendText(id, "third");
    ASSERT_TRUE(a2.has_value()) << (a2 ? "" : a2.error().message);
    EXPECT_EQ(a2->entries.size(), 3u);
    EXPECT_EQ(a2->entries[2].id, 3);

    const auto a3 = store_->AppendAudio(id, Bytes("memo"), "m4a");
    ASSERT_TRUE(a3.has_value()) << (a3 ? "" : a3.error().message);
    const Note& n = *a3;
    // Audio append adds no entry; the buffer is the new artifact.
    EXPECT_EQ(n.entries.size(), 3u);
    EXPECT_EQ(n.entries[2].id, 3);
    // Hash tracks the full entry list after every mutation.
    EXPECT_EQ(n.dedup.content_hash, ContentHash(n.entries));
    // created is immutable across the whole family.
    EXPECT_EQ(n.created, seed->created);
    EXPECT_EQ(n.processing.step, std::string(domain::StepTranscribe));
}

TEST_F(StoreTest, NextBufferIgnoresUnrepresentableMiddles) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Two middles strconv.Atoi rejects or demotes (store.go:746): the
    // LLONG_MIN spelling parses to a NEGATIVE that loses to max=0, and an
    // oversized magnitude is a parse error. Both are ignored, so the
    // numbering stays at 1.
    WriteFile(dir_ / (id + ".-9223372036854775808.m4a"), "min");
    WriteFile(dir_ / (id + ".99999999999999999999.m4a"), "big");

    const auto appended =
        store_->AppendAudio(id, Bytes("one"), "m4a");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".1.m4a")));
}

TEST_F(StoreTest, NextBufferWrapsPastMaxInt64LikeGo) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // A middle of LLONG_MAX: Go's max+1 wraps to MinInt64 (probe-verified)
    // and names the buffer "<id>.-9223372036854775808.<ext>". The C++
    // mirror wraps deliberately (no signed-overflow UB) to the same name.
    WriteFile(dir_ / (id + ".9223372036854775807.m4a"), "max");

    const auto appended =
        store_->AppendAudio(id, Bytes("wrapped"), "m4a");
    ASSERT_TRUE(appended.has_value())
        << (appended ? "" : appended.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".-9223372036854775808.m4a")));
}

TEST_F(StoreTest, AppendTextBlockedWhileTranscriptionRunning) {
    ASSERT_TRUE(store_->Init().has_value());
    // The gate covers BOTH pending and running statuses
    // (store.go:790-791); pin the running branch.
    CreateRequest req;
    req.source_kind = "audio";
    req.audio = Bytes("voice memo");
    req.audio_ext = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    auto on_disk = DeserializeNote(ReadFile(dir_ / (id + ".json")));
    ASSERT_TRUE(on_disk.has_value()) << on_disk.error();
    on_disk->processing.step = std::string(domain::StepTranscribe);
    on_disk->processing.status = std::string(domain::StatusRunning);
    WriteFile(dir_ / (id + ".json"), SerializeNote(*on_disk));

    const auto blocked = store_->AppendText(id, "nope");
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error().kind, StoreErrorKind::PendingTranscription);
    EXPECT_EQ(blocked.error().message,
              "entry_edit blocked while transcription pending: " + id);
}

TEST_F(StoreTest, AppendTextPersistFailureLeavesJsonModifiedWithoutRollback) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    FaultIndex faulty;
    Store failing(dir_, vcs_, faulty);
    failing.SetClock(FakeInstant);

    const auto appended = failing.AppendText(id, "second");
    ASSERT_FALSE(appended.has_value());
    EXPECT_EQ(appended.error().message, "index upsert: simulated");

    // AppendText has NO rollback (store.go:240-242): the JSON was already
    // written by persist and stays modified on disk. Contrast AppendAudio's
    // buffer-only rollback and Create's dual rollback.
    const std::string on_disk = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(on_disk.find("\"text\": \"second\""), std::string::npos)
        << "the appended JSON must remain on disk";
    // Only the seed's commit ran: persist failed before the vcs step.
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

}  // namespace
}  // namespace lucien::store
