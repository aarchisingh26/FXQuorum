#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/feed/decoder.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace fxq;
using nlohmann::json;

namespace {

const Config& config() {
    static Config c = load_config(std::string(FXQ_SOURCE_DIR) + "/configs/default.json");
    return c;
}

json good_quote() {
    return json{{"type", "quote"},
                {"schema_version", 1},
                {"source_id", "feed-a"},
                {"session_id", "a-0001"},
                {"pair", "EUR/USD"},
                {"sequence", 101},
                {"source_timestamp", "2026-01-01T12:00:00.000Z"},
                {"bid", "1.08498"},
                {"ask", "1.08502"}};
}

Timestamp t0() {
    return *parse_utc("2026-01-01T12:00:00.010Z");
}

QuoteDecodeResult decode(const json& j, SourceIndex adapter = 0) {
    return decode_quote(j.dump(), adapter, t0(), config());
}

Reason adapter_reason(const QuoteDecodeResult& r) {
    return std::get<AdapterReject>(r).reason;
}

Reason rejected_reason(const QuoteDecodeResult& r) {
    return std::get<QuoteRejected>(r).reason;
}

}

TEST(Decoder, DecodesValidQuote) {
    auto r = decode(good_quote());
    ASSERT_TRUE(std::holds_alternative<QuoteReceived>(r));
    const auto& q = std::get<QuoteReceived>(r).quote;
    EXPECT_EQ(q.source, 0u);
    EXPECT_EQ(q.pair, 0u);
    EXPECT_EQ(q.session_id, "a-0001");
    EXPECT_EQ(q.sequence, 101u);
    EXPECT_EQ(q.bid, 108498);
    EXPECT_EQ(q.ask, 108502);
    EXPECT_EQ(q.twice_mid(), 217000);
    EXPECT_EQ(q.received_at, t0());
    EXPECT_EQ(format_utc(q.source_time), "2026-01-01T12:00:00.000Z");
}

TEST(Decoder, UsesPairScale) {
    auto j = good_quote();
    j["pair"] = "USD/JPY";
    j["bid"] = "150.001";
    j["ask"] = "150.004";
    auto r = decode(j);
    ASSERT_TRUE(std::holds_alternative<QuoteReceived>(r));
    EXPECT_EQ(std::get<QuoteReceived>(r).quote.bid, 150001);
    EXPECT_EQ(std::get<QuoteReceived>(r).quote.pair, 2u);
}

TEST(Decoder, UntrustedEnvelopeIsRejectedAtAdapter) {
    EXPECT_EQ(adapter_reason(decode_quote("not json", 0, t0(), config())),
              Reason::MalformedMessage);
    EXPECT_EQ(adapter_reason(decode_quote("[1,2]", 0, t0(), config())), Reason::MalformedMessage);

    auto j = good_quote();
    j["type"] = "trade";
    EXPECT_EQ(adapter_reason(decode(j)), Reason::MalformedMessage);

    j = good_quote();
    j["schema_version"] = 2;
    EXPECT_EQ(adapter_reason(decode(j)), Reason::UnsupportedSchema);

    j = good_quote();
    j["source_id"] = "feed-z";
    EXPECT_EQ(adapter_reason(decode(j)), Reason::UnknownSource);

    EXPECT_EQ(adapter_reason(decode(good_quote(), 1)), Reason::SourceIdMismatch);

    j = good_quote();
    j["session_id"] = "";
    EXPECT_EQ(adapter_reason(decode(j)), Reason::MalformedMessage);
    j["session_id"] = std::string(65, 'x');
    EXPECT_EQ(adapter_reason(decode(j)), Reason::MalformedMessage);

    j = good_quote();
    j["pair"] = "GBP/USD";
    EXPECT_EQ(adapter_reason(decode(j)), Reason::UnknownPair);
}

TEST(Decoder, OversizedFrameIsRejected) {
    std::string frame(config().engine.max_frame_bytes + 1, ' ');
    EXPECT_EQ(adapter_reason(decode_quote(frame, 0, t0(), config())), Reason::MalformedMessage);
}

TEST(Decoder, TrustedEnvelopeWithBadBodyBecomesTypedRejection) {
    auto j = good_quote();
    j["sequence"] = 0;
    auto r = decode(j);
    EXPECT_EQ(rejected_reason(r), Reason::MalformedMessage);
    EXPECT_EQ(std::get<QuoteRejected>(r).sequence, 0u);

    j = good_quote();
    j["extra"] = 1;
    r = decode(j);
    EXPECT_EQ(rejected_reason(r), Reason::MalformedMessage);
    EXPECT_EQ(std::get<QuoteRejected>(r).sequence, 101u);

    j = good_quote();
    j["source_timestamp"] = "yesterday";
    EXPECT_EQ(rejected_reason(decode(j)), Reason::MalformedMessage);

    for (const json& bad :
         {json(1.08498), json("1.084985"), json("-1.0"), json("1e0"), json(nullptr)}) {
        j = good_quote();
        j["bid"] = bad;
        EXPECT_EQ(rejected_reason(decode(j)), Reason::InvalidPrice) << bad.dump();
    }
}

TEST(Decoder, DecodesRateSnapshot) {
    json j{{"type", "rate_snapshot"},
           {"schema_version", 1},
           {"version", 3},
           {"as_of", "2026-01-01T12:00:00Z"},
           {"rates", {{"EUR", "0.0250"}, {"USD", "0.0400"}, {"CAD", "0.0300"}, {"JPY", "0.0050"}}}};
    auto r = decode_rate_snapshot(j.dump(), t0(), config());
    ASSERT_TRUE(std::holds_alternative<RateReceived>(r));
    const auto& snap = std::get<RateReceived>(r).snapshot;
    EXPECT_EQ(snap.version, 3u);
    EXPECT_EQ(snap.rate("EUR"), 2'500'000);
    EXPECT_EQ(snap.rate("JPY"), 500'000);
    EXPECT_FALSE(snap.rate("GBP"));
}

TEST(Decoder, RejectsBadRateSnapshots) {
    json base{
        {"type", "rate_snapshot"},
        {"schema_version", 1},
        {"version", 3},
        {"as_of", "2026-01-01T12:00:00Z"},
        {"rates", {{"EUR", "0.0250"}, {"USD", "0.0400"}, {"CAD", "0.0300"}, {"JPY", "0.0050"}}}};
    auto reject = [&](json j) {
        auto r = decode_rate_snapshot(j.dump(), t0(), config());
        EXPECT_TRUE(std::holds_alternative<RateRejected>(r)) << j.dump();
        return std::get<RateRejected>(r);
    };
    auto j = base;
    j["rates"].erase("CAD");
    EXPECT_EQ(reject(j).version, 3u);
    j = base;
    j["rates"]["GBP"] = "0.01";
    reject(j);
    j = base;
    j["rates"]["EUR"] = "2.5";
    reject(j);
    j = base;
    j["rates"]["EUR"] = 0.025;
    reject(j);
    j = base;
    j["version"] = 0;
    EXPECT_FALSE(reject(j).version);
    j = base;
    j["as_of"] = "now";
    reject(j);
}
