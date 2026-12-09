#include "content_hash.h"

#include "third_party/sha256/sha256.h"

namespace lucien::store {

std::string ContentHash(std::span<const domain::Entry> entries) {
    // strings.Join(texts, "\n") exactly: the separator appears only
    // BETWEEN texts, so zero texts join to the empty string and two empty
    // texts join to a single "\n".
    std::string joined;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i != 0)
            joined += '\n';
        joined += entries[i].text;
    }
    const std::span<const std::byte> bytes(
        reinterpret_cast<const std::byte*>(joined.data()), joined.size());
    return "sha256:" + sha256::LowercaseHex(sha256::Compute(bytes));
}

}  // namespace lucien::store
