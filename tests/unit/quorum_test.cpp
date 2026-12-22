#include "fxquorum/pricing/spot.hpp"
#include "fxquorum/quorum/policy.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <gtest/gtest.h>
#include <random>

using namespace fxq;
using namespace fxq::test;

namespace {

const PairConfig& eurusd() {
    return default_config().pairs[0];
}

struct Board {
    std::array<Candidate, kSourceCount> storage;
    CandidateSet set;

    Board() {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            set.stale_reason[s] = Reason::SourceStale;
        }
    }

    void put(SourceIndex s, std::int64_t bid, std::int64_t ask, std::int64_t expiry_ms = 250) {
        storage[s] = Candidate{quote(s, 10 + s, 0, bid, ask), at_ms(expiry_ms)};
        set.fresh[s] = &storage[s];
        set.stale_reason[s] = Reason::None;
    }

    SpotDecision eval() const { return evaluate_strict_quorum(set, eurusd()); }
};

class QuorumTest : public ::testing::Test, public Board {};

std::vector<SourceIndex> sources_of(const SpotDecision& d) {
    std::vector<SourceIndex> out;
    for (const auto& c : d.contributors) {
        out.push_back(c.source);
    }
    return out;
}

}

TEST_F(QuorumTest, AllThreeAgreeIsHealthyWithMedians) {
    put(0, 108497, 108501);
    put(1, 108498, 108502);
    put(2, 108499, 108504, 200);
    auto d = eval();
    EXPECT_EQ(d.status, Status::Healthy);
    EXPECT_EQ(d.reason, Reason::QuorumHealthy);
    EXPECT_EQ(d.bid, 108498);
    EXPECT_EQ(d.ask, 108502);
    EXPECT_EQ(d.valid_until, at_ms(200));
    EXPECT_EQ(sources_of(d), (std::vector<SourceIndex>{0, 1, 2}));
    EXPECT_TRUE(d.excluded.empty());
    EXPECT_EQ(d.fresh_count, 3u);
    EXPECT_EQ(d.contributors[1].sequence, 11u);
    EXPECT_EQ(d.contributors[1].session_id, "b-0001");
}

TEST_F(QuorumTest, UniquePairIsDegradedAndOutlierIsNamed) {
    put(0, 108498, 108502);
    put(1, 108499, 108503);
    put(2, 108698, 108702);
    auto d = eval();
    EXPECT_EQ(d.status, Status::Degraded);
    EXPECT_EQ(d.reason, Reason::QuorumDegraded);
    EXPECT_EQ(sources_of(d), (std::vector<SourceIndex>{0, 1}));
    ASSERT_EQ(d.excluded.size(), 1u);
    EXPECT_EQ(d.excluded[0], (Exclusion{2, Reason::OutlierRelativeToQuorum}));
}

TEST_F(QuorumTest, TwoFreshAgreeingIsDegraded) {
    put(0, 108498, 108502);
    put(1, 108498, 108502);
    auto d = eval();
    EXPECT_EQ(d.status, Status::Degraded);
    ASSERT_EQ(d.excluded.size(), 1u);
    EXPECT_EQ(d.excluded[0], (Exclusion{2, Reason::SourceStale}));
}

TEST_F(QuorumTest, TwoMemberMeanRoundsOutward) {
    put(0, 108497, 108502);
    put(1, 108498, 108503);
    auto d = eval();
    EXPECT_EQ(d.bid, 108497);
    EXPECT_EQ(d.ask, 108503);
}

TEST_F(QuorumTest, ChainIsAmbiguous) {
    put(0, 100000 - 2, 100000 + 2);
    put(1, 100025 - 2, 100025 + 2);
    put(2, 100050 - 2, 100050 + 2);
    auto d = eval();
    EXPECT_EQ(d.status, Status::Unavailable);
    EXPECT_EQ(d.reason, Reason::AmbiguousQuorum);
    EXPECT_TRUE(d.contributors.empty());
    for (const auto& e : d.excluded) {
        EXPECT_EQ(e.reason, Reason::FreshNotSelected);
    }
}

TEST_F(QuorumTest, NoPairAgrees) {
    put(0, 100000, 100004);
    put(1, 101000, 101004);
    put(2, 102000, 102004);
    EXPECT_EQ(eval().reason, Reason::NoAgreeingQuorum);
}

TEST_F(QuorumTest, SingleCandidateIsInsufficient) {
    put(0, 108498, 108502);
    auto d = eval();
    EXPECT_EQ(d.reason, Reason::InsufficientCandidates);
    EXPECT_EQ(d.fresh_count, 1u);
    ASSERT_EQ(d.excluded.size(), 3u);
    EXPECT_EQ(d.excluded[0].reason, Reason::FreshNotSelected);
    EXPECT_EQ(d.excluded[1].reason, Reason::SourceStale);
}

TEST_F(QuorumTest, NoCandidates) {
    EXPECT_EQ(eval().reason, Reason::InsufficientCandidates);
    EXPECT_EQ(eval().fresh_count, 0u);
}

TEST_F(QuorumTest, AgreementBoundaryIsInclusive) {
    put(0, 99998, 100002);
    put(1, 100028, 100032);
    EXPECT_EQ(eval().status, Status::Degraded);
    put(1, 100029, 100033);
    EXPECT_EQ(eval().reason, Reason::NoAgreeingQuorum);
}

TEST_F(QuorumTest, CorrelatedErrorWinsAgainstHonestSource) {
    put(0, 108823, 108827);
    put(1, 108824, 108828);
    put(2, 108498, 108502);
    auto d = eval();
    EXPECT_EQ(d.status, Status::Degraded);
    EXPECT_EQ(sources_of(d), (std::vector<SourceIndex>{0, 1}));
    EXPECT_EQ(d.excluded[0], (Exclusion{2, Reason::OutlierRelativeToQuorum}));
}

TEST_F(QuorumTest, InvalidConsolidationFailsClosed) {
    put(0, 108498, 108502);
    put(1, 108503, 108503);
    EXPECT_EQ(eval().status, Status::Degraded);
    for (SourceIndex s : {0u, 1u}) {
        storage[s].quote.bid = 108600;
        storage[s].quote.ask = 108500;
    }
    auto d = eval();
    EXPECT_EQ(d.reason, Reason::InternalError);
    EXPECT_FALSE(d.available());
}

TEST_F(QuorumTest, PermutingSourcesGivesSameDecision) {
    std::mt19937_64 rng(11);
    std::uniform_int_distribution<std::int64_t> mid(99'950, 100'050);
    std::uniform_int_distribution<std::int64_t> half(0, 10);
    for (int trial = 0; trial < 2000; ++trial) {
        std::array<std::pair<std::int64_t, std::int64_t>, 3> quotes;
        for (auto& q : quotes) {
            auto m = mid(rng);
            auto h = half(rng);
            q = {m - h, m + h};
        }
        std::array<int, 3> perm{0, 1, 2};
        std::optional<SpotDecision> first;
        do {
            Board t;
            for (SourceIndex s = 0; s < 3; ++s) {
                t.put(s, quotes[perm[s]].first, quotes[perm[s]].second);
            }
            auto d = t.eval();
            if (!first) {
                first = d;
            } else {
                ASSERT_EQ(d.status, first->status);
                ASSERT_EQ(d.reason, first->reason);
                ASSERT_EQ(d.bid, first->bid);
                ASSERT_EQ(d.ask, first->ask);
                ASSERT_EQ(d.contributors.size(), first->contributors.size());
            }
            if (d.available()) {
                ASSERT_GE(d.contributors.size(), 2u);
                ASSERT_LE(d.bid, d.ask);
                ASSERT_TRUE(spread_within_bps(d.bid, d.ask, eurusd().max_spread_bps));
                for (std::size_t i = 0; i < d.contributors.size(); ++i) {
                    for (std::size_t j = i + 1; j < d.contributors.size(); ++j) {
                        ASSERT_TRUE(
                            mids_within_bps(t.storage[d.contributors[i].source].quote.twice_mid(),
                                            t.storage[d.contributors[j].source].quote.twice_mid(),
                                            eurusd().agreement_bps));
                    }
                }
            }
        } while (std::next_permutation(perm.begin(), perm.end()));
    }
}

TEST_F(QuorumTest, ValidatedSingleFeedUsesOnlyFirstSource) {
    put(1, 108498, 108502);
    put(2, 108498, 108502);
    EXPECT_FALSE(evaluate_single_source(set, eurusd(), false).available());
    put(0, 108600, 108604);
    auto d = evaluate_single_source(set, eurusd(), false);
    EXPECT_EQ(d.status, Status::Degraded);
    EXPECT_EQ(d.reason, Reason::SingleSourceSelected);
    EXPECT_EQ(d.bid, 108600);
    EXPECT_EQ(d.excluded[0], (Exclusion{1, Reason::FreshNotSelected}));
}

TEST_F(QuorumTest, PriorityFailoverTakesFirstFresh) {
    put(2, 108498, 108502);
    auto d = evaluate_single_source(set, eurusd(), true);
    ASSERT_TRUE(d.available());
    EXPECT_EQ(d.contributors[0].source, 2u);
}

TEST(SpotPolicyNames, RoundTrip) {
    for (auto p : {SpotPolicy::StrictQuorum, SpotPolicy::ValidatedSingleFeed,
                   SpotPolicy::PriorityFailover}) {
        EXPECT_EQ(spot_policy_from_string(to_string(p)), p);
    }
    EXPECT_FALSE(spot_policy_from_string("magic"));
}
