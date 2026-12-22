#include "fxquorum/engine/engine.hpp"
#include "fxquorum/experiment/replay.hpp"
#include "fxquorum/pricing/spot.hpp"
#include "fxquorum/quorum/agreement.hpp"
#include "fxquorum/simulation/scenario.hpp"
#include "fxquorum/simulation/trace.hpp"
#include "test_support.hpp"

#include <cmath>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>

using namespace fxq;
using namespace fxq::test;

namespace {

const Config& adaptive_config(VolatilityAggregate aggregate = VolatilityAggregate::LowerMedian) {
    static Config median = [] {
        Config c = default_config();
        c.agreement.mode = AgreementMode::Adaptive;
        return c;
    }();
    static Config mean = [] {
        Config c = default_config();
        c.agreement.mode = AgreementMode::Adaptive;
        c.agreement.aggregate = VolatilityAggregate::Mean;
        return c;
    }();
    return aggregate == VolatilityAggregate::Mean ? mean : median;
}

void feed(AgreementEstimator& est, SourceIndex s, int quotes, std::int64_t swing_ticks,
          std::int64_t start_ms = 0, std::int64_t step_ms = 50) {
    for (int i = 0; i < quotes; ++i) {
        std::int64_t up = i % 2 == 0 ? 0 : swing_ticks;
        std::int64_t ms = start_ms + i * step_ms;
        auto seq = static_cast<std::uint64_t>(i) + 1;
        est.observe(quote(s, seq, ms, 108498 + up, 108502 + up), at_ms(ms));
    }
}

double expected_bps(std::int64_t swing_ticks) {
    double r = 10'000.0 * 2.0 * static_cast<double>(swing_ticks) / 217'000.0;
    double sigma = r / std::sqrt(0.05);
    return std::clamp(4.0 * sigma * std::sqrt(0.1), 1.0, 10.0);
}

}

TEST(Agreement, CentiBpsMatchesWholeBpsComparison) {
    std::mt19937_64 rng(11);
    std::uniform_int_distribution<std::int64_t> mid(150'000, 320'000);
    std::uniform_int_distribution<std::int64_t> delta(-200, 200);
    std::uniform_int_distribution<std::int64_t> bps(0, 30);
    for (int i = 0; i < 20'000; ++i) {
        auto a = mid(rng);
        auto b = a + delta(rng);
        auto t = bps(rng);
        ASSERT_EQ(mids_within_centi_bps(a, b, t * 100), mids_within_bps(a, b, t));
    }
}

TEST(Agreement, StaticModeIgnoresObservations) {
    AgreementEstimator est(default_config());
    feed(est, 0, 50, 100);
    feed(est, 1, 50, 100);
    auto t = est.threshold(0, at_ms(2'500));
    EXPECT_EQ(t.centi_bps, default_config().pairs[0].agreement_bps * 100);
    EXPECT_TRUE(t.fallback);
}

TEST(Agreement, FallsBackToStaticUntilTwoSourcesAreWarm) {
    AgreementEstimator est(adaptive_config());
    feed(est, 0, 40, 20);
    feed(est, 1, 20, 20);
    auto t = est.threshold(0, at_ms(1'950));
    EXPECT_TRUE(t.fallback);
    EXPECT_EQ(t.sources_used, 1);
    EXPECT_EQ(t.centi_bps, 300);
    feed(est, 1, 21, 20);
    EXPECT_FALSE(est.threshold(0, at_ms(1'950)).fallback);
}

TEST(Agreement, ThresholdScalesWithObservedVolatility) {
    for (std::int64_t swing : {2, 20}) {
        AgreementEstimator est(adaptive_config());
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            feed(est, s, 60, swing);
        }
        auto t = est.threshold(0, at_ms(2'950));
        ASSERT_FALSE(t.fallback);
        EXPECT_NEAR(static_cast<double>(t.centi_bps) / 100.0, expected_bps(swing), 0.02) << swing;
    }
}

TEST(Agreement, ClampsToFloorAndCap) {
    AgreementEstimator calm(adaptive_config());
    AgreementEstimator wild(adaptive_config());
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        feed(calm, s, 60, 0);
        feed(wild, s, 60, 100);
    }
    EXPECT_EQ(calm.threshold(0, at_ms(2'950)).centi_bps, 100);
    EXPECT_EQ(wild.threshold(0, at_ms(2'950)).centi_bps, 1'000);
}

TEST(Agreement, OneNoisySourceCannotWidenTheMedianThreshold) {
    AgreementEstimator median(adaptive_config());
    AgreementEstimator mean(adaptive_config(VolatilityAggregate::Mean));
    for (auto* est : {&median, &mean}) {
        feed(*est, 0, 60, 2);
        feed(*est, 1, 60, 2);
        feed(*est, 2, 60, 60);
    }
    auto robust = median.threshold(0, at_ms(2'950));
    auto naive = mean.threshold(0, at_ms(2'950));
    EXPECT_NEAR(static_cast<double>(robust.centi_bps) / 100.0, expected_bps(2), 0.02);
    EXPECT_GT(naive.centi_bps, 5 * robust.centi_bps);
}

TEST(Agreement, QuietOrResetSourcesStopCounting) {
    AgreementEstimator est(adaptive_config());
    feed(est, 0, 60, 20);
    feed(est, 1, 60, 20);
    EXPECT_FALSE(est.threshold(0, at_ms(2'950)).fallback);
    EXPECT_TRUE(est.threshold(0, at_ms(2'950 + 2'001)).fallback);
    est.reset_source(1);
    EXPECT_FALSE(est.source_sigma(1, 0, at_ms(2'950)).has_value());
    EXPECT_TRUE(est.threshold(0, at_ms(2'950)).fallback);
}

TEST(Agreement, LongGapsAreNotTreatedAsReturns) {
    AgreementEstimator est(adaptive_config());
    feed(est, 0, 25, 0);
    feed(est, 1, 25, 0);
    est.observe(quote(0, 26, 1'200 + 1'500, 109498, 109502), at_ms(2'700));
    auto sigma = est.source_sigma(0, 0, at_ms(2'700));
    ASSERT_TRUE(sigma.has_value());
    EXPECT_EQ(sigma.value_or(-1.0), 0.0);
}

TEST(Agreement, DecisionUsesOnlyObservationsBeforeTheEvent) {
    SnapshotStore store;
    Engine engine(adaptive_config(VolatilityAggregate::Mean), SpotPolicy::StrictQuorum, "test",
                  store);
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    std::array<std::uint64_t, kSourceCount> seq{};
    std::int64_t ms = 0;
    for (int i = 0; i < 40; ++i) {
        ms = 10 + i * 50;
        std::int64_t up = i % 2 == 0 ? 0 : 2;
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine.apply(QuoteReceived{quote(s, ++seq[s], ms + s, 108498 + up, 108502 + up)},
                         at_ms(ms + s));
        }
    }
    ms += 50;
    auto before = engine.agreement().threshold(0, at_ms(ms));
    auto sigma_before = engine.agreement().source_sigma(0, 0, at_ms(ms));
    ASSERT_FALSE(before.fallback);
    engine.apply(QuoteReceived{quote(0, ++seq[0], ms, 108518, 108522)}, at_ms(ms));
    EXPECT_EQ(store.load()->pairs[0].spot.agreement_centi_bps, before.centi_bps);
    EXPECT_NE(engine.agreement().threshold(0, at_ms(ms)).centi_bps, before.centi_bps);
    ASSERT_TRUE(sigma_before.has_value());
    EXPECT_GT(engine.agreement().source_sigma(0, 0, at_ms(ms)).value_or(0.0),
              sigma_before.value_or(0.0));
}

TEST(Agreement, ReplayedThresholdsNeverDependOnLaterRecords) {
    const Config& config = adaptive_config();
    auto scenario =
        load_scenario(std::string(FXQ_SOURCE_DIR) + "/configs/scenarios/vol-regime.json", config);
    auto full = generate_trace(config, scenario, 3, origin());
    std::set<std::int64_t> seen;
    for (std::int64_t cut_ms : {4'000LL, 12'000LL, 21'000LL}) {
        Trace prefix = full;
        std::erase_if(prefix.records, [&](const TraceRecord& r) {
            return r.processing_ns >= cut_ms * 1'000'000LL;
        });
        auto a = replay_trace(config, full, SpotPolicy::StrictQuorum);
        auto b = replay_trace(config, prefix, SpotPolicy::StrictQuorum);
        std::size_t compared = 0;
        for (std::size_t i = 0; i < b.samples.size(); ++i) {
            const auto& x = a.samples[i];
            const auto& y = b.samples[i];
            ASSERT_EQ(x.offset_ns, y.offset_ns);
            ASSERT_EQ(x.agreement_centi_bps, y.agreement_centi_bps) << x.offset_ns;
            ASSERT_EQ(x.available, y.available) << x.offset_ns;
            ASSERT_EQ(x.bid, y.bid) << x.offset_ns;
            ASSERT_EQ(x.ask, y.ask) << x.offset_ns;
            seen.insert(x.agreement_centi_bps);
            ++compared;
        }
        EXPECT_GT(compared, 100u);
    }
    EXPECT_GT(seen.size(), 10u);
}

TEST(AgreementConfig, ParsesAdaptiveBlockAndHashesIt) {
    std::ifstream in(std::string(FXQ_SOURCE_DIR) + "/configs/default.json");
    auto j = nlohmann::json::parse(in);
    auto base_hash = config_hash(parse_config(j.dump()));
    j["agreement"] = {{"mode", "static"}};
    EXPECT_EQ(config_hash(parse_config(j.dump())), base_hash);
    j["agreement"] = {{"mode", "adaptive"},
                      {"z", 3.5},
                      {"floor_bps", 0.5},
                      {"cap_bps", 8},
                      {"aggregate", "mean"}};
    auto c = parse_config(j.dump());
    EXPECT_EQ(c.agreement.mode, AgreementMode::Adaptive);
    EXPECT_DOUBLE_EQ(c.agreement.z, 3.5);
    EXPECT_EQ(c.agreement.aggregate, VolatilityAggregate::Mean);
    EXPECT_EQ(c.agreement.horizon, Millis{100});
    EXPECT_NE(config_hash(c), base_hash);
    for (const auto& bad : {nlohmann::json{{"mode", "fuzzy"}},
                            nlohmann::json{{"mode", "adaptive"}, {"floor_bps", 5}, {"cap_bps", 2}},
                            nlohmann::json{{"mode", "adaptive"}, {"z", -1}},
                            nlohmann::json{{"mode", "adaptive"}, {"bogus", 1}}}) {
        j["agreement"] = bad;
        EXPECT_THROW(parse_config(j.dump()), ConfigError) << bad.dump();
    }
}

TEST(AgreementScenario, RegimeRaisesLatentVolatilityAndNeedsMultiplier) {
    const Config& c = default_config();
    EXPECT_THROW(
        parse_scenario(
            R"({"name":"x","faults":[{"kind":"volatility_regime","start_ms":0,"end_ms":5}]})", c),
        ConfigError);
    EXPECT_THROW(
        parse_scenario(
            R"({"name":"x","faults":[{"kind":"jitter","source":"feed-b","start_ms":0,"end_ms":5}]})",
            c),
        ConfigError);
    auto sc = parse_scenario(R"({"name":"x","duration_ms":6000,"faults":[
        {"kind":"volatility_regime","start_ms":3000,"end_ms":6000,"multiplier":20}]})",
                             c);
    EXPECT_FALSE(has_source_faults(sc));
    auto trace = generate_trace(c, sc, 5, origin());
    double calm = 0;
    double stress = 0;
    std::map<std::int64_t, double> eur;
    for (const auto& t : trace.truth) {
        if (t.pair == 0) {
            eur[t.offset_ns / 1'000'000] = t.reference_mid_ticks;
        }
    }
    double prev = 0;
    for (const auto& [ms, mid] : eur) {
        if (prev > 0) {
            double r = std::log(mid / prev);
            (ms <= 3'000 ? calm : stress) += r * r;
        }
        prev = mid;
    }
    EXPECT_GT(stress, 100 * calm);
}
