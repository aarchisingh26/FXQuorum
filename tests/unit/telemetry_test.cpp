#include "fxquorum/engine/engine.hpp"
#include "fxquorum/feed/decoder.hpp"
#include "fxquorum/telemetry/audit.hpp"
#include "fxquorum/telemetry/metrics.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sstream>

using namespace fxq;
using namespace fxq::test;

namespace {

void drive(Engine& engine, std::int64_t until_ms, std::initializer_list<SourceIndex> sources,
           std::array<std::uint64_t, kSourceCount>& seq, std::int64_t from_ms = 0) {
    for (std::int64_t ms = from_ms; ms <= until_ms; ms += 50) {
        for (auto s : sources) {
            engine.apply(QuoteReceived{quote(s, ++seq[s], ms, 108498, 108502)}, at_ms(ms));
        }
        engine.apply(ExpiryTick{at_ms(ms)}, at_ms(ms));
    }
}

bool has_line(const std::string& text, const std::string& line) {
    std::istringstream in(text);
    std::string l;
    while (std::getline(in, l)) {
        if (l == line) {
            return true;
        }
    }
    return false;
}

}

TEST(Metrics, ReflectsEngineState) {
    Metrics metrics(default_config());
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "m", store, &metrics);
    std::array<std::uint64_t, kSourceCount> seq{};
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    drive(engine, 200, {0, 1, 2}, seq);
    ScrapeInputs in;
    in.bundle = store.load();
    in.now = at_ms(200);
    in.queue_depth = 7;
    auto text = metrics.scrape(in);
    EXPECT_TRUE(has_line(text, R"(fxq_pair_status{pair="EUR/USD",status="HEALTHY"} 1)")) << text;
    EXPECT_TRUE(has_line(text, R"(fxq_quorum_size{pair="EUR/USD"} 3)"));
    EXPECT_TRUE(has_line(text, R"(fxq_pair_available{pair="USD/JPY"} 0)"));
    EXPECT_TRUE(has_line(text, R"(fxq_provider_eligible{pair="EUR/USD",source="feed-b"} 1)"));
    EXPECT_TRUE(has_line(text, "fxq_queue_depth 7"));
    EXPECT_TRUE(has_line(
        text,
        R"(fxq_quote_validation_total{outcome="accepted",pair="EUR/USD",reason="ACCEPTED",source="feed-a"} 5)"));
    EXPECT_NE(text.find("fxq_event_processing_seconds_bucket{kind=\"quote\",le=\"1e-05\"}"),
              std::string::npos);

    drive(engine, 600, {0, 1}, seq, 250);
    in.bundle = store.load();
    in.now = at_ms(600);
    text = metrics.scrape(in);
    EXPECT_TRUE(has_line(text, R"(fxq_pair_status{pair="EUR/USD",status="DEGRADED"} 1)"));
    EXPECT_TRUE(has_line(text, R"(fxq_provider_eligible{pair="EUR/USD",source="feed-c"} 0)"));
    EXPECT_NE(
        text.find(
            R"(fxq_quorum_decisions_total{pair="EUR/USD",reason="QUORUM_DEGRADED",status="DEGRADED"})"),
        std::string::npos);
}

TEST(Metrics, ExpiredSnapshotIsNotReportedAvailable) {
    Metrics metrics(default_config());
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "m", store, &metrics);
    std::array<std::uint64_t, kSourceCount> seq{};
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    drive(engine, 100, {0, 1, 2}, seq);
    ScrapeInputs in;
    in.bundle = store.load();
    in.now = at_ms(5'000);
    auto text = metrics.scrape(in);
    EXPECT_TRUE(has_line(text, R"(fxq_pair_available{pair="EUR/USD"} 0)"));
    EXPECT_TRUE(has_line(text, R"(fxq_pair_status{pair="EUR/USD",status="UNAVAILABLE"} 1)"));
}

TEST(Metrics, LabelCardinalityStaysBoundedUnderGarbage) {
    const auto& cfg = default_config();
    Metrics metrics(cfg);
    SnapshotStore store;
    Engine engine(cfg, SpotPolicy::StrictQuorum, "m", store, &metrics);
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    int base = 0;
    auto feed_garbage = [&](int rounds, int salt) {
        for (int n = 0; n < rounds; ++n) {
            int i = base + n;
            auto s = static_cast<SourceIndex>(i % 3);
            std::string frame = R"({"type":"quote","schema_version":1,"source_id":")" +
                                cfg.engine.sources[s] + R"(","session_id":"x)" +
                                std::to_string(i * 7919 + salt) +
                                R"(","pair":"EUR/USD","sequence":)" + std::to_string(i + 1) +
                                R"(,"source_timestamp":"bad","bid":"1","ask":"2"})";
            auto decoded = decode_quote(frame, s, at_ms(i), cfg);
            if (auto* r = std::get_if<QuoteRejected>(&decoded)) {
                engine.apply(*r, at_ms(i));
            }
            metrics.on_ingress(s, i % 2 ? "quote" : std::string("junk-") + std::to_string(i));
            metrics.on_request("other", 400 + static_cast<unsigned>(i % 100), Nanos{1000});
            engine.apply(QuoteReceived{quote(s, static_cast<std::uint64_t>(i + 1), i, 108498 + i,
                                             108502 + i)},
                         at_ms(i));
        }
        base += rounds;
    };
    feed_garbage(200, 1);
    ScrapeInputs in;
    in.bundle = store.load();
    in.now = at_ms(200);
    metrics.scrape(in);
    auto after_small = metrics.series_count();
    feed_garbage(5'000, 99);
    in.bundle = store.load();
    in.now = at_ms(base);
    metrics.scrape(in);
    EXPECT_EQ(metrics.series_count(), after_small);
    EXPECT_LT(metrics.series_count(), 500u);
}

TEST(Metrics, ObservingDoesNotChangeDecisions) {
    Metrics metrics(default_config());
    std::ostringstream sink;
    Logger logger(sink);
    AuditLog audit(default_config(), logger);
    ObserverList both;
    both.add(&metrics);
    both.add(&audit);
    SnapshotStore plain_store, observed_store;
    Engine plain(default_config(), SpotPolicy::StrictQuorum, "x", plain_store);
    Engine observed(default_config(), SpotPolicy::StrictQuorum, "x", observed_store, &both);
    std::array<std::uint64_t, kSourceCount> a{}, b{};
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        plain.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
        observed.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    drive(plain, 500, {0, 1, 2}, a);
    drive(observed, 500, {0, 1, 2}, b);
    drive(plain, 1'000, {0}, a, 550);
    drive(observed, 1'000, {0}, b, 550);
    auto p = plain_store.load();
    auto o = observed_store.load();
    ASSERT_EQ(p->revision, o->revision);
    for (std::size_t i = 0; i < p->pairs.size(); ++i) {
        EXPECT_EQ(p->pairs[i].spot, o->pairs[i].spot);
        EXPECT_EQ(p->pairs[i].version, o->pairs[i].version);
    }
}

TEST(Logger, WritesJsonLinesAndCountsDrops) {
    std::ostringstream sink;
    {
        Logger logger(sink, 64);
        for (int i = 0; i < 1000; ++i) {
            logger.log(LogLevel::Info, "tick", {{"i", i}});
        }
        logger.log(LogLevel::Debug, "hidden");
        logger.flush();
        EXPECT_EQ(logger.written() + logger.dropped(), 1000u);
    }
    std::istringstream in(sink.str());
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        auto j = nlohmann::json::parse(line);
        EXPECT_EQ(j["event"], "tick");
        EXPECT_EQ(j["level"], "INFO");
        EXPECT_TRUE(j.contains("ts"));
        ++n;
    }
    EXPECT_GT(n, 0);
    EXPECT_EQ(sink.str().find("hidden"), std::string::npos);
}

TEST(AuditLog, RecordsTransitionsAndProviderChanges) {
    std::ostringstream sink;
    {
        Logger logger(sink);
        AuditLog audit(default_config(), logger);
        SnapshotStore store;
        Engine engine(default_config(), SpotPolicy::StrictQuorum, "a", store, &audit);
        std::array<std::uint64_t, kSourceCount> seq{};
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
        }
        drive(engine, 200, {0, 1, 2}, seq);
        engine.apply(SourceDisconnected{2, session_for(2), at_ms(210), "t"}, at_ms(210));
        logger.flush();
    }
    auto text = sink.str();
    EXPECT_NE(
        text.find(
            R"("event":"quorum_state_transition","pair":"EUR/USD","from":"DEGRADED","to":"HEALTHY")"),
        std::string::npos)
        << text;
    EXPECT_NE(text.find(R"("from":"HEALTHY","to":"DEGRADED","reason":"QUORUM_DEGRADED")"),
              std::string::npos);
    EXPECT_NE(
        text.find(
            R"("event":"provider_state_change","source":"feed-c","pair":"EUR/USD","from":"ACTIVE","to":"DISCONNECTED")"),
        std::string::npos);
}

TEST(Metrics, LoneLiveSourceStaysEligibleWhilePairUnavailable) {
    Metrics metrics(default_config());
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "m", store, &metrics);
    std::array<std::uint64_t, kSourceCount> seq{};
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
    }
    drive(engine, 200, {0, 1, 2}, seq);
    engine.apply(SourceDisconnected{1, session_for(1), at_ms(220), "t"}, at_ms(220));
    engine.apply(SourceDisconnected{2, session_for(2), at_ms(230), "t"}, at_ms(230));
    drive(engine, 5'000, {0}, seq, 250);

    auto bundle = store.load();
    EXPECT_FALSE(bundle->pairs[0].spot.available());
    ASSERT_TRUE(bundle->providers[0].last_received_at.has_value());
    EXPECT_GE(*bundle->providers[0].last_received_at, at_ms(3'950));

    ScrapeInputs in;
    in.bundle = bundle;
    in.now = at_ms(5'000);
    auto text = metrics.scrape(in);
    EXPECT_TRUE(has_line(text, R"(fxq_pair_available{pair="EUR/USD"} 0)"));
    EXPECT_TRUE(has_line(text, R"(fxq_provider_eligible{pair="EUR/USD",source="feed-a"} 1)"))
        << text;
    EXPECT_TRUE(has_line(text, R"(fxq_provider_eligible{pair="EUR/USD",source="feed-b"} 0)"));
}

TEST(Engine, DiagnosticsRefreshDoesNotBumpPriceVersions) {
    SnapshotStore store;
    Engine engine(default_config(), SpotPolicy::StrictQuorum, "m", store);
    std::array<std::uint64_t, kSourceCount> seq{};
    engine.apply(SourceConnected{0, session_for(0), at_ms(0)}, at_ms(0));
    drive(engine, 500, {0}, seq);
    auto before = store.load();
    drive(engine, 3'000, {0}, seq, 550);
    auto after = store.load();
    EXPECT_GT(after->revision, before->revision);
    EXPECT_LE(after->revision - before->revision, 3u);
    for (std::size_t i = 0; i < after->pairs.size(); ++i) {
        EXPECT_EQ(after->pairs[i].version, before->pairs[i].version);
        EXPECT_EQ(after->pairs[i].forward_revision, before->pairs[i].forward_revision);
    }
}
