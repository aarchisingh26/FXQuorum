#include "fxquorum/api/router.hpp"
#include "fxquorum/api/sse.hpp"
#include "fxquorum/engine/engine.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace fxq;
using namespace fxq::test;
using nlohmann::json;

namespace {

class ApiTest : public ::testing::Test {
protected:
    ManualClock clock{origin()};
    SnapshotStore store;
    Engine engine{default_config(), SpotPolicy::StrictQuorum, "api-test", store};
    ApiCounters counters;
    Timestamp beat = origin();
    ApiContext ctx{default_config(),
                   store,
                   clock,
                   [] { return true; },
                   [this] { return beat; },
                   std::chrono::seconds(1),
                   [] { return std::string("fxq_up 1\n"); },
                   &counters};
    std::array<std::uint64_t, kSourceCount> seq{};

    void make_healthy(std::int64_t until_ms = 100) {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine.apply(SourceConnected{s, session_for(s), at_ms(0)}, at_ms(0));
        }
        for (std::int64_t ms = 0; ms <= until_ms; ms += 50) {
            for (SourceIndex s = 0; s < kSourceCount; ++s) {
                engine.apply(QuoteReceived{quote(s, ++seq[s], ms, 108498, 108502)}, at_ms(ms));
            }
        }
        RateSnapshot r{
            1,
            at_ms(until_ms),
            {{"CAD", 3'000'000}, {"EUR", 2'500'000}, {"JPY", 500'000}, {"USD", 4'000'000}}};
        engine.apply(RateReceived{r, at_ms(until_ms)}, at_ms(until_ms));
        clock.set(at_ms(until_ms));
    }

    json get(std::string_view target, unsigned expected = 200) {
        auto r = route_request(ctx, "GET", target);
        EXPECT_EQ(r.status, expected) << target << " " << r.body;
        EXPECT_TRUE(r.no_store);
        return json::parse(r.body);
    }
};

}

TEST_F(ApiTest, UnavailableQuoteIsHttp200WithNulls) {
    auto j = get("/v1/quotes/EUR/USD");
    EXPECT_EQ(j["status"], "UNAVAILABLE");
    EXPECT_EQ(j["available"], false);
    for (const char* k : {"bid", "ask", "mid", "spread_bps", "valid_until"}) {
        EXPECT_TRUE(j[k].is_null()) << k;
    }
    EXPECT_EQ(j["reason"], "INSUFFICIENT_CANDIDATES");
    EXPECT_EQ(j["quorum_size"], 0);
    EXPECT_EQ(j["excluded"].size(), 3u);
}

TEST_F(ApiTest, HealthyQuoteMatchesContract) {
    make_healthy();
    auto j = get("/v1/quotes/EUR/USD");
    EXPECT_EQ(j["schema_version"], 1);
    EXPECT_EQ(j["instrument"], "EUR/USD");
    EXPECT_EQ(j["pricing_type"], "indicative_spot");
    EXPECT_EQ(j["status"], "HEALTHY");
    EXPECT_EQ(j["bid"], "1.08498");
    EXPECT_EQ(j["ask"], "1.08502");
    EXPECT_EQ(j["mid"], "1.08500");
    EXPECT_DOUBLE_EQ(j["spread_bps"].get<double>(), 0.3687);
    EXPECT_EQ(j["engine_instance_id"], "api-test");
    EXPECT_EQ(j["valid_until"], "2026-01-01T12:00:00.350Z");
    EXPECT_EQ(j["configured_source_count"], 3);
    EXPECT_EQ(j["quorum_size"], 3);
    ASSERT_EQ(j["contributors"].size(), 3u);
    EXPECT_EQ(j["contributors"][0]["source_id"], "feed-a");
    EXPECT_EQ(j["contributors"][0]["session_id"], "a-0001");
    EXPECT_EQ(j["contributors"][0]["sequence"], 3);
    EXPECT_EQ(j["policy"], "strict_quorum_v1");
    EXPECT_EQ(j["reason"], "QUORUM_HEALTHY");
}

TEST_F(ApiTest, ExpiredSnapshotBecomesUnavailableView) {
    make_healthy();
    auto version = get("/v1/quotes/EUR/USD")["version"];
    clock.set(at_ms(350));
    auto j = get("/v1/quotes/EUR/USD");
    EXPECT_EQ(j["available"], false);
    EXPECT_EQ(j["status"], "UNAVAILABLE");
    EXPECT_EQ(j["reason"], "SNAPSHOT_EXPIRED");
    EXPECT_EQ(j["expired_view"], true);
    EXPECT_TRUE(j["bid"].is_null());
    EXPECT_EQ(j["version"], version);
    EXPECT_EQ(j["contributors"].size(), 0u);
    EXPECT_EQ(j["excluded"][0]["reason"], "SNAPSHOT_EXPIRED");
    EXPECT_EQ(counters.expired_spot_reads.load(), 1u);
    EXPECT_TRUE(store.load()->pairs[0].spot.available());

    auto f = get("/v1/forwards/EUR/USD?days=90");
    EXPECT_EQ(f["available"], false);
    EXPECT_EQ(f["reason"], "SNAPSHOT_EXPIRED");
    EXPECT_EQ(counters.expired_forward_reads.load(), 1u);
}

TEST_F(ApiTest, ForwardContract) {
    make_healthy();
    auto j = get("/v1/forwards/EUR/USD?days=90");
    EXPECT_EQ(j["pricing_type"], "theoretical_fx_forward");
    EXPECT_EQ(j["model"], "simple_cip_act365f_v1");
    EXPECT_EQ(j["maturity_days"], 90);
    EXPECT_EQ(j["bid"], "1.08896");
    EXPECT_EQ(j["ask"], "1.08901");
    EXPECT_EQ(j["mid"], "1.08899");
    EXPECT_EQ(j["forward_points_pips"], "39.884");
    EXPECT_EQ(j["rate_version"], 1);
    EXPECT_EQ(j["spot_version"], store.load()->pairs[0].version);
    EXPECT_EQ(j["reason"], "THEORETICAL_PRICE_AVAILABLE");
}

TEST_F(ApiTest, NonConfiguredTenorIsComputedOnDemand) {
    make_healthy();
    auto j = get("/v1/forwards/EUR/USD?days=45");
    EXPECT_EQ(j["available"], true);
    EXPECT_EQ(j["maturity_days"], 45);
}

TEST_F(ApiTest, UnavailableForwardKeepsLineage) {
    auto j = get("/v1/forwards/EUR/USD?days=30");
    EXPECT_EQ(j["available"], false);
    EXPECT_EQ(j["reason"], "SPOT_UNAVAILABLE");
    EXPECT_TRUE(j["forward_points_pips"].is_null());
    EXPECT_TRUE(j["rate_version"].is_null());
    EXPECT_EQ(j["spot_version"], 0);
}

TEST_F(ApiTest, StatusCodes) {
    get("/v1/quotes/GBP/USD", 404);
    EXPECT_EQ(get("/v1/quotes/eur/usd", 400)["error"]["code"], "MALFORMED_PAIR");
    get("/v1/quotes/EURUSD", 400);
    get("/v1/quotes/EUR/USD/X", 400);
    EXPECT_EQ(get("/v1/forwards/EUR/USD", 400)["error"]["code"], "INVALID_MATURITY");
    for (const char* bad : {"days=0", "days=366", "days=abc", "days=9x", "days=", "days=-1"}) {
        get(std::string("/v1/forwards/EUR/USD?") + bad, 400);
    }
    get("/v1/nothing", 404);
    EXPECT_EQ(route_request(ctx, "POST", "/v1/pairs").status, 405u);
    EXPECT_EQ(route_request(ctx, "DELETE", "/v1/quotes/EUR/USD").status, 405u);
    get(std::string("/v1/quotes/") + std::string(600, 'A'), 400);
}

TEST_F(ApiTest, HealthAndReadiness) {
    EXPECT_EQ(get("/healthz")["status"], "ok");
    clock.advance(std::chrono::seconds(5));
    EXPECT_EQ(get("/healthz", 503)["status"], "stalled");
    auto ready = get("/readyz");
    EXPECT_EQ(ready["ready"], true);
    EXPECT_EQ(ready["pairs"]["EUR/USD"], "UNAVAILABLE");
    ctx.ready = [] {
        return false;
    };
    get("/readyz", 503);
}

TEST_F(ApiTest, PairsProvidersAndMetrics) {
    make_healthy();
    auto pairs = get("/v1/pairs");
    ASSERT_EQ(pairs["pairs"].size(), 3u);
    EXPECT_EQ(pairs["pairs"][0]["symbol"], "EUR/USD");
    EXPECT_EQ(pairs["pairs"][0]["status"], "HEALTHY");
    auto prov = get("/v1/providers");
    ASSERT_EQ(prov["providers"].size(), 9u);
    EXPECT_EQ(prov["providers"][0]["state"], "ACTIVE");
    EXPECT_EQ(prov["providers"][1]["state"], "RECOVERING");
    auto m = route_request(ctx, "GET", "/metrics");
    EXPECT_EQ(m.status, 200u);
    EXPECT_EQ(m.content_type.rfind("text/plain", 0), 0u);
}

TEST_F(ApiTest, SseSnapshotAndDeltas) {
    make_healthy();
    SseCursor cursor;
    auto full = sse_full_snapshot(default_config(), *store.load(), clock.now(), cursor);
    EXPECT_NE(full.find("event: quote\n"), std::string::npos);
    EXPECT_NE(full.find("id: api-test-"), std::string::npos);
    std::size_t quotes = 0, forwards = 0;
    for (std::size_t p = 0; (p = full.find("event: quote", p)) != std::string::npos; ++p) {
        ++quotes;
    }
    for (std::size_t p = 0; (p = full.find("event: forward", p)) != std::string::npos; ++p) {
        ++forwards;
    }
    EXPECT_EQ(quotes, 3u);
    EXPECT_EQ(forwards, 12u);
    EXPECT_TRUE(sse_delta(default_config(), *store.load(), clock.now(), cursor).empty());

    engine.apply(QuoteReceived{quote(0, ++seq[0], 150, 108499, 108503)}, at_ms(150));
    auto delta = sse_delta(default_config(), *store.load(), at_ms(150), cursor);
    EXPECT_NE(delta.find("EUR/USD"), std::string::npos);
    EXPECT_EQ(delta.find("\"instrument\":\"USD/JPY\""), std::string::npos);
}

TEST(RouteLabel, IsBounded) {
    EXPECT_EQ(route_label("/v1/quotes/EUR/USD"), "/v1/quotes");
    EXPECT_EQ(route_label("/v1/forwards/EUR/USD?days=7"), "/v1/forwards");
    EXPECT_EQ(route_label("/random/abc123"), "other");
    EXPECT_EQ(route_label("/healthz"), "/healthz");
}
