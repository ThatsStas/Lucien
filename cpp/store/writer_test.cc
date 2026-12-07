// Writer tests: the atomic-write contract of store.go's writeAtomic
// (store.go:690-729). Readers never see a half-written note; the temp
// file never survives; the target lands 0600.

#include "writer.h"

#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace lucien::store {
namespace {

class WriterTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() /
               ("lucien-writer-" + std::to_string(::getpid()) + "-" +
                std::to_string(next_tag_++));
        std::filesystem::create_directories(dir_);
    }

    void TearDown() override {
        std::error_code ec;
        // Undo any restrictive modes so the recursive remove succeeds.
        std::filesystem::permissions(dir_,
                                     std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        std::filesystem::remove_all(dir_, ec);
    }

    static std::vector<std::byte> Bytes(std::string_view s) {
        std::vector<std::byte> v(s.size());
        for (std::size_t i = 0; i < s.size(); ++i) {
            v[i] = static_cast<std::byte>(static_cast<unsigned char>(s[i]));
        }
        return v;
    }

    static std::string ReadFile(const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f),
                           std::istreambuf_iterator<char>());
    }

    std::size_t TmpLitter() const {
        std::size_t n = 0;
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(dir_, ec)) {
            if (e.path().filename().string().starts_with(".tmp-")) ++n;
        }
        return n;
    }

    std::filesystem::path dir_;

  private:
    static inline std::size_t next_tag_ = 0;
};

TEST_F(WriterTest, HappyPathLandsBytesAtMode0600WithNoTmpLitter) {
    const auto target = dir_ / "note.json";
    const auto data = Bytes("{\"hello\": \"world\"}\n");
    const auto r = WriteAtomic(target, data);
    ASSERT_TRUE(r.has_value()) << (r ? "" : r.error().message);
    EXPECT_EQ(ReadFile(target), "{\"hello\": \"world\"}\n");
    const auto perms = std::filesystem::status(target).permissions();
    const auto non_owner = std::filesystem::perms::group_read |
                           std::filesystem::perms::group_write |
                           std::filesystem::perms::group_exec |
                           std::filesystem::perms::others_read |
                           std::filesystem::perms::others_write |
                           std::filesystem::perms::others_exec;
    EXPECT_TRUE((perms & std::filesystem::perms::owner_read) !=
                std::filesystem::perms::none);
    EXPECT_TRUE((perms & std::filesystem::perms::owner_write) !=
                std::filesystem::perms::none);
    // All six non-owner bits absent, not just the read bits.
    EXPECT_TRUE((perms & non_owner) == std::filesystem::perms::none);
    EXPECT_EQ(TmpLitter(), 0u);
}

TEST_F(WriterTest, OverwriteReplacesAtomically) {
    const auto target = dir_ / "note.json";
    ASSERT_TRUE(WriteAtomic(target, Bytes("old content")).has_value());
    ASSERT_TRUE(WriteAtomic(target, Bytes("new content, longer than before")).has_value());
    EXPECT_EQ(ReadFile(target), "new content, longer than before");
    EXPECT_EQ(TmpLitter(), 0u);
}

TEST_F(WriterTest, EmptyPayloadIsFine) {
    const auto target = dir_ / "empty.bin";
    const std::vector<std::byte> none;
    ASSERT_TRUE(WriteAtomic(target, none).has_value());
    EXPECT_EQ(ReadFile(target), "");
    EXPECT_EQ(TmpLitter(), 0u);
}

TEST_F(WriterTest, LargePayloadIsExact) {
    // 1 MiB of reproducible pseudo-random bytes.
    std::mt19937_64 rng(0xC0FFEEULL);
    std::vector<std::byte> data(1u << 20);
    for (auto& b : data) {
        b = static_cast<std::byte>(static_cast<unsigned char>(rng() & 0xFF));
    }
    const auto target = dir_ / "big.bin";
    ASSERT_TRUE(WriteAtomic(target, data).has_value());
    EXPECT_EQ(ReadFile(target).size(), data.size());
    std::size_t i = 0;
    for (char c : ReadFile(target)) {
        EXPECT_EQ(static_cast<unsigned char>(c),
                  static_cast<unsigned char>(data[i++]));
    }
    EXPECT_EQ(TmpLitter(), 0u);
}

TEST_F(WriterTest, MissingParentYieldsIoErrorAndCreatesNothing) {
    const auto target = dir_ / "no-such-dir" / "note.json";
    const auto r = WriteAtomic(target, Bytes("x"));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);
    EXPECT_FALSE(std::filesystem::exists(dir_ / "no-such-dir"));
}

TEST_F(WriterTest, ReadOnlyDirYieldsIoErrorWithoutTmpLitter) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root ignores directory permissions";
    }
    std::filesystem::permissions(dir_,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace);
    const auto r = WriteAtomic(dir_ / "note.json", Bytes("x"));
    std::filesystem::permissions(dir_,
                                 std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().kind, StoreErrorKind::Io);
    EXPECT_EQ(TmpLitter(), 0u);
}

TEST_F(WriterTest, UnrelatedFilesSurvive) {
    const auto keeper = dir_ / "keeper.json";
    ASSERT_TRUE(WriteAtomic(keeper, Bytes("keep me")).has_value());
    const auto stranger = dir_ / ".tmp-stranger";
    ASSERT_TRUE(WriteAtomic(stranger, Bytes("not mine")).has_value());
    ASSERT_TRUE(WriteAtomic(dir_ / "target.json", Bytes("payload")).has_value());
    EXPECT_EQ(ReadFile(keeper), "keep me");
    EXPECT_EQ(ReadFile(stranger), "not mine");
    EXPECT_EQ(ReadFile(dir_ / "target.json"), "payload");
}

TEST_F(WriterTest, BurstOfSequentialWritesLeavesNoCollisions) {
    const auto target = dir_ / "burst.json";
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(WriteAtomic(target, Bytes("iteration " + std::to_string(i)))
                        .has_value());
    }
    EXPECT_EQ(ReadFile(target), "iteration 9");
    EXPECT_EQ(TmpLitter(), 0u);
}

}  // namespace
}  // namespace lucien::store
