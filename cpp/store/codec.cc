#include "codec.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace lucien::store {
namespace {

using domain::Note;
using json = nlohmann::json;
using Clock = std::chrono::system_clock;

// ---------------------------------------------------------------------------
// Calendar maths (Howard Hinnant's algorithms; year 1 must round-trip)
// ---------------------------------------------------------------------------

constexpr int64_t DaysFromCivil(int y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);  // [0, 399]
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + static_cast<int64_t>(doe) - 719468;
}

struct CivilDate {
    int year;
    unsigned month;
    unsigned day;
};

constexpr CivilDate CivilFromDays(int64_t z) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);  // [0, 146096]
    const unsigned yoe =
        (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // [0, 399]
    const int64_t y = yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);  // [0, 365]
    const unsigned mp = (5 * doy + 2) / 153;                       // [0, 11]
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;               // [1, 31]
    const unsigned m = mp + (mp < 10 ? 3 : -9);                    // [1, 12]
    return {static_cast<int>(y + (m <= 2)), m, d};
}

bool IsLeapYear(int y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }

unsigned DaysInMonth(int y, unsigned m) {
    static constexpr unsigned kDim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && IsLeapYear(y)) return 29;
    return kDim[m - 1];
}

// Decodes one UTF-8 sequence at s[start]. On success returns the length and
// sets cp; on any invalid or overlong or surrogate sequence returns 0 (the
// caller emits one U+FFFD and advances one byte, matching Go's per-byte
// sanitisation).
std::size_t DecodeUtf8(std::string_view s, std::size_t start, uint32_t& cp) {
    const auto b0 = static_cast<unsigned char>(s[start]);
    auto cont = [&](std::size_t i, unsigned char lo, unsigned char hi) -> bool {
        if (i >= s.size()) return false;
        const unsigned char c = static_cast<unsigned char>(s[i]);
        return c >= lo && c <= hi;
    };
    if (b0 <= 0x7F) {
        cp = b0;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (!cont(start + 1, 0x80, 0xBF)) return 0;
        cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[start + 1]) & 0x3Fu);
        return 2;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (start + 2 >= s.size()) return 0;
        const unsigned char b1 = static_cast<unsigned char>(s[start + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[start + 2]);
        if (b0 == 0xE0 && !(b1 >= 0xA0 && b1 <= 0xBF)) return 0;  // overlong
        if (b0 == 0xED && !(b1 >= 0x80 && b1 <= 0x9F)) return 0;  // surrogate
        if (!(b1 >= 0x80 && b1 <= 0xBF)) return 0;
        if (!(b2 >= 0x80 && b2 <= 0xBF)) return 0;
        cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        return 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (start + 3 >= s.size()) return 0;
        const unsigned char b1 = static_cast<unsigned char>(s[start + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[start + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[start + 3]);
        if (b0 == 0xF0 && !(b1 >= 0x90 && b1 <= 0xBF)) return 0;  // overlong
        if (b0 == 0xF4 && !(b1 >= 0x80 && b1 <= 0x8F)) return 0;  // > U+10FFFF
        if (!(b1 >= 0x80 && b1 <= 0xBF)) return 0;
        if (!(b2 >= 0x80 && b2 <= 0xBF)) return 0;
        if (!(b3 >= 0x80 && b3 <= 0xBF)) return 0;
        cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) |
             (b3 & 0x3Fu);
        return 4;
    }
    return 0;  // 0x80-0xC1, 0xF5-0xFF: never valid leads
}

}  // namespace

// ---------------------------------------------------------------------------
// Public timestamp and escaping functions
// ---------------------------------------------------------------------------

// Go's zero-time instant in seconds since the epoch (year 1, Jan 1, 00:00
// UTC). Compared in seconds only; never converted to the nanosecond
// duration, which cannot hold it.
constexpr int64_t kGoZeroEpochSec = -62135596800LL;

std::string FormatTimestamp(Clock::time_point tp) {
    // Zero-time mapping (plan phase 2 trap): the default-constructed
    // time_point IS Go's zero time and serializes as the year-1 stamp.
    if (tp == Clock::time_point{}) {
        return "0001-01-01T00:00:00Z";
    }
    const auto since_epoch = tp.time_since_epoch();
    const auto whole = std::chrono::floor<std::chrono::seconds>(since_epoch);
    const int64_t secs = whole.count();
    const int64_t frac_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch - whole).count();

    const auto days_floor = std::chrono::floor<std::chrono::days>(std::chrono::seconds(secs));
    const auto tod = std::chrono::seconds(secs) - days_floor;  // [0, 86400)
    const auto ymd = CivilFromDays(days_floor.count());
    const int64_t rem = tod.count();

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02dT%02d:%02d:%02d", ymd.year, ymd.month,
                  ymd.day, static_cast<int>(rem / 3600), static_cast<int>((rem % 3600) / 60),
                  static_cast<int>(rem % 60));
    std::string out(buf);
    if (frac_ns > 0) {
        // Nine digits, trailing zeros stripped; the dot vanishes when the
        // fraction does (Go's RFC3339Nano shape).
        char frac[16];
        std::snprintf(frac, sizeof(frac), "%09d", static_cast<int>(frac_ns));
        int end = 9;
        while (end > 0 && frac[end - 1] == '0') --end;
        out += ".";
        out.append(frac, static_cast<std::size_t>(end));
    }
    out += "Z";
    return out;
}

namespace {

// The envelope-free core of the RFC 3339 parser: errors carry the bare
// "invalid timestamp: ..." reason. The public ParseTimestamp adds the
// "codec: parse:" envelope, and DeserializeNote's catch adds it exactly
// once, so a nested timestamp failure cannot double the envelope.
std::expected<Clock::time_point, std::string> ParseTimestampCore(std::string_view s) {
    auto bad = [](std::string_view why) {
        return std::unexpected(std::string("invalid timestamp: ") + std::string(why));
    };
    auto digit = [&](std::size_t i) -> int {
        if (i >= s.size() || s[i] < '0' || s[i] > '9') return -1;
        return s[i] - '0';
    };
    auto pair = [&](std::size_t i) -> int {
        const int a = digit(i);
        const int b = digit(i + 1);
        if (a < 0 || b < 0) return -1;
        return a * 10 + b;
    };

    // Shape: YYYY-MM-DDTHH:MM:SS[.frac](Z|+HH:MM|-HH:MM)
    if (s.size() < 20) return bad("too short");
    if (!(digit(0) >= 0 && digit(1) >= 0 && digit(2) >= 0 && digit(3) >= 0))
        return bad("year");
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':')
        return bad("shape");
    const int year = pair(0) * 100 + pair(2);
    const int month = pair(5);
    const int day = pair(8);
    const int hour = pair(11);
    const int minute = pair(14);
    const int second = pair(17);
    if (month < 1 || month > 12) return bad("month out of range");
    if (day < 1 || day > static_cast<int>(DaysInMonth(year, static_cast<unsigned>(month))))
        return bad("day out of range");
    if (hour > 23) return bad("hour out of range");
    if (minute > 59) return bad("minute out of range");
    // Leap seconds (":60") are rejected, exactly like Go's parser (probe-
    // verified against Go 1.27: json.Unmarshal answers "second out of
    // range"). Store timestamps never carry them.
    if (second > 59) return bad("second out of range");

    std::size_t pos = 19;
    int64_t frac_ns = 0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        const auto frac_start = pos;
        while (pos < s.size() && digit(pos) >= 0) ++pos;
        if (pos == frac_start) return bad("empty fraction");
        // Take the first nine digits, zero-pad; excess digits are discarded
        // (nanosecond resolution is all the writer can emit).
        char frac[10] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '\0'};
        const std::size_t take = std::min<std::size_t>(9, pos - frac_start);
        for (std::size_t i = 0; i < take; ++i) frac[i] = s[frac_start + i];
        frac_ns = 0;
        for (int i = 0; i < 9; ++i) frac_ns = frac_ns * 10 + (frac[i] - '0');
    }

    int64_t offset_secs = 0;
    if (pos >= s.size()) return bad("missing zone");
    if (s[pos] == 'Z') {
        pos += 1;
    } else if (s[pos] == '+' || s[pos] == '-') {
        const int sign = (s[pos] == '+') ? 1 : -1;
        if (s.size() < pos + 6 || s[pos + 3] != ':') return bad("zone shape");
        const int zh = pair(pos + 1);
        const int zm = pair(pos + 4);
        if (zh > 23 || zm > 59) return bad("zone out of range");
        offset_secs = sign * (zh * 3600 + zm * 60);
        pos += 6;
    } else {
        return bad("zone");
    }
    if (pos != s.size()) return bad("trailing characters");

    const int64_t local_secs =
        DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 +
        hour * 3600 + minute * 60 + second;
    const int64_t utc_secs = local_secs - offset_secs;

    // Zero-time mapping: the year-1 instant (under any zone that denotes
    // it) maps to the default-constructed time_point, the codec's
    // representation of Go's zero time.
    if (utc_secs == kGoZeroEpochSec && frac_ns == 0) {
        return Clock::time_point{};
    }

    // Range guard: system_clock is nanosecond-period here, so the
    // representable window is exactly [INT64_MIN ns, INT64_MAX ns]:
    // 1677-09-21T00:12:43.145224192Z through 2262-04-11T23:47:16.854775807Z.
    // Go accepts instants outside it; the codec rejects them (disclosed in
    // codec.h). The check must cover the SECONDS-PLUS-FRACTION SUM, not the
    // seconds alone: a boundary-second timestamp with an overflowing
    // fraction would overflow the sum below and wrap silently (signed
    // overflow UB; 2262-04-11T23:47:16.854775808Z wrapped to a 1677
    // stamp under a seconds-alone check).
    constexpr int64_t kNsPerSec = 1000000000LL;
    constexpr int64_t kMaxSec = std::numeric_limits<int64_t>::max() / kNsPerSec;
    constexpr int64_t kMaxFracAtMaxSec = std::numeric_limits<int64_t>::max() % kNsPerSec;
    // Division truncates toward zero, so kMinSec sits one second ABOVE the
    // true floor; the second below it is representable only when its
    // fraction reaches the INT64_MIN offset within that second.
    constexpr int64_t kMinSec = std::numeric_limits<int64_t>::min() / kNsPerSec;
    constexpr int64_t kMinSecMinus1MinFrac =
        kNsPerSec + (std::numeric_limits<int64_t>::min() % kNsPerSec);
    if (utc_secs > kMaxSec || (utc_secs == kMaxSec && frac_ns > kMaxFracAtMaxSec) ||
        utc_secs < kMinSec - 1 ||
        (utc_secs == kMinSec - 1 && frac_ns < kMinSecMinus1MinFrac)) {
        return bad("timestamp outside representable range");
    }

    // Build without an out-of-range intermediate: converting kMinSec-1
    // seconds to nanoseconds overflows int64 on its own (formally UB; the
    // two's-complement wrap cancels onto the right value, but UBSan flags
    // it). The guard guarantees the fraction is
    // at least the INT64_MIN offset within that second, so fold the
    // remaining delta into the bounded distance from INT64_MIN instead.
    if (utc_secs == kMinSec - 1) {
        return Clock::time_point(std::chrono::nanoseconds(
            std::numeric_limits<int64_t>::min() + (frac_ns - kMinSecMinus1MinFrac)));
    }
    return Clock::time_point(std::chrono::seconds(utc_secs)) +
           std::chrono::nanoseconds(frac_ns);
}

}  // namespace

std::expected<Clock::time_point, std::string> ParseTimestamp(std::string_view s) {
    auto parsed = ParseTimestampCore(s);
    if (!parsed) {
        return std::unexpected(std::string("codec: parse: ") + parsed.error());
    }
    return parsed;
}

std::string EscapeJsonString(std::string_view s) {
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
                case '<':
                    out += "\\u003c";
                    ++i;
                    continue;
                case '>':
                    out += "\\u003e";
                    ++i;
                    continue;
                case '&':
                    out += "\\u0026";
                    ++i;
                    continue;
                default:
                    break;
            }
            if (c < 0x20) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out += kHex[c >> 4];
                out += kHex[c & 0x0f];
                ++i;
                continue;
            }
            // Printable ASCII and DEL pass raw (Go does not escape DEL).
            out += static_cast<char>(c);
            ++i;
            continue;
        }
        uint32_t cp = 0;
        const std::size_t len = DecodeUtf8(s, i, cp);
        if (len == 0) {
            // Invalid byte: one raw U+FFFD, advance one (Go sanitises per
            // byte).
            out += "\xef\xbf\xbd";
            ++i;
            continue;
        }
        if (cp == 0x2028 || cp == 0x2029) {
            out += "\\u202";
            out += static_cast<char>('8' + (cp - 0x2028));
            i += len;
            continue;
        }
        out.append(s, i, len);
        i += len;
    }
    return out;
}

namespace {

// ---------------------------------------------------------------------------
// Emitter helpers (schema-fixed; Go struct field order)
// ---------------------------------------------------------------------------

std::string Quoted(std::string_view v) {
    return "\"" + EscapeJsonString(v) + "\"";
}

std::string OptTimeString(const std::optional<Clock::time_point>& t) {
    if (!t) return "null";
    return Quoted(FormatTimestamp(*t));
}

std::string OptStringString(const std::optional<std::string>& s) {
    if (!s) return "null";
    return Quoted(*s);
}

std::string EmitTag(const domain::Tag& t, int lvl) {
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    std::string o = "{\n";
    o += p1 + "\"name\": " + Quoted(t.name) + ",\n";
    o += p1 + "\"by\": " + Quoted(t.by) + "\n";
    o += p + "}";
    return o;
}

std::string EmitSource(const domain::Source& s, int lvl) {
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    std::string o = "{\n";
    o += p1 + "\"kind\": " + Quoted(s.kind) + ",\n";
    o += p1 + "\"url\": " + OptStringString(s.url) + "\n";
    o += p + "}";
    return o;
}

std::string EmitEntry(const domain::Entry& e, int lvl) {
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    std::string o = "{\n";
    o += p1 + "\"id\": " + std::to_string(e.id) + ",\n";
    o += p1 + "\"ts\": " + Quoted(FormatTimestamp(e.ts)) + ",\n";
    o += p1 + "\"kind\": " + Quoted(e.kind) + ",\n";
    o += p1 + "\"text\": " + Quoted(e.text) + "\n";
    o += p + "}";
    return o;
}

std::string EmitProcessing(const domain::Processing& pr, int lvl) {
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    std::string o = "{\n";
    o += p1 + "\"step\": " + Quoted(pr.step) + ",\n";
    o += p1 + "\"status\": " + Quoted(pr.status) + ",\n";
    o += p1 + "\"retry_count\": " + std::to_string(pr.retry_count) + ",\n";
    o += p1 + "\"next_retry_at\": " + OptTimeString(pr.next_retry_at) + ",\n";
    o += p1 + "\"last_error\": " + OptStringString(pr.last_error) + "\n";
    o += p + "}";
    return o;
}

std::string EmitDedup(const domain::Dedup& dd, int lvl) {
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    const std::string p2((lvl + 2) * 2, ' ');
    std::string o = "{\n";
    o += p1 + "\"url_hash\": " + OptStringString(dd.url_hash) + ",\n";
    o += p1 + "\"content_hash\": " + Quoted(dd.content_hash) + ",\n";
    if (dd.resaved.empty()) {
        o += p1 + "\"resaved\": []\n";
    } else {
        o += p1 + "\"resaved\": [\n";
        for (std::size_t i = 0; i < dd.resaved.size(); ++i) {
            if (i) o += ",\n";
            o += p2 + Quoted(FormatTimestamp(dd.resaved[i]));
        }
        o += "\n" + p1 + "]\n";
    }
    o += p + "}";
    return o;
}

template <typename T>
std::string EmitArrayOfObjects(const std::vector<T>& items, int lvl,
                               std::string (*emit_elem)(const T&, int)) {
    if (items.empty()) return "[]";
    const std::string p(lvl * 2, ' ');
    const std::string p1((lvl + 1) * 2, ' ');
    std::string o = "[\n";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) o += ",\n";
        o += p1 + emit_elem(items[i], lvl + 1);
    }
    o += "\n" + p + "]";
    return o;
}

std::string EmitTags(const std::vector<domain::Tag>& tags, int lvl) {
    return EmitArrayOfObjects(tags, lvl, EmitTag);
}

std::string EmitEntries(const std::vector<domain::Entry>& entries, int lvl) {
    return EmitArrayOfObjects(entries, lvl, EmitEntry);
}

}  // namespace

std::string SerializeNote(const Note& n) {
    std::string out = "{\n";
    out += "  \"id\": " + Quoted(n.id) + ",\n";
    out += "  \"created\": " + Quoted(FormatTimestamp(n.created)) + ",\n";
    out += "  \"modified\": " + Quoted(FormatTimestamp(n.modified)) + ",\n";
    out += "  \"state\": " + Quoted(n.state) + ",\n";
    out += "  \"state_changed_at\": " + Quoted(FormatTimestamp(n.state_changed_at)) + ",\n";
    out += "  \"tags\": " + EmitTags(n.tags, 1) + ",\n";
    out += "  \"priority\": " + std::to_string(n.priority) + ",\n";
    out += "  \"source\": " + EmitSource(n.source, 1) + ",\n";
    out += "  \"entries\": " + EmitEntries(n.entries, 1) + ",\n";
    out += "  \"processing\": " + EmitProcessing(n.processing, 1) + ",\n";
    out += "  \"remind_at\": " + OptTimeString(n.remind_at) + ",\n";
    out += "  \"defer_until\": " + OptTimeString(n.defer_until) + ",\n";
    out += "  \"dedup\": " + EmitDedup(n.dedup, 1) + "\n";
    out += "}\n";
    return out;
}

// ---------------------------------------------------------------------------
// Deserializer (nlohmann parse + strict field mapping)
// ---------------------------------------------------------------------------

namespace {

// Internal error carrier; the public envelope is added at the boundary.
struct CodecError : std::runtime_error {
    explicit CodecError(const std::string& msg) : std::runtime_error(msg) {}
};

[[noreturn]] void WrongType(std::string_view field, std::string_view want) {
    throw CodecError(std::string("field \"") + std::string(field) + "\": expected " +
                     std::string(want));
}

std::string GetStr(const json& obj, std::string_view field) {
    // Missing and null leave the Go zero value ("" ); anything else must be
    // a string.
    if (!obj.contains(field) || obj[field].is_null()) return "";
    const json& v = obj[field];
    if (!v.is_string()) WrongType(field, "string");
    return v.get<std::string>();
}

std::optional<std::string> GetOptStr(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) return std::nullopt;
    const json& v = obj[field];
    if (!v.is_string()) WrongType(field, "string or null");
    return v.get<std::string>();
}

int GetInt(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) return 0;
    const json& v = obj[field];
    if (!v.is_number_integer()) WrongType(field, "integer");
    // Shortcut: nlohmann's get<int64_t>() narrows
    // number_unsigned values past int64 WITHOUT checking, so a huge literal
    // would slip through the range check below as a negative number
    // (18446744073709551615 measured as -1). Branch on the unsigned side and
    // range-check before any cast; revisit if upstream adds checked
    // conversions.
    if (v.is_number_unsigned()) {
        const uint64_t wide_u = v.get<uint64_t>();
        if (wide_u > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
            throw CodecError(std::string("field \"") + std::string(field) +
                             "\": integer out of range");
        }
        return static_cast<int>(wide_u);
    }
    const int64_t wide = v.get<int64_t>();
    if (wide < std::numeric_limits<int>::min() || wide > std::numeric_limits<int>::max()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": integer out of range");
    }
    return static_cast<int>(wide);
}

Clock::time_point GetTime(const json& obj, std::string_view field) {
    // Missing and null leave Go's zero time, represented as the
    // default-constructed time_point; present values must parse.
    if (!obj.contains(field) || obj[field].is_null()) return Clock::time_point{};
    const json& v = obj[field];
    if (!v.is_string()) WrongType(field, "string");
    const auto parsed = ParseTimestampCore(v.get<std::string>());
    if (!parsed) throw CodecError(parsed.error());
    return *parsed;
}

std::optional<Clock::time_point> GetOptTime(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) return std::nullopt;
    const json& v = obj[field];
    if (!v.is_string()) WrongType(field, "string or null");
    const auto parsed = ParseTimestampCore(v.get<std::string>());
    if (!parsed) throw CodecError(parsed.error());
    return *parsed;
}

const json& GetObj(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": expected object");
    }
    const json& v = obj[field];
    if (!v.is_object()) WrongType(field, "object");
    return v;
}

const json& GetArr(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": expected array");
    }
    const json& v = obj[field];
    if (!v.is_array()) WrongType(field, "array");
    return v;
}

domain::Tag ParseTag(const json& v) {
    if (!v.is_object()) WrongType("tags element", "object");
    domain::Tag t;
    t.name = GetStr(v, "name");
    t.by = GetStr(v, "by");
    return t;
}

domain::Entry ParseEntry(const json& v) {
    if (!v.is_object()) WrongType("entries element", "object");
    domain::Entry e;
    e.id = GetInt(v, "id");
    e.ts = GetTime(v, "ts");
    e.kind = GetStr(v, "kind");
    e.text = GetStr(v, "text");
    return e;
}

}  // namespace

std::expected<Note, std::string> DeserializeNote(std::string_view text) {
    Note n;
    try {
        // Go's json.Unmarshal rejects a leading BOM ("invalid character
        // '\ufeff' looking for beginning of value"); nlohmann silently
        // skips it, so enforce parity here.
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            // Go prints the escape text '\ufeff' in this message; embed the
            // same literal characters rather than the raw BOM bytes.
            throw CodecError("invalid character '\\ufeff' looking for beginning of value");
        }
        json doc;
        try {
            doc = json::parse(std::string(text));
        } catch (const json::exception& e) {
            throw CodecError(std::string(e.what()));
        }
        if (!doc.is_object()) throw CodecError("note must be a JSON object");

        n.id = GetStr(doc, "id");
        n.created = GetTime(doc, "created");
        n.modified = GetTime(doc, "modified");
        n.state = GetStr(doc, "state");
        n.state_changed_at = GetTime(doc, "state_changed_at");
        if (doc.contains("tags") && !doc["tags"].is_null()) {
            const json& arr = GetArr(doc, "tags");
            for (const auto& el : arr) n.tags.push_back(ParseTag(el));
        }
        n.priority = GetInt(doc, "priority");

        if (doc.contains("source") && !doc["source"].is_null()) {
            const json& src = GetObj(doc, "source");
            n.source.kind = GetStr(src, "kind");
            n.source.url = GetOptStr(src, "url");
        }
        if (doc.contains("entries") && !doc["entries"].is_null()) {
            const json& arr = GetArr(doc, "entries");
            for (const auto& el : arr) n.entries.push_back(ParseEntry(el));
        }
        if (doc.contains("processing") && !doc["processing"].is_null()) {
            const json& pr = GetObj(doc, "processing");
            n.processing.step = GetStr(pr, "step");
            n.processing.status = GetStr(pr, "status");
            n.processing.retry_count = GetInt(pr, "retry_count");
            n.processing.next_retry_at = GetOptTime(pr, "next_retry_at");
            n.processing.last_error = GetOptStr(pr, "last_error");
        }
        n.remind_at = GetOptTime(doc, "remind_at");
        n.defer_until = GetOptTime(doc, "defer_until");
        if (doc.contains("dedup") && !doc["dedup"].is_null()) {
            const json& dd = GetObj(doc, "dedup");
            n.dedup.url_hash = GetOptStr(dd, "url_hash");
            n.dedup.content_hash = GetStr(dd, "content_hash");
            if (dd.contains("resaved") && !dd["resaved"].is_null()) {
                const json& arr = GetArr(dd, "resaved");
                for (const auto& el : arr) {
                    if (!el.is_string()) WrongType("dedup.resaved element", "string");
                    const auto parsed = ParseTimestampCore(el.get<std::string>());
                    if (!parsed) throw CodecError(parsed.error());
                    n.dedup.resaved.push_back(*parsed);
                }
            }
        }
    } catch (const CodecError& e) {
        return std::unexpected(std::string("codec: parse: ") + e.what());
    }
    return n;
}

}  // namespace lucien::store