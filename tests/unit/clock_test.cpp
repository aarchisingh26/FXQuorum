#include "fxquorum/clock/clock.hpp"
#include "fxquorum/clock/time_format.hpp"

#include <gtest/gtest.h>

using namespace fxq;
using namespace std::chrono_literals;

TEST(ManualClock, AdvancesOnlyWhenTold) {
    auto start = *parse_utc("2026-01-01T12:00:00Z");
    ManualClock clock(start);
    EXPECT_EQ(clock.now(), start);
    clock.advance(25ms);
    EXPECT_EQ(clock.now(), start + 25ms);
    clock.set(start);
    EXPECT_EQ(clock.now(), start);
}

TEST(SystemClock, IsMonotonic) {
    SystemClock clock;
    auto a = clock.now();
    auto b = clock.now();
    EXPECT_LE(a, b);
}

TEST(TimeFormat, ParsesFractionalSeconds) {
    auto t = parse_utc("2026-01-01T12:00:00.050Z");
    ASSERT_TRUE(t);
    EXPECT_EQ(format_utc(*t), "2026-01-01T12:00:00.050Z");
    auto nano = parse_utc("2026-01-01T12:00:00.000000001Z");
    ASSERT_TRUE(nano);
    EXPECT_EQ(*nano - *parse_utc("2026-01-01T12:00:00Z"), 1ns);
    EXPECT_EQ(format_utc(*nano), "2026-01-01T12:00:00.000000001Z");
}

TEST(TimeFormat, RejectsMalformedText) {
    for (const char* bad : {"", "2026-01-01 12:00:00Z", "2026-01-01T12:00:00",
                            "2026-02-30T00:00:00Z", "2026-01-01T24:00:00Z", "2026-01-01T12:00:00.Z",
                            "2026-01-01T12:00:00.0000000001Z", "2026-01-01T12:00:00+01:00"}) {
        EXPECT_FALSE(parse_utc(bad)) << bad;
    }
}
