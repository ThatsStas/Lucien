#include "ulid.h"

#include <bit>
#include <random>

namespace lucien::ulid {
namespace {

// Reverse lookup for the Crockford alphabet, mirroring oklog's dec table:
// digits and both cases of the alphabet (I, L, O, U excluded), everything
// else 0xFF.
constexpr std::array<unsigned char, 256> MakeDecTable() {
    std::array<unsigned char, 256> t{};
    t.fill(0xFF);
    for (std::size_t i = 0; i < kEncoding.size(); ++i) {
        const unsigned char upper = static_cast<unsigned char>(kEncoding[i]);
        t[upper]                  = static_cast<unsigned char>(i);
        if (upper >= 'A' && upper <= 'Z') {
            t[upper + ('a' - 'A')] = static_cast<unsigned char>(i);
        }
    }
    return t;
}
constexpr auto kDec = MakeDecTable();

void SetTime(Id& id, uint64_t ms) {
    for (unsigned i = 0; i < 6; ++i) {
        id[i] = static_cast<unsigned char>(ms >> (8 * (5 - i)));
    }
}

}  // namespace

// --- entropy sources ---------------------------------------------------------

void RandomSource::Fill(std::span<unsigned char> out) {
    // std::random_device is backed by the OS CSPRNG on Linux, playing the
    // crand.Reader role of the Go store.
    static thread_local std::random_device rd;
    for (unsigned char& b : out)
        b = static_cast<unsigned char>(rd());
}

FixedSource::FixedSource(std::array<unsigned char, 10> pattern)
    : pattern_(pattern) {}

void FixedSource::Fill(std::span<unsigned char> out) {
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = pattern_[i];
}

// --- monotonic entropy
// --------------------------------------------------------

MonotonicEntropy::MonotonicEntropy(EntropySource& source, uint64_t inc)
    : source_(source), inc_(inc == 0 ? kDefaultInc : inc) {}

std::expected<void, Error> MonotonicEntropy::FillMonotonic(
    uint64_t ms, std::span<unsigned char> out) {
    // Live gate, a word-for-word mirror of oklog's
    // !m.entropy.IsZero() && m.ms == ms: zero entropy forces a fresh
    // read even within one millisecond, including after an increment
    // drove the state to exactly zero.
    if ((hi_ | lo_) != 0 && prev_ms_ == ms) {
        // Increment the previous 80-bit entropy, mutating state even on
        // overflow exactly like oklog's uint80.Add.
        const uint64_t add    = SampleIncrement();
        const uint64_t old_lo = lo_;
        const uint16_t old_hi = hi_;
        lo_ += add;
        if (lo_ < old_lo)
            ++hi_;
        if (hi_ < old_hi)
            return std::unexpected(Error::MonotonicOverflow);
        out[0] = static_cast<unsigned char>(hi_ >> 8);
        out[1] = static_cast<unsigned char>(hi_);
        for (unsigned i = 0; i < 8; ++i) {
            out[2 + i] = static_cast<unsigned char>(lo_ >> (8 * (7 - i)));
        }
        return {};
    }
    source_.Fill(out);
    prev_ms_ = ms;
    hi_ = static_cast<uint16_t>((static_cast<uint16_t>(out[0]) << 8) | out[1]);
    lo_ = 0;
    for (unsigned i = 0; i < 8; ++i)
        lo_ = (lo_ << 8) | out[2 + i];
    return {};
}

uint64_t MonotonicEntropy::SampleIncrement() {
    if (inc_ <= 1)
        return 1;
    const unsigned bit_len  = 64 - std::countl_zero(inc_);  // bits.Len64
    const unsigned byte_len = (bit_len + 7) / 8;
    unsigned msbit_len      = bit_len % 8;
    if (msbit_len == 0)
        msbit_len = 8;
    std::array<unsigned char, 8> rnd{};
    uint64_t candidate = 0;
    while (candidate == 0 || candidate >= inc_) {
        source_.Fill(std::span<unsigned char>(rnd.data(), byte_len));
        rnd[0] &= static_cast<unsigned char>((1u << msbit_len) - 1);
        candidate = 0;
        for (unsigned i = 0; i < byte_len; ++i) {
            candidate |= static_cast<uint64_t>(rnd[i])
                         << (8 * i);  // little-endian
        }
    }
    return 1 + candidate;
}

// --- construction and encoding
// ------------------------------------------------

std::expected<Id, Error> New(uint64_t ms, EntropySource& entropy) {
    Id id{};
    if (ms > kMaxTime)
        return std::unexpected(Error::BigTime);
    SetTime(id, ms);
    entropy.Fill(std::span<unsigned char>(id.data() + 6, 10));
    return id;
}

std::expected<Id, Error> New(uint64_t ms, MonotonicEntropy& monotonic) {
    Id id{};
    if (ms > kMaxTime)
        return std::unexpected(Error::BigTime);
    SetTime(id, ms);
    if (auto r = monotonic.FillMonotonic(
            ms, std::span<unsigned char>(id.data() + 6, 10));
        !r.has_value()) {
        return std::unexpected(r.error());
    }
    return id;
}

std::string ToString(const Id& id) {
    unsigned __int128 v = 0;
    for (const unsigned char b : id)
        v = (v << 8) | b;
    std::string out(kEncodedSize, '0');
    for (std::size_t i = kEncodedSize; i-- > 0;) {
        out[i] = kEncoding[static_cast<unsigned>(v & 31)];
        v >>= 5;
    }
    return out;
}

std::expected<Id, Error> Parse(std::string_view encoded) {
    if (encoded.size() != kEncodedSize)
        return std::unexpected(Error::DataSize);
    // Character validation precedes the overflow check, mirroring oklog's
    // strict order: size, characters, overflow, decode.
    for (const char c : encoded) {
        if (kDec[static_cast<unsigned char>(c)] == 0xFF) {
            return std::unexpected(Error::InvalidCharacters);
        }
    }
    // 26 characters carry 130 bits; the first character's value must be at
    // most 7 so the top two bits vanish (oklog issue #9). Checking the
    // character value keeps the accumulation inside 128 bits.
    if (kDec[static_cast<unsigned char>(encoded[0])] > 7) {
        return std::unexpected(Error::Overflow);
    }
    unsigned __int128 v = 0;
    for (const char c : encoded) {
        v = (v << 5) | kDec[static_cast<unsigned char>(c)];
    }
    Id id{};
    for (std::size_t i = 16; i-- > 0;) {
        id[i] = static_cast<unsigned char>(v & 0xFF);
        v >>= 8;
    }
    return id;
}

uint64_t TimeMs(const Id& id) {
    uint64_t ms = 0;
    for (unsigned i = 0; i < 6; ++i)
        ms = (ms << 8) | id[i];
    return ms;
}

}  // namespace lucien::ulid
