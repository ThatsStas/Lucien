// Monotonic Crockford base32 ULIDs, the counterpart of the oklog/ulid/v2
// dependency the Go store leans on (store.go newID and the Read gate).
// Layout: 16 bytes, a 48-bit Unix-millisecond timestamp followed by 80
// bits of entropy, most-significant byte first; 26 encoded characters.

#ifndef LUCIEN_ULID_H
#define LUCIEN_ULID_H

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace lucien::ulid {

using Id = std::array<unsigned char, 16>;

// The Crockford base32 alphabet (no I, L, O, U) and the encoded length.
inline constexpr std::string_view kEncoding =
    "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr std::size_t kEncodedSize = 26;

// Largest representable millisecond timestamp (2^48 - 1).
constexpr uint64_t kMaxTime = 0xFFFFFFFFFFFFULL;

// MonotonicEntropy's inc == 0 default: oklog assigns math.MaxUint32.
inline constexpr uint64_t kDefaultInc = 0xFFFFFFFFULL;

// Error kinds mirror the oklog/ulid v2 sentinels:
// BigTime "ulid: time too big", DataSize "ulid: bad data size when
// unmarshaling", InvalidCharacters "ulid: bad data characters when
// unmarshaling", Overflow "ulid: overflow when unmarshaling",
// MonotonicOverflow "ulid: monotonic entropy overflow".
enum class Error {
    BigTime,
    DataSize,
    InvalidCharacters,
    Overflow,
    MonotonicOverflow,
};

// Entropy sources fill exactly 10 bytes per call. Production uses
// RandomSource (the OS CSPRNG, the crand.Reader role); tests use
// FixedSource for determinism.
class EntropySource {
   public:
    virtual ~EntropySource()                        = default;
    virtual void Fill(std::span<unsigned char> out) = 0;
};

class RandomSource final : public EntropySource {
   public:
    void Fill(std::span<unsigned char> out) override;
};

class FixedSource final : public EntropySource {
   public:
    explicit FixedSource(std::array<unsigned char, 10> pattern = {});
    void Fill(std::span<unsigned char> out) override;

   private:
    std::array<unsigned char, 10> pattern_;
};

// MonotonicEntropy mirrors oklog's MonotonicEntropy: within one
// millisecond the previous 80-bit entropy is incremented by a uniform
// random value in [1, inc]; across a millisecond boundary fresh entropy is
// read. inc == 0 selects kDefaultInc (oklog's math.MaxUint32). The
// same-millisecond gate is evaluated live on every call, mirroring
// oklog's !entropy.IsZero() check. Like the Go original it is not safe
// for concurrent use; the C++ store gains one explicit std::mutex around
// store operations (plan section 3.4), landing in phase 2, which will
// serialize callers.
class MonotonicEntropy {
   public:
    explicit MonotonicEntropy(EntropySource& source, uint64_t inc = 0);

    // Fills out with ten monotonic bytes for the given millisecond.
    // out must be exactly 10 bytes (the contract the Id layout guarantees).
    std::expected<void, Error> FillMonotonic(uint64_t ms,
                                             std::span<unsigned char> out);

   private:
    // Uniform random increment in [1, inc_], rejection-sampled from the
    // source exactly like oklog's MonotonicEntropy.random().
    uint64_t SampleIncrement();

    EntropySource& source_;
    uint64_t inc_;
    uint64_t prev_ms_ = 0;
    uint16_t hi_      = 0;
    uint64_t lo_      = 0;
};

// New builds an id from a Unix-millisecond timestamp and entropy: fresh
// bytes from a plain source, monotonic bytes from a MonotonicEntropy.
std::expected<Id, Error> New(uint64_t ms, EntropySource& entropy);
std::expected<Id, Error> New(uint64_t ms, MonotonicEntropy& monotonic);

// ToString encodes 26 uppercase Crockford characters, most-significant
// bit first.
std::string ToString(const Id& id);

// Parse decodes a 26-character string. Deliberate deviation from the Go
// store's call: store.go gates ids through oklog's NON-strict Parse,
// which checks only the length and that the first character is at most
// '7', silently decoding invalid characters as 0xFF (oklog's own
// TestParseRobustness proves arbitrary bytes pass). This port validates
// every character instead, with oklog ParseStrict semantics including its
// acceptance of lowercase letters, because the id becomes a filename and
// the C++ router's path handling differs from Go's. Reported to Stas
// 2026-12-06; recorded in the plan and the map.
std::expected<Id, Error> Parse(std::string_view encoded);

// TimeMs extracts the 48-bit millisecond timestamp.
uint64_t TimeMs(const Id& id);

}  // namespace lucien::ulid

#endif  // LUCIEN_ULID_H
