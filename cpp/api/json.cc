// The API's JSON emission seam (json.h). Every emitter here mirrors a Go
// counterpart byte-for-byte: field order from the Go structs, escaping
// from encoding/json with SetEscapeHTML(false) (probe-verified against
// Go 1.27), timestamps through the store codec's FormatTimestamp (the
// audited RFC3339 renderer).

#include "api/json.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "store/codec.h"

namespace lucien::api {
namespace {

constexpr char kHex[] = "0123456789abcdef";

// Decodes one UTF-8 sequence at s[i] into cp; answers the sequence
// length, or 0 for an invalid sequence (overlong, surrogate, truncated,
// or out of range) -- Go's utf8.DecodeRuneInString rejects the same
// shapes, and the encoder substitutes U+FFFD per invalid byte.
std::size_t DecodeOneUtf8(std::string_view s, std::size_t i, uint32_t& cp) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80) {
        cp = c0;
        return 1;
    }
    unsigned tail = 0;
    uint32_t base = 0;
    if ((c0 & 0xE0) == 0xC0) {
        tail = 1;
        base = c0 & 0x1Fu;
    } else if ((c0 & 0xF0) == 0xE0) {
        tail = 2;
        base = c0 & 0x0Fu;
    } else if ((c0 & 0xF8) == 0xF0) {
        tail = 3;
        base = c0 & 0x07u;
    } else {
        return 0;
    }
    if (i + tail >= s.size()) {
        return 0;
    }
    uint32_t r = base;
    for (unsigned k = 1; k <= tail; ++k) {
        const unsigned char ck = static_cast<unsigned char>(s[i + k]);
        if ((ck & 0xC0) != 0x80) {
            return 0;
        }
        r = (r << 6) | (ck & 0x3Fu);
    }
    // Overlong, surrogate and out-of-range rejection.
    const uint32_t min_cp = (tail == 1) ? 0x80u : (tail == 2) ? 0x800u
                                                              : 0x10000u;
    if (r < min_cp || (r >= 0xD800 && r <= 0xDFFF) || r > 0x10FFFF) {
        return 0;
    }
    cp = r;
    return tail + 1;
}

// ---- compact value renderers (the codec's Emit* twins, sans indent) ----

std::string OptTimeValue(
    const std::optional<std::chrono::system_clock::time_point>& t) {
    if (!t) {
        return "null";
    }
    return JsonQuoted(store::FormatTimestamp(*t));
}

std::string OptStringValue(const std::optional<std::string>& s) {
    if (!s) {
        return "null";
    }
    return JsonQuoted(*s);
}

std::string EmitTag(const domain::Tag& t) {
    return "{\"name\":" + JsonQuoted(t.name) + ",\"by\":" + JsonQuoted(t.by) +
           "}";
}

std::string EmitSource(const domain::Source& s) {
    return "{\"kind\":" + JsonQuoted(s.kind) + ",\"url\":" +
           OptStringValue(s.url) + "}";
}

std::string EmitEntry(const domain::Entry& e) {
    return "{\"id\":" + std::to_string(e.id) + ",\"ts\":" +
           JsonQuoted(store::FormatTimestamp(e.ts)) + ",\"kind\":" +
           JsonQuoted(e.kind) + ",\"text\":" + JsonQuoted(e.text) + "}";
}

std::string EmitProcessing(const domain::Processing& pr) {
    return "{\"step\":" + JsonQuoted(pr.step) + ",\"status\":" +
           JsonQuoted(pr.status) + ",\"retry_count\":" +
           std::to_string(pr.retry_count) + ",\"next_retry_at\":" +
           OptTimeValue(pr.next_retry_at) + ",\"last_error\":" +
           OptStringValue(pr.last_error) + "}";
}

std::string EmitDedup(const domain::Dedup& dd) {
    std::string out = "{\"url_hash\":" + OptStringValue(dd.url_hash) +
                      ",\"content_hash\":" + JsonQuoted(dd.content_hash) +
                      ",\"resaved\":[";
    for (std::size_t i = 0; i < dd.resaved.size(); ++i) {
        if (i) {
            out += ",";
        }
        out += JsonQuoted(store::FormatTimestamp(dd.resaved[i]));
    }
    out += "]}";
    return out;
}

template <typename T>
std::string EmitArray(const std::vector<T>& items,
                      std::string (*emit_one)(const T&)) {
    if (items.empty()) {
        return "[]";
    }
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) {
            out += ",";
        }
        out += emit_one(items[i]);
    }
    out += "]";
    return out;
}

}  // namespace

std::string ApiEscapeJsonString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
                case '"':
                    out += "\\\"";
                    ++i;
                    continue;
                case '\\':
                    out += "\\\\";
                    ++i;
                    continue;
                case '\b':
                    out += "\\b";
                    ++i;
                    continue;
                case '\f':
                    out += "\\f";
                    ++i;
                    continue;
                case '\n':
                    out += "\\n";
                    ++i;
                    continue;
                case '\r':
                    out += "\\r";
                    ++i;
                    continue;
                case '\t':
                    out += "\\t";
                    ++i;
                    continue;
                default:
                    break;
            }
            // The HTML set (< > &) stays RAW under SetEscapeHTML(false),
            // and DEL passes raw; other C0 controls escape as \u00XX.
            if (c < 0x20) {
                out += "\\u00";
                out += kHex[c >> 4];
                out += kHex[c & 0x0f];
                ++i;
                continue;
            }
            out += static_cast<char>(c);
            ++i;
            continue;
        }
        uint32_t cp = 0;
        const std::size_t len = DecodeOneUtf8(s, i, cp);
        if (len == 0) {
            // Invalid byte: one raw U+FFFD, advance one (Go sanitises
            // per byte).
            out += "\xef\xbf\xbd";
            ++i;
            continue;
        }
        // U+2028/U+2029 escape EVEN without the HTML set (probe-verified
        // against Go 1.27); every other valid code point passes raw.
        if (cp == 0x2028 || cp == 0x2029) {
            out += "\\u202";
            // The prefix already spells the first three hex digits, so
            // only the last digit (8 or 9) is appended.
            out += kHex[cp & 0x0f];
        } else {
            out.append(s, i, len);
        }
        i += len;
    }
    return out;
}

std::string JsonQuoted(std::string_view s) {
    return "\"" + ApiEscapeJsonString(s) + "\"";
}

std::string ErrorEnvelope(std::string_view msg) {
    return "{\"error\":" + JsonQuoted(msg) + "}";
}

std::string SerializeNoteCompact(const domain::Note& n) {
    // SerializeNote's field order (codec.cc), compact.
    std::string out = "{";
    out += "\"id\":" + JsonQuoted(n.id);
    out += ",\"created\":" + JsonQuoted(store::FormatTimestamp(n.created));
    out += ",\"modified\":" + JsonQuoted(store::FormatTimestamp(n.modified));
    out += ",\"state\":" + JsonQuoted(n.state);
    out += ",\"state_changed_at\":" +
           JsonQuoted(store::FormatTimestamp(n.state_changed_at));
    out += ",\"tags\":" + EmitArray(n.tags, &EmitTag);
    out += ",\"priority\":" + std::to_string(n.priority);
    out += ",\"source\":" + EmitSource(n.source);
    out += ",\"entries\":" + EmitArray(n.entries, &EmitEntry);
    out += ",\"processing\":" + EmitProcessing(n.processing);
    out += ",\"remind_at\":" + OptTimeValue(n.remind_at);
    out += ",\"defer_until\":" + OptTimeValue(n.defer_until);
    out += ",\"dedup\":" + EmitDedup(n.dedup);
    out += "}";
    return out;
}

std::string SerializeListResult(const index::ListResult& r) {
    // Summary's Go struct order (index.go:220-235): id, state, tags,
    // priority, created, modified, source, processing, snippet.
    std::string out = "{\"notes\":[";
    for (std::size_t i = 0; i < r.notes.size(); ++i) {
        const index::Summary& s = r.notes[i];
        if (i) {
            out += ",";
        }
        out += "{\"id\":" + JsonQuoted(s.id);
        out += ",\"state\":" + JsonQuoted(s.state);
        out += ",\"tags\":" + EmitArray(s.tags, &EmitTag);
        out += ",\"priority\":" + std::to_string(s.priority);
        out += ",\"created\":" + JsonQuoted(store::FormatTimestamp(s.created));
        out += ",\"modified\":" + JsonQuoted(store::FormatTimestamp(s.modified));
        out += ",\"source\":" + EmitSource(s.source);
        out += ",\"processing\":{\"step\":" + JsonQuoted(s.proc.step) +
               ",\"status\":" + JsonQuoted(s.proc.status) + "}";
        out += ",\"snippet\":" + JsonQuoted(s.snippet);
        out += "}";
    }
    out += "],\"total\":" + std::to_string(r.total) + "}";
    return out;
}

std::string SerializeTags(const std::vector<index::TagCount>& tags) {
    std::string out = "{\"tags\":[";
    for (std::size_t i = 0; i < tags.size(); ++i) {
        if (i) {
            out += ",";
        }
        out += "{\"tag\":" + JsonQuoted(tags[i].tag) + ",\"count\":" +
               std::to_string(tags[i].count) + "}";
    }
    out += "]}";
    return out;
}

}  // namespace lucien::api
