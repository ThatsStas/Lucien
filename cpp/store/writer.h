// Atomic file write: the counterpart of store.go's writeAtomic
// (store.go:690-729). Writes through a temp file in the destination
// directory, fsyncs the file, chmods 0600, renames over the target, then
// best-effort fsyncs the directory. Readers never see a half-written note
// (DESIGN.md 2); a failure before the rename leaves no temp litter.
//
// Disclosed divergences from the Go original:
// - Temp suffix: Go's os.CreateTemp draws its random suffix from Go's
//   internal RNG; this port draws 12 alphanumeric characters,
//   rejection-sampled (unbiased) from ulid::RandomSource. The ".tmp-"
//   prefix and same-directory placement match; suffix charset and length
//   are ephemeral details no consumer observes.
// - IO error text: Go surfaces *fs.PathError ("open <path>: <reason>");
//   this port flattens to the errno reason (same category as the config
//   loader's flattened PathError, disclosed precedent).

#ifndef LUCIEN_STORE_WRITER_H
#define LUCIEN_STORE_WRITER_H

#include <expected>
#include <filesystem>
#include <span>

#include "store/errors.h"

namespace lucien::store {

std::expected<void, StoreError> WriteAtomic(const std::filesystem::path& path,
                                            std::span<const std::byte> data);

}  // namespace lucien::store

#endif  // LUCIEN_STORE_WRITER_H
