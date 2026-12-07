#include "sha256.h"

#include "picosha2.h"

namespace lucien::sha256 {

Digest Compute(const std::span<const std::byte> data) {
    Digest digest{};
    // The vendored three-argument hash256 takes the output container by
    // reference (PROVENANCE.md records the API quirk). An empty span is
    // legal: the header pads and hashes the empty message.
    const auto* first = reinterpret_cast<const unsigned char*>(data.data());
    picosha2::hash256(first, first + data.size(), digest);
    return digest;
}

std::string LowercaseHex(const Digest& digest) {
    return picosha2::bytes_to_hex_string(digest.begin(), digest.end());
}

}  // namespace lucien::sha256
