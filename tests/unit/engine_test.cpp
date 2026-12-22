#include "fxquorum/engine/engine.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace fxq;
using namespace fxq::test;

namespace {

class RecordingObserver : public EngineObserver {
public:
    std::vector<std::pair<Status, Status>> transitions;
    int publishes = 0;
    int decisions = 0;

    void on_transition(PairIndex, Status from, const PairSnapshot& ps) override {
        transitions.emplace_back(from, ps.spot.status);
    }
    void on_publish(const std::shared_ptr<const SnapshotBundle>&) override { ++publishes; }
    void on_decision(PairIndex, const SpotDecision&) override { ++decisions; }
};

class EngineTest : public ::testing::Test {
protected:
    SnapshotStore store;
    RecordingObserver observer;
    Engine engine{default_config(), SpotPolicy::StrictQuorum, "test", store, &observer};
    std::array<std::uint64_t, kSourceCount> seq{};

    void connect_all(std::int64_t ms = 0) {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine.apply(SourceConnected{s, session_for(s), at_ms(ms)}, at_ms(ms));
        }
    }

    void send(SourceIndex s, std::int64_t ms, std::int64_t bid = 108498, std::int64_t ask = 108502,
              PairIndex pair = 0) {
        engine.apply(QuoteReceived{quote(s, ++seq[s], ms, bid, ask, pair)}, at_ms(ms));
    }

    void round(std::int64_t ms, std::initializer_list<SourceIndex> sources = {0, 1, 2}) {
        for (auto s : sources) {
            send(s, ms);
        }
    }

    const PairSnapshot& eur() const { return store.load()->pairs[0]; }
};

}

TEST_F(EngineTest, PublishesInitialUnavailableBundle) {
    auto b = store.load();
    ASSERT_TRUE(b);
    EXPECT_EQ(b->revision, 1u);
    EXPECT_EQ(b->pairs.size(), 3u);
    EXPECT_EQ(b->policy, "strict_quorum_v1");
    EXPECT_EQ(b->engine_instance_id, "test");
    for (const auto& ps : b->pairs) {
        EXPECT_EQ(ps.spot.status, Status::Unavailable);
        EXPECT_EQ(ps.spot.reason, Reason::InsufficientCandidates);
    }
    EXPECT_EQ(b->providers.size(), 9u);
}

TEST_F(EngineTest, RecoveringToHealthyToDegradedToUnavailable) {
    connect_all();
    round(0);
    round(50);
    EXPECT_EQ(eur().spot.status, Status::Unavailable);
    round(100);
    EXPECT_EQ(eur().spot.status, Status::Healthy);
    EXPECT_EQ(eur().spot.contributors.size(), 3u);

    round(150, {0, 1});
    round(200, {0, 1});
    round(250, {0, 1});
    round(300, {0, 1});
    engine.apply(ExpiryTick{at_ms(350)}, at_ms(350));
    EXPECT_EQ(eur().spot.status, Status::Degraded);
    ASSERT_EQ(eur().spot.excluded.size(), 1u);
    EXPECT_EQ(eur().spot.excluded[0], (Exclusion{2, Reason::SourceStale}));

    round(350, {0});
    round(400, {0});
    round(450, {0});
    round(500, {0});
    engine.apply(ExpiryTick{at_ms(550)}, at_ms(550));
    EXPECT_EQ(eur().spot.status, Status::Unavailable);
    EXPECT_EQ(eur().spot.reason, Reason::InsufficientCandidates);
    EXPECT_EQ(eur().spot.fresh_count, 1u);

    std::vector<std::pair<Status, Status>> expected{{Status::Unavailable, Status::Degraded},
                                                    {Status::Degraded, Status::Healthy},
                                                    {Status::Healthy, Status::Degraded},
                                                    {Status::Degraded, Status::Unavailable}};
    EXPECT_EQ(observer.transitions, expected);
}

TEST_F(EngineTest, TickWithoutMessagesWithdrawsPrice) {
    connect_all();
    round(0);
    round(50);
    round(100);
    ASSERT_TRUE(eur().spot.available());
    EXPECT_EQ(eur().spot.valid_until, at_ms(350));
    engine.apply(ExpiryTick{at_ms(349)}, at_ms(349));
    EXPECT_TRUE(eur().spot.available());
    engine.apply(ExpiryTick{at_ms(350)}, at_ms(350));
    EXPECT_FALSE(eur().spot.available());
    for (const auto& e : eur().spot.excluded) {
        EXPECT_EQ(e.reason, Reason::SourceStale);
    }
}

TEST_F(EngineTest, VersionChangesOnlyWithSemantics) {
    connect_all();
    round(0);
    round(50);
    round(100);
    auto v = eur().version;
    auto rev = store.load()->revision;
    engine.apply(ExpiryTick{at_ms(110)}, at_ms(110));
    engine.apply(ExpiryTick{at_ms(120)}, at_ms(120));
    EXPECT_EQ(eur().version, v);
    EXPECT_EQ(store.load()->revision, rev);
    send(0, 150);
    EXPECT_GT(eur().version, v);
}

TEST_F(EngineTest, DuplicateDoesNotRepublish) {
    connect_all();
    round(0);
    round(50);
    round(100);
    auto rev = store.load()->revision;
    engine.apply(QuoteReceived{quote(0, seq[0], 120, 108498, 108502)}, at_ms(120));
    EXPECT_EQ(store.load()->revision, rev);
}

TEST_F(EngineTest, OldBundlesStayImmutable) {
    connect_all();
    round(0);
    round(50);
    round(100);
    auto held = store.load();
    auto held_version = held->pairs[0].version;
    auto held_status = held->pairs[0].spot.status;
    engine.apply(SourceDisconnected{0, session_for(0), at_ms(110), "test"}, at_ms(110));
    engine.apply(SourceDisconnected{1, session_for(1), at_ms(110), "test"}, at_ms(110));
    EXPECT_EQ(held->pairs[0].version, held_version);
    EXPECT_EQ(held->pairs[0].spot.status, held_status);
    EXPECT_FALSE(eur().spot.available());
    EXPECT_NE(store.load(), held);
}

TEST_F(EngineTest, DisconnectExcludesImmediately) {
    connect_all();
    round(0);
    round(50);
    round(100);
    engine.apply(SourceDisconnected{2, session_for(2), at_ms(110), "test"}, at_ms(110));
    EXPECT_EQ(eur().spot.status, Status::Degraded);
    EXPECT_EQ(eur().spot.excluded[0], (Exclusion{2, Reason::SourceDisconnected}));
    const auto& diag = store.load()->providers[2 * 3 + 0];
    EXPECT_EQ(diag.source, 2u);
    EXPECT_FALSE(diag.connected);
    EXPECT_EQ(diag.state, ProviderState::Disconnected);
}

TEST_F(EngineTest, PairsDoNotInterfere) {
    connect_all();
    round(0);
    round(50);
    round(100);
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(QuoteReceived{quote(s, 1, 110, 134998, 135002, 1)}, at_ms(110));
    }
    EXPECT_EQ(eur().spot.status, Status::Healthy);
    EXPECT_EQ(store.load()->pairs[1].spot.status, Status::Unavailable);
}

TEST_F(EngineTest, QueuedQuoteTooOldIsRejected) {
    connect_all();
    auto q = quote(0, 1, 0, 108498, 108502);
    engine.apply(QuoteReceived{q}, at_ms(150));
    EXPECT_EQ(store.load()->providers[0].reason, Reason::IngressQueueStale);
}
