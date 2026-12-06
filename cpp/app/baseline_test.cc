// Pins the language baseline: std::expected is a C++23 facility (ISO/IEC
// 14882:2024) and every error-handling decision in the port rests on it
// (plan §2). SD-6 gives __cpp_lib_expected two C++23 tiers: 202202L for the
// base template (P0323R12) and 202211L for the monadic functions (P2505R5);
// a fully conforming C++23 library defines the higher tier, which is what
// this asserts. Keep ">=", not "==": SD-6 reserves 202606L for C++29.

#include <expected>
#include <utility>

#include <gtest/gtest.h>

static_assert(__cpp_lib_expected >= 202211L);

TEST(LanguageBaseline, StdExpectedIsAvailable) {
    std::expected<int, int> value{42};
    EXPECT_EQ(value.value(), 42);
}

TEST(LanguageBaseline, StdExpectedCarriesErrors) {
    std::expected<int, int> failure{std::unexpect};
    EXPECT_FALSE(failure.has_value());
}
