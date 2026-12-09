// Domain layer: the note schema types, the chain table and the validation
// rules. Counterpart of internal/notestore/note.go (DESIGN.md 3.2 and 4).
// Error messages match the Go originals exactly because the API surfaces
// them to clients. ContentHash arrives with the store slice that
// introduces sha256 (plan phase 2).

#ifndef LUCIEN_DOMAIN_NOTE_H
#define LUCIEN_DOMAIN_NOTE_H

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lucien::domain {

// Processing steps and statuses (DESIGN.md 4, 5).
inline constexpr std::string_view StepTranscribe = "transcribe";
inline constexpr std::string_view StepExtract    = "extract";
inline constexpr std::string_view StepTag        = "tag";
inline constexpr std::string_view StepEmbed      = "embed";
inline constexpr std::string_view StepNone       = "none";

inline constexpr std::string_view StatusPending = "pending";
inline constexpr std::string_view StatusRunning = "running";
inline constexpr std::string_view StatusFailed  = "failed";

// Validity predicates over the schema's finite vocabularies (the note.go
// sets).
bool IsValidState(std::string_view s);
bool IsValidSourceKind(std::string_view s);
bool IsValidEntryKind(std::string_view s);
bool IsValidTagBy(std::string_view s);
bool IsValidStep(std::string_view s);
bool IsValidStatus(std::string_view s);

// Chain table (DESIGN.md 4). FirstStep is the chain entry point for a
// source kind; NextStep is the step after current. Both answer "none" for
// unknown kinds and steps, the terminal rest state.
std::string FirstStep(std::string_view sourceKind);
std::string NextStep(std::string_view sourceKind, std::string_view current);

// Renders s the way Go's %q verb renders it inside error messages (quoted,
// C0 controls escaped). Shared by the domain validators and the store's
// sentinel messages; the known Unicode gaps are tracked in plan phase 4.
std::string QuoteGo(std::string_view s);

struct Tag {
    std::string name;
    std::string by;  // "agent" | "human"
};

struct Source {
    std::string kind;  // text | audio | link | youtube | ribbon
    std::optional<std::string> url;
};

struct Entry {
    int id = 0;
    std::chrono::system_clock::time_point ts{};
    std::string kind;  // text | transcript | excerpt
    std::string text;
};

struct Processing {
    std::string step;
    std::string status;
    int retry_count = 0;
    std::optional<std::chrono::system_clock::time_point> next_retry_at;
    std::optional<std::string> last_error;
};

struct Dedup {
    std::optional<std::string> url_hash;
    std::string content_hash;
    std::vector<std::chrono::system_clock::time_point> resaved;
};

// The full note document as stored in <id>.json (DESIGN.md 3.2). Member
// order mirrors the Go struct order; the phase-2 codec must serialize in
// this order for byte parity.
struct Note {
    std::string id;
    std::chrono::system_clock::time_point created{};
    std::chrono::system_clock::time_point modified{};
    std::string state;
    std::chrono::system_clock::time_point state_changed_at{};
    std::vector<Tag> tags;
    int priority = 0;
    Source source;
    std::vector<Entry> entries;
    Processing processing;
    std::optional<std::chrono::system_clock::time_point> remind_at;
    std::optional<std::chrono::system_clock::time_point> defer_until;
    Dedup dedup;
};

// Validates a note against the schema rules (note.go validate). Answers
// void on success or the Go-original error message on violation; the first
// violation in check order wins.
std::expected<void, std::string> Validate(const Note& n);

}  // namespace lucien::domain

#endif  // LUCIEN_DOMAIN_NOTE_H
