#include "fixtures.hpp"
#include "fxquorum/experiment/replay.hpp"
#include "fxquorum/simulation/scenario.hpp"

#include <map>

namespace fxq::bench {

namespace {

const Trace& trace_for(std::int64_t duration_ms) {
    static std::map<std::int64_t, Trace> cache;
    auto it = cache.find(duration_ms);
    if (it == cache.end()) {
        auto scenario =
            load_scenario(FXQ_SOURCE_DIR "/configs/scenarios/mixed-faults.json", config());
        scenario.duration_ms = duration_ms;
        scenario.faults.clear();
        it = cache.emplace(duration_ms, generate_trace(config(), scenario, 1, at_us(0))).first;
    }
    return it->second;
}

void BM_ReplayStrictQuorum(benchmark::State& state) {
    const auto& trace = trace_for(state.range(0) * 1'000);
    std::uint64_t quotes = 0;
    for (const auto& r : trace.records) {
        quotes += r.kind == RecordKind::Quote ? 1 : 0;
    }
    std::uint64_t events = 0;
    for (auto _ : state) {
        auto result = replay_trace(config(), trace, SpotPolicy::StrictQuorum);
        events = result.events;
        benchmark::DoNotOptimize(result);
    }
    auto iters = static_cast<double>(state.iterations());
    state.counters["records"] = static_cast<double>(trace.records.size());
    state.counters["engine_events"] = static_cast<double>(events);
    state.counters["quotes"] = static_cast<double>(quotes);
    state.counters["engine_events/s"] =
        benchmark::Counter(static_cast<double>(events) * iters, benchmark::Counter::kIsRate);
    state.counters["quotes/s"] =
        benchmark::Counter(static_cast<double>(quotes) * iters, benchmark::Counter::kIsRate);
    state.SetLabel("3 pairs, 3 sources, no faults; includes JSON decode and 10 ms sampling");
}
BENCHMARK(BM_ReplayStrictQuorum)->Arg(10)->Arg(60)->Arg(300)->Unit(benchmark::kMillisecond);

}

}
