// SHA-256 facade over the vendored PicoSHA2 header (third_party/sha256).
// The vendored header is included only in sha256.cc, so its warning
// surface stays contained; consumers see this clean interface. Counterpart
// of crypto/sha256 in the Go tree (ContentHash, note.go:128-135).

#ifndef LUCIEN_THIRD_PARTY_SHA256_SHA256_H
#define LUCIEN_THIRD_PARTY_SHA256_SHA256_H

#include <array>
#include <span>
#include <string>

namespace lucien::sha256 {

// Digest size in bytes (SHA-256).
inline constexpr std::size_t kDigestSize = 32;

using Digest = std::array<unsigned char, kDigestSize>;

// Computes the SHA-256 digest of data.
Digest Compute(const std::span<const std::byte> data);

// Lowercase hex encoding, matching Go's hex.EncodeToString.
std::string LowercaseHex(const Digest& digest);

}  // namespace lucien::sha256

#endif  // LUCIEN_THIRD_PARTY_SHA256_SHA256_H
