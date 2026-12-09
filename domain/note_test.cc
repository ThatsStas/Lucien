// Behavioural spec for the domain layer, ported from the rules in
// internal/notestore/note.go. Error messages are pinned to the Go originals
// because the API surfaces them to clients (plan section 3.2).

#include "note.h"

#include <gtest/gtest.h>

#include <functional>

namespace lucien::domain {
namespace {

// A canonical clock value; the domain stores instants, the store truncates.
const auto kEpoch = std::chrono::system_clock::from_time_t(1700000000);

Note CanonicalNote() {
    Note n;
    n.id                = "01M95XYGQ3Y26BGDKJF5SN9Z4R";
    n.created           = kEpoch;
    n.modified          = kEpoch;
    n.state             = "inbox";
    n.state_changed_at  = kEpoch;
    n.tags              = {};
    n.priority          = 0;
    n.source.kind       = "text";
    n.entries           = {Entry{1, kEpoch, "text", "some text"}};
    n.processing.step   = "tag";
    n.processing.status = "pending";
    return n;
}

TEST(DomainConstants, MatchDesignValues) {
    EXPECT_EQ(StepTranscribe, "transcribe");
    EXPECT_EQ(StepExtract, "extract");
    EXPECT_EQ(StepTag, "tag");
    EXPECT_EQ(StepEmbed, "embed");
    EXPECT_EQ(StepNone, "none");
    EXPECT_EQ(StatusPending, "pending");
    EXPECT_EQ(StatusRunning, "running");
    EXPECT_EQ(StatusFailed, "failed");
}

TEST(ValidityPredicates, MembershipMatchesNoteGo) {
    for (const char* s :
         {"inbox", "todo", "in_progress", "done", "someday", "archived"}) {
        EXPECT_TRUE(IsValidState(s)) << s;
    }
    EXPECT_FALSE(IsValidState("bogus"));
    EXPECT_FALSE(IsValidState(""));

    for (const char* s : {"text", "audio", "link", "youtube", "ribbon"}) {
        EXPECT_TRUE(IsValidSourceKind(s)) << s;
    }
    EXPECT_FALSE(IsValidSourceKind("bogus"));

    for (const char* s : {"text", "transcript", "excerpt"}) {
        EXPECT_TRUE(IsValidEntryKind(s)) << s;
    }
    EXPECT_FALSE(IsValidEntryKind("bogus"));

    EXPECT_TRUE(IsValidTagBy("agent"));
    EXPECT_TRUE(IsValidTagBy("human"));
    EXPECT_FALSE(IsValidTagBy("robot"));

    for (const char* s : {"transcribe", "extract", "tag", "embed", "none"}) {
        EXPECT_TRUE(IsValidStep(s)) << s;
    }
    EXPECT_FALSE(IsValidStep("bogus"));

    for (const char* s : {"pending", "running", "failed"}) {
        EXPECT_TRUE(IsValidStatus(s)) << s;
    }
    EXPECT_FALSE(IsValidStatus("bogus"));
}

TEST(Chains, FirstStepPerSourceKind) {
    EXPECT_EQ(FirstStep("audio"), "transcribe");
    EXPECT_EQ(FirstStep("link"), "extract");
    EXPECT_EQ(FirstStep("youtube"), "extract");
    EXPECT_EQ(FirstStep("text"), "tag");
    EXPECT_EQ(FirstStep("ribbon"), "tag");
    EXPECT_EQ(FirstStep("bogus"), "none");
    EXPECT_EQ(FirstStep(""), "none");
}

TEST(Chains, NextStepWalksAndRests) {
    EXPECT_EQ(NextStep("audio", "transcribe"), "tag");
    EXPECT_EQ(NextStep("audio", "tag"), "embed");
    EXPECT_EQ(NextStep("audio", "embed"), "none");
    EXPECT_EQ(NextStep("link", "extract"), "tag");
    EXPECT_EQ(NextStep("link", "tag"), "embed");
    EXPECT_EQ(NextStep("link", "embed"), "none");
    EXPECT_EQ(NextStep("youtube", "extract"), "tag");
    EXPECT_EQ(NextStep("youtube", "tag"), "embed");
    EXPECT_EQ(NextStep("youtube", "embed"), "none");
    EXPECT_EQ(NextStep("text", "tag"), "embed");
    EXPECT_EQ(NextStep("text", "embed"), "none");
    // Unknown step or unknown kind rest at "none" (note.go nextStep).
    EXPECT_EQ(NextStep("audio", "bogus"), "none");
    EXPECT_EQ(NextStep("bogus", "transcribe"), "none");
}

TEST(Validate, AcceptsCanonicalNote) {
    const Note n = CanonicalNote();
    EXPECT_TRUE(Validate(n).has_value());
}

TEST(Validate, RejectsEachRuleWithTheGoMessage) {
    struct Case {
        const char* name;
        std::function<void(Note&)> mutate;
        std::string expected;
    };
    const std::vector<Case> cases = {
        {"empty id", [](Note& n) { n.id = ""; }, "note id empty"},
        {"bad state", [](Note& n) { n.state = "bogus"; },
         "invalid state \"bogus\""},
        {"bad source kind", [](Note& n) { n.source.kind = "bogus"; },
         "invalid source kind \"bogus\""},
        {"priority high", [](Note& n) { n.priority = 20; },
         "priority 20 outside -20..19"},
        {"priority low", [](Note& n) { n.priority = -21; },
         "priority -21 outside -20..19"},
        {"tag empty name", [](Note& n) { n.tags = {Tag{"", "human"}}; },
         "tag with empty name"},
        {"tag bad by", [](Note& n) { n.tags = {Tag{"x", "robot"}}; },
         "tag \"x\" has invalid by \"robot\""},
        {"entry id zero",
         [](Note& n) { n.entries = {Entry{0, kEpoch, "text", "t"}}; },
         "entry id 0 below 1"},
        {"entry bad kind",
         [](Note& n) { n.entries = {Entry{1, kEpoch, "bogus", "t"}}; },
         "entry 1 has invalid kind \"bogus\""},
        {"bad step", [](Note& n) { n.processing.step = "bogus"; },
         "invalid processing step \"bogus\""},
        {"bad status", [](Note& n) { n.processing.status = "bogus"; },
         "invalid processing status \"bogus\""},
        {"state quote escape", [](Note& n) { n.state = "bo\"gu`s"; },
         "invalid state \"bo\\\"gu`s\""},
        // Split literals: "a\x07b" would parse \x07b as one hex escape (0x7B).
        {"state bel letter escape",
         [](Note& n) {
             n.state =
                 "a\x07"
                 "b";
         },
         "invalid state \"a\\ab\""},
        {"state ff letter escape",
         [](Note& n) {
             n.state =
                 "a\x0c"
                 "b";
         },
         "invalid state \"a\\fb\""},
        {"state vt letter escape",
         [](Note& n) {
             n.state =
                 "a\x0b"
                 "b";
         },
         "invalid state \"a\\vb\""},
        {"state bs letter escape",
         [](Note& n) {
             n.state =
                 "a\x08"
                 "b";
         },
         "invalid state \"a\\bb\""},
        {"state del escape",
         [](Note& n) {
             n.state =
                 "a\x7f"
                 "b";
         },
         "invalid state \"a\\x7fb\""},
        {"state nul escape", [](Note& n) { n.state = std::string("a\0b", 3); },
         "invalid state \"a\\x00b\""},
        {"state tab escape", [](Note& n) { n.state = "tab\there"; },
         "invalid state \"tab\\there\""},
        {"empty state", [](Note& n) { n.state = ""; }, "invalid state \"\""},
        {"empty source kind", [](Note& n) { n.source.kind = ""; },
         "invalid source kind \"\""},
        {"empty step", [](Note& n) { n.processing.step = ""; },
         "invalid processing step \"\""},
        {"empty status", [](Note& n) { n.processing.status = ""; },
         "invalid processing status \"\""},
        {"tag empty by", [](Note& n) { n.tags = {Tag{"x", ""}}; },
         "tag \"x\" has invalid by \"\""},
        {"entry empty kind",
         [](Note& n) { n.entries = {Entry{1, kEpoch, "", "t"}}; },
         "entry 1 has invalid kind \"\""},
    };
    for (const auto& c : cases) {
        Note n = CanonicalNote();
        c.mutate(n);
        const auto result = Validate(n);
        EXPECT_FALSE(result.has_value()) << c.name;
        EXPECT_EQ(result.error(), c.expected) << c.name;
    }
}

TEST(Validate, PriorityBoundaryIsInclusive) {
    Note lo     = CanonicalNote();
    lo.priority = -20;
    EXPECT_TRUE(Validate(lo).has_value());
    Note hi     = CanonicalNote();
    hi.priority = 19;
    EXPECT_TRUE(Validate(hi).has_value());
}

TEST(Validate, FirstViolationWinsInGoCheckOrder) {
    // note.go checks id, then state, then source kind, then priority.
    Note n     = CanonicalNote();
    n.id       = "";
    n.state    = "bogus";
    n.priority = 99;
    EXPECT_EQ(Validate(n).error(), "note id empty");
}

TEST(Validate, AdjacentRulePairsResolveInGoCheckOrder) {
    struct Pair {
        const char* name;
        std::function<void(Note&)> mutate;
        std::string expected;
    };
    const std::vector<Pair> pairs = {
        {"state over source kind",
         [](Note& n) {
             n.state       = "bogus";
             n.source.kind = "bogus";
         },
         "invalid state \"bogus\""},
        {"source kind over priority",
         [](Note& n) {
             n.source.kind = "bogus";
             n.priority    = 99;
         },
         "invalid source kind \"bogus\""},
        {"priority over tags",
         [](Note& n) {
             n.priority = 99;
             n.tags     = {Tag{"", "human"}};
         },
         "priority 99 outside -20..19"},
        {"tags over entries",
         [](Note& n) {
             n.tags    = {Tag{"", "human"}};
             n.entries = {Entry{0, kEpoch, "text", "t"}};
         },
         "tag with empty name"},
        {"entries over step",
         [](Note& n) {
             n.entries         = {Entry{0, kEpoch, "text", "t"}};
             n.processing.step = "bogus";
         },
         "entry id 0 below 1"},
        {"step over status",
         [](Note& n) {
             n.processing.step   = "bogus";
             n.processing.status = "bogus";
         },
         "invalid processing step \"bogus\""},
    };
    for (const auto& p : pairs) {
        Note n = CanonicalNote();
        p.mutate(n);
        EXPECT_EQ(Validate(n).error(), p.expected) << p.name;
    }
}

}  // namespace
}  // namespace lucien::domain
