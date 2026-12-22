#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/spot.hpp"

#include <gtest/gtest.h>
#include <random>

using namespace fxq;

TEST(Decimal, ParsesPricesToTicks) {
    EXPECT_EQ(parse_price_ticks("1.08498", 5), 108498);
    EXPECT_EQ(parse_price_ticks("150.001", 3), 150001);
    EXPECT_EQ(parse_price_ticks("1.085", 5), 108500);
    EXPECT_EQ(parse_price_ticks("1", 5), 100000);
    EXPECT_EQ(parse_price_ticks("0.00001", 5), 1);
    EXPECT_EQ(parse_price_ticks("0", 5), 0);
}

TEST(Decimal, NeverRoundsExcessPrecision) {
    EXPECT_FALSE(parse_price_ticks("1.084985", 5));
    EXPECT_FALSE(parse_price_ticks("150.0001", 3));
    EXPECT_FALSE(parse_price_ticks("1.085000", 5));
}

TEST(Decimal, RejectsMalformedText) {
    for (const char* bad : {"", "-1.0", "+1.0", "1e5", "1.0e-3", "NaN", "Infinity", "inf", ".5",
                            "5.", "1..0", "01.5", "1,5", " 1.5", "1.5 ", "0x10", "1.5.6", "--1"}) {
        EXPECT_FALSE(parse_price_ticks(bad, 5)) << bad;
    }
}

TEST(Decimal, RejectsOverflowAndOutOfRange) {
    EXPECT_FALSE(parse_price_ticks("10000000.00001", 5));
    EXPECT_EQ(parse_price_ticks("10000000.00000", 5), kMaxPriceTicks);
    EXPECT_FALSE(parse_price_ticks("99999999999999999999", 0));
    EXPECT_FALSE(parse_decimal("92233720368547758070", 0, false, INT64_MAX));
    EXPECT_FALSE(parse_decimal("922337203685477580.8", 1, false, INT64_MAX));
}

TEST(Decimal, ParsesSignedRates) {
    EXPECT_EQ(parse_rate("0.0250"), 2'500'000);
    EXPECT_EQ(parse_rate("-0.005"), -500'000);
    EXPECT_EQ(parse_rate("-0"), 0);
    EXPECT_EQ(parse_rate("0.00000001"), 1);
    EXPECT_FALSE(parse_rate("0.000000001"));
    EXPECT_FALSE(parse_rate("101"));
}

TEST(Decimal, FormatsFixedPoint) {
    EXPECT_EQ(format_decimal(108498, 5), "1.08498");
    EXPECT_EQ(format_decimal(1, 5), "0.00001");
    EXPECT_EQ(format_decimal(150000, 3), "150.000");
    EXPECT_EQ(format_decimal(-39884, 3), "-39.884");
    EXPECT_EQ(format_decimal(-5, 3), "-0.005");
    EXPECT_EQ(format_decimal(0, 2), "0.00");
    EXPECT_EQ(format_decimal(42, 0), "42");
}

TEST(Decimal, FormatsHalfTickMidpointsExactly) {
    EXPECT_EQ(format_half_units(108498 + 108502, 5), "1.08500");
    EXPECT_EQ(format_half_units(108498 + 108501, 5), "1.084995");
    EXPECT_EQ(format_half_units(150001 + 150002, 3), "150.0015");
}

TEST(Decimal, ScaleToDecimals) {
    EXPECT_EQ(decimals_for_scale(100000), 5);
    EXPECT_EQ(decimals_for_scale(1000), 3);
    EXPECT_EQ(decimals_for_scale(1), 0);
    EXPECT_EQ(decimals_for_scale(250), -1);
}

TEST(Decimal, RoundTripsRandomValues) {
    std::mt19937_64 rng(7);
    std::uniform_int_distribution<std::int64_t> dist(0, kMaxPriceTicks);
    for (int i = 0; i < 20000; ++i) {
        auto v = dist(rng);
        for (int d : {0, 3, 5, 8}) {
            auto text = format_decimal(v, d);
            EXPECT_EQ(parse_decimal(text, d, false, kMaxPriceTicks), v) << text;
        }
    }
}

TEST(Spot, SpreadBoundaryIsInclusive) {
    EXPECT_TRUE(spread_within_bps(100000, 100050, 5));
    EXPECT_FALSE(spread_within_bps(100000, 100051, 5));
    EXPECT_TRUE(spread_within_bps(108500, 108500, 0));
    EXPECT_NEAR(spread_bps(108498, 108502), 0.368664, 1e-6);
}

TEST(Spot, AgreementIsSymmetricAndInclusive) {
    std::int64_t a = 2 * 100000;
    std::int64_t b = 2 * 100030;
    EXPECT_EQ(mids_within_bps(a, b, 3), mids_within_bps(b, a, 3));
    EXPECT_TRUE(mids_within_bps(2'000'000, 2'000'600, 3));
    EXPECT_FALSE(mids_within_bps(2'000'000, 2'000'602, 3));
    EXPECT_TRUE(mids_within_bps(a, a, 0));
}

TEST(Spot, ArithmeticStaysInRangeAtBounds) {
    EXPECT_TRUE(spread_within_bps(kMaxPriceTicks - 1, kMaxPriceTicks, 10'000));
    EXPECT_TRUE(mids_within_bps(2 * kMaxPriceTicks, 2 * kMaxPriceTicks - 1, 10'000));
}
