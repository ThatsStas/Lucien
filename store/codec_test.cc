// Behavioural spec for the note codec under the fast-path contract
// (docs/CPP-FAST-PATH-PLAN.md section 2): whole-second RFC 3339 UTC
// timestamps with lenient reads, ordered_json serialization with a fixed
// field order and RFC 8259 escaping, and a schema-compatible reader. The
// golden corpus (cpp/testing/golden/, produced by the REAL Go store) is
// kept as the data-compatibility fixture: every Go-era file must still
// parse. Byte identity with Go's output is NOT a contract any more.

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
#define EXPECT_ERR_STARTS_WITH(actual, prefix)             \
    EXPECT_TRUE(std::string(actual).rfind(prefix, 0) == 0) \
        << "got: " << (actual)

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
            if (std::filesystem::exists(p))
                return p.string();
        }
        const auto flat = std::filesystem::path(srcdir) / rel;
        if (std::filesystem::exists(flat))
            return flat.string();
    }
    return rel;
}

std::string GoldenBytes(const char* name) {
    return ReadFile(TestDataPath(std::string("testing/golden/") + name));
}

// Minimal valid note mirroring the golden shape.
Note MinimalNote() {
    Note n;
    n.id                       = "01TESTNOTE00000000000000";
    const auto ts              = Tp(kGoldenEpochSec);
    n.created                  = ts;
    n.modified                 = ts;
    n.state                    = "inbox";
    n.state_changed_at         = ts;
    n.tags                     = {};
    n.priority                 = 0;
    n.source.kind              = "text";
    n.source.url               = std::nullopt;
    n.entries                  = {};
    n.processing.step          = "none";
    n.processing.status        = "pending";
    n.processing.retry_count   = 0;
    n.processing.next_retry_at = std::nullopt;
    n.processing.last_error    = std::nullopt;
    n.remind_at                = std::nullopt;
    n.defer_until              = std::nullopt;
    n.dedup.url_hash           = std::nullopt;
    n.dedup.content_hash       = "";
    n.dedup.resaved            = {};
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
// Data compatibility: the Go-era corpus must still parse
// ---------------------------------------------------------------------------

TEST(GoldenCorpus, GoEraFilesStillParse) {
    for (const char* name :
         {"audio-transcribed.json", "html-escaped.json", "text-patched.json",
          "text-pristine.json", "trashed-note.json"}) {
        SCOPED_TRACE(name);
        const std::string bytes = GoldenBytes(name);
        ASSERT_FALSE(bytes.empty()) << "corpus file not found";
        const auto note = DeserializeNote(bytes);
        ASSERT_TRUE(note.has_value()) << note.error();
        EXPECT_FALSE(note->id.empty());
    }
}

TEST(GoldenCorpus, SerializeDeserializeIsIdempotent) {
    // Our serializer is deterministic, so the SECOND serialization must
    // equal the first byte-for-byte (semantic round trip, not Go parity).
    for (const char* name :
         {"audio-transcribed.json", "html-escaped.json", "text-patched.json",
          "text-pristine.json", "trashed-note.json"}) {
        SCOPED_TRACE(name);
        const std::string bytes = GoldenBytes(name);
        const auto n1           = DeserializeNote(bytes);
        ASSERT_TRUE(n1.has_value()) << n1.error();
        const std::string out = SerializeNote(*n1);
        const auto n2         = DeserializeNote(out);
        ASSERT_TRUE(n2.has_value()) << n2.error();
        EXPECT_EQ(out, SerializeNote(*n2));
    }
}

// ---------------------------------------------------------------------------
// Timestamps: whole-second RFC 3339 UTC, lenient read
// ---------------------------------------------------------------------------

TEST(Timestamps, FormatsWholeSecondsAsUtcZulu) {
    EXPECT_EQ(FormatTimestamp(Tp(86400)), "1970-01-02T00:00:00Z");
    EXPECT_EQ(FormatTimestamp(Tp(kGoldenEpochSec)), "2026-12-06T15:30:44Z");
    // Sub-second components floor away: the canonical precision is seconds.
    const auto base = Tp(kGoldenEpochSec);
    EXPECT_EQ(FormatTimestamp(base + std::chrono::milliseconds(500)),
              "2026-12-06T15:30:44Z");
    EXPECT_EQ(FormatTimestamp(base + std::chrono::nanoseconds(999999999)),
              "2026-12-06T15:30:44Z");
}

TEST(Timestamps, DefaultConstructedIsUnixEpoch) {
    // Natural chrono semantics: the default time_point is the epoch. The
    // store always populates its times, so the degenerate case never ships.
    EXPECT_EQ(FormatTimestamp(std::chrono::system_clock::time_point{}),
              "1970-01-01T00:00:00Z");
    const auto parsed = ParseTimestamp("1970-01-01T00:00:00Z");
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(*parsed, std::chrono::system_clock::time_point{});
}

TEST(Timestamps, HonoursOffsetsOnInputNormalisesToUtcOnOutput) {
    const auto parsed = ParseTimestamp("2026-12-06T17:30:44+02:00");
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(*parsed, Tp(kGoldenEpochSec));  // 17:30+02:00 == 15:30Z
    const auto neg = ParseTimestamp("2026-12-06T15:30:44-05:00");
    ASSERT_TRUE(neg.has_value()) << neg.error();
    EXPECT_EQ(*neg, Tp(kGoldenEpochSec + 5 * 3600));
    EXPECT_EQ(FormatTimestamp(*parsed), "2026-12-06T15:30:44Z");
}

TEST(Timestamps, TruncatesFractionsOnInput) {
    // Lenient read: fractions are accepted and truncated, never rounded.
    const auto a = ParseTimestamp("2026-12-06T15:30:44.999999Z");
    ASSERT_TRUE(a.has_value()) << a.error();
    EXPECT_EQ(*a, Tp(kGoldenEpochSec));
    const auto b = ParseTimestamp("2026-12-06T15:30:44.1234567891Z");
    ASSERT_TRUE(b.has_value()) << b.error();
    EXPECT_EQ(*b, Tp(kGoldenEpochSec));
}

TEST(Timestamps, ValidatesCalendarDates) {
    // chrono's year_month_day::ok() catches impossible dates.
    ASSERT_FALSE(ParseTimestamp("2026-02-30T00:00:00Z").has_value());
    ASSERT_FALSE(ParseTimestamp("2026-04-31T00:00:00Z").has_value());
    ASSERT_FALSE(
        ParseTimestamp("2026-02-29T00:00:00Z").has_value());  // not a leap year
    ASSERT_TRUE(
        ParseTimestamp("2024-02-29T00:00:00Z").has_value());  // leap year
}

TEST(Timestamps, RangeWindowIsTheClockRepresentableOne) {
    // system_clock is nanosecond-period: roughly 1677..2262. The guard is
    // conservative by less than a second at each edge (whole seconds only).
    ASSERT_TRUE(ParseTimestamp("1677-09-21T00:12:44Z").has_value());
    ASSERT_FALSE(ParseTimestamp("1677-09-21T00:12:43Z").has_value());
    ASSERT_TRUE(ParseTimestamp("2262-04-11T23:47:16Z").has_value());
    ASSERT_FALSE(ParseTimestamp("2262-04-11T23:47:17Z").has_value());
    const auto far = ParseTimestamp("2500-01-01T00:00:00Z");
    ASSERT_FALSE(far.has_value());
    EXPECT_ERR_STARTS_WITH(far.error(), "codec: parse:");
}

TEST(Timestamps, RejectsGarbage) {
    for (const char* bad : {"not a time", "2026-13-01T00:00:00Z",
                            "2026-12-06T25:00:00Z", "2026-12-06T15:30:44",
                            "2026-12-06T15:30:60Z",  // leap second
                            "2026-12-06T15:30:44+24:00",
                            "2026-12-06T15:30:44,5Z", "2026-12-06", ""}) {
        SCOPED_TRACE(bad);
        const auto r = ParseTimestamp(bad);
        ASSERT_FALSE(r.has_value());
        EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
    }
}

// ---------------------------------------------------------------------------
// Escaping: RFC 8259 via nlohmann (no HTML-entity escaping)
// ---------------------------------------------------------------------------

TEST(Escaping, AngleBracketsAndAmpersandStayRaw) {
    Note n    = MinimalNote();
    n.entries = {domain::Entry{1, Tp(kGoldenEpochSec), "text", "a<b>c&d"}};
    const std::string out = SerializeNote(n);
    EXPECT_NE(out.find("a<b>c&d"), std::string::npos);
    EXPECT_EQ(out.find("\\u003c"), std::string::npos);
    const auto back = DeserializeNote(out);
    ASSERT_TRUE(back.has_value()) << back.error();
    EXPECT_EQ(back->entries.at(0).text, "a<b>c&d");
}

TEST(Escaping, QuotesBackslashesAndControlsEscapeStandard) {
    Note n    = MinimalNote();
    n.entries = {
        domain::Entry{1, Tp(kGoldenEpochSec), "text", "q\"q \\ back\nnl\ttab"}};
    const std::string out = SerializeNote(n);
    EXPECT_NE(out.find("\\\""), std::string::npos);
    EXPECT_NE(out.find("\\\\"), std::string::npos);
    EXPECT_NE(out.find("\\n"), std::string::npos);
    EXPECT_NE(out.find("\\t"), std::string::npos);
    const auto back = DeserializeNote(out);
    ASSERT_TRUE(back.has_value()) << back.error();
    EXPECT_EQ(back->entries.at(0).text, "q\"q \\ back\nnl\ttab");
}

TEST(Escaping, PrintableUnicodePassesRaw) {
    Note n    = MinimalNote();
    n.entries = {
        domain::Entry{1, Tp(kGoldenEpochSec), "text", "\U0001F600 é \u00a0"}};
    const std::string out = SerializeNote(n);
    EXPECT_NE(out.find("\U0001F600"), std::string::npos);
    const auto back = DeserializeNote(out);
    ASSERT_TRUE(back.has_value()) << back.error();
    EXPECT_EQ(back->entries.at(0).text, "\U0001F600 é \u00a0");
}

// ---------------------------------------------------------------------------
// Document shape
// ---------------------------------------------------------------------------

TEST(DocumentShape, FixedFieldOrderAndIndent) {
    const std::string out = SerializeNote(MinimalNote());
    // Fixed order: id, created, modified, state, state_changed_at, tags,
    // priority, source, entries, processing, remind_at, defer_until, dedup.
    std::size_t prev = 0;
    for (const char* field :
         {"\"id\"", "\"created\"", "\"modified\"", "\"state\"",
          "\"state_changed_at\"", "\"tags\"", "\"priority\"", "\"source\"",
          "\"entries\"", "\"processing\"", "\"remind_at\"", "\"defer_until\"",
          "\"dedup\""}) {
        const std::size_t pos = out.find(field, prev);
        ASSERT_NE(pos, std::string::npos) << field;
        prev = pos;
    }
    // 2-space indent, trailing newline.
    EXPECT_NE(out.find("\n  \"id\":"), std::string::npos);
    EXPECT_EQ(out.back(), '\n');
    EXPECT_EQ(out[out.size() - 2], '}');
}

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
    const std::string out = SerializeNote(MinimalNote());
    ASSERT_FALSE(out.empty());
    EXPECT_EQ(out.back(), '\n');
    EXPECT_EQ(out[out.size() - 2], '}');
}

TEST(DocumentShape, NullSlicesNormaliseToBrackets) {
    // A null collection in a damaged file reads as empty; we write [].
    std::string doc = kMinimalDoc;
    const auto pos  = doc.find("\"tags\": []");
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
    EXPECT_EQ(FormatTimestamp(note->created), "2026-12-06T15:30:44Z");
}

TEST(DocumentShape, PopulatedShapesRoundTripSemantically) {
    // Multi-element collections, present optional strings, populated
    // resaved and negative priority: the shapes the corpus under-covers.
    Note n        = MinimalNote();
    n.state       = "todo";
    n.priority    = -7;
    n.tags        = {domain::Tag{"urgent & <now>", "human"},
                     domain::Tag{"voice-capture", "agent"}};
    n.source.kind = "link";
    n.source.url  = "https://example.com/a?b=<c>&d=\"e\"";
    n.entries = {domain::Entry{1, Tp(kGoldenEpochSec), "text", "first <entry>"},
                 domain::Entry{2, Tp(kGoldenEpochSec + 1), "excerpt",
                               "second \"quoted\" entry"}};
    n.processing.step          = "embed";
    n.processing.status        = "failed";
    n.processing.retry_count   = 3;
    n.processing.next_retry_at = Tp(kGoldenEpochSec + 300);
    n.processing.last_error    = "whisper timed out & retried";
    n.remind_at                = Tp(kGoldenEpochSec + 86400);
    n.dedup.url_hash           = "sha256:755d5b82";
    n.dedup.resaved = {Tp(kGoldenEpochSec - 86400), Tp(kGoldenEpochSec)};

    const std::string out = SerializeNote(n);
    const auto back       = DeserializeNote(out);
    ASSERT_TRUE(back.has_value()) << back.error();
    EXPECT_EQ(SerializeNote(*back), out);  // deterministic round trip
    ASSERT_TRUE(back->source.url.has_value());
    EXPECT_EQ(*back->source.url, "https://example.com/a?b=<c>&d=\"e\"");
    ASSERT_TRUE(back->dedup.url_hash.has_value());
    ASSERT_TRUE(back->processing.last_error.has_value());
    EXPECT_EQ(*back->processing.last_error, "whisper timed out & retried");
    ASSERT_TRUE(back->processing.next_retry_at.has_value());
    ASSERT_TRUE(back->remind_at.has_value());
    EXPECT_EQ(back->priority, -7);
    EXPECT_EQ(back->tags.size(), 2u);
    EXPECT_EQ(back->entries.size(), 2u);
    EXPECT_EQ(back->dedup.resaved.size(), 2u);
    EXPECT_EQ(back->tags.at(0).name, "urgent & <now>");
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
    const auto pos  = doc.find("\"id\": \"01TEST\"");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 15, "\"id\": 5");
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
}

TEST(Errors, BadTimestampInDocumentRejected) {
    std::string doc = kMinimalDoc;
    const auto pos  = doc.find("2026-12-06T15:30:44Z");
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
    // silently; GetInt must range-check the unsigned side before any cast.
    for (const char* lit : {"18446744073709551615", "9223372036854775808"}) {
        SCOPED_TRACE(lit);
        std::string doc = kMinimalDoc;
        const auto pos  = doc.find("\"priority\": 0");
        ASSERT_NE(pos, std::string::npos);
        doc.replace(pos, 13, std::string("\"priority\": ") + lit);
        const auto r = DeserializeNote(doc);
        ASSERT_FALSE(r.has_value());
        EXPECT_ERR_STARTS_WITH(
            r.error(),
            "codec: parse: field \"priority\": integer out of range");
    }
    // The accepted side of the boundary: INT_MAX parses. Validation is the
    // store's job, not the codec's.
    std::string doc = kMinimalDoc;
    const auto pos  = doc.find("\"priority\": 0");
    ASSERT_NE(pos, std::string::npos);
    doc.replace(pos, 13, "\"priority\": 2147483647");
    ASSERT_TRUE(DeserializeNote(doc).has_value());
}

// ---------------------------------------------------------------------------
// Reader policy: loud rejection of damaged documents
// ---------------------------------------------------------------------------

TEST(ReaderPolicy, BomRejected) {
    std::string doc = std::string("\xEF\xBB\xBF") + kMinimalDoc;
    const auto r    = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(),
                           "codec: parse: invalid JSON document: leading BOM");
}

TEST(ReaderPolicy, InvalidUtf8InStringsRejected) {
    std::string doc = kMinimalDoc;
    const auto pos  = doc.find("01TEST");
    ASSERT_NE(pos, std::string::npos);
    doc.insert(pos, 1, '\xFF');  // raw invalid byte inside the id string
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
}

TEST(ReaderPolicy, LoneSurrogateEscapeRejected) {
    std::string doc = kMinimalDoc;
    const auto pos  = doc.find("01TEST");
    ASSERT_NE(pos, std::string::npos);
    // Literal JSON text: a lone high surrogate escape inside the id string.
    doc.replace(pos, 6, "01\\ud800TEST");
    const auto r = DeserializeNote(doc);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "codec: parse:");
}

}  // namespace
}  // namespace lucien::store