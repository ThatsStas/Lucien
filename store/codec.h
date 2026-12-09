// Note codec: the serialization seam of the store.
//
// CONTRACT (docs/CPP-FAST-PATH-PLAN.md section 2 — greenfield, own
// requirements; the Go byte-parity regime is retired):
//
// - Timestamps: written as RFC 3339 UTC with WHOLE seconds
//   ("2026-12-08T22:45:00Z"). Read leniently: fractional seconds are
//   accepted and truncated, 'Z' or +/-HH:MM offsets are honoured. Leap
//   seconds and instants outside the clock's representable window are
//   rejected. A default-constructed time_point is the Unix epoch
//   (natural chrono semantics); the store always populates its times.
//
// - Note files: nlohmann ordered_json in a FIXED field order, 2-space
//   indent, trailing newline. RFC 8259 escaping (no HTML-entity
//   escaping). The schema is identical to the Go-era schema, so
//   existing note files parse unchanged; the bytes we write differ
//   from Go's (no \u003c-style escapes, whole seconds only).
//
// - Reader: lenient about missing and null fields (zero values),
//   strict about types, loud about damaged documents (leading BOM,
//   ill-formed UTF-8, unpaired surrogate escapes — nlohmann rejects
//   all three).

#ifndef LUCIEN_STORE_CODEC_H
#define LUCIEN_STORE_CODEC_H

#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "domain/note.h"

namespace lucien::store {

// Formats an instant as RFC 3339 UTC, whole seconds, 'Z' suffix.
std::string FormatTimestamp(std::chrono::system_clock::time_point tp);

// Parses an RFC 3339 timestamp. Fractions truncate to whole seconds;
// offsets are honoured (the result is an absolute instant). Errors
// carry a "codec: parse:" message.
std::expected<std::chrono::system_clock::time_point, std::string>
ParseTimestamp(std::string_view s);

// Serializes a note: ordered_json document in the fixed field order,
// 2-space indent, trailing newline. Deterministic: equal notes give
// equal bytes (the store's content-equality check relies on this).
std::string SerializeNote(const domain::Note& n);

// Parses a note document. Lenient about missing/null fields, strict
// about types. Errors carry a "codec: parse:" message.
std::expected<domain::Note, std::string> DeserializeNote(std::string_view text);

}  // namespace lucien::store

#endif  // LUCIEN_STORE_CODEC_H