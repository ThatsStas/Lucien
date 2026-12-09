#include "note.h"

#include <algorithm>
#include <array>

namespace lucien::domain {
namespace {

template <typename T, std::size_t N>
bool Contains(const std::array<T, N>& set, std::string_view s) {
    return std::find(set.begin(), set.end(), s) != set.end();
}

// The note.go validity sets (DESIGN.md 3.2).
constexpr std::array STATES{"inbox", "todo",    "in_progress",
                            "done",  "someday", "archived"};
constexpr std::array SOURCE_KINDS{"text", "audio", "link", "youtube", "ribbon"};
constexpr std::array ENTRY_KINDS{"text", "transcript", "excerpt"};
constexpr std::array TAG_BY{"agent", "human"};
constexpr std::array STEPS{StepTranscribe, StepExtract, StepTag, StepEmbed,
                           StepNone};
constexpr std::array STATUSES{StatusPending, StatusRunning, StatusFailed};

// Chain table (DESIGN.md 4). Steps whose pipelines are not registered in a
// phase stay pending; the worker skips them. len is the real chain length;
// the slot beyond it pads with StepNone.
struct Chain {
    std::string_view kind;
    std::array<std::string_view, 3> steps;
    std::size_t len;
};

constexpr Chain CHAINS[] = {
    {"audio", {StepTranscribe, StepTag, StepEmbed}, 3},
    {"link", {StepExtract, StepTag, StepEmbed}, 3},
    {"youtube", {StepExtract, StepTag, StepEmbed}, 3},
    {"text", {StepTag, StepEmbed, StepNone}, 2},
    {"ribbon", {StepTag, StepEmbed, StepNone}, 2},
};

}  // namespace

// Mimics Go's %q for the values that reach these messages: printable ASCII
// passes through, quote, backslash, the C0 controls (letter escapes where
// Go has them, \xNN otherwise) and DEL get escaped. KNOWN GAPS, tracked in
// plan phase 4: Go also escapes non-printable Unicode runes (U+00A0,
// U+2028, U+2029, U+00AD, ...) as lowercase-hex \uXXXX, and escapes
// malformed UTF-8 bytes individually as \xNN; this implementation passes
// both through raw. The blast radius is error-text rendering only; the
// upgrade to rune-aware quoting lands with the API slice, where the
// malformed-byte policy (passthrough vs \ufffd substitution) must match
// the phase-2 codec's decode rule. Exported for the store slice, whose
// sentinel messages (invalid source kind, unsupported audio format, id
// field mismatch) render values with Go's %q verb too.
std::string QuoteGo(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (const unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\a':  // 0x07
                out += "\\a";
                break;
            case '\b':  // 0x08
                out += "\\b";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\v':  // 0x0b
                out += "\\v";
                break;
            case '\f':  // 0x0c
                out += "\\f";
                break;
            case '\r':
                out += "\\r";
                break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    // Go escapes DEL as \x7f and the remaining C0 controls
                    // as \xNN.
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\x";
                    out += kHex[c >> 4];
                    out += kHex[c & 0x0f];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}

bool IsValidState(std::string_view s) { return Contains(STATES, s); }
bool IsValidSourceKind(std::string_view s) { return Contains(SOURCE_KINDS, s); }
bool IsValidEntryKind(std::string_view s) { return Contains(ENTRY_KINDS, s); }
bool IsValidTagBy(std::string_view s) { return Contains(TAG_BY, s); }
bool IsValidStep(std::string_view s) { return Contains(STEPS, s); }
bool IsValidStatus(std::string_view s) { return Contains(STATUSES, s); }

std::string FirstStep(std::string_view sourceKind) {
    for (const Chain& c : CHAINS) {
        if (c.kind == sourceKind)
            return std::string(c.steps[0]);
    }
    return std::string(StepNone);
}

std::string NextStep(std::string_view sourceKind, std::string_view current) {
    for (const Chain& c : CHAINS) {
        if (c.kind != sourceKind)
            continue;
        for (std::size_t i = 0; i < c.len; ++i) {
            if (c.steps[i] == current && i + 1 < c.len)
                return std::string(c.steps[i + 1]);
        }
    }
    return std::string(StepNone);
}

std::expected<void, std::string> Validate(const Note& n) {
    // Check order mirrors note.go validate(): id, state, source kind,
    // priority, tags, entries, step, status.
    if (n.id.empty())
        return std::unexpected(std::string("note id empty"));
    if (!IsValidState(n.state)) {
        return std::unexpected(std::string("invalid state ") +
                               QuoteGo(n.state));
    }
    if (!IsValidSourceKind(n.source.kind)) {
        return std::unexpected(std::string("invalid source kind ") +
                               QuoteGo(n.source.kind));
    }
    if (n.priority < -20 || n.priority > 19) {
        return std::unexpected(std::string("priority ") +
                               std::to_string(n.priority) + " outside -20..19");
    }
    for (const Tag& t : n.tags) {
        if (t.name.empty())
            return std::unexpected(std::string("tag with empty name"));
        if (!IsValidTagBy(t.by)) {
            return std::unexpected(std::string("tag ") + QuoteGo(t.name) +
                                   " has invalid by " + QuoteGo(t.by));
        }
    }
    for (const Entry& e : n.entries) {
        if (e.id < 1) {
            return std::unexpected(std::string("entry id ") +
                                   std::to_string(e.id) + " below 1");
        }
        if (!IsValidEntryKind(e.kind)) {
            return std::unexpected(std::string("entry ") +
                                   std::to_string(e.id) + " has invalid kind " +
                                   QuoteGo(e.kind));
        }
    }
    if (!IsValidStep(n.processing.step)) {
        return std::unexpected(std::string("invalid processing step ") +
                               QuoteGo(n.processing.step));
    }
    if (!IsValidStatus(n.processing.status)) {
        return std::unexpected(std::string("invalid processing status ") +
                               QuoteGo(n.processing.status));
    }
    return {};
}

}  // namespace lucien::domain
