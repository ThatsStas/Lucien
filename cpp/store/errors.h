// Store error taxonomy: the sentinel kinds of internal/notestore
// (store.go:22-28), which the API layer maps to HTTP codes (DESIGN.md 5).
// Carried in std::expected per the plan's cross-cutting rule. The message
// text mirrors the Go originals wherever the API surfaces it to clients;
// the Io kind is the one disclosed flattening (Go surfaces nested
// *fs.PathError "open <path>: <reason>"; this port keeps the errno reason
// only, the same category as the config loader's flattened PathError).

#ifndef LUCIEN_STORE_ERRORS_H
#define LUCIEN_STORE_ERRORS_H

#include <optional>
#include <string>

#include "domain/note.h"

namespace lucien::store {

enum class StoreErrorKind {
    Validation,           // Create gates and validate() violations
    NotFound,             // ErrNotFound "note not found"
    Corrupt,              // ErrCorrupt "corrupt note file"
    Stale,                // ErrStale "base_modified mismatch"
    PendingTranscription, // ErrPendingTranscription
    EntryNotFound,        // ErrEntryNotFound
    StepMismatch,         // ErrStepMismatch
    UnsupportedAudio,     // ErrUnsupportedAudio "unsupported audio format"
    Io,                   // filesystem failure, errno reason flattened
};

struct StoreError {
    StoreErrorKind kind;
    std::string message;
    // Set ONLY on Stale: Go returns the full current note ALONGSIDE
    // ErrStale so the API can answer 409 with it (store.go:307-309,
    // DESIGN.md 5.7). std::expected cannot carry value and error at the
    // same time, so the note rides in the error. Empty for every other
    // kind. The default member initializer keeps two-element aggregate
    // constructions (kind, message) warning-free.
    std::optional<domain::Note> context{};
};

}  // namespace lucien::store

#endif  // LUCIEN_STORE_ERRORS_H
