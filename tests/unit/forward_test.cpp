#include "fxquorum/engine/engine.hpp"
#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/forward.hpp"
#include "test_support.hpp"

#include <array>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>

using namespace fxq;
using namespace fxq::test;

namespace {

std::int64_t rate(const char* text) {
    return *parse_rate(text);
}

RateReceived rates_at(std::uint64_t version, std::int64_t as_of_ms, std::int64_t received_ms) {
    RateSnapshot s;
    s.version = version;
    s.as_of = at_ms(as_of_ms);
    s.rates = {{"CAD", rate("0.0300")},
               {"EUR", rate("0.0250")},
               {"JPY", rate("0.0050")},
               {"USD", rate("0.0400")}};
    return RateReceived{s, at_ms(received_ms)};
}

}

TEST(Forward, WorkedExample) {
    auto r = price_forward(108498, 108502, rate("0.0250"), rate("0.0400"), 90, 10);
    ASSERT_TRUE(std::holds_alternative<ForwardPrice>(r));
    auto f = std::get<ForwardPrice>(r);
    EXPECT_EQ(f.mid, 108899);
    EXPECT_EQ(f.bid, 108896);
    EXPECT_EQ(f.ask, 108901);
    EXPECT_EQ(format_decimal(f.points_milli_pips, 3), "39.884");
}

TEST(Forward, MatchesIndependentOracle) {
    std::ifstream in(std::string(FXQ_SOURCE_DIR) + "/tests/golden/forwards.json");
    ASSERT_TRUE(in);
    auto fixture = nlohmann::json::parse(in);
    const auto& cfg = default_config();
    std::size_t checked = 0;
    for (const auto& c : fixture["cases"]) {
        const auto* pair = cfg.find_pair(c["pair"].get<std::string>());
        ASSERT_NE(pair, nullptr);
        auto bid = parse_price_ticks(c["spot_bid"].get<std::string>(), pair->decimals);
        auto ask = parse_price_ticks(c["spot_ask"].get<std::string>(), pair->decimals);
        auto rb = parse_rate(c["rate_base"].get<std::string>());
        auto rq = parse_rate(c["rate_quote"].get<std::string>());
        ASSERT_TRUE(bid && ask && rb && rq) << c.dump();
        auto r = price_forward(*bid, *ask, *rb, *rq, c["days"].get<int>(), pair->pip_ticks);
        ASSERT_TRUE(std::holds_alternative<ForwardPrice>(r)) << c.dump();
        auto f = std::get<ForwardPrice>(r);
        const auto& e = c["expected"];
        EXPECT_EQ(format_decimal(f.bid, pair->decimals), e["bid"].get<std::string>()) << c["id"];
        EXPECT_EQ(format_decimal(f.ask, pair->decimals), e["ask"].get<std::string>()) << c["id"];
        EXPECT_EQ(format_decimal(f.mid, pair->decimals), e["mid"].get<std::string>()) << c["id"];
        EXPECT_EQ(format_decimal(f.points_milli_pips, 3),
                  e["forward_points_pips"].get<std::string>())
            << c["id"];
        ++checked;
    }
    EXPECT_GE(checked, 200u);
}

TEST(Forward, Invariants) {
    Rational spot(108500, 100000);
    EXPECT_EQ(theoretical_forward(spot, rate("0.03"), rate("0.03"), 180), spot);
    EXPECT_GT(theoretical_forward(spot, rate("0.01"), rate("0.05"), 30), spot);
    EXPECT_LT(theoretical_forward(spot, rate("0.05"), rate("0.01"), 30), spot);
    auto f = theoretical_forward(spot, rate("0.025"), rate("0.04"), 90);
    auto g = theoretical_forward(1 / spot, rate("0.04"), rate("0.025"), 90);
    EXPECT_EQ(f * g, Rational(1));
}

TEST(Forward, EqualRatesKeepSpot) {
    auto f =
        std::get<ForwardPrice>(price_forward(108498, 108502, rate("0.03"), rate("0.03"), 90, 10));
    EXPECT_EQ(f.bid, 108498);
    EXPECT_EQ(f.ask, 108502);
    EXPECT_EQ(f.mid, 108500);
    EXPECT_EQ(f.points_milli_pips, 0);
}

TEST(Forward, NegativePointsRoundAwayFromZero) {
    auto f = std::get<ForwardPrice>(
        price_forward(108498, 108502, rate("0.0400"), rate("0.0250"), 90, 10));
    EXPECT_LT(f.points_milli_pips, 0);
    EXPECT_LE(f.bid, f.mid);
    EXPECT_LE(f.mid, f.ask);
}

TEST(Forward, RejectsBadInputs) {
    EXPECT_EQ(std::get<Reason>(price_forward(108498, 108502, 0, 0, 0, 10)),
              Reason::InvalidMaturity);
    EXPECT_EQ(std::get<Reason>(price_forward(108498, 108502, 0, 0, 366, 10)),
              Reason::InvalidMaturity);
    EXPECT_EQ(std::get<Reason>(price_forward(108498, 108502, -kRateScale * 2, 0, 365, 10)),
              Reason::InvalidAccrualFactor);
    EXPECT_EQ(std::get<Reason>(price_forward(0, 108502, 0, 0, 30, 10)), Reason::SpotUnavailable);
}

TEST(Forward, LargePricesDoNotOverflow) {
    auto r = price_forward(kMaxPriceTicks - 10, kMaxPriceTicks, rate("0"), rate("1.0"), 365, 10);
    ASSERT_TRUE(std::holds_alternative<ForwardPrice>(r));
    EXPECT_EQ(std::get<ForwardPrice>(r).ask, 2 * kMaxPriceTicks);
}

TEST(RateBook, VersionsAndExpiry) {
    RateBook book(default_config().engine);
    EXPECT_EQ(book.availability(at_ms(0)), Reason::RateMissing);
    EXPECT_TRUE(book.on_snapshot(rates_at(1, 0, 10)));
    EXPECT_EQ(book.availability(at_ms(59'999)), Reason::None);
    EXPECT_EQ(book.availability(at_ms(60'000)), Reason::RateStale);

    EXPECT_FALSE(book.on_snapshot(rates_at(1, 100, 100)));
    EXPECT_FALSE(book.on_snapshot(rates_at(0, 100, 100)));
    EXPECT_EQ(book.state().current->snapshot.version, 1u);

    EXPECT_TRUE(book.on_snapshot(rates_at(2, 1000, 1000)));
    EXPECT_EQ(book.state().current->expiry, at_ms(61'000));
}

TEST(RateBook, FutureAsOfAndRejectionsInvalidate) {
    RateBook book(default_config().engine);
    book.on_snapshot(rates_at(1, 0, 0));
    EXPECT_TRUE(book.on_snapshot(rates_at(2, 10'000, 0)));
    EXPECT_EQ(book.availability(at_ms(0)), Reason::InvalidRateSnapshot);
    EXPECT_TRUE(book.on_snapshot(rates_at(3, 0, 0)));
    EXPECT_EQ(book.availability(at_ms(0)), Reason::None);

    EXPECT_FALSE(
        book.on_rejected(RateRejected{std::nullopt, at_ms(1), Reason::InvalidRateSnapshot}));
    EXPECT_FALSE(book.on_rejected(RateRejected{2, at_ms(1), Reason::InvalidRateSnapshot}));
    EXPECT_TRUE(book.on_rejected(RateRejected{4, at_ms(1), Reason::InvalidRateSnapshot}));
    EXPECT_EQ(book.availability(at_ms(1)), Reason::InvalidRateSnapshot);
}

class EngineForwardTest : public ::testing::Test {
protected:
    SnapshotStore store;
    Engine engine{default_config(), SpotPolicy::StrictQuorum, "fwd", store};
    std::array<std::uint64_t, kSourceCount> seq{};

    void healthy_until(std::int64_t end_ms, std::int64_t start_ms = 0) {
        for (std::int64_t ms = start_ms; ms <= end_ms; ms += 50) {
            for (SourceIndex s = 0; s < kSourceCount; ++s) {
                engine.apply(QuoteReceived{quote(s, ++seq[s], ms, 108498, 108502)}, at_ms(ms));
            }
        }
    }

    const PairSnapshot& eur() const { return store.load()->pairs[0]; }

    void SetUp() override {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
        }
    }
};

TEST_F(EngineForwardTest, ForwardNeedsSpotAndRates) {
    ASSERT_EQ(eur().forwards.size(), 4u);
    EXPECT_EQ(eur().forward(90)->reason, Reason::SpotUnavailable);
    healthy_until(100);
    EXPECT_EQ(eur().forward(90)->reason, Reason::RateMissing);
    engine.apply(rates_at(1, 100, 100), at_ms(100));
    const auto* f = eur().forward(90);
    ASSERT_TRUE(f->available());
    EXPECT_EQ(f->status, Status::Healthy);
    EXPECT_EQ(f->price->mid, 108899);
    EXPECT_EQ(f->rate_version, 1u);
    EXPECT_EQ(f->spot_version, eur().version);
    EXPECT_EQ(f->valid_until, eur().spot.valid_until);
}

TEST_F(EngineForwardTest, RateOnlyUpdateKeepsSpotLineage) {
    healthy_until(100);
    engine.apply(rates_at(1, 100, 100), at_ms(100));
    auto spot_version = eur().version;
    auto fwd_rev = eur().forward_revision;
    engine.apply(rates_at(2, 120, 120), at_ms(120));
    EXPECT_EQ(eur().version, spot_version);
    EXPECT_GT(eur().forward_revision, fwd_rev);
    EXPECT_EQ(eur().forward(30)->rate_version, 2u);
    EXPECT_EQ(eur().forward(30)->spot_version, spot_version);
}

TEST_F(EngineForwardTest, RateExpiryWithdrawsOnlyForwards) {
    engine.apply(rates_at(1, 0, 0), at_ms(0));
    healthy_until(59'950);
    EXPECT_TRUE(eur().forward(7)->available());
    healthy_until(60'050, 60'000);
    EXPECT_TRUE(eur().spot.available());
    for (const auto& f : eur().forwards) {
        EXPECT_FALSE(f.available());
        EXPECT_EQ(f.reason, Reason::RateStale);
    }
    engine.apply(rates_at(2, 60'050, 60'050), at_ms(60'050));
    EXPECT_TRUE(eur().forward(365)->available());
}

TEST_F(EngineForwardTest, ForwardExpiryIsEarlierOfSpotAndRates) {
    engine.apply(rates_at(1, -59'850, 0), at_ms(0));
    healthy_until(100);
    const auto* f = eur().forward(90);
    ASSERT_TRUE(f->available());
    EXPECT_EQ(f->valid_until, at_ms(150));
    EXPECT_LT(f->valid_until, eur().spot.valid_until);
}

TEST(ForwardMemo, ReturnsExactlyWhatPriceForwardReturns) {
    ForwardMemo memo;
    std::mt19937_64 rng(7);
    std::uniform_int_distribution<int> pick(0, 3);
    std::array<std::int64_t, 4> bids{108498, 108497, 108498, 1};
    std::array<std::int64_t, 4> rates{2'500'000, 4'000'000, -50'000, 0};
    std::uint64_t calls = 0;
    for (int i = 0; i < 5'000; ++i) {
        auto bid = bids[static_cast<std::size_t>(pick(rng))];
        auto ask = bid + 4;
        auto rb = rates[static_cast<std::size_t>(pick(rng) % 2)];
        auto rq = rates[static_cast<std::size_t>(pick(rng))];
        int days = std::array{7, 90, 90, 365}[static_cast<std::size_t>(pick(rng))];
        auto expected = price_forward(bid, ask, rb, rq, days, 10);
        auto got = memo.price(bid, ask, rb, rq, days, 10);
        ASSERT_EQ(got, expected) << i;
        ASSERT_EQ(memo.price(bid, ask, rb, rq, days, 10), expected);
        calls += 2;
    }
    EXPECT_EQ(memo.hits() + memo.misses(), calls);
    EXPECT_GE(memo.hits(), calls / 2);
}
