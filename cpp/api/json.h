// The API's JSON emission seam: Go's encoding/json wire rules with
// SetEscapeHTML(false), hand-written because the stack pins nlohmann to
// the PARSING role and no nlohmann dump reproduces Go's escape rules
// (U+2028/U+2029 stay raw there; Go escapes them even without the HTML
// set, and invalid UTF-8 is substituted per byte). Counterparts of
// internal/api's jsonOut/jsonErr plus the read routes' response
// payloads. Probe-verified against Go 1.27.

#ifndef LUCIEN_API_JSON_H
#define LUCIEN_API_JSON_H

#include <string>
#include <string_view>
#include <vector>

#include "domain/note.h"
#include "index/index.h"

namespace lucien::api {

// Go encoding/json string escaping WITHOUT the surrounding quotes and
// WITHOUT the HTML set: \" \\ and the five control shortcuts (\b \f \n
// \r \t) escape; other C0 controls escape as lowercase-hex \u00XX; the
// HTML set (< > &) and DEL (0x7f) pass RAW; U+2028/U+2029 escape EVEN
// without the HTML set; invalid UTF-8 bytes become one raw U+FFFD each
// (Go sanitises per byte). The store codec's EscapeJsonString is the
// HTML-set twin for file documents; this is the API's twin.
std::string ApiEscapeJsonString(std::string_view s);

// ApiEscapeJsonString wrapped in quotes: one JSON string value.
std::string JsonQuoted(std::string_view s);

// The {"error": msg} envelope (server.go:760-764), compact.
std::string ErrorEnvelope(std::string_view msg);

// The note document, COMPACT (server.go:749-758's jsonOut marshals the
// note struct): SerializeNote's field order and value rendering without
// the file format's indentation.
std::string SerializeNoteCompact(const domain::Note& n);

// GET /v1/notes' body (index.go:238-241 with Summary :220-235):
// {"notes":[...],"total":N}, Summary keys in Go struct order.
std::string SerializeListResult(const index::ListResult& r);

// GET /v1/tags' body (server.go:395): {"tags":[{"tag":..,"count":..}]}.
std::string SerializeTags(const std::vector<index::TagCount>& tags);

}  // namespace lucien::api

#endif  // LUCIEN_API_JSON_H
