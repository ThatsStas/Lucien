// Behavioural spec for the note codec, driven by the golden corpus
// (cpp/testing/golden/, produced by the real Go store through
// tests/golden/main.go): every file must survive deserialize -> serialize
// byte-for-byte. The unit groups pin the defensive rules the corpus cannot
// exercise (plan phase 2): Go's encoding/json escaping (HTML set, U+2028/29,
// control shortcuts, DEL raw, invalid UTF-8 -> raw U+FFFD, probe-verified
// against Go 1.27), the RFC 3339 timestamp rules including the zero-time
// trap, the null-versus-empty-collection contract, the populated resaved
// branch (Go-oracle literal), and the reader's BOM/invalid-UTF-8 policy.

#include "codec.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace lucien::store {
namespace {

using domain::Note;

// Prefix assertion for the error envelopes whose full text is library-shaped.
#define EXPECT_ERR_STARTS_WITH(actual, prefix) \
    EXPECT_TRUE(std::string(actual).rfind(prefix, 0) == 0) << "got: " << (actual)

// The golden corpus instant: 2026-12-06T15:30:44Z, epoch + 1796571044 s.
constexpr int64_t kGoldenEpochSec = 1796571044;

std::chrono::system_clock::time_point Tp(int64_t secs) {
    return std::chrono::system_clock::time_point(std::chrono::seconds(secs));
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

// Locates a data-dependency file under the Bazel runfiles tree, falling back
// to the plain relative path for direct runs (same pattern as the config
// suite's fixture locator).
std::string TestDataPath(const std::string& rel) {
    if (const char* srcdir = std::getenv("TEST_SRCDIR")) {
        if (const char* ws = std::getenv("TEST_WORKSPACE")) {
            const auto p = std::filesystem::path(srcdir) / ws / rel;
            if (std::filesystem::exists(p)) return p.string();
        }
        const auto flat = std::filesystem::path(srcdir) / rel;
        if (std::filesystem::exists(flat)) return flat.string();
    }
    return rel;
}

std::string GoldenBytes(const char* name) {
    return ReadFile(TestDataPath(std::string("testing/golden/") + name));
}

// Minimal valid note mirroring the golden shape.
Note MinimalNote() {
    Note n;
    n.id = "01TESTNOTE00000000000000";
    const auto ts = Tp(kGoldenEpochSec);
    n.created = ts;
    n.modified = ts;
    n.state = "inbox";
    n.state_changed_at = ts;
    n.tags = {};
    n.priority = 0;
    n.source.kind = "text";
    n.source.url = std::nullopt;
    n.entries = {};
    n.processing.step = "none";
    n.processing.status = "pending";
    n.processing.retry_count = 0;
    n.processing.next_retry_at = std::nullopt;
    n.processing.last_error = std::nullopt;
    n.remind_at = std::nullopt;
    n.defer_until = std::nullopt;
    n.dedup.url_hash = std::nullopt;
    n.dedup.content_hash = "";
    n.dedup.resaved = {};
    return n;
}

// Hand-built minimal document (kept independent of the emitter so the
// deserializer is tested against foreign formatting).
const char* const kMinimalDoc = R"({
  "id": "01TEST",
  "created": "2026-12-06T15:30:44Z",
  "modified": "2026-12-06T15:30:44Z",
  "state": "inbox",
  "state_changed_at": "2026-12-06T15:30:44Z",
  "tags": [],
  "priority": 0,
  "source": {"kind": "text", "url": null},
  "entries": [],
  "processing": {"step": "none", "status": "pending", "retry_count": 0,
                 "next_retry_at": null, "last_error": null},
  "remind_at": null,
  "defer_until": null,
  "dedup": {"url_hash": null, "content_hash": "", "resaved": []}
})";

// ---------------------------------------------------------------------------
// The acceptance gate: byte parity against the real Go store's output
// ---------------------------------------------------------------------------

TEST(GoldenCorpus, RoundTripsByteIdentical) {
    for (const char* name : {"audio-transcribed.json", "html-escaped.json",
                             "text-patched.json", "text-pristine.json",
                             "trashed-note.json"}) {
        SCOPED_TRACE(name);
        const std::string bytes = GoldenBytes(name);
        ASSERT_FALSE(bytes.empty()) << "corpus file not found";
        const auto note = DeserializeNote(bytes);
        ASSERT_TRUE(note.has_value()) << note.error();
        EXPECT_EQ(SerializeNote(*note), bytes);
    }
}

TEST(GoldenCorpus, SerializeDeserializeIsIdempotent) {
    for (const char* name : {"audio-transcribed.json", "html-escaped.json",
                             "text-patched.json", "text-pristine.json",
                             "trashed-note.json"}) {
        SCOPED_TRACE(name);
        const std::string bytes = GoldenBytes(name);
        const auto n1 = DeserializeNote(bytes);
        ASSERT_TRUE(n1.has_value()) << n1.error();
        const std::string out = SerializeNote(*n1);
        const auto n2 = DeserializeNote(out);
        ASSERT_TRUE(n2.has_value()) << n2.error();
        EXPECT_EQ(out, SerializeNote(*n2));
    }
}

// ---------------------------------------------------------------------------
// Timestamps (plan phase 2: whole-second RFC 3339 Z, the zero-time trap)
// ---------------------------------------------------------------------------

TEST(Timestamps, FormatsWholeSecondsAsUtcZulu) {
    EXPECT_EQ(FormatTimestamp(Tp(86400)), "1970-01-02T00:00:00Z");
    EXPECT_EQ(FormatTimestamp(Tp(kGoldenEpochSec)), "2026-12-06T15:30:44Z");
}

TEST(Timestamps, StripsFractionalTrailingZeros) {
    // Go's RFC3339Nano shape: fraction only when nonzero, trailing zeros
    // stripped, up to nine digits.
    const auto base = Tp(kGoldenEpochSec);
    EXPECT_EQ(FormatTimestamp(base + std::chrono::milliseconds(500)),
              "2026-12-06T15:30:44.5Z");
    EXPECT_EQ(FormatTimestamp(base + std::chrono::milliseconds(100)),
              "2026-12-06T15:30:44.1Z");
    EXPECT_EQ(FormatTimestamp(base + std::chrono::nanoseconds(123456789)),
              "2026-12-06T15:30:44.123456789Z");
}

TEST(Timestamps, DefaultConstructedMapsToGoZeroTime) {
    // The trap recorded in plan phase 2: Go's zero time.Time serializes as
    // "0001-01-01T00:00:00Z" while a default-constructed time_point is the
    // epoch. The codec maps default-constructed instants to Go's zero
    // value (the plan's ruling); the real epoch instant is sacrificed and
    // would serialize as the year-1 stamp. Nanosecond-period system_clock
    // cannot hold year 1 at all (-6.2e19 ns overflows int64), so the
    // mapping is the only sound choice.
    EXPECT_EQ(FormatTimestamp(std::chrono::system_clock::time_point{}),
              "0001-01-01T00:00:00Z");
    const auto parsed = ParseTimestamp("0001-01-01T00:00:00Z");
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(*parsed, std::chrono::system_clock::time_point{});
    // A note with an unset time serializes with the year-1 stamp, matching
    // what the Go store writes for zero times.
    Note n = MinimalNote();
    n.created = {};
    EXPECT_NE(SerializeNote(n).find("\"created\": \"0001-01-01T00:00:00Z\""),
              std::string::npos);
    // Instants outside the representable window are rejected, not silently
    // aliased (disclosed in codec.h).
    const auto far = ParseTimestamp("2500-01-01T00:00:00Z");
    ASSERT_FALSE(far.has_value());
    EXPECT_ERR_STARTS_WITH(far.error(), "codec: parse:");
}

TEST(Timestamps, HonoursOffsetsOnInputNormalisesToUtcOnOutput) {
    const auto parsed = ParseTimestamp("2026-12-06T17:30:44+02:00");
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(*parsed, Tp(kGoldenEpochSec));  // 17:30+02:00 == 15:30Z
    // Negative zones are honoured the same way: 15:30:44-05:00 == 20:30:44Z.
    const auto neg = ParseTimestamp("2026-12-06T15:30:44-05:00");
    ASSERT_TRUE(neg.has_value()) << neg.error();
    EXPECT_EQ(*neg, Tp(kGoldenEpochSec + 5 * 3600));
    // The writer normalises to UTC Z; the store's clock is UTC so this is
    // invisible in store-produced files (disclosed in codec.h).
    EXPECT_EQ(FormatTimestamp(*parsed), "2026-12-06T15:30:44Z");
}

TEST(Timestamps, RangeGuardCoversSecondPlusFraction) {
    // The exact representable window. A seconds-alone check would let a
    // boundary-second timestamp with an overflowing fraction slip through
    // and the seconds-plus-fraction sum would wrap silently under signed
    // overflow.
    // Highest representable instant: INT64_MAX ns.
    const auto hi = ParseTimestamp("2262-04-11T23:47:16.854775807Z");
    ASSERT_TRUE(hi.has_value()) << hi.error();
    EXPECT_EQ(hi->time_since_epoch().count(), std::numeric_limits<int64_t>::max());
    EXPECT_EQ(FormatTimestamp(*hi), "2262-04-11T23:47:16.854775807Z");
    // One nanosecond further: rejected, never wrapped.
    const auto hi_over = ParseTimestamp("2262-04-11T23:47:16.854775808Z");
    ASSERT_FALSE(hi_over.has_value());
    EXPECT_ERR_STARTS_WITH(hi_over.error(), "codec: parse: invalid timestamp:");
    // Lowest representable instant: INT64_MIN ns.
    const auto lo = ParseTimestamp("1677-09-21T00:12:43.145224192Z");
    ASSERT_TRUE(lo.has_value()) << lo.error();
    EXPECT_EQ(lo->time_since_epoch().count(), std::numeric_limits<int64_t>::min());
    EXPECT_EQ(FormatTimestamp(*lo), "1677-09-21T00:12:43.145224192Z");
    // One nanosecond below: rejected.
    ASSERT_FALSE(ParseTimestamp("1677-09-21T00:12:43.145224191Z").has_value());
    // Whole seconds around both edges.
    ASSERT_TRUE(ParseTimestamp("1677-09-21T00:12:44Z").has_value());
    ASSERT_FALSE(ParseTimestamp("1677-09-21T00:12:43Z").has_value());
    ASSERT_FALSE(ParseTimestamp("1677-09-21T00:12:42Z").has_value());
    ASSERT_FALSE(ParseTimestamp("2262-04-11T23:47:17Z").has_value());
}

TEST(Timestamps, RejectsGarbage) {
    // Includes the leap second, the +24:00 zone, and the comma fraction
    // separator (all disclosed in codec.h; Go rejects ":60", cannot
    // re-marshal +24:00, and tolerates ',').
    for (const char* bad : {"not a time", "2026-13-01T00:00:00Z",
                            "2026-12-06T25:00:00Z", "2026-12-06T15:30:44",
                            "2026-12-06T15:30:60Z",
                            "2026-12-06T15:30:44+24:00",
                            "2026-12-06T15:30:44,5Z", "2026-12-06", ""}) {
        SCOPED_TRACE(bad);
        const auto r = ParseTimestamp(bad);
        ASSERT_FALSE(r.has_value());
        EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
    }
}

TEST(Timestamps, DiscardsFractionDigitsPastNine) {
    // Go's parser truncates fraction digits past nine (probe-verified:
    // .1234567891 and .1234567895 both give 123456789 ns); the codec
    // discards the same digits instead of rounding or rejecting.
    const auto a = ParseTimestamp("2026-12-06T15:30:44.1234567891Z");
    ASSERT_TRUE(a.has_value()) << a.error();
    EXPECT_EQ(*a, Tp(kGoldenEpochSec) + std::chrono::nanoseconds(123456789));
    const auto b = ParseTimestamp("2026-12-06T15:30:44.1234567899Z");
    ASSERT_TRUE(b.has_value()) << b.error();
    EXPECT_EQ(*b, Tp(kGoldenEpochSec) + std::chrono::nanoseconds(123456789));
}

// ---------------------------------------------------------------------------
// Escaping (probe-verified against Go 1.27 encoding/json)
// ---------------------------------------------------------------------------

TEST(Escaping, HtmlSetEscaped) {
    EXPECT_EQ(EscapeJsonString("a<b>c&d"), "a\\u003cb\\u003ec\\u0026d");
}

TEST(Escaping, LineSeparatorsEscaped) {
    EXPECT_EQ(EscapeJsonString("\u2028x\u2029"), "\\u2028x\\u2029");
}

TEST(Escaping, ControlShortcutsAndHexForms) {
    EXPECT_EQ(EscapeJsonString("\b\f\n\r\t"), "\\b\\f\\n\\r\\t");
    // A NUL-containing literal must carry its explicit length: the
    // const-char* form would stop at the terminator.
    EXPECT_EQ(EscapeJsonString(std::string_view("\x00", 1)), "\\u0000");
    EXPECT_EQ(EscapeJsonString("\x1f"), "\\u001f");
}

TEST(Escaping, DelPassesRawUnlikePercentQ) {
    // Go's JSON encoder does not escape DEL (0x7f); %q does. Probe-verified.
    EXPECT_EQ(EscapeJsonString("\x7f"), std::string(1, '\x7f'));
}

TEST(Escaping, InvalidUtf8BecomesRawReplacementChar) {
    // Go sanitises invalid bytes to U+FFFD and writes it as raw UTF-8;
    // one replacement per invalid byte.
    EXPECT_EQ(EscapeJsonString("a\xff" "b"), "a\xef\xbf\xbd" "b");
    EXPECT_EQ(EscapeJsonString("\xe2\x82"), "\xef\xbf\xbd\xef\xbf\xbd");
}

TEST(Escaping, QuoteAndBackslash) {
    EXPECT_EQ(EscapeJsonString("\""), "\\\"");
    EXPECT_EQ(EscapeJsonString("\\"), "\\\\");
}

TEST(Escaping, PrintableUnicodePassesRaw) {
    EXPECT_EQ(EscapeJsonString("\U0001F600é\u00a0\u00ad"),
              "\U0001F600é\u00a0\u00ad");
}

// ---------------------------------------------------------------------------
// Document shape
// ---------------------------------------------------------------------------

TEST(DocumentShape, UnsetOptionalsAreExplicitNulls) {
    const std::string out = SerializeNote(MinimalNote());
    EXPECT_NE(out.find("\"remind_at\": null"), std::string::npos);
    EXPECT_NE(out.find("\"defer_until\": null"), std::string::npos);
    EXPECT_NE(out.find("\"url\": null"), std::string::npos);
    EXPECT_NE(out.find("\"next_retry_at\": null"), std::string::npos);
    EXPECT_NE(out.find("\"last_error\": null"), std::string::npos);
    EXPECT_NE(out.find("\"url_hash\": null"), std::string::npos);
}

TEST(DocumentShape, EmptyCollectionsAreBrackets) {
    const std::string out = SerializeNote(MinimalNote());
    EXPECT_NE(out.find("\"tags\": []"), std::string::npos);
    EXPECT_NE(out.find("\"entries\": []"), std::string::npos);
    EXPECT_NE(out.find("\"resaved\": []"), std::string::npos);
}

TEST(DocumentShape, TrailingNewlineAppended) {
    // Go's persist appends '\n' after MarshalIndent (store.go:665-669).
    const std::string out = SerializeNote(MinimalNote());
    ASSERT_FALSE(out.empty());
    EXPECT_EQ(out.back(), '\n');
    EXPECT_EQ(out[out.size() - 2], '}');
}

TEST(DocumentShape, NullSlicesNormaliseToBrackets) {
    // Go reads "tags": null into a nil slice and would write it back as
    // null; std::vector has no nil state, so the codec normalises to [].
    // The store never writes null slices, so store-produced files are
    // unaffected (disclosed in codec.h).
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("\"tags\": []");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 10, "\"tags\": null");
    const auto note = DeserializeNote(doc);
    ASSERT_TRUE(note.has_value()) << note.error();
    EXPECT_TRUE(note->tags.empty());
    EXPECT_NE(SerializeNote(*note).find("\"tags\": []"), std::string::npos);
}

TEST(DocumentShape, MinimalDocumentDeserializes) {
    const auto note = DeserializeNote(kMinimalDoc);
    ASSERT_TRUE(note.has_value()) << note.error();
    EXPECT_EQ(note->id, "01TEST");
    EXPECT_EQ(note->state, "inbox");
    EXPECT_TRUE(note->tags.empty());
    EXPECT_TRUE(note->entries.empty());
    EXPECT_EQ(note->source.kind, "text");
    EXPECT_FALSE(note->source.url.has_value());
    EXPECT_EQ(note->processing.step, "none");
    EXPECT_EQ(note->processing.status, "pending");
    EXPECT_FALSE(note->remind_at.has_value());
    EXPECT_EQ(note->dedup.content_hash, "");
    // The stamp survived the hand-rolled parser.
    EXPECT_EQ(FormatTimestamp(note->created), "2026-12-06T15:30:44Z");
}

// ---------------------------------------------------------------------------
// Error envelopes
// ---------------------------------------------------------------------------

TEST(Errors, GarbageDocumentsRejected) {
    for (const char* bad : {"", "not json", "{", "{\"id\": }"}) {
        SCOPED_TRACE(bad);
        const auto r = DeserializeNote(bad);
        ASSERT_FALSE(r.has_value());
        EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
    }
}

TEST(Errors, WrongTypesRejected) {
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("\"id\": \"01TEST\"");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 15, "\"id\": 5");
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
}

TEST(Errors, BadTimestampInDocumentRejected) {
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("2026-12-06T15:30:44Z");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 20, "garbage");
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
    // Exactly one envelope: a doubled envelope from a nested failure would
    // start at 14.
    EXPECT_EQ(r.error().find("codec: parse:", 14), std::string::npos);
}

TEST(Errors, HugeUnsignedIntegersRejectedWithoutNarrowing) {
    // nlohmann's get<int64_t>() narrows number_unsigned values past int64
    // silently; GetInt must range-check the unsigned side before any cast
    // (18446744073709551615 narrows to -1 without it).
    for (const char* lit : {"18446744073709551615", "9223372036854775808"}) {
        SCOPED_TRACE(lit);
        std::string doc = kMinimalDoc;
        const auto pos = doc.find("\"priority\": 0");
        ASSERT_NE(pos, std::string::npos);
        doc.replace(pos, 13, std::string("\"priority\": ") + lit);
        const auto r = DeserializeNote(doc);
        ASSERT_FALSE(r.has_value());
        EXPECT_ERR_STARTS_WITH(r.error(),
                               "codec: parse: field \"priority\": integer out of range");
    }
    // The accepted side of the boundary: INT_MAX parses. Validation is the
    // store's job, not the codec's.
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("\"priority\": 0");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 13, "\"priority\": 2147483647");
    ASSERT_TRUE(DeserializeNote(doc).has_value());
}

// ---------------------------------------------------------------------------
// Populated dedup.resaved: the emitter and parse branch the corpus never
// reaches (every golden file carries an empty resaved). The expected
// document is the real Go marshaller's output
// (encoding/json MarshalIndent, note.go field order), generated by the
// scratch resaved-oracle; it folds a fractional entry stamp, a negative
// priority and HTML escaping inside a nested object into the same pin.
// ---------------------------------------------------------------------------

const char kPopulatedResavedDoc[] = R"DOC({
  "id": "01JE5XK7QP4N2M8V6T3R9W0YZX",
  "created": "2026-12-06T20:15:30Z",
  "modified": "2026-12-06T20:15:30Z",
  "state": "inbox",
  "state_changed_at": "2026-12-06T20:15:30Z",
  "tags": [
    {
      "name": "urgent \u0026 \u003cnow\u003e",
      "by": "human"
    }
  ],
  "priority": -7,
  "source": {
    "kind": "text",
    "url": null
  },
  "entries": [
    {
      "id": 1,
      "ts": "2026-12-06T20:15:30.5Z",
      "kind": "text",
      "text": "line one\nline \u003ctwo\u003e"
    }
  ],
  "processing": {
    "step": "tag",
    "status": "pending",
    "retry_count": 0,
    "next_retry_at": null,
    "last_error": null
  },
  "remind_at": null,
  "defer_until": "2027-01-01T00:00:00Z",
  "dedup": {
    "url_hash": null,
    "content_hash": "sha256:1d49ea157503e26291d9fbc3c0bcf2ead2a3a07182d604badbe8bc6e4c8db13a",
    "resaved": [
      "2026-12-05T08:00:00Z",
      "2026-12-06T12:00:00.123456789Z"
    ]
  }
}
)DOC";

Note PopulatedResavedNote() {
    Note n;
    n.id = "01JE5XK7QP4N2M8V6T3R9W0YZX";
    const auto base = Tp(1796588130);  // 2026-12-06T20:15:30Z
    n.created = base;
    n.modified = base;
    n.state = "inbox";
    n.state_changed_at = base;
    n.tags = {domain::Tag{"urgent & <now>", "human"}};
    n.priority = -7;
    n.source.kind = "text";
    n.source.url = std::nullopt;
    n.entries = {domain::Entry{1, base + std::chrono::nanoseconds(500000000), "text",
                               "line one\nline <two>"}};
    n.processing.step = "tag";
    n.processing.status = "pending";
    n.processing.retry_count = 0;
    n.processing.next_retry_at = std::nullopt;
    n.processing.last_error = std::nullopt;
    n.remind_at = std::nullopt;
    n.defer_until = Tp(1798761600);  // 2027-01-01T00:00:00Z
    n.dedup.url_hash = std::nullopt;
    n.dedup.content_hash =
        "sha256:1d49ea157503e26291d9fbc3c0bcf2ead2a3a07182d604badbe8bc6e4c8db13a";
    n.dedup.resaved = {Tp(1796457600),  // 2026-12-05T08:00:00Z
                       Tp(1796558400) + std::chrono::nanoseconds(123456789)};
    return n;                          // 2026-12-06T12:00:00.123456789Z
}

TEST(Dedup, PopulatedResavedMatchesGoOracle) {
    const Note n = PopulatedResavedNote();
    EXPECT_EQ(SerializeNote(n), kPopulatedResavedDoc);

    const auto back = DeserializeNote(kPopulatedResavedDoc);
    ASSERT_TRUE(back.has_value()) << back.error();
    // The parse leg re-serializes to the same bytes, pinning both branches.
    EXPECT_EQ(SerializeNote(*back), kPopulatedResavedDoc);
    ASSERT_EQ(back->dedup.resaved.size(), 2u);
    // The nine-digit fraction survives the round trip.
    EXPECT_EQ(back->dedup.resaved[1].time_since_epoch().count() % 1000000000LL,
              123456789LL);
    EXPECT_EQ(back->priority, -7);
    EXPECT_EQ(back->tags.at(0).name, "urgent & <now>");
}

// ---------------------------------------------------------------------------
// Mainstream shapes the golden corpus never carries: the opt-string
// present sides (source.url,
// dedup.url_hash, processing.last_error), a populated next_retry_at and
// remind_at, and MULTI-ELEMENT object arrays (the EmitArrayOfObjects comma
// path). Link notes, dedup notes, failed processing and multi-tag notes are
// store-produced realities; a flipped ternary or dropped comma here would
// keep the suite green while breaking byte parity. Expected bytes come
// from the real Go marshaller (scratch mainstream-oracle).
// ---------------------------------------------------------------------------

const char kMainstreamDoc[] = R"DOC({
  "id": "01JE5XM4RT8Y2K6Q0P3N7V5WBZ",
  "created": "2026-12-06T21:00:00Z",
  "modified": "2026-12-06T21:00:00Z",
  "state": "todo",
  "state_changed_at": "2026-12-06T21:00:00Z",
  "tags": [
    {
      "name": "groceries \u0026 \u003cerrands\u003e",
      "by": "human"
    },
    {
      "name": "voice-capture",
      "by": "agent"
    }
  ],
  "priority": 12,
  "source": {
    "kind": "link",
    "url": "https://example.com/a?b=\u003cc\u003e\u0026d=\"e\""
  },
  "entries": [
    {
      "id": 1,
      "ts": "2026-12-06T21:00:00Z",
      "kind": "text",
      "text": "first \u003centry\u003e"
    },
    {
      "id": 2,
      "ts": "2026-12-06T21:00:01Z",
      "kind": "excerpt",
      "text": "second \"quoted\" entry"
    }
  ],
  "processing": {
    "step": "embed",
    "status": "failed",
    "retry_count": 3,
    "next_retry_at": "2026-12-06T21:05:00Z",
    "last_error": "whisper timed out \u0026 retried"
  },
  "remind_at": "2026-12-07T09:00:00Z",
  "defer_until": null,
  "dedup": {
    "url_hash": "sha256:755d5b82af82760426f935370ef70f7556f86912ce125770de0245332b01ab64",
    "content_hash": "sha256:252353a483e016d758cd95f00a0bdb1206c3e2c159c5b303237ff68dd8270aff",
    "resaved": []
  }
}
)DOC";

Note MainstreamNote() {
    Note n;
    n.id = "01JE5XM4RT8Y2K6Q0P3N7V5WBZ";
    const auto base = Tp(1796590800);  // 2026-12-06T21:00:00Z
    n.created = base;
    n.modified = base;
    n.state = "todo";
    n.state_changed_at = base;
    n.tags = {domain::Tag{"groceries & <errands>", "human"},
              domain::Tag{"voice-capture", "agent"}};
    n.priority = 12;
    n.source.kind = "link";
    n.source.url = "https://example.com/a?b=<c>&d=\"e\"";
    n.entries = {
        domain::Entry{1, base, "text", "first <entry>"},
        domain::Entry{2, Tp(1796590801), "excerpt", "second \"quoted\" entry"},
    };
    n.processing.step = "embed";
    n.processing.status = "failed";
    n.processing.retry_count = 3;
    n.processing.next_retry_at = Tp(1796591100);  // 2026-12-06T21:05:00Z
    n.processing.last_error = "whisper timed out & retried";
    n.remind_at = Tp(1796634000);  // 2026-12-07T09:00:00Z
    n.defer_until = std::nullopt;
    n.dedup.url_hash =
        "sha256:755d5b82af82760426f935370ef70f7556f86912ce125770de0245332b01ab64";
    n.dedup.content_hash =
        "sha256:252353a483e016d758cd95f00a0bdb1206c3e2c159c5b303237ff68dd8270aff";
    n.dedup.resaved = {};
    return n;
}

TEST(DocumentShape, MainstreamShapesMatchGoOracle) {
    const Note n = MainstreamNote();
    EXPECT_EQ(SerializeNote(n), kMainstreamDoc);

    const auto back = DeserializeNote(kMainstreamDoc);
    ASSERT_TRUE(back.has_value()) << back.error();
    EXPECT_EQ(SerializeNote(*back), kMainstreamDoc);
    // The opt-string present sides survive the round trip.
    ASSERT_TRUE(back->source.url.has_value());
    EXPECT_EQ(*back->source.url, "https://example.com/a?b=<c>&d=\"e\"");
    ASSERT_TRUE(back->dedup.url_hash.has_value());
    ASSERT_TRUE(back->processing.last_error.has_value());
    EXPECT_EQ(*back->processing.last_error, "whisper timed out & retried");
    ASSERT_TRUE(back->processing.next_retry_at.has_value());
    ASSERT_TRUE(back->remind_at.has_value());
    EXPECT_EQ(back->tags.size(), 2u);
    EXPECT_EQ(back->entries.size(), 2u);
}

// ---------------------------------------------------------------------------
// Reader policy: the BOM is rejected for Go
// parity; invalid UTF-8 inside string values and lone surrogate escapes are
// rejected as the disclosed divergence (Go's scanner sanitises instead;
// codec.h records the ruling).
// ---------------------------------------------------------------------------

TEST(ReaderPolicy, BomRejectedLikeGo) {
    std::string doc = std::string("\xEF\xBB\xBF") + kMinimalDoc;
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse: invalid character");
    // Go prints the escape text '\ufeff' in this message; match its display.
    EXPECT_NE(r.error().find("'\\ufeff'"), std::string::npos);
}

TEST(ReaderPolicy, InvalidUtf8InStringsRejected) {
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("01TEST");
    ASSERT_NE(pos, std::string::npos);
    doc.insert(pos, 1, '\xFF');  // raw invalid byte inside the id string
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
}

TEST(ReaderPolicy, LoneSurrogateEscapeRejected) {
    std::string doc = kMinimalDoc;
    const auto pos = doc.find("01TEST");
    ASSERT_NE(pos, std::string::npos);
    // Literal JSON text: a lone high surrogate escape inside the id string.
    doc.replace(pos, 6, "01\\ud800TEST");
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
    // Pin the nlohmann error class that carries this rejection.
    EXPECT_NE(r.error().find("parse_error.101"), std::string::npos);
}

}  // namespace
}  // namespace lucien::store