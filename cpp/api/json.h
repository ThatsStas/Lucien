// The API's JSON emission seam: nlohmann renders every payload under
// OUR contract (docs/CPP-FAST-PATH-PLAN.md): RFC 8259 escaping, compact
// output, fixed field order per schema. Counterparts of the envelope
// helpers plus the read routes' response payloads.

#ifndef LUCIEN_API_JSON_H
#define LUCIEN_API_JSON_H

#include <string>
#include <string_view>
#include <vector>

#include "domain/note.h"
#include "index/index.h"

namespace lucien::api {

// One JSON string value, quoted and escaped per RFC 8259.
std::string JsonQuoted(std::string_view s);

// The {"error": msg} envelope, compact.
std::string ErrorEnvelope(std::string_view msg);

// The note document, COMPACT: the codec's fixed field order without
// the file format's indentation.
std::string SerializeNoteCompact(const domain::Note& n);

// GET /v1/notes' body: {"notes":[...],"total":N}, Summary keys in the
// schema's fixed order.
std::string SerializeListResult(const index::ListResult& r);

// GET /v1/tags' body: {"tags":[{"tag":..,"count":..}]}.
std::string SerializeTags(const std::vector<index::TagCount>& tags);

}  // namespace lucien::api

#endif  // LUCIEN_API_JSON_H