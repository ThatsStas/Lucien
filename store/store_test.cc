// Store tests: the vertical slices of internal/notestore.Store this port
// lands in phase 2 (store.go ground truth): slice 2.2 brought Init, Create,
// Read, All, the persist side-effect order, the recording doubles, and the
// mutex hardening under concurrent Creates; slice 2.3 adds the append
// family (AppendText/AppendAudio, buffer numbering, the transcription
// gate); slice 2.4 Edit/Patch; slice 2.5 Delete (the trash move); slice
// 2.6 the worker transitions (Claim/CompleteStep/FailStep); slice 2.7 the
// buffer helpers (AudioBuffers/ReadBuffer/DeleteBuffers), ResetToPending
// and SupportedAudioExt. Ids are
// NOT deterministic (the store draws real entropy like Go's
// crand.Reader); the tests pin structure, ordering and byte contracts
// instead, the way the Go suite does.

#include "store.h"

#include <gtest/gtest.h>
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
    return Clock::time_point(
        std::chrono::nanoseconds(kFakeEpochSec * 1000000000LL));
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
    n.id      = std::move(id);
    n.created = n.modified = n.state_changed_at = FakeNow();
    n.state                                     = "inbox";
    n.source.kind                               = "text";
    n.processing.step                           = std::string(domain::StepTag);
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
        req.text        = std::move(text);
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
    std::filesystem::permissions(dir_,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write |
                                     std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::group_read,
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
    const auto deep              = dir_ / "anc-one" / "anc-two" / "notes";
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
    EXPECT_NE(file.find("\"created\": \"2026-12-06T15:30:44Z\""),
              std::string::npos);
    EXPECT_EQ(file.find('.'), std::string::npos);  // no fraction anywhere
}

TEST_F(StoreTest, MonotonicIdsWithinFrozenMilliseconds) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto first  = store_->Create(TextReq("first"));
    const auto second = store_->Create(TextReq("second"));
    ASSERT_TRUE(first.has_value()) << (first ? "" : first.error().message);
    ASSERT_TRUE(second.has_value()) << (second ? "" : second.error().message);
    // Same frozen millisecond: monotonic entropy forces id2 > id1.
    EXPECT_GT(second->id, first->id);
}

TEST_F(StoreTest, ValidationGatesMirrorGoMessages) {
    ASSERT_TRUE(store_->Init().has_value());

    auto req     = TextReq("x");
    req.priority = 20;
    auto r       = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "priority 20 outside -20..19");

    req       = TextReq("x");
    req.state = "bogus";
    r         = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid state \"bogus\"");

    req             = TextReq("x");
    req.source_kind = "bogus";
    r               = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid source kind \"bogus\"");

    req = TextReq("   ");
    r   = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "text note requires non-empty text");
}

TEST_F(StoreTest, AudioFlowWritesBufferBeforeJsonAndRecordsCommit) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind    = "audio";
    req.audio          = Bytes("RIFF....fake-audio-payload");
    req.audio_ext      = ".M4A";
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
    req.source_kind    = "audio";
    req.audio          = Bytes("x");
    req.audio_ext      = "FLAC";
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    EXPECT_TRUE(fs::exists(dir_ / (created->id + ".1.flac")));

    // Bad extension: UnsupportedAudio with the normalised ext quoted.
    req             = CreateRequest{};
    req.source_kind = "audio";
    req.audio       = Bytes("x");
    req.audio_ext   = "txt";
    auto r          = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::UnsupportedAudio);
    EXPECT_EQ(r.error().message, "unsupported audio format: \"txt\"");

    // Missing audio data: Validation.
    req             = CreateRequest{};
    req.source_kind = "audio";
    req.audio_ext   = "m4a";
    r               = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "audio note requires audio data");

    // The inverse of the disclosed trim divergence: an NBSP-padded
    // extension is rejected HERE, where Go's Unicode-aware trim would
    // normalise it to "m4a" and accept (store.cc discloses).
    req             = CreateRequest{};
    req.source_kind = "audio";
    req.audio       = Bytes("x");
    req.audio_ext   = "m4a\xc2\xa0";
    r               = store_->Create(req);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::UnsupportedAudio);
}

TEST_F(StoreTest, ExoticWhitespaceTextIsAcceptedPerDisclosure) {
    // Pins the disclosed ruling-3 behaviour: the ASCII-only trim accepts
    // a text consisting solely of non-ASCII Unicode whitespace, where
    // Go's strings.TrimSpace would reject it (store.cc discloses).
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind    = "text";
    req.text           = "\xc2\xa0\xc2\xa0";  // two NBSPs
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
    EXPECT_EQ(
        r.error().message.rfind(
            std::string("corrupt note file: ") + kUlidA + ": codec: parse:", 0),
        0u);

    // Valid document whose id field disagrees with the filename.
    Note mismatched = BaseNote(kUlidB);
    WriteFile(dir_ / (std::string(kUlidA) + ".json"),
              SerializeNote(mismatched));
    r = store_->Read(kUlidA);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Corrupt);
    EXPECT_EQ(r.error().message, std::string("corrupt note file: ") + kUlidA +
                                     ": id field is \"" + kUlidB + "\"");

    // Schema-violating value (priority outside -20..19).
    Note bad_priority     = BaseNote(kUlidA);
    bad_priority.priority = 99;
    WriteFile(dir_ / (std::string(kUlidA) + ".json"),
              SerializeNote(bad_priority));
    r = store_->Read(kUlidA);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Corrupt);
    EXPECT_EQ(r.error().message, std::string("corrupt note file: ") + kUlidA +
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
    req.source_kind    = "audio";
    req.audio          = Bytes("payload");
    req.audio_ext      = "m4a";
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
    constexpr int kThreads   = 8;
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
    for (auto& th : pool)
        th.join();

    std::set<std::string> all_ids;
    for (auto& ids : per_thread) {
        for (const auto& id : ids)
            all_ids.insert(id);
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
    req.remind_at      = FakeInstant() + std::chrono::milliseconds(500);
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

TEST_F(StoreTest,
       AppendTextAddsEntryResetProcessingToEmbedPendingAndPinsCommitContract) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    int wakes            = 0;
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
    ASSERT_TRUE(nbsp.has_value()) << (nbsp ? "" : nbsp.error().message);
    EXPECT_EQ(nbsp->entries.size(), 2u);
}

TEST_F(StoreTest, AppendTextBlockedWhileTranscriptionPending) {
    ASSERT_TRUE(store_->Init().has_value());
    // An audio note boots at transcribe/pending (store.go FirstStep).
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("voice memo");
    req.audio_ext   = "m4a";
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
    on_disk->processing.step   = std::string(domain::StepEmbed);
    on_disk->processing.status = std::string(domain::StatusPending);
    WriteFile(dir_ / (id + ".json"), SerializeNote(*on_disk));

    const auto after = store_->AppendText(id, "now it works");
    ASSERT_TRUE(after.has_value()) << (after ? "" : after.error().message);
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
    EXPECT_EQ(missing.error().message,
              "note not found: " + std::string(kUlidA));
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

    const auto appended = store_->AppendAudio(id, Bytes("voice memo"), "m4a");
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

    const auto appended = store_->AppendAudio(id, Bytes("four"), "m4a");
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

    const auto appended = store_->AppendAudio(id, Bytes("twenty-one"), "m4a");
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

    const auto appended = failing.AppendAudio(id, Bytes(" doomed "), "m4a");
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

    const auto appended = store_->AppendAudio(id, Bytes("one"), "m4a");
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

    const auto appended = store_->AppendAudio(id, Bytes("wrapped"), "m4a");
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
    req.audio       = Bytes("voice memo");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    auto on_disk = DeserializeNote(ReadFile(dir_ / (id + ".json")));
    ASSERT_TRUE(on_disk.has_value()) << on_disk.error();
    on_disk->processing.step   = std::string(domain::StepTranscribe);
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

// ---------------------------------------------------------------------------
// Slice 2.4: Edit/Patch (store.go:277-387, 798-817). Optimistic concurrency
// via base_modified; the stale error carries the full current note.
// ---------------------------------------------------------------------------

TEST_F(StoreTest, EditAppliesPatchBumpsModifiedAndCommitsEditMessage) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    int wakes            = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    // Step the clock so "modified bumped" is a real discriminator, not a
    // frozen-clock coincidence.
    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([stepped] { return stepped; });

    Patch p;
    p.priority        = 5;
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    const Note& n = *edited;

    EXPECT_EQ(n.priority, 5);
    EXPECT_EQ(n.modified, stepped);
    EXPECT_EQ(n.created, seed->created);
    EXPECT_EQ(n.state_changed_at, seed->state_changed_at);
    // EDITS NEVER FIRE THE WORKER WAKE (store.go:378 passes wake=false).
    EXPECT_EQ(wakes, 0);

    // One commit "edit <id>" over the JSON.
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "edit " + id);
    ASSERT_EQ(commits[1].paths.size(), 1u);
    EXPECT_EQ(commits[1].paths[0], id + ".json");
    const auto& upserts = idx_.Upserts();
    ASSERT_EQ(upserts.size(), 2u);
    EXPECT_EQ(SerializeNote(upserts[1]), SerializeNote(n));
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), SerializeNote(n));
}

TEST_F(StoreTest, EditStaleReturnsTheCurrentNoteAlongsideTheError) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // A base_modified one second older than the note's stamp: stale.
    Patch p;
    p.priority       = 5;
    const auto stale = store_->Edit(id, p, FakeNow() - std::chrono::seconds(1));
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error().kind, StoreErrorKind::Stale);
    EXPECT_EQ(stale.error().message, "base_modified mismatch");
    // THE CARRIER PIN (store.go:307-309): the FULL CURRENT note rides
    // WITH the error so the API can answer 409 with it — unpatched.
    ASSERT_TRUE(stale.error().context.has_value());
    const Note& current = *stale.error().context;
    EXPECT_EQ(current.id, id);
    EXPECT_EQ(current.priority, seed->priority);
    EXPECT_EQ(current.modified, FakeNow());
    // Nothing persisted: the seed's commit is the only one.
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, EditStateChangeBumpsStateChangedAtAndUsesStateMessage) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Step the clock one second forward so the stamp bump is OBSERVABLE
    // (a frozen clock would make every stamp equal).
    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([stepped] { return stepped; });

    Patch p;
    p.state           = "in_progress";
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    EXPECT_EQ(edited->state, "in_progress");
    EXPECT_EQ(edited->state_changed_at, stepped)
        << "a REAL state change must bump state_changed_at";
    EXPECT_EQ(edited->modified, stepped);

    // The commit message grammar (DESIGN.md 10): "state <id> <new>".
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "state " + id + " in_progress");
}

TEST_F(StoreTest, EditSameStateKeepsStampAndEditMessage) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Step the clock: modified WILL move, so an unchanged
    // state_changed_at is a real discriminator, not a frozen-clock
    // coincidence (store.go:321-325 gates on inequality).
    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([stepped] { return stepped; });

    Patch p;
    p.state           = "inbox";
    p.priority        = 3;
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    EXPECT_EQ(edited->state_changed_at, seed->state_changed_at);
    EXPECT_EQ(edited->modified, stepped);
    EXPECT_EQ(edited->priority, 3);
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "edit " + id);
}

TEST_F(StoreTest, EditInvalidStateRejected) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);

    Patch p;
    p.state      = "bogus";
    const auto r = store_->Edit(seed->id, p, FakeNow());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid state \"bogus\"");
    // The note carrier is Stale-ONLY (ruling 12).
    EXPECT_FALSE(r.error().context.has_value());
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, EditTagsReplaceTheWholeListAndGateEachTag) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Replacement semantics: the full list as sent (DESIGN.md 5.7).
    Patch p;
    p.tags            = std::vector<domain::Tag>{{"urgent", "human"}};
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    ASSERT_EQ(edited->tags.size(), 1u);
    EXPECT_EQ(edited->tags[0].name, "urgent");
    EXPECT_EQ(edited->tags[0].by, "human");

    // Per-tag gates BEFORE replacement; the message is Go's %+v struct
    // format (store.go:330): raw field values, no quoting.
    Patch bad_by;
    bad_by.tags   = std::vector<domain::Tag>{{"x", "robot"}};
    const auto r1 = store_->Edit(id, bad_by, FakeNow());
    ASSERT_FALSE(r1.has_value());
    EXPECT_EQ(r1.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r1.error().message, "invalid tag {Name:x By:robot}");

    Patch empty_name;
    empty_name.tags = std::vector<domain::Tag>{{"", "human"}};
    const auto r2   = store_->Edit(id, empty_name, FakeNow());
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().message, "invalid tag {Name: By:human}");

    // Hostile characters pass through RAW (probe-verified %+v parity):
    // spaces, braces and tabs are neither quoted nor escaped.
    Patch hostile;
    hostile.tags  = std::vector<domain::Tag>{{"a b}c{d", "x\ty"}};
    const auto rh = store_->Edit(id, hostile, FakeNow());
    ASSERT_FALSE(rh.has_value());
    EXPECT_EQ(rh.error().message, "invalid tag {Name:a b}c{d By:x\ty}");

    // The rejected patches changed nothing: still one commit, one tag.
    EXPECT_EQ(vcs_.Commits().size(), 2u);
    const auto back = store_->Read(id);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->tags.size(), 1u);
}

TEST_F(StoreTest, EditPriorityOutsideRangeRejected) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);

    Patch hi;
    hi.priority   = 20;
    const auto r1 = store_->Edit(seed->id, hi, FakeNow());
    ASSERT_FALSE(r1.has_value());
    EXPECT_EQ(r1.error().message, "priority 20 outside -20..19");

    Patch lo;
    lo.priority   = -21;
    const auto r2 = store_->Edit(seed->id, lo, FakeNow());
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().message, "priority -21 outside -20..19");
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, EditSetRemindAtSetsAndClears) {
    ASSERT_TRUE(store_->Init().has_value());
    auto req        = TextReq("remind me");
    req.remind_at   = FakeInstant() + std::chrono::milliseconds(500);
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Set with a new value: truncated to whole seconds.
    Patch set_p;
    set_p.set_remind_at = true;
    set_p.remind_at     = FakeNow() + std::chrono::seconds(3600);
    const auto set_ed   = store_->Edit(id, set_p, FakeNow());
    ASSERT_TRUE(set_ed.has_value()) << (set_ed ? "" : set_ed.error().message);
    ASSERT_TRUE(set_ed->remind_at.has_value());
    EXPECT_EQ(*set_ed->remind_at, FakeNow() + std::chrono::seconds(3600));

    // Clear: the flag engages with an absent value (store.go:344-346,
    // truncTime(nil) == nil).
    Patch clr;
    clr.set_remind_at = true;
    const auto clr_ed = store_->Edit(id, clr, FakeNow());
    ASSERT_TRUE(clr_ed.has_value()) << (clr_ed ? "" : clr_ed.error().message);
    EXPECT_FALSE(clr_ed->remind_at.has_value());
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"remind_at\": null"), std::string::npos);

    // The defer twin (store.go:347-349): set with a value, then clear.
    Patch dset;
    dset.set_defer_until = true;
    dset.defer_until     = FakeNow() + std::chrono::seconds(7200);
    const auto d1        = store_->Edit(id, dset, FakeNow());
    ASSERT_TRUE(d1.has_value()) << (d1 ? "" : d1.error().message);
    ASSERT_TRUE(d1->defer_until.has_value());
    EXPECT_EQ(*d1->defer_until, FakeNow() + std::chrono::seconds(7200));

    Patch dclr;
    dclr.set_defer_until = true;
    const auto d2        = store_->Edit(id, dclr, FakeNow());
    ASSERT_TRUE(d2.has_value()) << (d2 ? "" : d2.error().message);
    EXPECT_FALSE(d2->defer_until.has_value());
    const std::string file2 = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file2.find("\"defer_until\": null"), std::string::npos);
}

TEST_F(StoreTest, EditEntryEditTextReplacementRehashes) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    Patch p;
    p.entry_edit      = EntryEdit{1, "replaced"};
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    ASSERT_EQ(edited->entries.size(), 1u);
    EXPECT_EQ(edited->entries[0].text, "replaced");
    // The hash recomputes over the entries (store.go:362).
    EXPECT_EQ(edited->dedup.content_hash, ContentHash(edited->entries));
    EXPECT_NE(edited->dedup.content_hash, seed->dedup.content_hash);
}

TEST_F(StoreTest, EditEntryIdNotFoundSentinel) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);

    Patch p;
    p.entry_edit = EntryEdit{7, "ghost"};
    const auto r = store_->Edit(seed->id, p, FakeNow());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::EntryNotFound);
    EXPECT_EQ(r.error().message, "entry id not found: 7");
    // The note carrier is Stale-ONLY (ruling 12): every other error kind
    // leaves it empty.
    EXPECT_FALSE(r.error().context.has_value());
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, EditEntryEditBlockedWhileTranscribing) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("voice memo");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // THE BARE SENTINEL (store.go:310-313): unlike the append gate, the
    // Edit gate does NOT wrap the id into the message.
    Patch p;
    p.entry_edit = EntryEdit{1, "x"};
    const auto r = store_->Edit(id, p, FakeNow());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::PendingTranscription);
    EXPECT_EQ(r.error().message,
              "entry_edit blocked while transcription pending");

    // Without the entry-edit engagement, the same note edits freely.
    Patch plain;
    plain.priority = 2;
    const auto ok  = store_->Edit(id, plain, FakeNow());
    ASSERT_TRUE(ok.has_value()) << (ok ? "" : ok.error().message);
}

TEST_F(StoreTest, EditSamplesTheClockTwiceAtGoPoints) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // A COUNTING clock yields a distinct value per call. Go samples
    // s.Now() separately at store.go:323 (state_changed_at) and :370
    // (modified); under a moving clock the two samples can straddle a
    // second boundary. A conflated pair (one hoisted sample reused for
    // both stamps) can never do that, so this test pins the sample COUNT
    // and POINTS: sample 1 lands on state_changed_at, sample 2 on
    // modified, and the two differ.
    int calls = 0;
    store_->SetClock(
        [&calls] { return FakeNow() + std::chrono::seconds(++calls); });

    Patch p;
    p.state           = "in_progress";
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);

    EXPECT_EQ(edited->state_changed_at, FakeNow() + std::chrono::seconds(1))
        << "state_changed_at must carry the FIRST sample";
    EXPECT_EQ(edited->modified, FakeNow() + std::chrono::seconds(2))
        << "modified must carry the SECOND sample";
    EXPECT_NE(edited->state_changed_at, edited->modified)
        << "the two samples must be distinct clock reads";
    EXPECT_EQ(calls, 2) << "Edit must sample the clock exactly twice";
}

TEST_F(StoreTest, EditEmptyTagListPersistsEmptyArray) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "text";
    req.text        = "seed";
    req.tags        = std::vector<domain::Tag>{{"urgent", "human"}};
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Replacing the tags with the EMPTY list is a real change (not a
    // no-op): the file must carry "tags": [] afterwards.
    Patch p;
    p.tags            = std::vector<domain::Tag>{};
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    EXPECT_TRUE(edited->tags.empty());
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"tags\": []"), std::string::npos);
    EXPECT_EQ(vcs_.Commits().size(), 2u);
}

TEST_F(StoreTest, EditTagsNullHandMadeFileNoOpsPerDisclosure) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Hand-make the invariant-violating file (disclosed corner 1):
    // "tags": [...] becomes "tags": null.
    std::string file = ReadFile(dir_ / (id + ".json"));
    const auto pos   = file.find("\"tags\": [");
    ASSERT_NE(pos, std::string::npos);
    const auto close = file.find(']', pos);
    ASSERT_NE(close, std::string::npos);
    file.replace(pos, close - pos + 1, "\"tags\": null");
    WriteFile(dir_ / (id + ".json"), file);

    // Read still succeeds: the codec normalises null to [] at decode
    // time (ruling 9)...
    const auto back = store_->Read(id);
    ASSERT_TRUE(back.has_value()) << (back ? "" : back.error().message);
    EXPECT_TRUE(back->tags.empty());

    // ...and an empty-tags patch is a NO-OP here, where Go would
    // persist (its decoder keeps the nil slice and its string-level
    // comparison sees null != []). The file stays untouched.
    Patch p;
    p.tags       = std::vector<domain::Tag>{};
    const auto r = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), file);
}

TEST_F(StoreTest, EditSameStateSamplesClockOnce) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // The same-state branch never samples the clock (the stamp sits
    // inside the inequality branch), so a counting clock must see
    // EXACTLY ONE read: the modified stamp.
    int calls = 0;
    store_->SetClock(
        [&calls] { return FakeNow() + std::chrono::seconds(++calls); });

    Patch p;
    p.state           = "inbox";  // same as the seed's state
    p.priority        = 3;
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    EXPECT_EQ(calls, 1) << "same-state patch must sample the clock once";
    EXPECT_EQ(edited->modified, FakeNow() + std::chrono::seconds(1));
    EXPECT_EQ(edited->state_changed_at, seed->state_changed_at);
}

TEST_F(StoreTest, EditPersistFailurePropagatesWithoutRollback) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    FaultIndex faulty;
    Store failing(dir_, vcs_, faulty);
    failing.SetClock(FakeInstant);

    Patch p;
    p.priority   = 5;
    const auto r = failing.Edit(id, p, FakeNow());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().message, "index upsert: simulated");

    // Go carries NO Edit rollback (store.go:378-380): the JSON was
    // already written by persist and stays modified on disk. Mirrored.
    const std::string on_disk = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(on_disk.find("\"priority\": 5"), std::string::npos)
        << "the edited JSON must remain on disk";
    // Only the seed's commit ran: persist failed before the vcs step.
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, EditStaleWinsOverTranscriptionGate) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("voice memo");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Wrong base AND an entry edit on a transcribing note: the STALE
    // check runs first (store.go:307-309 precedes :310-313), so the
    // result is Stale with the note carrier, not PendingTranscription.
    Patch p;
    p.entry_edit = EntryEdit{1, "x"};
    const auto r = store_->Edit(id, p, FakeNow() - std::chrono::seconds(1));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Stale);
    EXPECT_EQ(r.error().message, "base_modified mismatch");
    ASSERT_TRUE(r.error().context.has_value());
    EXPECT_EQ(r.error().context->id, id);
}

TEST_F(StoreTest, EditCombinedStateChangeAndEntryEditUsesStateMessage) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([stepped] { return stepped; });

    // A combined patch: state change AND entry edit in one call.
    Patch p;
    p.state           = "in_progress";
    p.entry_edit      = EntryEdit{1, "combined"};
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);
    EXPECT_EQ(edited->state, "in_progress");
    EXPECT_EQ(edited->state_changed_at, stepped);
    ASSERT_EQ(edited->entries.size(), 1u);
    EXPECT_EQ(edited->entries[0].text, "combined");
    // The hash recomputes over the edited entries (store.go:362).
    EXPECT_EQ(edited->dedup.content_hash, ContentHash(edited->entries));
    EXPECT_NE(edited->dedup.content_hash, seed->dedup.content_hash);

    // The state-change message grammar wins even with an entry edit.
    const auto& commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "state " + id + " in_progress");
}

TEST_F(StoreTest, EditNoOpSkipsPersistEntirely) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    int wakes            = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });
    const std::string before = ReadFile(dir_ / (id + ".json"));

    // A patch whose effect is content-equal (priority already 0): the
    // no-op path returns the note with NO persist, NO commit, NO wake,
    // and the file bytes untouched (store.go:365-369, DESIGN.md 10).
    // The stepped clock makes "modified did not move" a real pin: the
    // no-op returns BEFORE the modified bump.
    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([stepped] { return stepped; });
    Patch p;
    p.priority   = 0;
    const auto r = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(r->modified, seed->modified);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
    EXPECT_EQ(idx_.Upserts().size(), 1u);
    EXPECT_EQ(wakes, 0);
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), before);

    // An ALL-DISENGAGED patch is a guaranteed no-op too: nothing to
    // apply, content-equal trivially, nothing persisted.
    const auto empty_patch = store_->Edit(id, Patch{}, FakeNow());
    ASSERT_TRUE(empty_patch.has_value())
        << (empty_patch ? "" : empty_patch.error().message);
    EXPECT_EQ(empty_patch->modified, seed->modified);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
    EXPECT_EQ(wakes, 0);
}

TEST_F(StoreTest, EditOnUnknownIdSurfacesReadErrors) {
    ASSERT_TRUE(store_->Init().has_value());
    Patch p;
    p.priority         = 1;
    const auto missing = store_->Edit(kUlidA, p, FakeNow());
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(missing.error().message,
              "note not found: " + std::string(kUlidA));
    const auto evil = store_->Edit("../evil", p, FakeNow());
    ASSERT_FALSE(evil.has_value());
    EXPECT_EQ(evil.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(evil.error().message, "note not found: ../evil");
}

// --- Delete (slice 2.5, store.go:389-422) ------------------------------------

// A double whose CommitPaths always fails: pins the Delete commit-failure
// propagation, the only Vcs failure surface Delete exercises. Records the
// attempted commit so the test can assert what WAS asked for.
class FaultVcs final : public Vcs {
   public:
    std::expected<void, StoreError> Init() override { return {}; }
    std::expected<void, StoreError> CommitPaths(
        const std::vector<std::string>& paths,
        const std::string& message) override {
        ++commits_;
        last_paths_   = paths;
        last_message_ = message;
        return std::unexpected(StoreError{StoreErrorKind::Io, "boom"});
    }
    int Calls() const { return commits_; }
    const std::vector<std::string>& LastPaths() const { return last_paths_; }
    const std::string& LastMessage() const { return last_message_; }

   private:
    int commits_ = 0;
    std::vector<std::string> last_paths_;
    std::string last_message_;
};

TEST_F(StoreTest, DeleteMovesJsonAndBuffersToTrashAndCommitsAlternatingPairs) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind    = "audio";
    req.audio          = Bytes("payload");
    req.audio_ext      = "m4a";
    const auto created = store_->Create(req);
    ASSERT_TRUE(created.has_value())
        << (created ? "" : created.error().message);
    const std::string id = created->id;

    // Delete must not sample the clock at all (Go's Delete never calls
    // s.Now()): a counting clock installed after Create must see zero
    // reads. Wake must not fire either (store.go:389-422 has no wake).
    int clock_calls = 0;
    store_->SetClock([&clock_calls] {
        ++clock_calls;
        return FakeNow();
    });
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(clock_calls, 0) << "Delete must not sample the clock";
    EXPECT_EQ(wakes, 0) << "Delete must not fire the wake hook";

    // Both files moved to .trash, gone from the notes directory.
    EXPECT_FALSE(fs::exists(dir_ / (id + ".json")));
    EXPECT_FALSE(fs::exists(dir_ / (id + ".1.m4a")));
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".1.m4a")));

    // Index removal recorded, one commit with the alternating
    // source/trash path pairs in move order (store.go:408-419): the
    // JSON pair FIRST (the seeded name), then the enumerated buffers.
    EXPECT_EQ(idx_.Removals(), std::vector<std::string>({id}));
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);  // the add-note commit plus the delete
    EXPECT_EQ(commits[1].message, "delete " + id);
    EXPECT_EQ(commits[1].paths, (std::vector<std::string>{
                                    id + ".json", ".trash/" + id + ".json",
                                    id + ".1.m4a", ".trash/" + id + ".1.m4a"}));
}

TEST_F(StoreTest, DeleteTextNoteCommitsJsonPairOnly) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("hello"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_FALSE(fs::exists(dir_ / (id + ".json")));
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "delete " + id);
    EXPECT_EQ(commits[1].paths, (std::vector<std::string>{
                                    id + ".json", ".trash/" + id + ".json"}));
    EXPECT_EQ(idx_.Removals(), std::vector<std::string>({id}));
}

TEST_F(StoreTest, DeleteLeavesOtherNotesAndUnprefixedEntriesAlone) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto a = store_->Create(TextReq("alpha"));
    const auto b = store_->Create(TextReq("beta"));
    ASSERT_TRUE(a.has_value()) << (a ? "" : a.error().message);
    ASSERT_TRUE(b.has_value()) << (b ? "" : b.error().message);

    // A DIRECTORY carrying the prefix (Go's !e.IsDir() skip, store.go:404)
    // and an unrelated file must both survive.
    fs::create_directory(dir_ / (a->id + ".junk"));
    WriteFile(dir_ / "zzz-other.json", "{}");

    const auto r = store_->Delete(a->id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);

    EXPECT_TRUE(fs::exists(dir_ / (b->id + ".json")));
    EXPECT_TRUE(fs::exists(dir_ / (a->id + ".junk")))
        << "prefix-matching DIRECTORIES must be skipped";
    EXPECT_TRUE(fs::exists(dir_ / "zzz-other.json"));
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (a->id + ".json")));
    EXPECT_EQ(idx_.Removals(), std::vector<std::string>({a->id}));
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 3u);  // two adds plus the delete
    EXPECT_EQ(commits[2].message, "delete " + a->id);
    EXPECT_EQ(commits[2].paths.size(), 2u);
}

TEST_F(StoreTest, DeleteEnumeratesInSortedOrderKeepingJsonSeedFirst) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Hand-place two buffers whose LEXICOGRAPHIC order differs from
    // numeric order: Go's ReadDir sorts by name, so "10" precedes "2".
    // The seeded "<id>.json" stays FIRST regardless of sort position
    // (store.go:398 seeds, :403-407 appends in ReadDir order). Plant
    // ".2" FIRST so the pin discriminates on insertion-order
    // filesystems (tmpfs): natural iteration would otherwise already
    // equal the sorted order and the test would pass without the sort.
    WriteFile(dir_ / (id + ".2.m4a"), "two");
    WriteFile(dir_ / (id + ".10.m4a"), "ten");

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].paths, (std::vector<std::string>{
                                    id + ".json", ".trash/" + id + ".json",
                                    id + ".10.m4a", ".trash/" + id + ".10.m4a",
                                    id + ".2.m4a", ".trash/" + id + ".2.m4a"}));
}

TEST_F(StoreTest, DeleteUnknownOrMalformedIdsSurfaceReadErrors) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto missing = store_->Delete(kUlidA);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(missing.error().message,
              "note not found: " + std::string(kUlidA));
    // The strict ULID gate rejects traversal attempts before any
    // filesystem contact (ruling 8, inherited through read_locked):
    // the trash directory stays empty, nothing was moved.
    const auto evil = store_->Delete("../evil");
    ASSERT_FALSE(evil.has_value());
    EXPECT_EQ(evil.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(evil.error().message, "note not found: ../evil");
    std::error_code ec;
    int trash_entries = 0;
    for (fs::directory_iterator tit(dir_ / ".trash", ec), tend; tit != tend;
         tit.increment(ec)) {
        ++trash_entries;
    }
    EXPECT_FALSE(ec);
    EXPECT_EQ(trash_entries, 0);
}

TEST_F(StoreTest, DeleteFailsEarlyWhenTrashIsAHandMadeFile) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Hand-make .trash a REGULAR FILE. Go's MkdirAll fails immediately
    // with ENOTDIR (store.go:395); this port detects the same condition
    // before enumeration and any side effect (flattened errno reason,
    // disclosure 4's category).
    std::error_code ec;
    fs::remove(dir_ / ".trash", ec);
    ASSERT_FALSE(ec);
    WriteFile(dir_ / ".trash", "not a directory");

    const auto r = store_->Delete(id);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);
    EXPECT_EQ(r.error().message, "Not a directory");
    // Early failure: nothing moved, nothing removed, nothing committed.
    EXPECT_TRUE(fs::exists(dir_ / (id + ".json")));
    EXPECT_TRUE(idx_.Removals().empty());
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, DeleteIndexRemoveFailurePropagatesWrappedNoRollback) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // FaultIndex fails BOTH Upsert and Remove, so the note must be
    // created by the healthy store first; the faulty store only Deletes.
    FaultIndex faulty;
    Store failing(dir_, vcs_, faulty);
    failing.SetClock(FakeInstant);

    const auto r = failing.Delete(id);
    ASSERT_FALSE(r.has_value());
    // The wrap mirrors store.go:416's "index remove: %w".
    EXPECT_EQ(r.error().message, "index remove: simulated");
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);

    // NO rollback (store.go:408-417 has none): the JSON was already
    // moved to trash when the index step failed, and it STAYS there.
    EXPECT_FALSE(fs::exists(dir_ / (id + ".json")));
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
    // The commit never ran: it sits AFTER the index step.
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, DeleteCommitFailurePropagatesVerbatim) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Healthy index, faulty VCS: Create ran on the fixture store, the
    // Delete runs on a store wired to FaultVcs.
    FaultVcs faulty;
    Store failing(dir_, faulty, idx_);
    failing.SetClock(FakeInstant);

    const auto r = failing.Delete(id);
    ASSERT_FALSE(r.has_value());
    // store.go:418-420 propagates the commit error VERBATIM (no wrap).
    EXPECT_EQ(r.error().message, "boom");
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);

    // The moves and the index removal DID happen before the commit
    // (store.go:408-417); no rollback undoes them.
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
    EXPECT_EQ(idx_.Removals(), std::vector<std::string>({id}));
    EXPECT_EQ(faulty.Calls(), 1);
    EXPECT_EQ(faulty.LastMessage(), "delete " + id);
    EXPECT_EQ(faulty.LastPaths(), (std::vector<std::string>{
                                      id + ".json", ".trash/" + id + ".json"}));
}

TEST_F(StoreTest, DeleteRecreatesMissingTrashPrivately) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Someone deleted .trash out from under the store: Delete's
    // MkdirAll mirror (store.go:395) recreates it privately, like
    // CreatePrivateChain pins created levels at 0700.
    std::error_code ec;
    fs::remove_all(dir_ / ".trash", ec);
    ASSERT_FALSE(ec);

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    const auto st = fs::status(dir_ / ".trash");
    ASSERT_TRUE(fs::is_directory(st));
    EXPECT_EQ((st.permissions() & fs::perms::owner_all), fs::perms::owner_all);
    EXPECT_EQ(
        (st.permissions() & (fs::perms::group_read | fs::perms::group_write |
                             fs::perms::group_exec | fs::perms::others_read |
                             fs::perms::others_write | fs::perms::others_exec)),
        fs::perms::none);
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
}

TEST_F(StoreTest, DeleteHasNoStateGate) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Archive the note first: Delete gates on NOTHING but readability
    // (store.go:389-393 is Read then straight to the moves).
    Patch p;
    p.state           = "archived";
    const auto edited = store_->Edit(id, p, FakeNow());
    ASSERT_TRUE(edited.has_value()) << (edited ? "" : edited.error().message);

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_TRUE(fs::exists(dir_ / ".trash" / (id + ".json")));
    EXPECT_EQ(idx_.Removals(), std::vector<std::string>({id}));
}

TEST_F(StoreTest, DeleteMovesPrefixSymlinkToDirectoryLikeGoTree) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // A prefix-matching SYMLINK-TO-DIRECTORY: Go's DirEntry.IsDir
    // reflects the DIRENT (type L, not D), so the Go tree MOVES it
    // (oracle-verified against the real store); the port's
    // symlink_status dir test must agree (ruling 6). The target sits
    // under a dot-prefixed name so enumeration never sees it.
    fs::create_directory(dir_ / ".target");
    std::error_code lec;
    fs::create_directory_symlink(dir_ / ".target", dir_ / (id + ".symdir"),
                                 lec);
    ASSERT_FALSE(lec);

    const auto r = store_->Delete(id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);

    // The symlink itself moved (rename moves the LINK, not the
    // target): gone from the notes directory, present in trash still
    // a symlink, and staged as its own alternating pair.
    EXPECT_EQ(fs::symlink_status(dir_ / (id + ".symdir")).type(),
              fs::file_type::not_found);
    EXPECT_TRUE(fs::is_symlink(dir_ / ".trash" / (id + ".symdir")));
    EXPECT_TRUE(fs::is_directory(dir_ / ".target"))
        << "the symlink TARGET must stay put";
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(
        commits[1].paths,
        (std::vector<std::string>{id + ".json", ".trash/" + id + ".json",
                                  id + ".symdir", ".trash/" + id + ".symdir"}));
}

// --- Worker transitions (slice 2.6, store.go:429-513) ------------------------

TEST_F(StoreTest, ClaimFlipsPendingToRunningWithoutCommitOrWake) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Fresh text note: the text chain starts at "tag", pending.
    ASSERT_EQ(seed->processing.step, std::string(domain::StepTag));
    ASSERT_EQ(seed->processing.status, std::string(domain::StatusPending));

    // Step the clock so "modified did not move" discriminates, and make
    // the clock COUNTING: Claim samples NO clock at all (store.go:429-443
    // never calls s.Now()).
    int clock_calls    = 0;
    const auto stepped = FakeNow() + std::chrono::seconds(1);
    store_->SetClock([&clock_calls, stepped] {
        ++clock_calls;
        return stepped;
    });
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    const auto claimed = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    EXPECT_EQ(clock_calls, 0) << "Claim must not sample the clock";
    EXPECT_EQ(wakes, 0) << "Claim must not fire the wake hook";
    EXPECT_EQ(claimed->processing.status, std::string(domain::StatusRunning));
    EXPECT_EQ(claimed->processing.step, std::string(domain::StepTag))
        << "Claim flips STATUS only, the step stays";
    EXPECT_EQ(claimed->modified, seed->modified)
        << "Claim does not stamp modified";

    // The claim RIDES INTO the next content commit: the file is written
    // (persist with commit=false still writes + upserts) but nothing
    // commits and the index hears about it.
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"status\": \"running\""), std::string::npos);
    EXPECT_EQ(idx_.Upserts().size(), 2u);
    EXPECT_EQ(vcs_.Commits().size(), 1u);  // only the add-note commit
}

TEST_F(StoreTest, ClaimRequiresPendingStatus) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto first = store_->Claim(id);
    ASSERT_TRUE(first.has_value()) << (first ? "" : first.error().message);

    // Second claim: only a PENDING note can be claimed (store.go:434-436),
    // which serializes claims per note. The %q-quoted status mirrors
    // Go's fmt.Errorf("%w: claim needs pending, status is %q", ...).
    const auto second = store_->Claim(id);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().kind, StoreErrorKind::StepMismatch);
    EXPECT_EQ(second.error().message,
              "processing step/status mismatch: claim needs pending, "
              "status is \"running\"");

    // The rejected claim left no trace: one upsert (the first claim),
    // no commit, the file still says running.
    EXPECT_EQ(idx_.Upserts().size(), 2u);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"status\": \"running\""), std::string::npos);
}

TEST_F(StoreTest, WorkerTransitionsSurfaceReadErrors) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto missing_claim = store_->Claim(kUlidA);
    ASSERT_FALSE(missing_claim.has_value());
    EXPECT_EQ(missing_claim.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(missing_claim.error().message,
              "note not found: " + std::string(kUlidA));

    const auto missing_complete = store_->CompleteStep(
        kUlidA, "tag", [](domain::Note&) {}, "transcribe x");
    ASSERT_FALSE(missing_complete.has_value());
    EXPECT_EQ(missing_complete.error().kind, StoreErrorKind::NotFound);

    const auto missing_fail =
        store_->FailStep(kUlidA, "tag", 0, std::nullopt, "");
    ASSERT_FALSE(missing_fail.has_value());
    EXPECT_EQ(missing_fail.error().kind, StoreErrorKind::NotFound);

    // The strict ULID gate rejects malformed ids before any filesystem
    // contact (ruling 8); all three transitions inherit it through the
    // same read_locked funnel, so one representative pin suffices.
    const auto evil = store_->Claim("../evil");
    ASSERT_FALSE(evil.has_value());
    EXPECT_EQ(evil.error().kind, StoreErrorKind::NotFound);
    EXPECT_EQ(evil.error().message, "note not found: ../evil");
}

TEST_F(StoreTest, CompleteStepAdvancesChainResetsBookkeepingAndCommits) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    ASSERT_EQ(seed->processing.step, std::string(domain::StepTranscribe));

    // The real worker flow: claim, fail WITH a retry schedule (pending,
    // retry bookkeeping set), claim again (retry_count SURVIVES the
    // claim), then complete. CompleteStep must RESET the bookkeeping.
    const auto claimed = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    const auto failed = store_->FailStep(id, "transcribe", 2,
                                         FakeInstant() + std::chrono::hours(24),
                                         "whisper died");
    ASSERT_TRUE(failed.has_value()) << (failed ? "" : failed.error().message);
    ASSERT_EQ(failed->processing.retry_count, 2);
    const auto reclamed = store_->Claim(id);
    ASSERT_TRUE(reclamed.has_value())
        << (reclamed ? "" : reclamed.error().message);
    ASSERT_EQ(reclamed->processing.retry_count, 2)
        << "Claim must not touch the retry bookkeeping";

    // CompleteStep samples the clock EXACTLY ONCE (the modified stamp,
    // store.go:460) and fires the wake hook (store.go:473 passes
    // wake=true).
    int clock_calls    = 0;
    const auto stepped = FakeNow() + std::chrono::seconds(3);
    store_->SetClock([&clock_calls, stepped] {
        ++clock_calls;
        return stepped;
    });
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    const auto done = store_->CompleteStep(
        id, "transcribe",
        [](domain::Note& n) {
            // The audio note starts entry-less; apply adds a transcript
            // entry with a ZERO stamp (must be filled) and bumps the
            // priority (must ride into the commit).
            n.entries.push_back(
                domain::Entry{1, {}, "transcript", "hello world"});
            n.priority = 7;
        },
        "transcribe " + id);
    ASSERT_TRUE(done.has_value()) << (done ? "" : done.error().message);

    // Chain advance: audio transcribe -> tag, back to pending.
    EXPECT_EQ(done->processing.step, std::string(domain::StepTag));
    EXPECT_EQ(done->processing.status, std::string(domain::StatusPending));
    // Bookkeeping reset (store.go:459 replaces the whole Processing).
    EXPECT_EQ(done->processing.retry_count, 0);
    EXPECT_FALSE(done->processing.next_retry_at.has_value());
    EXPECT_FALSE(done->processing.last_error.has_value());
    // One clock sample, landing on modified.
    EXPECT_EQ(clock_calls, 1);
    EXPECT_EQ(done->modified, stepped);
    // The zero entry stamp was filled with modified (store.go:461-465).
    ASSERT_EQ(done->entries.size(), 1u);
    EXPECT_EQ(done->entries[0].ts, stepped);
    // Hash recomputed over the entries (store.go:469).
    EXPECT_EQ(done->dedup.content_hash, ContentHash(done->entries));
    EXPECT_EQ(done->priority, 7);

    // The commit carries the CALLER's message over the JSON alone.
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "transcribe " + id);
    EXPECT_EQ(commits[1].paths, std::vector<std::string>({id + ".json"}));
    EXPECT_EQ(wakes, 1);
    // Upserts: create, claim, fail, claim, complete.
    EXPECT_EQ(idx_.Upserts().size(), 5u);

    // The file on disk reflects the completion.
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"status\": \"pending\""), std::string::npos);
    EXPECT_NE(file.find("\"priority\": 7"), std::string::npos);
    EXPECT_NE(file.find("hello world"), std::string::npos);
}

TEST_F(StoreTest, CompleteStepGateMirrorsGoFormat) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Premature completion (pending, never claimed): the gate demands
    // step/running and reports what it HAS (store.go:454-457, %s not %q).
    const auto premature = store_->CompleteStep(
        id, "transcribe", [](domain::Note&) {}, "transcribe x");
    ASSERT_FALSE(premature.has_value());
    EXPECT_EQ(premature.error().kind, StoreErrorKind::StepMismatch);
    EXPECT_EQ(premature.error().message,
              "processing step/status mismatch: want transcribe/running, "
              "have transcribe/pending");

    // Wrong step while running.
    const auto claimed = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    const auto wrong =
        store_->CompleteStep(id, "tag", [](domain::Note&) {}, "transcribe x");
    ASSERT_FALSE(wrong.has_value());
    EXPECT_EQ(wrong.error().message,
              "processing step/status mismatch: want tag/running, "
              "have transcribe/running");

    // Neither gate breach left a trace.
    EXPECT_EQ(idx_.Upserts().size(), 2u);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, CompleteStepValidateFailureBlocksPersist) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    const auto claimed   = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    const std::string before = ReadFile(dir_ / (id + ".json"));

    // apply poisons the state; validate (store.go:470-472) runs AFTER
    // apply and BEFORE persist, so nothing reaches the disk or the
    // index or the commit.
    const auto r = store_->CompleteStep(
        id, "transcribe", [](domain::Note& n) { n.state = "bogus"; },
        "transcribe " + id);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message, "invalid state \"bogus\"");
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), before);
    EXPECT_EQ(idx_.Upserts().size(), 2u);  // create + claim only
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, CompleteStepFillsOnlyMissingEntryStamps) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    const auto claimed   = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);

    const auto stepped = FakeNow() + std::chrono::seconds(5);
    store_->SetClock([stepped] { return stepped; });

    const auto done = store_->CompleteStep(
        id, "transcribe",
        [](domain::Note& n) {
            // One entry WITH a stamp (keeps it), one ZERO stamp (gets
            // filled with modified).
            n.entries.push_back(
                domain::Entry{1, FakeInstant(), "text", "kept"});
            n.entries.push_back(domain::Entry{2, {}, "transcript", "filled"});
        },
        "transcribe " + id);
    ASSERT_TRUE(done.has_value()) << (done ? "" : done.error().message);
    ASSERT_EQ(done->entries.size(), 2u);
    EXPECT_EQ(done->entries[0].ts, FakeInstant()) << "a set stamp must survive";
    EXPECT_EQ(done->entries[1].ts, stepped)
        << "a zero stamp must be filled with modified";
}

TEST_F(StoreTest, FailStepWithNextRetryKeepsPendingTruncatesAndWakes) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    const auto claimed   = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);

    // FailStep samples NO clock (store.go:483-513 never calls s.Now()).
    int clock_calls = 0;
    store_->SetClock([&clock_calls] {
        ++clock_calls;
        return FakeNow();
    });
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    // A FRACTIONAL nextRetry: truncTime (store.go:495) floors it to
    // whole seconds, and the note goes back to PENDING for retry.
    const auto frac = FakeInstant() + std::chrono::hours(24);
    const auto r = store_->FailStep(id, "transcribe", 2, frac, "whisper died");
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(clock_calls, 0) << "FailStep must not sample the clock";
    EXPECT_EQ(wakes, 1) << "FailStep FIRES the wake hook (store.go:502)";
    EXPECT_EQ(r->processing.status, std::string(domain::StatusPending));
    EXPECT_EQ(r->processing.retry_count, 2);
    EXPECT_EQ(r->processing.step, std::string(domain::StepTranscribe))
        << "FailStep does not advance the step";
    const auto expected_trunc = Clock::time_point(
        std::chrono::nanoseconds((kFakeEpochSec + 86400) * 1000000000LL));
    ASSERT_TRUE(r->processing.next_retry_at.has_value());
    EXPECT_EQ(*r->processing.next_retry_at, expected_trunc);
    ASSERT_TRUE(r->processing.last_error.has_value());
    EXPECT_EQ(*r->processing.last_error, "whisper died");

    // Bookkeeping persists WITHOUT a commit (DESIGN.md 10: "Not
    // committed: retry bookkeeping").
    EXPECT_EQ(vcs_.Commits().size(), 1u);
    EXPECT_EQ(idx_.Upserts().size(), 3u);
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"retry_count\": 2"), std::string::npos);
    EXPECT_NE(file.find("\"last_error\": \"whisper died\""), std::string::npos);
    EXPECT_NE(file.find("\"next_retry_at\": \"2026-12-07T15:30:44Z\""),
              std::string::npos)
        << "the truncated stamp, fraction stripped";
    EXPECT_EQ(file.find(".789"), std::string::npos);
}

TEST_F(StoreTest, FailStepWithoutNextRetryMarksFailedPermanently) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    const auto claimed   = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    // Disengaged nextRetry: permanently FAILED (store.go:498-501), and
    // the last_error is ENGAGED EVEN WHEN EMPTY (store.go:493-494 takes
    // the address of the string unconditionally).
    const auto r = store_->FailStep(id, "transcribe", 3, std::nullopt, "");
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(r->processing.status, std::string(domain::StatusFailed));
    EXPECT_FALSE(r->processing.next_retry_at.has_value());
    EXPECT_EQ(r->processing.retry_count, 3);
    ASSERT_TRUE(r->processing.last_error.has_value());
    EXPECT_EQ(*r->processing.last_error, "");
    EXPECT_EQ(wakes, 1);
    EXPECT_EQ(vcs_.Commits().size(), 1u);

    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"status\": \"failed\""), std::string::npos);
    EXPECT_NE(file.find("\"last_error\": \"\""), std::string::npos);
}

TEST_F(StoreTest, FailStepGateMirrorsCompleteStepGate) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Same gate shape as CompleteStep (store.go:488-491): demanding
    // step/running, reporting what it has, %s not %q.
    const auto r = store_->FailStep(id, "transcribe", 1, std::nullopt, "boom");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::StepMismatch);
    EXPECT_EQ(r.error().message,
              "processing step/status mismatch: want transcribe/running, "
              "have transcribe/pending");
    EXPECT_EQ(idx_.Upserts().size(), 1u);
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, CompleteStepTerminalAdvanceRestsAtNone) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // The text chain is tag -> embed -> NONE (the terminal rest state,
    // note.go:114-122). Walk it to the end through the store: each
    // completion needs a fresh claim, and the terminal advance rests at
    // "none" FOREVER (NextStep finds no "none" in any chain and returns
    // StepNone), so a completion at "none" stays at "none".
    const auto c1 = store_->Claim(id);
    ASSERT_TRUE(c1.has_value()) << (c1 ? "" : c1.error().message);
    const auto s1 =
        store_->CompleteStep(id, "tag", [](domain::Note&) {}, "tag " + id);
    ASSERT_TRUE(s1.has_value()) << (s1 ? "" : s1.error().message);
    EXPECT_EQ(s1->processing.step, std::string(domain::StepEmbed));
    EXPECT_EQ(s1->processing.status, std::string(domain::StatusPending));

    const auto c2 = store_->Claim(id);
    ASSERT_TRUE(c2.has_value()) << (c2 ? "" : c2.error().message);
    const auto s2 =
        store_->CompleteStep(id, "embed", [](domain::Note&) {}, "embed " + id);
    ASSERT_TRUE(s2.has_value()) << (s2 ? "" : s2.error().message);
    EXPECT_EQ(s2->processing.step, std::string(domain::StepNone));
    EXPECT_EQ(s2->processing.status, std::string(domain::StatusPending));

    // Resting at the terminal step: claimable, completable, still none.
    const auto c3 = store_->Claim(id);
    ASSERT_TRUE(c3.has_value()) << (c3 ? "" : c3.error().message);
    const auto s3 =
        store_->CompleteStep(id, "none", [](domain::Note&) {}, "none " + id);
    ASSERT_TRUE(s3.has_value()) << (s3 ? "" : s3.error().message);
    EXPECT_EQ(s3->processing.step, std::string(domain::StepNone));
    EXPECT_EQ(s3->processing.status, std::string(domain::StatusPending));
}

TEST_F(StoreTest, ClaimRejectionQuotesFailedStatusToo) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Drive the note to PERMANENTLY FAILED, then claim: the identical
    // gate branch quotes the offending status, so the %q path must
    // render "failed" exactly as it rendered "running".
    const auto claimed = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    const auto failed =
        store_->FailStep(id, "transcribe", 1, std::nullopt, "dead");
    ASSERT_TRUE(failed.has_value()) << (failed ? "" : failed.error().message);
    ASSERT_EQ(failed->processing.status, std::string(domain::StatusFailed));

    const auto r = store_->Claim(id);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::StepMismatch);
    EXPECT_EQ(r.error().message,
              "processing step/status mismatch: claim needs pending, "
              "status is \"failed\"");
    // The rejected claim left no trace.
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

// --- Worker support: buffers and boot recovery (slice 2.7)
// --------------------

TEST_F(StoreTest, AudioBuffersListsNumberedBuffersInCaptureOrder) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Hand-place more buffers: the NUMBER decides the order, not the
    // name (store.go:563 sorts by num), so 10 trails 2 even though it
    // leads lexicographically. Signed middles and upper-case extensions
    // are valid (strconv.Atoi accepts '+', parseBufferName lowers).
    WriteFile(dir_ / (id + ".2.m4a"), "two");
    WriteFile(dir_ / (id + ".3.ogg"), "three");
    WriteFile(dir_ / (id + ".+4.flac"), "four");
    WriteFile(dir_ / (id + ".5.WAV"), "five");
    WriteFile(dir_ / (id + ".10.wav"), "ten");
    // A prefix-matching DIRECTORY is skipped (store.go:556-558).
    fs::create_directory(dir_ / (id + ".junk"));

    const auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value()) << (bufs ? "" : bufs.error().message);
    EXPECT_EQ(*bufs, (std::vector<std::string>{id + ".1.m4a", id + ".2.m4a",
                                               id + ".3.ogg", id + ".+4.flac",
                                               id + ".5.WAV", id + ".10.wav"}));
}

TEST_F(StoreTest, AudioBuffersIgnoresForeignAndMalformedNames) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Every one of these fails parseBufferName (store.go:520-540):
    // zero number, non-numeric middle, unsupported extension, garbage
    // middle, foreign prefix, dash-separated name, dot-hidden name,
    // NO DOT at all ("<id>.m4a": mid has no '.'), and the dot == 0
    // shape ("<id>..m4a": empty middle before the dot).
    WriteFile(dir_ / (id + ".0.m4a"), "zero");
    WriteFile(dir_ / (id + ".x.m4a"), "letters");
    WriteFile(dir_ / (id + ".1.exe"), "wrong ext");
    WriteFile(dir_ / (id + ".abc.m4a"), "garbage");
    WriteFile(dir_ / (std::string(kUlidB) + ".1.m4a"), "foreign");
    WriteFile(dir_ / (id + "-other.m4a"), "dash");
    WriteFile(dir_ / ("." + id + ".1.m4a"), "hidden");
    WriteFile(dir_ / (id + ".m4a"), "no dot");
    WriteFile(dir_ / (id + "..m4a"), "empty middle");

    const auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value()) << (bufs ? "" : bufs.error().message);
    EXPECT_EQ(*bufs, std::vector<std::string>({id + ".1.m4a"}))
        << "only the well-formed numbered buffer of THIS id survives";
}

TEST_F(StoreTest, AudioBuffersHasNoExistenceGate) {
    ASSERT_TRUE(store_->Init().has_value());
    // Go's AudioBuffers never checks the note's existence and never
    // joins the id into a path (store.go:545-569): an unknown id simply
    // enumerates nothing, and a traversal-shaped id can never reach the
    // filesystem because only DIRECTORY LISTING names are examined.
    const auto unknown = store_->AudioBuffers(kUlidA);
    ASSERT_TRUE(unknown.has_value())
        << (unknown ? "" : unknown.error().message);
    EXPECT_TRUE(unknown->empty());
    const auto evil = store_->AudioBuffers("../evil");
    ASSERT_TRUE(evil.has_value()) << (evil ? "" : evil.error().message);
    EXPECT_TRUE(evil->empty());
}

TEST_F(StoreTest, ReadBufferReturnsBytesAndRejectsForeignNames) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    const auto bytes = store_->ReadBuffer(id, id + ".1.m4a");
    ASSERT_TRUE(bytes.has_value()) << (bytes ? "" : bytes.error().message);
    EXPECT_EQ(*bytes, Bytes("payload"));

    // filepath.Base normalization: a "./"-prefixed name of the note's
    // OWN buffer is accepted (Base strips the prefix, store.go:577).
    const auto dotted = store_->ReadBuffer(id, "./" + id + ".1.m4a");
    ASSERT_TRUE(dotted.has_value()) << (dotted ? "" : dotted.error().message);
    EXPECT_EQ(*dotted, Bytes("payload"));
    // ..-prefixed too: Base reduces it to the bare name.
    const auto parented = store_->ReadBuffer(id, "../" + id + ".1.m4a");
    ASSERT_TRUE(parented.has_value())
        << (parented ? "" : parented.error().message);
    EXPECT_EQ(*parented, Bytes("payload"));

    // Rejections: the "notestore: %q is not an audio buffer of %s"
    // shape (store.go:575), %q-quoted name.
    auto expect_rejected = [&](const std::string& name) {
        const auto r = store_->ReadBuffer(id, name);
        ASSERT_FALSE(r.has_value()) << name;
        EXPECT_EQ(r.error().kind, StoreErrorKind::Validation) << name;
        EXPECT_EQ(r.error().message, "notestore: " + domain::QuoteGo(name) +
                                         " is not an audio buffer of " + id)
            << name;
    };
    expect_rejected(id + ".json");                    // the note itself
    expect_rejected(id + ".1.exe");                   // unsupported extension
    expect_rejected(id + ".0.m4a");                   // zero number
    expect_rejected(id + ".x.m4a");                   // non-numeric middle
    expect_rejected(std::string(kUlidB) + ".1.m4a");  // foreign id
    expect_rejected("../../etc/passwd");  // true traversal: Base saves it

    // A well-formed name whose file is absent: the raw read error,
    // flattened (store.go:577 returns os.ReadFile's error verbatim).
    const auto phantom = store_->ReadBuffer(id, id + ".9.m4a");
    ASSERT_FALSE(phantom.has_value());
    EXPECT_EQ(phantom.error().kind, StoreErrorKind::Io);
    EXPECT_EQ(phantom.error().message, "No such file or directory");
}

TEST_F(StoreTest, DeleteBuffersRemovesAndCommitsConditionally) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    WriteFile(dir_ / (id + ".2.m4a"), "two");

    // Happy path: both buffers removed, the commit carries the names
    // AS GIVEN (store.go:596 passes names, not basenames), and neither
    // the index nor the wake hook is involved (buffers are not indexed
    // content; deletion arms no pending note).
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });
    const std::size_t upserts_before = idx_.Upserts().size();
    const auto r = store_->DeleteBuffers(id, {id + ".1.m4a", id + ".2.m4a"},
                                         "transcribe " + id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_FALSE(fs::exists(dir_ / (id + ".1.m4a")));
    EXPECT_FALSE(fs::exists(dir_ / (id + ".2.m4a")));
    EXPECT_EQ(wakes, 0);
    EXPECT_EQ(idx_.Upserts().size(), upserts_before);
    const auto commits = vcs_.Commits();
    ASSERT_EQ(commits.size(), 2u);
    EXPECT_EQ(commits[1].message, "transcribe " + id);
    EXPECT_EQ(commits[1].paths,
              (std::vector<std::string>{id + ".1.m4a", id + ".2.m4a"}));

    // Empty commit message: removals happen, NO commit (store.go:595).
    WriteFile(dir_ / (id + ".3.m4a"), "three");
    const auto nocmt = store_->DeleteBuffers(id, {id + ".3.m4a"}, "");
    ASSERT_TRUE(nocmt.has_value()) << (nocmt ? "" : nocmt.error().message);
    EXPECT_FALSE(fs::exists(dir_ / (id + ".3.m4a")));
    EXPECT_EQ(vcs_.Commits().size(), 2u);

    // Empty name list with a message: the len(names) > 0 guard skips
    // the commit (store.go:595).
    const auto empty = store_->DeleteBuffers(id, {}, "transcribe x");
    ASSERT_TRUE(empty.has_value()) << (empty ? "" : empty.error().message);
    EXPECT_EQ(vcs_.Commits().size(), 2u);

    // Already-deleted buffers are NOT an error (store.go:591 tolerates
    // IsNotExist): a crashed step re-runs indistinguishably (DESIGN.md
    // 4). The commit still runs (names non-empty, msg set).
    const auto ghost =
        store_->DeleteBuffers(id, {id + ".7.m4a"}, "transcribe " + id);
    ASSERT_TRUE(ghost.has_value()) << (ghost ? "" : ghost.error().message);
    EXPECT_EQ(vcs_.Commits().size(), 3u);
    EXPECT_EQ(vcs_.Commits()[2].paths,
              std::vector<std::string>({id + ".7.m4a"}));

    // THE DISCRIMINATING PIN for "names AS GIVEN" (store.go:596): a
    // "./"-prefixed name keeps its prefix in the recorded commit paths
    // while the removal still happens through the basename join. Bare
    // names cannot tell the two behaviours apart; this case can.
    WriteFile(dir_ / (id + ".8.m4a"), "eight");
    const auto prefixed =
        store_->DeleteBuffers(id, {"./" + id + ".8.m4a"}, "cleanup " + id);
    ASSERT_TRUE(prefixed.has_value())
        << (prefixed ? "" : prefixed.error().message);
    EXPECT_FALSE(fs::exists(dir_ / (id + ".8.m4a")));
    EXPECT_EQ(vcs_.Commits().size(), 4u);
    EXPECT_EQ(vcs_.Commits()[3].paths,
              std::vector<std::string>{"./" + id + ".8.m4a"});
}

TEST_F(StoreTest, DeleteBuffersCommitErrorPropagatesVerbatim) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // The commit error propagates VERBATIM (store.go:597-598), no wrap.
    // The ghost name keeps the removal tolerant (ENOENT) so the flow
    // reaches the commit with the faulty VCS wired in.
    FaultVcs faulty;
    Store failing(dir_, faulty, idx_);
    failing.SetClock(FakeInstant);

    const auto r = failing.DeleteBuffers(id, {id + ".9.m4a"}, "cleanup");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().message, "boom");
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);
    EXPECT_EQ(faulty.Calls(), 1);
    EXPECT_EQ(faulty.LastMessage(), "cleanup");
}

TEST_F(StoreTest, BufferNamesWithTrailingSlashMatchGoBaseSemantics) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // Go's filepath.Base strips trailing separators BEFORE the
    // ownership check (probed: Base("<id>.1.m4a/") == "<id>.1.m4a"),
    // while libstdc++'s path::filename() returns "" for the same
    // input. The GoBase replica is used at the ownership check AND
    // both joins, so the trailing-slash name is ACCEPTED here exactly
    // as in Go — and the joins still resolve through the basename.
    const auto bytes = store_->ReadBuffer(id, id + ".1.m4a/");
    ASSERT_TRUE(bytes.has_value()) << (bytes ? "" : bytes.error().message);
    EXPECT_EQ(*bytes, Bytes("payload"));

    // Removal through the trailing-slash name: the file goes via the
    // basename join, and the commit records the name AS GIVEN (slash
    // and all, store.go:596).
    const auto r = store_->DeleteBuffers(id, {id + ".1.m4a/"}, "cleanup " + id);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_FALSE(fs::exists(dir_ / (id + ".1.m4a")));
    EXPECT_EQ(vcs_.Commits().size(), 2u);
    EXPECT_EQ(vcs_.Commits()[1].paths,
              std::vector<std::string>({id + ".1.m4a/"}));
}

TEST_F(StoreTest, AudioBuffersEnumeratesPrefixSymlinkToDirectory) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // K7's second clause: the dir test uses the entry's OWN type, so a
    // prefix-matching symlink-to-directory that parses as a buffer name
    // is ENUMERATED (Go's DirEntry.IsDir is false for it; ruling 6).
    fs::create_directory(dir_ / ".target");
    std::error_code lec;
    fs::create_directory_symlink(dir_ / ".target", dir_ / (id + ".6.m4a"), lec);
    ASSERT_FALSE(lec);

    const auto bufs = store_->AudioBuffers(id);
    ASSERT_TRUE(bufs.has_value()) << (bufs ? "" : bufs.error().message);
    EXPECT_EQ(*bufs, (std::vector<std::string>{id + ".1.m4a", id + ".6.m4a"}));
}

TEST_F(StoreTest, DeleteBuffersValidatesEveryNameBeforeRemovingAny) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    WriteFile(dir_ / (id + ".2.m4a"), "two");

    // The validation pass (store.go:585-589) runs BEFORE any removal:
    // a mixed list aborts whole, the good buffer stays on disk.
    const auto r = store_->DeleteBuffers(id, {id + ".1.m4a", id + ".1.exe"},
                                         "transcribe " + id);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Validation);
    EXPECT_EQ(r.error().message,
              "notestore: " + domain::QuoteGo(id + ".1.exe") +
                  " is not an audio buffer of " + id);
    EXPECT_TRUE(fs::exists(dir_ / (id + ".1.m4a")))
        << "validation-first: the good buffer must survive";
    EXPECT_TRUE(fs::exists(dir_ / (id + ".2.m4a")));
    EXPECT_EQ(vcs_.Commits().size(), 1u);
}

TEST_F(StoreTest, ResetToPendingFlipsRunningBackWithoutSideEffects) {
    ASSERT_TRUE(store_->Init().has_value());
    CreateRequest req;
    req.source_kind = "audio";
    req.audio       = Bytes("payload");
    req.audio_ext   = "m4a";
    const auto seed = store_->Create(req);
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;
    const auto claimed   = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    ASSERT_EQ(claimed->processing.status, std::string(domain::StatusRunning));

    // Boot recovery (DESIGN.md 6 rule 3): the running note goes back to
    // pending. BOOKKEEPING ONLY: modified untouched (the stepped clock
    // proves no stamp was taken), no commit, no wake, but the file IS
    // persisted and the index upserted (store.go:614).
    int clock_calls    = 0;
    const auto stepped = FakeNow() + std::chrono::seconds(7);
    store_->SetClock([&clock_calls, stepped] {
        ++clock_calls;
        return stepped;
    });
    int wakes = 0;
    store_->SetWorkerWake([&wakes] { ++wakes; });

    const auto reset = store_->ResetToPending(id);
    ASSERT_TRUE(reset.has_value()) << (reset ? "" : reset.error().message);
    EXPECT_EQ(reset->processing.status, std::string(domain::StatusPending));
    EXPECT_EQ(clock_calls, 0) << "ResetToPending must not sample the clock";
    EXPECT_EQ(wakes, 0) << "ResetToPending must not fire the wake hook";
    EXPECT_EQ(reset->modified, seed->modified)
        << "modified is untouched (bookkeeping only)";
    const std::string file = ReadFile(dir_ / (id + ".json"));
    EXPECT_NE(file.find("\"status\": \"pending\""), std::string::npos);
    EXPECT_EQ(vcs_.Commits().size(), 1u);  // no commit
    EXPECT_EQ(idx_.Upserts().size(), 3u);  // create + claim + reset

    // The Go "note re-armed after boot" log line fired through the
    // store logger since the logging slice; git_test.cc pins it.
}

TEST_F(StoreTest, ResetToPendingIsANoOpForAnyOtherStatus) {
    ASSERT_TRUE(store_->Init().has_value());
    const auto seed = store_->Create(TextReq("seed"));
    ASSERT_TRUE(seed.has_value()) << (seed ? "" : seed.error().message);
    const std::string id = seed->id;

    // PENDING: no-op, no persist at all (store.go:610-612 returns
    // BEFORE the stamp/persist): upserts and the file stay untouched.
    const std::string before = ReadFile(dir_ / (id + ".json"));
    const auto pending       = store_->ResetToPending(id);
    ASSERT_TRUE(pending.has_value())
        << (pending ? "" : pending.error().message);
    EXPECT_EQ(pending->processing.status, std::string(domain::StatusPending));
    EXPECT_EQ(idx_.Upserts().size(), 1u);
    EXPECT_EQ(ReadFile(dir_ / (id + ".json")), before);

    // FAILED: also a no-op.
    const auto claimed = store_->Claim(id);
    ASSERT_TRUE(claimed.has_value())
        << (claimed ? "" : claimed.error().message);
    const auto failed = store_->FailStep(id, "tag", 1, std::nullopt, "dead");
    ASSERT_TRUE(failed.has_value()) << (failed ? "" : failed.error().message);
    const std::size_t upserts_after_failed = idx_.Upserts().size();
    const auto again                       = store_->ResetToPending(id);
    ASSERT_TRUE(again.has_value()) << (again ? "" : again.error().message);
    EXPECT_EQ(again->processing.status, std::string(domain::StatusFailed));
    EXPECT_EQ(idx_.Upserts().size(), upserts_after_failed);
    EXPECT_EQ(vcs_.Commits().size(), 1u);

    // Read errors surface verbatim.
    const auto missing = store_->ResetToPending(kUlidA);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().kind, StoreErrorKind::NotFound);
}

TEST_F(StoreTest, SupportedAudioExtNormalizesAndChecksMembership) {
    // store.go:773-775: lower(strip-leading-dot(trim(ext))) then
    // membership. The API layer uses it for 415 decisions.
    EXPECT_TRUE(SupportedAudioExt("m4a"));
    EXPECT_TRUE(SupportedAudioExt("M4A"));
    EXPECT_TRUE(SupportedAudioExt(".wav"));
    EXPECT_TRUE(SupportedAudioExt("  ogg  "));
    EXPECT_TRUE(SupportedAudioExt("FLAC"));
    EXPECT_FALSE(SupportedAudioExt("exe"));
    EXPECT_FALSE(SupportedAudioExt(""));
    EXPECT_FALSE(SupportedAudioExt("m4"));
    EXPECT_FALSE(SupportedAudioExt("m4aa"));
    // Disclosure 3's inverse direction: an extension padded with exotic
    // Unicode whitespace normalises in Go (accepted) but fails here.
    EXPECT_FALSE(SupportedAudioExt("m4a\u00a0"));
}

}  // namespace
}  // namespace lucien::store
