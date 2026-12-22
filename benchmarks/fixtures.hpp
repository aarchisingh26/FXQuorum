#pragma once

#include "alloc_counter.hpp"
#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <benchmark/benchmark.h>
#include <string>

namespace fxq::bench {

inline const Config& config() {
    static const Config c = load_config(FXQ_SOURCE_DIR "/configs/default.json");
    return c;
}

inline Timestamp at_us(std::int64_t us) {
    static const Timestamp origin = *parse_utc("2026-01-01T12:00:00Z");
    return origin + std::chrono::microseconds(us);
}

inline std::string session(SourceIndex s) {
    return config().engine.sources[s] + "-0001";
}

inline Quote make_quote(SourceIndex s, PairIndex p, std::uint64_t seq, Timestamp t,
                        std::int64_t bid, std::int64_t ask) {
    Quote q;
    q.source = s;
    q.pair = p;
    q.session_id = session(s);
    q.sequence = seq;
    q.source_time = t;
    q.received_at = t;
    q.bid = bid;
    q.ask = ask;
    return q;
}

inline RateReceived make_rates(std::uint64_t version, Timestamp t) {
    RateSnapshot snap;
    snap.version = version;
    snap.as_of = t;
    snap.rates = {{"EUR", 2'500'000}, {"USD", 4'000'000}, {"CAD", 3'250'000}, {"JPY", 50'000}};
    return {snap, t};
}

class AllocMeter {
public:
    explicit AllocMeter(benchmark::State& state) : state_(state), start_(alloc_counts()) {}
    ~AllocMeter() {
        auto end = alloc_counts();
        auto iters = static_cast<double>(state_.iterations());
        if (iters > 0) {
            state_.counters["allocs/op"] =
                static_cast<double>(end.allocations - start_.allocations) / iters;
            state_.counters["bytes/op"] = static_cast<double>(end.bytes - start_.bytes) / iters;
        }
    }
    AllocMeter(const AllocMeter&) = delete;
    AllocMeter& operator=(const AllocMeter&) = delete;

private:
    benchmark::State& state_;
    AllocCounts start_;
};

}
