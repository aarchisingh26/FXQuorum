#include "fxquorum/engine/bounded_queue.hpp"
#include "fxquorum/engine/runner.hpp"
#include "fxquorum/feed/live_feed.hpp"
#include "test_support.hpp"

#include <atomic>
#include <gtest/gtest.h>
#include <thread>

using namespace fxq;
using namespace fxq::test;
using namespace std::chrono_literals;

namespace {

template <class Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 5s) {
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

}

TEST(BoundedQueue, FullAndEmptyTransitions) {
    BoundedQueue<int> q(2);
    EXPECT_TRUE(q.try_push(1));
    EXPECT_TRUE(q.try_push(2));
    EXPECT_FALSE(q.try_push(3));
    EXPECT_EQ(q.size(), 2u);
    std::vector<int> out;
    std::stop_source ss;
    EXPECT_EQ(q.pop_batch(out, 10, 1ms, ss.get_token()), 2u);
    EXPECT_EQ(out, (std::vector<int>{1, 2}));
    EXPECT_EQ(q.pop_batch(out, 10, 1ms, ss.get_token()), 0u);
    EXPECT_TRUE(q.try_push(4));
}

TEST(BoundedQueue, BatchIsBounded) {
    BoundedQueue<int> q(10);
    for (int i = 0; i < 10; ++i) {
        q.try_push(i);
    }
    std::vector<int> out;
    std::stop_source ss;
    EXPECT_EQ(q.pop_batch(out, 4, 1ms, ss.get_token()), 4u);
    EXPECT_EQ(q.size(), 6u);
}

TEST(BoundedQueue, BlockedProducerWakesWhenSpaceFrees) {
    BoundedQueue<int> q(1);
    q.try_push(1);
    std::atomic<bool> pushed{false};
    std::jthread producer([&](std::stop_token st) { pushed = q.push_for(2, 5s, st); });
    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(pushed);
    std::vector<int> out;
    std::stop_source ss;
    q.pop_batch(out, 1, 1ms, ss.get_token());
    producer.join();
    EXPECT_TRUE(pushed);
}

TEST(BoundedQueue, ProducerTimesOutAndStopInterrupts) {
    BoundedQueue<int> q(1);
    q.try_push(1);
    std::stop_source ss;
    EXPECT_FALSE(q.push_for(2, 10ms, ss.get_token()));
    std::atomic<bool> done{false};
    std::jthread producer([&](std::stop_token st) {
        q.push_for(3, 60s, st);
        done = true;
    });
    std::this_thread::sleep_for(10ms);
    producer.request_stop();
    producer.join();
    EXPECT_TRUE(done);
}

TEST(BoundedQueue, CloseWakesConsumer) {
    BoundedQueue<int> q(4);
    std::atomic<bool> returned{false};
    std::jthread consumer([&](std::stop_token st) {
        std::vector<int> out;
        q.pop_batch(out, 4, 60s, st);
        returned = true;
    });
    std::this_thread::sleep_for(10ms);
    q.close();
    consumer.join();
    EXPECT_TRUE(returned);
    EXPECT_FALSE(q.try_push(1));
}

TEST(EngineRunner, TicksWithoutInputAndShutsDown) {
    ManualClock clock(origin());
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "t", store);
    EngineRunner runner(engine, clock, 64, 5ms);
    runner.start();
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        ASSERT_TRUE(runner.submit(SourceConnected{s, session_for(s), clock.now()}));
    }
    for (std::uint64_t i = 1; i <= 3; ++i) {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            ASSERT_TRUE(runner.submit(QuoteReceived{quote(s, i, 0, 108498, 108502)}));
        }
    }
    ASSERT_TRUE(eventually([&] { return store.load()->pairs[0].spot.status == Status::Healthy; }));
    clock.advance(400ms);
    ASSERT_TRUE(eventually([&] { return !store.load()->pairs[0].spot.available(); }));
    EXPECT_EQ(store.load()->pairs[0].spot.excluded[0].reason, Reason::SourceStale);
    EXPECT_TRUE(eventually([&] { return runner.heartbeat() >= origin() + 400ms; }));
    runner.stop();
    EXPECT_FALSE(runner.running());
}

class WithdrawalDepth final : public EngineObserver {
public:
    const EngineRunner* runner = nullptr;
    std::atomic<std::int64_t> depth{-1};

    void on_transition(PairIndex pair, Status, const PairSnapshot& now) override {
        if (runner != nullptr && pair == 0 && now.spot.status == Status::Unavailable &&
            depth.load() < 0) {
            depth.store(static_cast<std::int64_t>(runner->queue_depth()));
        }
    }
};

TEST(EngineRunner, ExpiryIsNotStarvedByBursts) {
    ManualClock clock(origin());
    SnapshotStore store;
    WithdrawalDepth withdrawal;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "t", store, &withdrawal);
    EngineRunner runner(engine, clock, 100'000, 5ms, 64);
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        runner.submit(SourceConnected{s, session_for(s), clock.now()});
    }
    for (std::uint64_t i = 1; i <= 3; ++i) {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            runner.submit(QuoteReceived{quote(s, i, 0, 108498, 108502)});
        }
    }
    runner.start();
    ASSERT_TRUE(eventually([&] { return store.load()->pairs[0].spot.available(); }));
    runner.stop();

    EngineRunner flood(engine, clock, 100'000, 1ms, 64);
    for (int i = 0; i < 50'000; ++i) {
        flood.submit(QuoteReceived{quote(0, 2, 0, 108498, 108502)});
    }
    withdrawal.runner = &flood;
    clock.advance(400ms);
    flood.start();
    ASSERT_TRUE(eventually([&] { return !store.load()->pairs[0].spot.available(); }));
    EXPECT_GT(withdrawal.depth.load(), 40'000);
    flood.stop();
}

TEST(EngineRunner, OverloadIsCounted) {
    ManualClock clock(origin());
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "t", store);
    EngineRunner runner(engine, clock, 16, 5ms);
    int accepted = 0;
    for (int i = 0; i < 20; ++i) {
        accepted += runner.submit(ExpiryTick{clock.now()}) ? 1 : 0;
    }
    EXPECT_EQ(accepted, 16);
    EXPECT_EQ(runner.overloads(), 4u);
}

TEST(EngineRunner, ConcurrentReadersSeeCoherentBundles) {
    SystemClock clock;
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "t", store);
    EngineRunner runner(engine, clock, 4096, 5ms);
    LiveFeeds feeds(default_config(), runner, clock, 1);
    runner.start();
    feeds.start();
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::vector<std::jthread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            std::uint64_t last = 0;
            while (!stop.load()) {
                auto b = store.load();
                if (b->revision < last || b->pairs.size() != 3) {
                    ++bad;
                }
                last = b->revision;
                for (const auto& ps : b->pairs) {
                    if (ps.spot.available() &&
                        (ps.spot.bid > ps.spot.ask || ps.spot.contributors.size() < 2)) {
                        ++bad;
                    }
                }
            }
        });
    }
    EXPECT_TRUE(eventually([&] {
        auto b = store.load();
        return b->pairs[0].spot.status == Status::Healthy &&
               b->pairs[2].spot.status == Status::Healthy;
    }));
    feeds.set_frozen(2, true);
    EXPECT_TRUE(eventually([&] { return store.load()->pairs[0].spot.status == Status::Degraded; }));
    feeds.set_connected(1, false);
    EXPECT_TRUE(eventually([&] { return !store.load()->pairs[0].spot.available(); }));
    feeds.set_frozen(2, false);
    feeds.set_connected(1, true);
    EXPECT_TRUE(eventually([&] { return store.load()->pairs[0].spot.status == Status::Healthy; }));
    stop = true;
    readers.clear();
    feeds.stop();
    runner.stop();
    EXPECT_EQ(bad.load(), 0);
    EXPECT_EQ(runner.overloads(), 0u);
}
