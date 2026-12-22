#include "fxquorum/validation/validator.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace fxq;
using namespace fxq::test;
using namespace std::chrono_literals;

namespace {
const PairConfig& eurusd() {
    return default_config().pairs[0];
}
const EngineConfig& engine() {
    return default_config().engine;
}
}

TEST(Validator, AcceptsOrderedQuoteWithinSpread) {
    EXPECT_EQ(check_structure(quote(0, 1, 0, 108498, 108502), eurusd()), Reason::None);
    EXPECT_EQ(check_structure(quote(0, 1, 0, 108500, 108500), eurusd()), Reason::None);
}

TEST(Validator, RejectsNonPositiveAndCrossed) {
    EXPECT_EQ(check_structure(quote(0, 1, 0, 0, 108502), eurusd()), Reason::InvalidPrice);
    EXPECT_EQ(check_structure(quote(0, 1, 0, 108498, -1), eurusd()), Reason::InvalidPrice);
    EXPECT_EQ(check_structure(quote(0, 1, 0, 108503, 108502), eurusd()), Reason::CrossedMarket);
}

TEST(Validator, SpreadLimitIsInclusive) {
    EXPECT_EQ(check_structure(quote(0, 1, 0, 100000, 100050), eurusd()), Reason::None);
    EXPECT_EQ(check_structure(quote(0, 1, 0, 100000, 100051), eurusd()), Reason::ExcessiveSpread);
}

TEST(Validator, ExpiryIsEarlierOfSourceAndIngressWindows) {
    auto q = quote(0, 1, 0, 108498, 108502);
    EXPECT_EQ(quote_expiry(q, engine()), at_ms(250));
    q.source_time = at_ms(-100);
    EXPECT_EQ(quote_expiry(q, engine()), at_ms(200));
}

TEST(Validator, ClockChecksInPrecedenceOrder) {
    auto q = quote(0, 1, 100, 108498, 108502);
    EXPECT_EQ(check_clocks(q, at_ms(100), engine(), std::nullopt), Reason::None);
    EXPECT_EQ(check_clocks(q, at_ms(99), engine(), std::nullopt), Reason::IngressTimestampInvalid);

    auto future = q;
    future.source_time = at_ms(151);
    EXPECT_EQ(check_clocks(future, at_ms(100), engine(), std::nullopt),
              Reason::SourceTimestampFuture);
    future.source_time = at_ms(150);
    EXPECT_EQ(check_clocks(future, at_ms(100), engine(), std::nullopt), Reason::None);

    EXPECT_EQ(check_clocks(q, at_ms(201), engine(), std::nullopt), Reason::IngressQueueStale);
    EXPECT_EQ(check_clocks(q, at_ms(200), engine(), std::nullopt), Reason::None);

    auto old = q;
    old.source_time = at_ms(-200);
    EXPECT_EQ(check_clocks(old, at_ms(100), engine(), std::nullopt), Reason::SourceTimestampStale);
    old.source_time = at_ms(-199);
    EXPECT_EQ(check_clocks(old, at_ms(100), engine(), std::nullopt), Reason::None);

    EXPECT_EQ(check_clocks(q, at_ms(100), engine(), at_ms(101)), Reason::SourceTimestampRegression);
    EXPECT_EQ(check_clocks(q, at_ms(100), engine(), at_ms(100)), Reason::None);
}
