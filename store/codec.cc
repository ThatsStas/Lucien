#include "codec.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <vector>

#include "jsonutil/jsonutil.h"

namespace lucien::store {
namespace {

using domain::Note;
using json  = nlohmann::json;
using Clock = std::chrono::system_clock;

}  // namespace

// ---------------------------------------------------------------------------
// Timestamps: RFC 3339 UTC, whole seconds
// ---------------------------------------------------------------------------

std::string FormatTimestamp(Clock::time_point tp) {
    // Whole seconds, floored toward minus infinity; the calendar comes
    // from std::chrono (no hand-rolled civil math).
    const auto secs =
        std::chrono::floor<std::chrono::seconds>(tp.time_since_epoch());
    const auto days = std::chrono::floor<std::chrono::days>(secs);
    const auto ymd  = std::chrono::year_month_day(std::chrono::sys_days(days));
    const auto rem  = (secs - days).count();  // [0, 86400)

    char buf[32];
    std::snprintf(
        buf, sizeof(buf), "%04d-%02u-%02dT%02d:%02d:%02dZ",
        static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
        static_cast<unsigned>(ymd.day()), static_cast<int>(rem / 3600),
        static_cast<int>((rem % 3600) / 60), static_cast<int>(rem % 60));
    return std::string(buf);
}

namespace {

// The envelope-free core of the RFC 3339 parser: errors carry the bare
// "invalid timestamp: ..." reason. The public ParseTimestamp adds the
// "codec: parse:" envelope, and DeserializeNote's catch adds it exactly
// once, so a nested timestamp failure cannot double the envelope.
//
// Lenient read per the contract: a fraction after the dot is accepted
// and TRUNCATED (the store's canonical precision is whole seconds);
// 'Z' or +/-HH:MM zones are honoured. Rejected: leap seconds, malformed
// shapes, trailing characters, instants outside the nanosecond clock's
// representable window (1677-09-21 .. 2262-04-11 approximately).
std::expected<Clock::time_point, std::string> ParseTimestampCore(
    std::string_view s) {
    auto bad = [](std::string_view why) {
        return std::unexpected(std::string("invalid timestamp: ") +
                               std::string(why));
    };
    auto digit = [&](std::size_t i) -> int {
        if (i >= s.size() || s[i] < '0' || s[i] > '9')
            return -1;
        return s[i] - '0';
    };
    auto pair = [&](std::size_t i) -> int {
        const int a = digit(i);
        const int b = digit(i + 1);
        if (a < 0 || b < 0)
            return -1;
        return a * 10 + b;
    };

    // Shape: YYYY-MM-DDTHH:MM:SS[.frac](Z|+HH:MM|-HH:MM)
    if (s.size() < 20)
        return bad("too short");
    for (std::size_t i = 0; i < 4; ++i) {
        if (digit(i) < 0)
            return bad("year");
    }
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' ||
        s[16] != ':')
        return bad("shape");
    const int year   = pair(0) * 100 + pair(2);
    const int month  = pair(5);
    const int day    = pair(8);
    const int hour   = pair(11);
    const int minute = pair(14);
    const int second = pair(17);
    if (month < 1 || month > 12)
        return bad("month out of range");
    if (hour > 23)
        return bad("hour out of range");
    if (minute > 59)
        return bad("minute out of range");
    if (second > 59)
        return bad("second out of range");

    // Calendar validation via chrono: catches Feb 30 and friends.
    const std::chrono::year_month_day ymd(
        std::chrono::year(year),
        std::chrono::month(static_cast<unsigned>(month)),
        std::chrono::day(static_cast<unsigned>(day)));
    if (!ymd.ok())
        return bad("day out of range");

    std::size_t pos = 19;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        const auto frac_start = pos;
        while (pos < s.size() && digit(pos) >= 0)
            ++pos;
        if (pos == frac_start)
            return bad("empty fraction");
        // Fraction accepted and truncated: canonical precision is seconds.
    }

    int64_t offset_secs = 0;
    if (pos >= s.size())
        return bad("missing zone");
    if (s[pos] == 'Z') {
        pos += 1;
    } else if (s[pos] == '+' || s[pos] == '-') {
        const int sign = (s[pos] == '+') ? 1 : -1;
        if (s.size() < pos + 6 || s[pos + 3] != ':')
            return bad("zone shape");
        const int zh = pair(pos + 1);
        const int zm = pair(pos + 4);
        if (zh > 23 || zm > 59)
            return bad("zone out of range");
        offset_secs = sign * (zh * 3600 + zm * 60);
        pos += 6;
    } else {
        return bad("zone");
    }
    if (pos != s.size())
        return bad("trailing characters");

    const int64_t day_secs =
        std::chrono::sys_days(ymd).time_since_epoch().count() * 86400;
    const int64_t utc_secs =
        day_secs + hour * 3600 + minute * 60 + second - offset_secs;

    // Representable-window guard: system_clock is nanosecond-period, so
    // the seconds must fit int64/1e9. Truncation makes the check simple:
    // no fraction participates in the sum.
    constexpr int64_t kNsPerSec = 1000000000LL;
    constexpr int64_t kMaxSec = std::numeric_limits<int64_t>::max() / kNsPerSec;
    constexpr int64_t kMinSec = std::numeric_limits<int64_t>::min() / kNsPerSec;
    if (utc_secs > kMaxSec || utc_secs < kMinSec) {
        return bad("timestamp outside representable range");
    }
    return Clock::time_point(std::chrono::seconds(utc_secs));
}

}  // namespace

std::expected<Clock::time_point, std::string> ParseTimestamp(
    std::string_view s) {
    auto parsed = ParseTimestampCore(s);
    if (!parsed) {
        return std::unexpected(std::string("codec: parse: ") + parsed.error());
    }
    return parsed;
}

// ---------------------------------------------------------------------------
// Serializer: ordered_json, fixed field order, 2-space indent
// ---------------------------------------------------------------------------

namespace {

using oj = nlohmann::ordered_json;

oj TagToJson(const domain::Tag& t) {
    oj o      = oj::object();
    o["name"] = t.name;
    o["by"]   = t.by;
    return o;
}

oj SourceToJson(const domain::Source& s) {
    oj o      = oj::object();
    o["kind"] = s.kind;
    o["url"]  = s.url.has_value() ? oj(*s.url) : oj(nullptr);
    return o;
}

oj EntryToJson(const domain::Entry& e) {
    oj o      = oj::object();
    o["id"]   = e.id;
    o["ts"]   = FormatTimestamp(e.ts);
    o["kind"] = e.kind;
    o["text"] = e.text;
    return o;
}

oj ProcessingToJson(const domain::Processing& pr) {
    oj o               = oj::object();
    o["step"]          = pr.step;
    o["status"]        = pr.status;
    o["retry_count"]   = pr.retry_count;
    o["next_retry_at"] = pr.next_retry_at.has_value()
                             ? oj(FormatTimestamp(*pr.next_retry_at))
                             : oj(nullptr);
    o["last_error"] =
        pr.last_error.has_value() ? oj(*pr.last_error) : oj(nullptr);
    return o;
}

oj DedupToJson(const domain::Dedup& dd) {
    oj o          = oj::object();
    o["url_hash"] = dd.url_hash.has_value() ? oj(*dd.url_hash) : oj(nullptr);
    o["content_hash"] = dd.content_hash;
    oj resaved        = oj::array();
    for (const auto& t : dd.resaved)
        resaved.push_back(FormatTimestamp(t));
    o["resaved"] = resaved;
    return o;
}

}  // namespace

std::string SerializeNote(const Note& n) {
    oj doc                  = oj::object();
    doc["id"]               = n.id;
    doc["created"]          = FormatTimestamp(n.created);
    doc["modified"]         = FormatTimestamp(n.modified);
    doc["state"]            = n.state;
    doc["state_changed_at"] = FormatTimestamp(n.state_changed_at);
    oj tags                 = oj::array();
    for (const auto& t : n.tags)
        tags.push_back(TagToJson(t));
    doc["tags"]     = tags;
    doc["priority"] = n.priority;
    doc["source"]   = SourceToJson(n.source);
    oj entries      = oj::array();
    for (const auto& e : n.entries)
        entries.push_back(EntryToJson(e));
    doc["entries"]     = entries;
    doc["processing"]  = ProcessingToJson(n.processing);
    doc["remind_at"]   = n.remind_at.has_value()
                             ? oj(FormatTimestamp(*n.remind_at))
                             : oj(nullptr);
    doc["defer_until"] = n.defer_until.has_value()
                             ? oj(FormatTimestamp(*n.defer_until))
                             : oj(nullptr);
    doc["dedup"]       = DedupToJson(n.dedup);
    return doc.dump(2) + "\n";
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
    throw CodecError(std::string("field \"") + std::string(field) +
                     "\": expected " + std::string(want));
}

std::string GetStr(const json& obj, std::string_view field) {
    // Missing and null leave the zero value (""); anything else must be
    // a string.
    if (!obj.contains(field) || obj[field].is_null())
        return "";
    const json& v = obj[field];
    if (!v.is_string())
        WrongType(field, "string");
    return v.get<std::string>();
}

std::optional<std::string> GetOptStr(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null())
        return std::nullopt;
    const json& v = obj[field];
    if (!v.is_string())
        WrongType(field, "string or null");
    return v.get<std::string>();
}

int GetInt(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null())
        return 0;
    const json& v = obj[field];
    if (!v.is_number_integer())
        WrongType(field, "integer");
    // nlohmann's get<int64_t>() narrows number_unsigned values past int64
    // WITHOUT checking, so a huge literal would slip through the range
    // check below as a negative number. Branch on the unsigned side and
    // range-check before any cast.
    if (v.is_number_unsigned()) {
        const uint64_t wide_u = v.get<uint64_t>();
        if (wide_u > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
            throw CodecError(std::string("field \"") + std::string(field) +
                             "\": integer out of range");
        }
        return static_cast<int>(wide_u);
    }
    const int64_t wide = v.get<int64_t>();
    if (wide < std::numeric_limits<int>::min() ||
        wide > std::numeric_limits<int>::max()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": integer out of range");
    }
    return static_cast<int>(wide);
}

Clock::time_point GetTime(const json& obj, std::string_view field) {
    // Missing and null leave the default-constructed time_point (the
    // Unix epoch); present values must parse.
    if (!obj.contains(field) || obj[field].is_null())
        return Clock::time_point{};
    const json& v = obj[field];
    if (!v.is_string())
        WrongType(field, "string");
    const auto parsed = ParseTimestampCore(v.get<std::string>());
    if (!parsed)
        throw CodecError(parsed.error());
    return *parsed;
}

std::optional<Clock::time_point> GetOptTime(const json& obj,
                                            std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null())
        return std::nullopt;
    const json& v = obj[field];
    if (!v.is_string())
        WrongType(field, "string or null");
    const auto parsed = ParseTimestampCore(v.get<std::string>());
    if (!parsed)
        throw CodecError(parsed.error());
    return *parsed;
}

const json& GetObj(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": expected object");
    }
    const json& v = obj[field];
    if (!v.is_object())
        WrongType(field, "object");
    return v;
}

const json& GetArr(const json& obj, std::string_view field) {
    if (!obj.contains(field) || obj[field].is_null()) {
        throw CodecError(std::string("field \"") + std::string(field) +
                         "\": expected array");
    }
    const json& v = obj[field];
    if (!v.is_array())
        WrongType(field, "array");
    return v;
}

domain::Tag ParseTag(const json& v) {
    if (!v.is_object())
        WrongType("tags element", "object");
    domain::Tag t;
    t.name = GetStr(v, "name");
    t.by   = GetStr(v, "by");
    return t;
}

domain::Entry ParseEntry(const json& v) {
    if (!v.is_object())
        WrongType("entries element", "object");
    domain::Entry e;
    e.id   = GetInt(v, "id");
    e.ts   = GetTime(v, "ts");
    e.kind = GetStr(v, "kind");
    e.text = GetStr(v, "text");
    return e;
}

}  // namespace

std::expected<Note, std::string> DeserializeNote(std::string_view text) {
    Note n;
    try {
        // Loud rejection of a leading BOM (damaged or hand-made file).
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            throw CodecError("invalid JSON document: leading BOM");
        }
        json doc;
        // Depth-budget guard (jsonutil.h): a damaged or hostile note
        // file must not take the process down through the parser's
        // unlimited recursion.
        if (jsonutil::ExceedsNestingBudget(text)) {
            throw CodecError(
                "invalid JSON document: nesting depth over budget");
        }
        try {
            doc = json::parse(std::string(text));
        } catch (const json::exception& e) {
            throw CodecError(std::string(e.what()));
        }
        if (!doc.is_object())
            throw CodecError("note must be a JSON object");

        n.id               = GetStr(doc, "id");
        n.created          = GetTime(doc, "created");
        n.modified         = GetTime(doc, "modified");
        n.state            = GetStr(doc, "state");
        n.state_changed_at = GetTime(doc, "state_changed_at");
        if (doc.contains("tags") && !doc["tags"].is_null()) {
            const json& arr = GetArr(doc, "tags");
            for (const auto& el : arr)
                n.tags.push_back(ParseTag(el));
        }
        n.priority = GetInt(doc, "priority");

        if (doc.contains("source") && !doc["source"].is_null()) {
            const json& src = GetObj(doc, "source");
            n.source.kind   = GetStr(src, "kind");
            n.source.url    = GetOptStr(src, "url");
        }
        if (doc.contains("entries") && !doc["entries"].is_null()) {
            const json& arr = GetArr(doc, "entries");
            for (const auto& el : arr)
                n.entries.push_back(ParseEntry(el));
        }
        if (doc.contains("processing") && !doc["processing"].is_null()) {
            const json& pr             = GetObj(doc, "processing");
            n.processing.step          = GetStr(pr, "step");
            n.processing.status        = GetStr(pr, "status");
            n.processing.retry_count   = GetInt(pr, "retry_count");
            n.processing.next_retry_at = GetOptTime(pr, "next_retry_at");
            n.processing.last_error    = GetOptStr(pr, "last_error");
        }
        n.remind_at   = GetOptTime(doc, "remind_at");
        n.defer_until = GetOptTime(doc, "defer_until");
        if (doc.contains("dedup") && !doc["dedup"].is_null()) {
            const json& dd       = GetObj(doc, "dedup");
            n.dedup.url_hash     = GetOptStr(dd, "url_hash");
            n.dedup.content_hash = GetStr(dd, "content_hash");
            if (dd.contains("resaved") && !dd["resaved"].is_null()) {
                const json& arr = GetArr(dd, "resaved");
                for (const auto& el : arr) {
                    if (!el.is_string())
                        WrongType("dedup.resaved element", "string");
                    const auto parsed =
                        ParseTimestampCore(el.get<std::string>());
                    if (!parsed)
                        throw CodecError(parsed.error());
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