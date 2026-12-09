// Behavioural spec for the ULID port, grounded in oklog/ulid v2.1.2's own
// test suite: the known-answer vector comes from TestAlizainCompatibility,
// the strict-parser rejections from TestParseStrictInvalidCharacters, and
// the laxness this port deliberately does NOT reproduce is documented by
// oklog's TestParseRobustness (arbitrary bytes pass the non-strict Parse).

#include "ulid.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace lucien::ulid {
namespace {

// oklog TestAlizainCompatibility: ms 1469918176385 with ten zero bytes
// encodes to exactly this string.
constexpr uint64_t kVectorMs        = 1469918176385ULL;
constexpr const char* kVectorString = "01ARYZ6S410000000000000000";

uint64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Ten bytes, all zero except the last, so increment tests can predict the
// carry-free result.
std::array<unsigned char, 10> Pattern(unsigned char last) {
    std::array<unsigned char, 10> p{};
    p[9] = last;
    return p;
}

std::vector<unsigned char> Vec(const Id& id) { return {id.begin(), id.end()}; }

TEST(KnownAnswer, EncodesAndDecodes) {
    FixedSource zeros;
    const auto id = New(kVectorMs, zeros);
    ASSERT_TRUE(id.has_value());
    EXPECT_EQ(ToString(*id), kVectorString);

    const auto parsed = Parse(kVectorString);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(Vec(*parsed), Vec(*id));
    EXPECT_EQ(TimeMs(*parsed), kVectorMs);
}

TEST(Encoding, ShapeAndAlphabet) {
    RandomSource src;
    const uint64_t ms = NowMs();
    const auto id     = New(ms, src);
    ASSERT_TRUE(id.has_value());
    const std::string s = ToString(*id);
    EXPECT_EQ(s.size(), kEncodedSize);
    for (const char c : s) {
        EXPECT_NE(kEncoding.find(c), std::string::npos) << "char " << c;
    }
    EXPECT_EQ(TimeMs(*id), ms);
}

TEST(Ordering, IncreasingMillisecondsSortLexicographically) {
    FixedSource src(Pattern(7));
    std::string prev;
    for (uint64_t ms = kVectorMs; ms < kVectorMs + 100; ++ms) {
        const auto id = New(ms, src);
        ASSERT_TRUE(id.has_value());
        const std::string s = ToString(*id);
        EXPECT_GT(s, prev);
        prev = s;
    }
}

TEST(Monotonic, IncreasesWithinSameMillisecond) {
    RandomSource src;
    MonotonicEntropy mono(src);
    const uint64_t ms = NowMs();
    std::string prev;
    for (int i = 0; i < 100; ++i) {
        const auto id = New(ms, mono);
        ASSERT_TRUE(id.has_value());
        const std::string s = ToString(*id);
        EXPECT_GT(s, prev);
        prev = s;
    }
}

TEST(Monotonic, IncrementsByExactlyOneWhenIncIsOne) {
    FixedSource src(Pattern(5));
    MonotonicEntropy mono(src, 1);
    const auto first  = New(1000, mono);
    const auto second = New(1000, mono);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    // The first fill reads the pattern fresh; the second increments by
    // exactly one (oklog random() short-circuits inc <= 1). The increment
    // lands in the last entropy byte, id[15].
    EXPECT_EQ((*second)[15], (*first)[15] + 1);
    EXPECT_EQ(
        std::vector<unsigned char>(first->begin(), first->begin() + 15),
        std::vector<unsigned char>(second->begin(), second->begin() + 15));
}

TEST(Monotonic, FreshEntropyAcrossMillisecondBoundary) {
    FixedSource src(Pattern(9));
    MonotonicEntropy mono(src);
    const auto a = New(1000, mono);
    const auto b = New(1001, mono);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    // Across the boundary the source is read fresh: the same pattern again,
    // not an increment of the previous entropy.
    const std::array<unsigned char, 10> pattern = Pattern(9);
    EXPECT_EQ(std::vector<unsigned char>(a->begin() + 6, a->end()),
              std::vector<unsigned char>(pattern.begin(), pattern.end()));
    EXPECT_EQ(std::vector<unsigned char>(b->begin() + 6, b->end()),
              std::vector<unsigned char>(pattern.begin(), pattern.end()));
    EXPECT_EQ(TimeMs(*a), 1000ULL);
    EXPECT_EQ(TimeMs(*b), 1001ULL);
}

TEST(Monotonic, OverflowIsReported) {
    // oklog warns that monotonic reads "are not guaranteed to terminate"
    // without enough randomness: a fixed all-FF source would spin forever
    // in the rejection sampler. This sequenced source yields maximal fresh
    // entropy and then a minimal increment, forcing the 80-bit overflow.
    struct OverflowSource final : EntropySource {
        void Fill(std::span<unsigned char> out) override {
            if (out.size() == 10) {
                std::fill(out.begin(), out.end(),
                          0xFF);  // fresh entropy: the maximum
            } else {
                std::fill(out.begin(), out.end(),
                          0);  // increment candidate, LE
                out[0] = 1;    // 1 < inc, accepted
            }
        }
    };
    OverflowSource src;
    MonotonicEntropy mono(src);
    const auto first = New(1000, mono);
    ASSERT_TRUE(first.has_value());
    const auto second = New(1000, mono);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), Error::MonotonicOverflow);
}

TEST(Monotonic, ZeroEntropyIsReReadNotIncremented) {
    // oklog's IsZero gate re-reads zero entropy instead of incrementing
    // it, so two same-ms calls over an all-zero source both read fresh.
    FixedSource src;  // all zeros
    MonotonicEntropy mono(src);
    const auto a = New(1000, mono);
    const auto b = New(1000, mono);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    const std::vector<unsigned char> zeros(10, 0);
    EXPECT_EQ(std::vector<unsigned char>(a->begin() + 6, a->end()), zeros);
    EXPECT_EQ(std::vector<unsigned char>(b->begin() + 6, b->end()), zeros);
}

TEST(Monotonic, CarryPropagatesFromLoToHi) {
    // hi=0x0001, lo=2^64-1 with inc=1 must roll over to hi=0x0002,
    // lo=0, pinning the uint80 carry arm (oklog's TestMonotonicOverflow
    // covers only the overflow arm).
    const std::array<unsigned char, 10> pattern = {
        0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    FixedSource src(pattern);
    MonotonicEntropy mono(src, 1);
    const auto first  = New(1000, mono);
    const auto second = New(1000, mono);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ((*second)[6], 0x00);
    EXPECT_EQ((*second)[7], 0x02);
    for (std::size_t i = 8; i < 16; ++i) {
        EXPECT_EQ((*second)[i], 0x00) << "byte " << i;
    }
}

TEST(Monotonic, IncTwoAlwaysAddsTwo) {
    // With inc=2 the rejection sampler is deterministic: bit_len 2, mask
    // 3, rejects 0 and >= 2, so the only accepted candidate is 1 and the
    // add is exactly 2. Pins the sampler geometry for small inc.
    struct TwoSource final : EntropySource {
        void Fill(std::span<unsigned char> out) override {
            std::fill(out.begin(), out.end(), 0);
            if (out.size() == 1) {
                out[0] = 1;  // sampler candidate: accepted
            } else {
                out[out.size() - 1] = 5;  // fresh entropy ends in 5
            }
        }
    };
    TwoSource src;
    MonotonicEntropy mono(src, 2);
    const auto first  = New(1000, mono);
    const auto second = New(1000, mono);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ((*second)[15], (*first)[15] + 2);
}

TEST(DefaultInc, MatchesMathMaxUint32) {
    // oklog assigns math.MaxUint32 when inc == 0; the constant must not
    // drift.
    EXPECT_EQ(kDefaultInc, 0xFFFFFFFFULL);
}

TEST(Parse, RejectsWrongSizes) {
    EXPECT_EQ(Parse("").error(), Error::DataSize);
    EXPECT_EQ(Parse(std::string(kVectorString).substr(0, 25)).error(),
              Error::DataSize);
    EXPECT_EQ(Parse(std::string(kVectorString) + "0").error(), Error::DataSize);
}

TEST(Parse, RejectsInvalidCharacters) {
    // oklog TestParseStrictInvalidCharacters: 0x00 and 0xFF at every index,
    // plus the punctuation and excluded Crockford lookalikes.
    for (std::size_t i = 0; i < kEncodedSize; ++i) {
        const std::array<int, 9> bad_values = {0x00, 0xFF, '!', '-', '_',
                                               '+',  '/',  '.', ':'};
        for (const int bad : bad_values) {
            std::string s(kVectorString);
            s[i]         = static_cast<char>(bad);
            const auto r = Parse(s);
            ASSERT_FALSE(r.has_value()) << "index " << i;
            EXPECT_EQ(r.error(), Error::InvalidCharacters) << "index " << i;
        }
    }
    for (const char* bad : {"I", "L", "O", "U", "i", "l", "o", "u"}) {
        std::string s(kVectorString);
        s[5] = *bad;
        EXPECT_EQ(Parse(s).error(), Error::InvalidCharacters) << bad;
    }
}

TEST(Parse, RejectsOverflowLeadingCharacter) {
    // First character > '7' exceeds the 128-bit depth (oklog issue #9).
    for (const char* lead : {"8", "9", "A", "Z"}) {
        std::string s =
            std::string(lead) + std::string(kVectorString).substr(1);
        EXPECT_EQ(Parse(s).error(), Error::Overflow) << lead;
    }
    // '7' as the leading character is valid.
    EXPECT_TRUE(Parse("7" + std::string(kVectorString).substr(1)).has_value());
}

TEST(Parse, AcceptsLowercaseLikeTheOklogDecTable) {
    std::string lower(kVectorString);
    for (char& c : lower) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    const auto r = Parse(lower);
    ASSERT_TRUE(r.has_value());
    const auto upper = Parse(kVectorString);
    ASSERT_TRUE(upper.has_value());
    EXPECT_EQ(Vec(*r), Vec(*upper));
}

TEST(New, RejectsTimesBeyondFortyEightBits) {
    FixedSource src;
    EXPECT_TRUE(New(kMaxTime, src).has_value());
    EXPECT_EQ(New(kMaxTime + 1, src).error(), Error::BigTime);
}

TEST(Time, ExtractsFortyEightBitStamp) {
    FixedSource src;
    for (const uint64_t ms : {static_cast<uint64_t>(0),
                              static_cast<uint64_t>(1), kVectorMs, kMaxTime}) {
        const auto id = New(ms, src);
        ASSERT_TRUE(id.has_value());
        EXPECT_EQ(TimeMs(*id), ms);
    }
}

TEST(RoundTrip, SurvivesEncodeDecode) {
    RandomSource src;
    MonotonicEntropy mono(src);
    for (int i = 0; i < 1000; ++i) {
        const auto id = New(NowMs() + static_cast<uint64_t>(i % 3), mono);
        ASSERT_TRUE(id.has_value());
        const auto back = Parse(ToString(*id));
        ASSERT_TRUE(back.has_value());
        EXPECT_EQ(Vec(*back), Vec(*id));
    }
}

}  // namespace
}  // namespace lucien::ulid
