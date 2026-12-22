#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/experiment/evaluate.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace fxq;
using namespace fxq::test;

namespace {

constexpr std::int64_t kMs = 1'000'000;

class TraceBuilder {
public:
    TraceBuilder() {
        trace.manifest.trace_id = "unit";
        trace.manifest.time_origin = origin();
        trace.manifest.warmup_ms = 20;
        trace.manifest.sample_interval_ms = 10;
        trace.manifest.pairs = {0};
    }

    TraceBuilder& connect(SourceIndex s, std::int64_t ms, int generation = 1) {
        TraceRecord r;
        r.kind = RecordKind::Lifecycle;
        r.processing_ns = r.ingress_ns = ms * kMs;
        r.source = s;
        r.session_id = session_for(s, generation);
        r.connect = true;
        trace.records.push_back(r);
        return *this;
    }

    TraceBuilder& disconnect(SourceIndex s, std::int64_t ms, int generation = 1) {
        connect(s, ms, generation);
        trace.records.back().connect = false;
        return *this;
    }

    TraceBuilder& quote(SourceIndex s, std::uint64_t seq, std::int64_t ms, const std::string& bid,
                        const std::string& ask, std::int64_t source_ms = -1, int generation = 1) {
        TraceRecord r;
        r.kind = RecordKind::Quote;
        r.processing_ns = r.ingress_ns = ms * kMs;
        r.source = s;
        r.frame = R"({"type":"quote","schema_version":1,"source_id":")" +
                  default_config().engine.sources[s] + R"(","session_id":")" +
                  session_for(s, generation) + R"(","pair":"EUR/USD","sequence":)" +
                  std::to_string(seq) + R"(,"source_timestamp":")" +
                  format_utc(at_ms(source_ms < 0 ? ms : source_ms)) + R"(","bid":")" + bid +
                  R"(","ask":")" + ask + R"("})";
        trace.records.push_back(r);
        return *this;
    }

    TraceBuilder& samples(std::int64_t from_ms, std::int64_t to_ms, double reference = 108500.0) {
        for (auto ms = from_ms; ms <= to_ms; ms += 10) {
            TraceRecord r;
            r.kind = RecordKind::Sample;
            r.processing_ns = r.ingress_ns = ms * kMs;
            trace.records.push_back(r);
            trace.truth.push_back({ms * kMs, 0, reference, {}});
        }
        return *this;
    }

    Trace build() {
        std::stable_sort(trace.records.begin(), trace.records.end(),
                         [](const auto& a, const auto& b) {
                             if (a.processing_ns != b.processing_ns) {
                                 return a.processing_ns < b.processing_ns;
                             }
                             return a.kind < b.kind;
                         });
        return trace;
    }

    Trace trace;
};

SampleRow row(std::int64_t ms, bool available, std::int64_t bid = 108498, std::int64_t ask = 108502,
              std::int64_t valid_ms = 1'000'000, int contributors = 2,
              Status status = Status::Degraded) {
    SampleRow r;
    r.offset_ns = ms * kMs;
    r.available = available;
    r.status = available ? status : Status::Unavailable;
    if (available) {
        r.bid = bid;
        r.ask = ask;
        r.valid_until_ns = valid_ms * kMs;
        for (int i = 0; i < contributors; ++i) {
            r.contributes[static_cast<std::size_t>(i)] = true;
        }
    }
    return r;
}

Trace grid_trace(std::int64_t to_ms) {
    TraceBuilder b;
    b.samples(0, to_ms);
    return b.build();
}

}

TEST(NaiveBaseline, KeepsServingLastQuoteAfterFeedGoesSilent) {
    auto trace =
        TraceBuilder().connect(0, 0).quote(0, 1, 5, "1.08498", "1.08502").samples(0, 1'000).build();
    auto result = replay_naive(default_config(), trace);
    ASSERT_EQ(result.samples.size(), 101u);
    EXPECT_FALSE(result.samples[0].available);
    EXPECT_TRUE(result.samples.back().available);
    EXPECT_EQ(result.samples.back().bid, 108498);

    auto ev = evaluate(default_config(), trace, result, ExperimentPolicy::NaiveSingleFeed, {});
    EXPECT_EQ(ev.whole_run.eligible, 99u);
    EXPECT_EQ(ev.whole_run.available, 99u);
    EXPECT_EQ(ev.whole_run.stale_violations, 99u - 24u);
    EXPECT_EQ(ev.whole_run.error_violations, 0u);
    EXPECT_EQ(ev.whole_run.bad_available, ev.whole_run.stale_violations);
}

TEST(NaiveBaseline, IgnoresOrderAgeAndSpreadButWithdrawsOnDisconnect) {
    auto trace = TraceBuilder()
                     .connect(0, 0)
                     .quote(0, 5, 10, "1.08498", "1.08502")
                     .quote(0, 2, 20, "1.08400", "1.08600", 1)
                     .quote(0, 6, 30, "1.08500", "1.08499")
                     .quote(1, 1, 30, "1.20000", "1.20010")
                     .quote(0, 7, 40, "1.08490", "1.08510", 40, 2)
                     .disconnect(0, 55)
                     .samples(15, 15)
                     .samples(25, 25)
                     .samples(35, 35)
                     .samples(45, 45)
                     .samples(60, 60)
                     .build();
    auto r = replay_naive(default_config(), trace).samples;
    ASSERT_EQ(r.size(), 5u);
    EXPECT_EQ(r[0].bid, 108498);
    EXPECT_EQ(r[1].bid, 108400);
    EXPECT_EQ(r[1].ask, 108600);
    EXPECT_EQ(r[2].bid, 108400);
    EXPECT_EQ(r[3].bid, 108400);
    EXPECT_FALSE(r[4].available);
    EXPECT_EQ(r[4].reason, Reason::SourceDisconnected);
}

TEST(NaiveBaseline, ReconnectClearsPreviousSessionQuote) {
    auto trace = TraceBuilder()
                     .connect(0, 0)
                     .quote(0, 1, 10, "1.08498", "1.08502")
                     .connect(0, 20, 2)
                     .samples(25, 25)
                     .quote(0, 1, 30, "1.08490", "1.08510", 30, 2)
                     .samples(35, 35)
                     .build();
    auto r = replay_naive(default_config(), trace).samples;
    ASSERT_EQ(r.size(), 2u);
    EXPECT_FALSE(r[0].available);
    EXPECT_EQ(r[1].bid, 108490);
}

TEST(Evaluate, DenominatorsExcludeWarmupAndCountViolationsOnce) {
    auto trace = grid_trace(60);
    ReplayResult result;
    result.policy = "strict_quorum_v1";
    result.samples = {row(0, true, 1, 2),
                      row(10, false),
                      row(20, true),
                      row(30, true, 108600, 108700, 30),
                      row(40, true, 108498, 108502, 1'000'000, 1),
                      row(50, false),
                      row(60, true, 108502, 108498)};
    auto ev = evaluate(default_config(), trace, result, ExperimentPolicy::StrictQuorum, {});
    const auto& c = ev.whole_run;
    EXPECT_EQ(c.eligible, 5u);
    EXPECT_EQ(c.available, 4u);
    EXPECT_EQ(c.error_violations, 1u);
    EXPECT_EQ(c.stale_violations, 1u);
    EXPECT_EQ(c.lineage_violations, 1u);
    EXPECT_EQ(c.structural_violations, 1u);
    EXPECT_EQ(c.bad_available, 3u);

    auto j = counts_json(c);
    EXPECT_DOUBLE_EQ(j["availability"].get<double>(), 0.8);
    EXPECT_DOUBLE_EQ(j["bad_quote_rate_given_available"].get<double>(), 0.75);
    EXPECT_DOUBLE_EQ(j["unsafe_output_fraction"].get<double>(), 0.6);
    EXPECT_DOUBLE_EQ(j["withheld_fraction"].get<double>(), 0.2);
}

TEST(Evaluate, ZeroAvailableReportsNullNotZero) {
    auto trace = grid_trace(50);
    ReplayResult result;
    for (std::int64_t ms = 0; ms <= 50; ms += 10) {
        result.samples.push_back(row(ms, false));
    }
    auto ev = evaluate(default_config(), trace, result, ExperimentPolicy::StrictQuorum, {});
    auto j = counts_json(ev.whole_run);
    EXPECT_EQ(j["availability"].get<double>(), 0.0);
    EXPECT_TRUE(j["bad_quote_rate_given_available"].is_null());
    EXPECT_TRUE(j["error_bps"].is_null());
    EXPECT_FALSE(summarize_errors({}).has_value());
}

TEST(Evaluate, RecoveryIsMeasuredFromRepairAndCensoredWhenNeverRestored) {
    auto trace = grid_trace(2'000);
    trace.manifest.faults = {{"disconnect", "outage", {1, 2}, std::nullopt, 100, 300},
                             {"disconnect", "late", {1, 2}, std::nullopt, 1'900, 1'960}};
    ReplayResult result;
    for (std::int64_t ms = 0; ms <= 2'000; ms += 10) {
        bool up = ms < 100 || (ms >= 350 && ms < 1'900);
        Status st = ms >= 380 || ms < 100 ? Status::Healthy : Status::Degraded;
        result.samples.push_back(row(ms, up, 108498, 108502, 1'000'000, 3, st));
    }
    auto strict = evaluate(default_config(), trace, result, ExperimentPolicy::StrictQuorum, {});
    ASSERT_EQ(strict.windows.size(), 2u);
    EXPECT_TRUE(strict.windows[0].disrupted);
    ASSERT_TRUE(strict.windows[0].recovery_ms.has_value());
    EXPECT_EQ(*strict.windows[0].recovery_ms, 80);
    EXPECT_TRUE(strict.windows[1].censored);
    EXPECT_FALSE(strict.windows[1].recovery_ms.has_value());

    auto failover =
        evaluate(default_config(), trace, result, ExperimentPolicy::PriorityFailover, {});
    EXPECT_EQ(*failover.windows[0].recovery_ms, 50);

    EXPECT_EQ(strict.windows[0].counts.eligible, 20u);
    EXPECT_EQ(strict.healthy.eligible, (1'890u - 1'300u) / 10u + 1u + (100u - 20u) / 10u);
}

TEST(Evaluate, OutlierConfusionUsesInjectedLabels) {
    auto trace = grid_trace(100);
    trace.manifest.faults = {{"price_offset", "outlier", {1}, std::optional<PairIndex>{0}, 50, 80}};
    ReplayResult result;
    for (std::int64_t ms = 0; ms <= 100; ms += 10) {
        auto r = row(ms, true);
        if (ms == 50 || ms == 60 || ms == 90) {
            r.source_reason[ms == 90 ? 2 : 1] = Reason::OutlierRelativeToQuorum;
        }
        result.samples.push_back(r);
    }
    auto ev = evaluate(default_config(), trace, result, ExperimentPolicy::StrictQuorum, {});
    const auto& c = ev.outlier_detection;
    EXPECT_EQ(c.tp, 2u);
    EXPECT_EQ(c.fn, 1u);
    EXPECT_EQ(c.fp, 1u);
    EXPECT_EQ(c.tp + c.fp + c.fn + c.tn, 9u * 3u);
}

TEST(Evaluate, MissingTruthFailsLoudly) {
    auto trace = grid_trace(30);
    trace.truth.pop_back();
    ReplayResult result;
    for (std::int64_t ms = 0; ms <= 30; ms += 10) {
        result.samples.push_back(row(ms, true));
    }
    EXPECT_THROW(evaluate(default_config(), trace, result, ExperimentPolicy::StrictQuorum, {}),
                 std::runtime_error);
}
