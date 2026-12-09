// Differential test of the vendored SHA-256 against the Go oracle
// (crypto/sha256 via go1.27.4). The constants come from the slice-2.2
// oracle run and are the single source of truth for the vendor's
// correctness; filler byte i = (i*31+7) mod 256.

#include "sha256.h"

#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace lucien::sha256 {
namespace {

std::vector<std::byte> Filler(int n) {
    std::vector<std::byte> b(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        b[static_cast<std::size_t>(i)] = static_cast<std::byte>((i * 31 + 7) & 0xFF);
    }
    return b;
}

std::string HexOf(const std::vector<std::byte>& data) {
    return LowercaseHex(Compute(data));
}

TEST(Sha256Vendor, PaddingBoundarySweepAgainstGoOracle) {
    struct Case {
        int len;
        const char* want;
    };
    const Case cases[] = {
        {0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {1, "ca358758f6d27e6cf45272937977a748fd88391db679ceda7dc7bf1f005ee879"},
        {55, "8aa994584139d128848eeebc4e815639ba5ab6e6e39574195a63ac4f14f7c43b"},
        {56, "ad574708f75c044c9b85de64cb568ee7711ff4f36448c6242f053ba8f6cc2b63"},
        {63, "280ed3e8ff1df845b2e7dfe6ac6cee817bef20e783cc65abc41b818b4d2fe076"},
        {64, "c6ab9724ade5b6a7a1edfffb12f3aa9181351355af8fd08c919952ad211339dd"},
        {65, "788367c73c7ddf4c53f65e68cc0d943e6227ab55b0e78ba63ace822b1c6301c0"},
        {119, "3d610547d68216dedf7435a4fb6260353911f6b3fd3f18805ddb8be285d726fe"},
        {120, "1f80156a804cb7862ad113e8200e9d74499723e7c7854d5f48776d3148e09656"},
        {121, "614571410beab3df68d50132a341d338575653da8374c630441bbe380b9b3136"},
        {1000, "5097e7d587352f5097062ae679f37bda5802d9f875aba14c8cb4d1a188ada179"},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.len);
        EXPECT_EQ(HexOf(Filler(c.len)), c.want);
    }
}

TEST(Sha256Vendor, KnownVectorAbc) {
    // FIPS 180-4 sample, triangulating the oracle constants.
    const std::string abc{'a', 'b', 'c'};
    const std::span<const std::byte> data(
        reinterpret_cast<const std::byte*>(abc.data()), abc.size());
    EXPECT_EQ(LowercaseHex(Compute(data)),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Sha256Vendor, EmptySpanIsLegal) {
    const std::span<const std::byte> empty;
    EXPECT_EQ(LowercaseHex(Compute(empty)),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

}  // namespace
}  // namespace lucien::sha256
