// Store error taxonomy: the sentinel kinds of internal/notestore
// (store.go:22-28), which the API layer maps to HTTP codes (DESIGN.md 5).
// Carried in std::expected per the plan's cross-cutting rule. The message
// text mirrors the Go originals wherever the API surfaces it to clients;
// the Io kind is the one disclosed flattening (Go surfaces nested
// *fs.PathError "open <path>: <reason>"; this port keeps the errno reason
// only, the same category as the config loader's flattened PathError).

#ifndef LUCIEN_STORE_ERRORS_H
#define LUCIEN_STORE_ERRORS_H

#include <string>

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
};

}  // namespace lucien::store

#endif  // LUCIEN_STORE_ERRORS_H
