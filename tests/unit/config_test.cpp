#include "fxquorum/config/config.hpp"

#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sstream>

using namespace fxq;
using nlohmann::json;

namespace {

json default_json() {
    std::ifstream in(std::string(FXQ_SOURCE_DIR) + "/configs/default.json");
    return json::parse(in);
}

void expect_rejected(const json& j, const std::string& fragment) {
    try {
        parse_config(j.dump());
        FAIL() << "expected rejection containing '" << fragment << "'";
    } catch (const ConfigError& e) {
        EXPECT_NE(std::string(e.what()).find(fragment), std::string::npos) << e.what();
    }
}

}

TEST(Config, LoadsDefaultFile) {
    auto c = load_config(std::string(FXQ_SOURCE_DIR) + "/configs/default.json");
    ASSERT_EQ(c.engine.sources.size(), 3u);
    EXPECT_EQ(c.engine.sources[0], "feed-a");
    EXPECT_EQ(c.engine.min_quorum, 2);
    EXPECT_EQ(c.engine.max_source_age, Millis{300});
    ASSERT_EQ(c.pairs.size(), 3u);
    const auto* jpy = c.find_pair("USD/JPY");
    ASSERT_NE(jpy, nullptr);
    EXPECT_EQ(jpy->decimals, 3);
    EXPECT_EQ(jpy->base, "USD");
    EXPECT_EQ(jpy->quote, "JPY");
    EXPECT_EQ(c.pricing.rate_min, -50'000'000);
    EXPECT_EQ(c.pricing.rate_max, 100'000'000);
    EXPECT_EQ(c.http.port, 8080);
    EXPECT_EQ(c.http.host, "127.0.0.1");
}

TEST(Config, LoadsDemoFile) {
    EXPECT_NO_THROW(load_config(std::string(FXQ_SOURCE_DIR) + "/configs/demo.json"));
}

TEST(Config, RejectsUnknownKeys) {
    auto j = default_json();
    j["engine"]["queue_capcity"] = 10;
    expect_rejected(j, "config.engine.queue_capcity: unknown key");
    j = default_json();
    j["extra"] = true;
    expect_rejected(j, "config.extra: unknown key");
    j = default_json();
    j["pairs"][0]["pip"] = 1;
    expect_rejected(j, "config.pairs[0].pip: unknown key");
}

TEST(Config, RejectsMissingKeys) {
    auto j = default_json();
    j["engine"].erase("min_quorum");
    expect_rejected(j, "min_quorum: is required");
}

TEST(Config, RejectsDuplicateOrWrongSourceCount) {
    auto j = default_json();
    j["engine"]["sources"] = {"feed-a", "feed-a", "feed-c"};
    expect_rejected(j, "unique");
    j["engine"]["sources"] = {"feed-a", "feed-b"};
    expect_rejected(j, "exactly three");
    j["engine"]["sources"] = {"feed-a", "", "feed-c"};
    expect_rejected(j, "non-empty");
}

TEST(Config, RejectsInvalidThresholds) {
    auto j = default_json();
    j["engine"]["min_quorum"] = 1;
    expect_rejected(j, "min_quorum");
    j = default_json();
    j["engine"]["expiry_tick_ms"] = 100;
    expect_rejected(j, "quarter");
    j = default_json();
    j["engine"]["max_source_age_ms"] = 0;
    expect_rejected(j, "max_source_age_ms");
    j = default_json();
    j["pairs"][0]["max_spread_bps"] = 0;
    expect_rejected(j, "max_spread_bps");
    j = default_json();
    j["pairs"][0]["agreement_bps"] = 2.5;
    expect_rejected(j, "integer");
    j = default_json();
    j["simulation"]["quote_interval_ms"] = 400;
    expect_rejected(j, "fresh");
}

TEST(Config, RejectsInvalidScales) {
    auto j = default_json();
    j["pairs"][0]["scale"] = 12345;
    expect_rejected(j, "power of ten");
    j = default_json();
    j["pairs"][0]["scale"] = 1;
    expect_rejected(j, "scale");
    j = default_json();
    j["pairs"][0]["pip_ticks"] = 100000;
    expect_rejected(j, "pip_ticks");
}

TEST(Config, RejectsBadPairs) {
    auto j = default_json();
    j["pairs"][1]["symbol"] = "EUR/USD";
    expect_rejected(j, "duplicate pair");
    j = default_json();
    j["pairs"][0]["symbol"] = "EURUSD";
    expect_rejected(j, "EUR/USD");
    j = default_json();
    j["pairs"][0]["symbol"] = "usd/usd";
    expect_rejected(j, "EUR/USD");
}

TEST(Config, RejectsUnsafeRatesAndTenors) {
    auto j = default_json();
    j["pricing"]["rate_min"] = "-1.0";
    expect_rejected(j, "accrual");
    j = default_json();
    j["pricing"]["rate_max"] = "1e2";
    expect_rejected(j, "decimal string");
    j = default_json();
    j["pricing"]["tenors_days"] = {7, 7};
    expect_rejected(j, "unique");
    j = default_json();
    j["pricing"]["tenors_days"] = {0};
    expect_rejected(j, "between 1 and 365");
}

TEST(Config, RejectsBadListenAddress) {
    auto j = default_json();
    j["http"]["listen_address"] = "localhost";
    expect_rejected(j, "host:port");
    j["http"]["listen_address"] = "127.0.0.1:99999";
    expect_rejected(j, "65535");
}

TEST(Config, RejectsMalformedJson) {
    EXPECT_THROW(parse_config("{"), ConfigError);
    EXPECT_THROW(parse_config("[]"), ConfigError);
    EXPECT_THROW(load_config("/nonexistent/fxq.json"), ConfigError);
}
