// ContentHash: the dedup hash of a note's entry texts, the counterpart of
// note.go:128-135. "sha256:" + lowercase hex of sha256(the entry texts
// joined by "\n"); an empty entry list hashes the empty string. Lands
// with the store slice that introduces sha256, as domain/note.h promises.

#ifndef LUCIEN_STORE_CONTENT_HASH_H
#define LUCIEN_STORE_CONTENT_HASH_H

#include <span>
#include <string>

#include "domain/note.h"

namespace lucien::store {

std::string ContentHash(std::span<const domain::Entry> entries);

}  // namespace lucien::store

#endif  // LUCIEN_STORE_CONTENT_HASH_H
