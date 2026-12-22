#include "../unit/test_support.hpp"
#include "fxquorum/experiment/evaluate.hpp"
#include "fxquorum/experiment/replay.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <set>

using namespace fxq;
using namespace fxq::test;

namespace {

constexpr std::int64_t kMs = 1'000'000;

Scenario scenario(const std::string& name) {
    return load_scenario(std::string(FXQ_SOURCE_DIR) + "/configs/scenarios/" + name + ".json",
                         default_config());
}

struct Run {
    Trace trace;
    ReplayResult result;
};

const Run& run(const std::string& name) {
    static std::map<std::string, Run> cache;
    auto it = cache.find(name);
    if (it == cache.end()) {
        Run r;
        r.trace = generate_trace(default_config(), scenario(name), 42, origin());
        r.result = replay_trace(default_config(), r.trace, SpotPolicy::StrictQuorum);
        it = cache.emplace(name, std::move(r)).first;
    }
    return it->second;
}

std::vector<const SampleRow*> window(const Run& r, std::int64_t from_ms, std::int64_t to_ms,
                                     PairIndex pair = 0) {
    std::vector<const SampleRow*> out;
    for (const auto& s : r.result.samples) {
        if (s.pair == pair && s.offset_ns >= from_ms * kMs && s.offset_ns < to_ms * kMs) {
            out.push_back(&s);
        }
    }
    return out;
}

std::array<bool, 3> members(std::initializer_list<SourceIndex> sources) {
    std::array<bool, 3> m{};
    for (auto s : sources) {
        m[s] = true;
    }
    return m;
}

double reference(const Run& r, std::int64_t offset_ns, PairIndex pair) {
    for (const auto& t : r.trace.truth) {
        if (t.offset_ns == offset_ns && t.pair == pair) {
            return t.reference_mid_ticks;
        }
    }
    return 0.0;
}

const std::vector<std::string> kAll{"healthy",          "frozen-feed",       "outlier-feed",
                                    "dual-failure",     "ambiguous-quorum",  "sequence-faults",
                                    "correlated-fault", "rate-expiry",       "volatile-move",
                                    "load-stall",       "mixed-faults",      "graded-disagreement",
                                    "vol-regime",       "stress-correlated", "jitter-feed"};

const Config& adaptive_config() {
    static Config c = [] {
        Config a = default_config();
        a.agreement.mode = AgreementMode::Adaptive;
        return a;
    }();
    return c;
}

}

TEST(Scenario, RejectsBadDefinitions) {
    const auto& c = default_config();
    EXPECT_THROW(parse_scenario("{}", c), ConfigError);
    EXPECT_THROW(parse_scenario(R"({"name":"x","bogus":1})", c), ConfigError);
    EXPECT_THROW(parse_scenario(R"({"name":"x","faults":[{"kind":"melt","source":"feed-a"}]})", c),
                 ConfigError);
    EXPECT_THROW(parse_scenario(R"({"name":"x","faults":[{"kind":"freeze"}]})", c), ConfigError);
    EXPECT_THROW(
        parse_scenario(R"({"name":"x","faults":[{"kind":"freeze","source":"feed-z"}]})", c),
        ConfigError);
    EXPECT_THROW(parse_scenario(R"({"name":"x","pairs":["GBP/USD"]})", c), ConfigError);
    EXPECT_THROW(
        parse_scenario(
            R"({"name":"x","faults":[{"kind":"invalid_price","source":"feed-a","variant":"odd"}]})",
            c),
        ConfigError);
}

TEST(Scenario, AllFixtureFilesLoad) {
    for (const auto& name : kAll) {
        EXPECT_NO_THROW(scenario(name)) << name;
    }
}

TEST(Trace, SameSeedIsByteIdentical) {
    const auto& c = default_config();
    auto sc = scenario("mixed-faults");
    auto a = generate_trace(c, sc, 7, origin());
    auto b = generate_trace(c, sc, 7, origin());
    ASSERT_EQ(a.records.size(), b.records.size());
    for (std::size_t i = 0; i < a.records.size(); ++i) {
        ASSERT_EQ(record_line(c, a.records[i]), record_line(c, b.records[i])) << i;
    }
    ASSERT_EQ(a.truth.size(), b.truth.size());
    for (std::size_t i = 0; i < a.truth.size(); ++i) {
        ASSERT_EQ(truth_line(c, a.truth[i]), truth_line(c, b.truth[i]));
    }
    EXPECT_EQ(manifest_json(c, a.manifest).dump(), manifest_json(c, b.manifest).dump());

    auto other = generate_trace(c, sc, 8, origin());
    bool differs = other.records.size() != a.records.size();
    for (std::size_t i = 0; !differs && i < a.records.size(); ++i) {
        differs = record_line(c, a.records[i]) != record_line(c, other.records[i]);
    }
    EXPECT_TRUE(differs);
}

TEST(Trace, RecordsAreOrderedAndIndexed) {
    const auto& t = run("mixed-faults").trace;
    for (std::size_t i = 0; i < t.records.size(); ++i) {
        EXPECT_EQ(t.records[i].index, i);
        if (i > 0) {
            ASSERT_GE(t.records[i].processing_ns, t.records[i - 1].processing_ns);
        }
        ASSERT_LE(t.records[i].ingress_ns, t.records[i].processing_ns);
    }
    EXPECT_EQ(t.manifest.trace_id, "mixed-faults-seed42-v1");
    EXPECT_EQ(t.manifest.faults.size(), 11u);
}

TEST(Trace, RoundTripsThroughFilesAndTruthNeverReachesPolicy) {
    const auto& c = default_config();
    const auto& original = run("frozen-feed");
    auto dir = std::filesystem::temp_directory_path() / "fxq-trace-roundtrip";
    std::filesystem::remove_all(dir);
    write_trace(c, original.trace, dir);

    std::ifstream in(dir / "input_trace.ndjson");
    std::string line;
    while (std::getline(in, line)) {
        ASSERT_EQ(line.find("reference"), std::string::npos);
        ASSERT_EQ(line.find("active_faults"), std::string::npos);
    }
    std::filesystem::remove(dir / "truth.ndjson");
    auto loaded = read_trace(c, dir, false, true);
    EXPECT_TRUE(loaded.truth.empty());
    EXPECT_THROW(read_trace(c, dir, true, true), ConfigError);

    auto replayed = replay_trace(c, loaded, SpotPolicy::StrictQuorum);
    ASSERT_EQ(replayed.samples.size(), original.result.samples.size());
    for (std::size_t i = 0; i < replayed.samples.size(); ++i) {
        ASSERT_EQ(sample_csv_row(c, "p", replayed.samples[i]),
                  sample_csv_row(c, "p", original.result.samples[i]));
    }
    std::filesystem::remove_all(dir);
}

TEST(Trace, RejectsTamperedFiles) {
    const auto& c = default_config();
    auto dir = std::filesystem::temp_directory_path() / "fxq-trace-tamper";
    std::filesystem::remove_all(dir);
    write_trace(c, run("healthy").trace, dir);
    auto cfg = c;
    cfg.pairs[0].agreement_bps = 9;
    EXPECT_THROW(read_trace(cfg, dir, true, true), ConfigError);
    EXPECT_NO_THROW(read_trace(cfg, dir, true, false));

    std::ifstream in(dir / "input_trace.ndjson");
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    std::swap(lines[3], lines[400]);
    std::ofstream out(dir / "input_trace.ndjson");
    for (const auto& l : lines) {
        out << l << "\n";
    }
    out.close();
    EXPECT_THROW(read_trace(c, dir, true, true), ConfigError);
    std::filesystem::remove_all(dir);
}

TEST(Scenarios, AvailableOutputIsAlwaysFreshAndCorroborated) {
    for (const auto& name : kAll) {
        for (const auto& s : run(name).result.samples) {
            if (!s.available) {
                continue;
            }
            int n = s.contributes[0] + s.contributes[1] + s.contributes[2];
            ASSERT_GE(n, 2) << name << " t=" << s.offset_ns;
            ASSERT_LE(s.bid, s.ask) << name;
            ASSERT_GT(s.valid_until_ns, s.offset_ns) << name;
        }
    }
}

TEST(Scenarios, S0HealthyStaysHealthy) {
    for (const auto* s : window(run("healthy"), 500, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy) << s->offset_ns / kMs;
    }
}

TEST(Scenarios, S1FrozenFeedDegradesThenRecovers) {
    for (const auto* s : window(run("frozen-feed"), 3'400, 6'000)) {
        ASSERT_EQ(s->status, Status::Degraded) << s->offset_ns / kMs;
        ASSERT_EQ(s->contributes, members({0, 1}));
        ASSERT_EQ(s->source_reason[2], Reason::SourceStale);
    }
    for (const auto* s : window(run("frozen-feed"), 6'400, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy) << s->offset_ns / kMs;
    }
}

TEST(Scenarios, S2IsolatedOutlierIsExcluded) {
    for (const auto* s : window(run("outlier-feed"), 3'100, 6'000)) {
        ASSERT_EQ(s->status, Status::Degraded) << s->offset_ns / kMs;
        ASSERT_EQ(s->contributes, members({0, 2}));
        ASSERT_EQ(s->source_reason[1], Reason::OutlierRelativeToQuorum);
    }
    for (const auto* s : window(run("outlier-feed"), 6'100, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy);
    }
}

TEST(Scenarios, S3DualFailureWithdrawsPrice) {
    for (const auto* s : window(run("dual-failure"), 3'000, 6'000)) {
        ASSERT_FALSE(s->available) << s->offset_ns / kMs;
        ASSERT_EQ(s->reason, Reason::InsufficientCandidates);
        ASSERT_EQ(s->source_reason[1], Reason::SourceDisconnected);
    }
    auto after = window(run("dual-failure"), 6'500, 10'001);
    ASSERT_FALSE(after.empty());
    for (const auto* s : after) {
        ASSERT_EQ(s->status, Status::Healthy);
    }
}

TEST(Scenarios, S4AmbiguousChainFailsClosed) {
    for (const auto* s : window(run("ambiguous-quorum"), 3'100, 6'000)) {
        ASSERT_FALSE(s->available) << s->offset_ns / kMs;
        ASSERT_EQ(s->reason, Reason::AmbiguousQuorum);
    }
}

TEST(Scenarios, S5EachSequenceAndTimestampFaultHasItsReason) {
    std::map<Reason, std::int64_t> first_seen;
    for (const auto& o : run("sequence-faults").result.outcomes) {
        if (o.source == 0 && o.outcome != Outcome::Accepted && !first_seen.contains(o.reason)) {
            first_seen[o.reason] = o.offset_ns / kMs;
        }
    }
    auto expect_near = [&](Reason r, std::int64_t ms) {
        ASSERT_TRUE(first_seen.contains(r)) << to_string(r);
        EXPECT_GE(first_seen[r], ms) << to_string(r);
        EXPECT_LT(first_seen[r], ms + 120) << to_string(r);
    };
    expect_near(Reason::DuplicateOrOldSequence, 2'000);
    expect_near(Reason::SequenceGap, 3'000);
    expect_near(Reason::SourceTimestampStale, 5'000);
    expect_near(Reason::SourceTimestampFuture, 6'000);
    expect_near(Reason::CrossedMarket, 7'000);
    expect_near(Reason::InvalidPrice, 7'500);
    expect_near(Reason::ExcessiveSpread, 8'000);
    for (const auto* s : window(run("sequence-faults"), 8'400, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy);
    }
}

TEST(Scenarios, S6CorrelatedErrorIsAcceptedAsLimitation) {
    const auto& r = run("correlated-fault");
    std::size_t wrong = 0;
    for (const auto* s : window(r, 3'100, 6'000)) {
        ASSERT_TRUE(s->available);
        ASSERT_EQ(s->contributes, members({0, 1}));
        ASSERT_EQ(s->source_reason[2], Reason::OutlierRelativeToQuorum);
        double mid = static_cast<double>(s->bid + s->ask) / 2.0;
        double ref = reference(r, s->offset_ns, 0);
        if (10'000.0 * std::abs(mid - ref) / ref > 20.0) {
            ++wrong;
        }
    }
    EXPECT_GT(wrong, 250u);
}

TEST(Scenarios, S7RateExpiryWithdrawsOnlyForwards) {
    const auto& r = run("rate-expiry");
    for (const auto* s : window(r, 1'000, 79'000)) {
        ASSERT_TRUE(s->forward_available) << s->offset_ns / kMs;
    }
    for (const auto* s : window(r, 80'100, 85'000)) {
        ASSERT_TRUE(s->available) << s->offset_ns / kMs;
        ASSERT_FALSE(s->forward_available);
        ASSERT_EQ(s->forward_reason, Reason::RateStale);
    }
    for (const auto* s : window(r, 85'200, 90'001)) {
        ASSERT_TRUE(s->forward_available);
    }
}

TEST(Scenarios, S8LegitimateJumpCausesOnlyBriefDisruption) {
    const auto& r = run("volatile-move");
    std::size_t disrupted = 0;
    for (const auto* s : window(r, 4'000, 4'500)) {
        disrupted += s->status != Status::Healthy ? 1 : 0;
    }
    EXPECT_GT(disrupted, 0u);
    EXPECT_LT(disrupted, 10u);
    for (const auto* s : window(r, 4'500, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy);
    }
}

TEST(Scenarios, S9StallNeverServesExpiredPrices) {
    const auto& r = run("load-stall");
    std::size_t expired_views = 0;
    for (const auto* s : window(r, 3'000, 4'000)) {
        expired_views += s->expired_view ? 1 : 0;
        ASSERT_TRUE(!s->available || s->valid_until_ns > s->offset_ns);
    }
    EXPECT_GT(expired_views, 50u);
    std::size_t queue_stale = 0;
    for (const auto& o : r.result.outcomes) {
        queue_stale += o.reason == Reason::IngressQueueStale ? 1 : 0;
    }
    EXPECT_GT(queue_stale, 0u);
    for (const auto* s : window(r, 4'300, 10'001)) {
        ASSERT_EQ(s->status, Status::Healthy);
    }
}

TEST(Scenarios, S10MixedRunCoversAllPairsAndReplaysIdentically) {
    const auto& r = run("mixed-faults");
    std::set<PairIndex> pairs;
    for (const auto& s : r.result.samples) {
        pairs.insert(s.pair);
    }
    EXPECT_EQ(pairs.size(), 3u);
    auto again = replay_trace(default_config(), r.trace, SpotPolicy::StrictQuorum);
    ASSERT_EQ(again.samples.size(), r.result.samples.size());
    for (std::size_t i = 0; i < again.samples.size(); ++i) {
        ASSERT_EQ(sample_csv_row(default_config(), "x", again.samples[i]),
                  sample_csv_row(default_config(), "x", r.result.samples[i]));
    }
}

TEST(Scenarios, S11GradedDisagreementWithdrawsBeyondAgreementThreshold) {
    const auto& r = run("graded-disagreement");
    for (const auto* s : window(r, 2'100, 4'000)) {
        EXPECT_TRUE(s->available) << s->offset_ns;
        EXPECT_EQ(s->contributes, members({0, 1}));
    }
    for (const auto* s : window(r, 4'100, 14'000)) {
        EXPECT_FALSE(s->available) << s->offset_ns;
        EXPECT_EQ(s->reason, Reason::NoAgreeingQuorum) << s->offset_ns;
    }
    for (const auto* s : window(r, 15'200, 16'000)) {
        EXPECT_EQ(s->status, Status::Healthy);
    }
}

TEST(FaultRotation, MovesSourcesAndOffsetsAndKeepsSourceFreeScenarios) {
    auto outlier = rotate_sources(scenario("outlier-feed"), 2);
    ASSERT_EQ(outlier.faults.size(), 1u);
    EXPECT_EQ(outlier.name, "outlier-feed-rot2");
    ASSERT_EQ(outlier.faults[0].offsets_bps.size(), 1u);
    EXPECT_EQ(outlier.faults[0].offsets_bps.begin()->first, 0);
    auto dual = rotate_sources(scenario("dual-failure"), 1);
    EXPECT_EQ(dual.faults[0].sources, std::vector<SourceIndex>{2});
    EXPECT_EQ(dual.faults[1].sources, std::vector<SourceIndex>{0});
    EXPECT_EQ(rotate_sources(scenario("dual-failure"), 3).name, "dual-failure");
    EXPECT_TRUE(has_source_faults(scenario("correlated-fault")));
    EXPECT_FALSE(has_source_faults(scenario("healthy")));
    EXPECT_FALSE(has_source_faults(scenario("load-stall")));
}

TEST(PolicyComparison, QuorumRejectsOutlierThatSingleFeedPoliciesServe) {
    auto trace =
        generate_trace(default_config(), rotate_sources(scenario("outlier-feed"), 2), 7, origin());
    auto bad = [&](ExperimentPolicy p) {
        auto e = evaluate(default_config(), trace, run_policy(default_config(), trace, p), p, {});
        return e.whole_run;
    };
    auto strict = bad(ExperimentPolicy::StrictQuorum);
    EXPECT_EQ(strict.bad_available, 0u);
    EXPECT_EQ(strict.available, strict.eligible);
    for (auto p : {ExperimentPolicy::NaiveSingleFeed, ExperimentPolicy::ValidatedSingleFeed,
                   ExperimentPolicy::PriorityFailover}) {
        auto c = bad(p);
        EXPECT_GT(c.error_violations, 250u) << to_string(p);
        EXPECT_EQ(c.stale_violations, 0u) << to_string(p);
    }
}

TEST(PolicyComparison, FailoverStaysUpThroughDualFailureWhereQuorumWithdraws) {
    auto trace = generate_trace(default_config(), scenario("dual-failure"), 7, origin());
    auto counts = [&](ExperimentPolicy p) {
        return evaluate(default_config(), trace, run_policy(default_config(), trace, p), p, {})
            .whole_run;
    };
    auto strict = counts(ExperimentPolicy::StrictQuorum);
    auto failover = counts(ExperimentPolicy::PriorityFailover);
    EXPECT_EQ(failover.available, failover.eligible);
    EXPECT_EQ(failover.bad_available, 0u);
    EXPECT_LT(strict.available + 290, strict.eligible);
    EXPECT_EQ(strict.bad_available, 0u);
}

TEST(PolicyComparison, NaiveServesFrozenFeedPastExpiry) {
    auto trace =
        generate_trace(default_config(), rotate_sources(scenario("frozen-feed"), 1), 7, origin());
    auto naive = evaluate(default_config(), trace,
                          run_policy(default_config(), trace, ExperimentPolicy::NaiveSingleFeed),
                          ExperimentPolicy::NaiveSingleFeed, {});
    EXPECT_EQ(naive.whole_run.available, naive.whole_run.eligible);
    EXPECT_GT(naive.whole_run.stale_violations, 250u);
    auto validated =
        evaluate(default_config(), trace,
                 run_policy(default_config(), trace, ExperimentPolicy::ValidatedSingleFeed),
                 ExperimentPolicy::ValidatedSingleFeed, {});
    EXPECT_EQ(validated.whole_run.stale_violations, 0u);
    EXPECT_LT(validated.whole_run.available + 250, validated.whole_run.eligible);
}

TEST(Scenarios, AdaptiveAgreementKeepsTheSameSafetyInvariants) {
    for (const auto& name : kAll) {
        auto adaptive = replay_trace(adaptive_config(), run(name).trace, SpotPolicy::StrictQuorum);
        ASSERT_EQ(adaptive.samples.size(), run(name).result.samples.size()) << name;
        for (const auto& s : adaptive.samples) {
            ASSERT_GE(s.agreement_centi_bps, 100) << name;
            ASSERT_LE(s.agreement_centi_bps, 1'000) << name;
            if (!s.available) {
                continue;
            }
            int n = s.contributes[0] + s.contributes[1] + s.contributes[2];
            ASSERT_GE(n, 2) << name << " t=" << s.offset_ns;
            ASSERT_LT(s.bid, s.ask) << name;
            ASSERT_GT(s.valid_until_ns, s.offset_ns) << name;
        }
    }
}

TEST(Scenarios, S14JitteringFeedNeverJoinsATwoSourceQuorum) {
    const auto adaptive =
        replay_trace(adaptive_config(), run("jitter-feed").trace, SpotPolicy::StrictQuorum);
    for (const auto* result : {&run("jitter-feed").result, &adaptive}) {
        for (const auto& s : result->samples) {
            if (s.pair == 0 && s.offset_ns >= 8'500 * kMs && s.offset_ns < 11'500 * kMs) {
                ASSERT_FALSE(s.available && s.contributes[1]) << s.offset_ns / kMs;
            }
        }
    }
}

TEST(Scenarios, S12AdaptiveThresholdTracksTheVolatilityRegime) {
    auto adaptive =
        replay_trace(adaptive_config(), run("vol-regime").trace, SpotPolicy::StrictQuorum);
    std::int64_t calm = 0;
    std::int64_t shock = 0;
    for (const auto& s : adaptive.samples) {
        if (s.pair != 0) {
            continue;
        }
        if (s.offset_ns >= 3'000 * kMs && s.offset_ns < 7'000 * kMs) {
            calm = std::max(calm, s.agreement_centi_bps);
        }
        if (s.offset_ns >= 20'000 * kMs && s.offset_ns < 22'000 * kMs) {
            shock = std::max(shock, s.agreement_centi_bps);
        }
    }
    EXPECT_EQ(calm, 100);
    EXPECT_EQ(shock, 1'000);
}
