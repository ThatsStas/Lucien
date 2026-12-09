// Unit tests for the JSON depth-budget guard: the counter's string/
// escape awareness and the budget boundary. Pure functions, no I/O.

#include "jsonutil/jsonutil.h"

#include <string>

#include <gtest/gtest.h>

namespace lucien::jsonutil {
namespace {

TEST(JsonUtilTest, FlatObjectIsDepthOne) {
    EXPECT_EQ(MaxNestingDepth("{\"a\":1,\"b\":\"x\"}"), 1);
}

TEST(JsonUtilTest, NestedPeakCountsEveryOpener) {
    // { { [ { [  -> peak 5
    EXPECT_EQ(MaxNestingDepth("{\"a\":{\"b\":[1,{\"c\":[]}]}}"), 5);
}

TEST(JsonUtilTest, BracketsInsideStringsDoNotCount) {
    // {"a":"[[["} : the three brackets sit inside the string.
    EXPECT_EQ(MaxNestingDepth("{\"a\":\"[[[\"}"), 1);
    EXPECT_EQ(MaxNestingDepth("[\"{\""), 1);
}

TEST(JsonUtilTest, EscapeSequencesKeepStatePaired) {
    // {\"a\":\"x\\\"y[\"} : the \" does not close the string, so the
    // bracket inside it is inert.
    EXPECT_EQ(MaxNestingDepth("{\"a\":\"x\\\"y[\"}"), 1);
    // {\"a\":\"x\\\\\"} : \\ is an escaped backslash; the quote after
    // it closes the string.
    EXPECT_EQ(MaxNestingDepth("{\"a\":\"x\\\\\"}"), 1);
}

TEST(JsonUtilTest, UnterminatedStringSwallowIsSafe) {
    // The opening brace counts, the string never closes: the rest is
    // swallowed. The parser rejects such a body as malformed anyway.
    EXPECT_LE(MaxNestingDepth("[\"unclosed [[[["), 1);
    EXPECT_FALSE(ExceedsNestingBudget("[\"unclosed [[[["));
}

TEST(JsonUtilTest, UnbalancedClosersClampToZeroPeak) {
    EXPECT_EQ(MaxNestingDepth("]]}{]["), 0);
}

TEST(JsonUtilTest, EmptyIsEmpty) {
    EXPECT_EQ(MaxNestingDepth(""), 0);
    EXPECT_FALSE(ExceedsNestingBudget(""));
}

TEST(JsonUtilTest, BudgetBoundaryIsExclusive) {
    const std::string at_budget(static_cast<size_t>(kMaxNestingDepth), '[');
    EXPECT_FALSE(ExceedsNestingBudget(at_budget));
    const std::string over_budget(at_budget);
    std::string body = over_budget;
    body.push_back('[');
    EXPECT_TRUE(ExceedsNestingBudget(body));
}

TEST(JsonUtilTest, ClosingTailDoesNotHideThePeak) {
    // 20k openers followed by 20k closers ends at depth 0 but PEAKED
    // at 20k: the parser recurses on the peak, so the guard must too.
    std::string body(20000, '[');
    body.append(20000, ']');
    EXPECT_TRUE(ExceedsNestingBudget(body));
}

}  // namespace
}  // namespace lucien::jsonutil
