// Note codec: the serialization seam of internal/notestore (plan phase 2).
// Writer = Go's json.MarshalIndent(n, "", "  ") plus the trailing newline
// persist appends (store.go:665-669); reader = json.Unmarshal (store.go:205).
// Byte parity against the golden corpus (cpp/testing/golden/) is the
// acceptance gate.
//
// Library roles (disclosed deviation from the plan's stack line): nlohmann
// PARSES (the reader side); the SERIALIZER is hand-written because Go's
// encoding/json escaping rules cannot be reproduced by any nlohmann dump
// (no escaping hook exists, and pre-escaping collides with nlohmann's own
// backslash escaping). The schema is closed, so the emitter is mechanical.

#ifndef LUCIEN_STORE_CODEC_H
#define LUCIEN_STORE_CODEC_H

#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "domain/note.h"

namespace lucien::store {

// Formats an instant the way Go's encoding/json marshals time.Time: UTC,
// RFC 3339, 'Z' suffix; a fraction appears only when nonzero, with trailing
// zeros stripped (Go's RFC3339Nano shape).
//
// ZERO-TIME MAPPING (the plan phase-2 trap): a default-constructed
// time_point IS the codec's representation of Go's zero time.Time and
// formats as "0001-01-01T00:00:00Z". The real Unix-epoch instant is
// therefore unrepresentable and would serialize as the year-1 stamp; no
// store-produced note carries it (the store always populates its times).
//
// RANGE: system_clock on this toolchain is nanosecond-period, so the
// representable window is exactly [INT64_MIN ns, INT64_MAX ns]:
// 1677-09-21T00:12:43.145224192Z through 2262-04-11T23:47:16.854775807Z.
// ParseTimestamp rejects instants outside it; the guard covers the
// seconds-plus-fraction sum, not the seconds alone. Store timestamps are
// human-scale and never approach the limits.
//
// NOTE: Go preserves the time's location on output (a +02:00 time marshals
// with "+02:00"); this writer normalises to UTC. Invisible for
// store-produced files because the store's clock is UTC (the golden corpus
// is all Z).
std::string FormatTimestamp(std::chrono::system_clock::time_point tp);

// Parses an RFC 3339 timestamp (the Go reader's counterpart). Offsets are
// honoured on input; the result is an absolute instant. The year-1 zero
// instant maps back to a default-constructed time_point (see
// FormatTimestamp). Canonical shape only: uppercase 'T', 'Z' or +/-HH:MM
// zones, with zone hours 00..23 per RFC 3339; Go's quirky acceptance of
// +24:00 (a time it cannot even re-marshal) is rejected here. The
// fraction separator is '.' only; Go's parser also tolerates ','
// (probe-verified against Go 1.27), rejected here as part of the
// canonical-shape rule. Leap seconds (":60") are rejected here exactly
// as Go's parser rejects them (probe-verified against Go 1.27); instants
// outside the representable range are the disclosed divergence, Go
// accepts those. Store timestamps carry none of these. Errors carry a
// "codec: parse:" message.
std::expected<std::chrono::system_clock::time_point, std::string>
ParseTimestamp(std::string_view s);

// Go encoding/json string escaping, WITHOUT the surrounding quotes: the
// HTML set (< > &) and U+2028/U+2029 escape as \u003c \u003e \u0026 \u2028
// \u2029; the five control shortcuts plus \" and \\ escape; other C0
// controls escape as lowercase-hex \u00XX; DEL (0x7f) passes RAW (Go's
// JSON encoder does not escape it, unlike %q); invalid UTF-8 bytes are
// replaced with a raw U+FFFD, one replacement per invalid byte (Go
// sanitises per byte). Probe-verified against Go 1.27.
std::string EscapeJsonString(std::string_view s);

// Serializes a note to the exact bytes the Go store writes: the indented
// document in Go struct field order, then '\n'.
std::string SerializeNote(const domain::Note& n);

// Parses a note document (the Go store's json.Unmarshal counterpart).
// Lenient about missing and null fields (Go leaves them zeroed); strict
// about types (Go errors). Integers are checked against the C++ schema's
// 32-bit int domain, while Go's int is 64-bit: a value past the C++
// domain (e.g. 4294967296) is rejected at parse here. For priority the
// end result matches Go (its validation refuses the range -20..19); for
// entries[].id and processing.retry_count Go accepts such values end to
// end (entry ids are checked only for >= 1, retry counts are never
// validated), a hand-made-file divergence under the loud-rejection
// posture below. Store-produced files never carry out-of-domain
// integers: entry ids are assigned sequentially from 1 and retry counts
// are capped by the configured max_retries. Null slices normalise to
// empty vectors: std::vector has no nil state, and the store never
// writes null slices, so store-produced files are unaffected. Errors
// carry a "codec: parse:" message.
//
// READER POLICY (disclosed): a leading UTF-8 BOM is
// rejected, exactly as Go rejects it. Raw invalid UTF-8 inside string
// values is rejected here, while Go's scanner accepts the document and
// sanitises each invalid byte to U+FFFD; the divergence is deliberate.
// Store-produced files never carry invalid UTF-8 (the writer sanitises on
// output) and never carry a BOM, so both rules bite only on damaged or
// hand-made files, where a loud rejection beats silent substitution. The
// same posture covers escape-level damage: an unpaired \ud800 surrogate
// escape is rejected here, while Go's scanner substitutes U+FFFD. The
// same posture covers structural nulls: Go's Unmarshal accepts a null
// document or null elements inside tags/entries/resaved (zeroing them),
// while this codec rejects them; store-produced files never carry these
// shapes.
std::expected<domain::Note, std::string> DeserializeNote(std::string_view text);

}  // namespace lucien::store

#endif  // LUCIEN_STORE_CODEC_H