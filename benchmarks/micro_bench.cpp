#include "fixtures.hpp"
#include "fxquorum/api/router.hpp"
#include "fxquorum/engine/engine.hpp"
#include "fxquorum/feed/decoder.hpp"
#include "fxquorum/provider/tracker.hpp"
#include "fxquorum/telemetry/metrics.hpp"
#include "fxquorum/validation/validator.hpp"

namespace fxq::bench {

namespace {

std::string quote_frame(std::uint64_t seq) {
    return R"({"type":"quote","schema_version":1,"source_id":"feed-a","session_id":"feed-a-0001",)"
           R"("pair":"EUR/USD","sequence":)" +
           std::to_string(seq) + R"(,"source_timestamp":")" + format_utc(at_us(0)) +
           R"(","bid":"1.08498","ask":"1.08502"})";
}

void BM_DecodeQuote(benchmark::State& state) {
    auto frame = quote_frame(42);
    AllocMeter meter(state);
    for (auto _ : state) {
        auto r = decode_quote(frame, 0, at_us(1'000), config());
        benchmark::DoNotOptimize(r);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_DecodeQuote);

void BM_ValidateQuote(benchmark::State& state) {
    auto q = make_quote(0, 0, 1, at_us(0), 108498, 108502);
    const auto& cfg = config();
    AllocMeter meter(state);
    for (auto _ : state) {
        auto a = check_structure(q, cfg.pairs[0]);
        auto b = check_clocks(q, at_us(1'000), cfg.engine, std::nullopt);
        auto e = quote_expiry(q, cfg.engine);
        benchmark::DoNotOptimize(a);
        benchmark::DoNotOptimize(b);
        benchmark::DoNotOptimize(e);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ValidateQuote);

struct QuorumCase {
    std::array<Candidate, kSourceCount> candidates;
    CandidateSet set;
};

QuorumCase quorum_case(std::array<std::int64_t, 3> mids) {
    QuorumCase c;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        c.candidates[s] = {make_quote(s, 0, 1, at_us(0), mids[s] - 2, mids[s] + 2), at_us(250'000)};
        c.set.fresh[s] = &c.candidates[s];
    }
    return c;
}

void BM_StrictQuorum(benchmark::State& state) {
    static const std::array<std::array<std::int64_t, 3>, 3> cases{
        {{108500, 108501, 108499}, {108500, 108717, 108499}, {108478, 108500, 108522}}};
    auto c = quorum_case(cases[static_cast<std::size_t>(state.range(0))]);
    const auto& pair = config().pairs[0];
    AllocMeter meter(state);
    for (auto _ : state) {
        auto d = evaluate_strict_quorum(c.set, pair);
        benchmark::DoNotOptimize(d);
    }
    state.SetItemsProcessed(state.iterations());
    state.SetLabel(
        std::array{"healthy", "outlier", "ambiguous"}[static_cast<std::size_t>(state.range(0))]);
}
BENCHMARK(BM_StrictQuorum)->Arg(0)->Arg(1)->Arg(2);

void BM_ForwardPrice(benchmark::State& state) {
    RateBook book(config().engine);
    book.on_snapshot(make_rates(1, at_us(0)));
    SpotDecision spot;
    spot.status = Status::Healthy;
    spot.bid = 108498;
    spot.ask = 108502;
    spot.valid_until = at_us(250'000);
    const auto& pair = config().pairs[0];
    AllocMeter meter(state);
    for (auto _ : state) {
        auto f = build_forward(pair, spot, 1, book.state(), 90, at_us(1'000));
        benchmark::DoNotOptimize(f);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ForwardPrice);

class WarmEngine {
public:
    explicit WarmEngine(EngineObserver* observer = nullptr, const Config& cfg = config())
        : engine_(cfg, SpotPolicy::StrictQuorum, "bench", store_, observer) {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            engine_.apply(SourceConnected{s, session(s), at_us(0)}, at_us(0));
        }
        engine_.apply(make_rates(1, at_us(0)), at_us(0));
        for (int round = 0; round < 5; ++round) {
            quote_round();
        }
    }

    void quote(SourceIndex s, PairIndex p, std::int64_t mid) {
        now_ += 50;
        auto seq = ++seq_[s][p];
        engine_.apply(QuoteReceived{make_quote(s, p, seq, at_us(now_), mid - 2, mid + 2)},
                      at_us(now_));
    }

    void quote_round() {
        static constexpr std::array<std::int64_t, 3> kMids{108500, 136000, 150000};
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            for (PairIndex p = 0; p < config().pairs.size(); ++p) {
                quote(s, p, kMids[p]);
            }
        }
    }

    void tick() {
        now_ += 50;
        engine_.apply(ExpiryTick{at_us(now_)}, at_us(now_));
    }

    SnapshotStore& store() { return store_; }

private:
    SnapshotStore store_;
    Engine engine_;
    std::int64_t now_ = 1'000;
    std::array<std::array<std::uint64_t, 8>, kSourceCount> seq_{};
};

const Config& adaptive_config() {
    static Config c = [] {
        Config a = config();
        a.agreement.mode = AgreementMode::Adaptive;
        return a;
    }();
    return c;
}

void BM_EngineQuote(benchmark::State& state) {
    bool moving = state.range(0) != 0;
    bool observed = state.range(1) != 0;
    bool adaptive = state.range(2) != 0;
    Metrics metrics(config());
    WarmEngine engine(observed ? &metrics : nullptr, adaptive ? adaptive_config() : config());
    std::int64_t i = 0;
    AllocMeter meter(state);
    for (auto _ : state) {
        auto s = static_cast<SourceIndex>(i % 3);
        std::int64_t mid = moving ? 108500 + (i / 3) % 7 : 108500;
        engine.quote(s, 0, mid);
        ++i;
    }
    state.SetItemsProcessed(state.iterations());
    state.SetLabel(std::string(moving ? "price moves" : "price steady") +
                   (observed ? ", metrics observer" : ", no observer") +
                   (adaptive ? ", adaptive agreement" : ""));
}
BENCHMARK(BM_EngineQuote)->Args({0, 0, 0})->Args({1, 0, 0})->Args({1, 1, 0})->Args({1, 1, 1});

void BM_EngineTick(benchmark::State& state) {
    WarmEngine engine;
    AllocMeter meter(state);
    for (auto _ : state) {
        engine.tick();
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_EngineTick);

void BM_RouteSpot(benchmark::State& state) {
    WarmEngine engine;
    ManualClock clock(at_us(2'000));
    ApiContext ctx{config(), engine.store(), clock};
    AllocMeter meter(state);
    for (auto _ : state) {
        auto r = route_request(ctx, "GET", "/v1/quotes/EUR/USD");
        benchmark::DoNotOptimize(r);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_RouteSpot);

void BM_MetricsScrape(benchmark::State& state) {
    Metrics metrics(config());
    WarmEngine engine(&metrics);
    ScrapeInputs in;
    in.bundle = engine.store().load();
    in.now = at_us(2'000);
    AllocMeter meter(state);
    for (auto _ : state) {
        auto text = metrics.scrape(in);
        benchmark::DoNotOptimize(text);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_MetricsScrape);

}

}
