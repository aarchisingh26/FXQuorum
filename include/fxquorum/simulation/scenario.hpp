#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace fxq {

enum class FaultKind : std::uint8_t {
    Freeze,
    Disconnect,
    StaleTimestamp,
    FutureTimestamp,
    Duplicate,
    OutOfOrder,
    SequenceGap,
    InvalidPrice,
    WideSpread,
    PriceOffset,
    RateFreeze,
    Stall,
    Jump,
    VolatilityRegime,
    Jitter,
};

std::string_view to_string(FaultKind k);

struct FaultSpec {
    FaultKind kind = FaultKind::Freeze;
    std::string label;
    std::vector<SourceIndex> sources;
    std::optional<PairIndex> pair;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
    std::map<SourceIndex, double> offsets_bps;
    double jump_bps = 0.0;
    double multiplier = 1.0;
    std::int64_t shift_ms = 0;
    std::int64_t spread_ticks = 0;
    std::string variant;

    bool covers(std::int64_t ms) const { return ms >= start_ms && ms < end_ms; }
    bool applies_to(SourceIndex s) const;
    bool applies_to_pair(PairIndex p) const { return !pair || *pair == p; }
};

struct Scenario {
    std::string name;
    std::string description;
    std::int64_t duration_ms = 10'000;
    std::vector<PairIndex> pairs;
    std::map<PairIndex, std::int64_t> start_ticks;
    double volatility_bps_per_sqrt_s = 0.5;
    std::int64_t noise_ticks = 1;
    std::int64_t quote_interval_ms = 50;
    std::int64_t rate_refresh_ms = 20'000;
    std::int64_t sample_interval_ms = 10;
    std::int64_t warmup_ms = 500;
    std::vector<FaultSpec> faults;
};

Scenario parse_scenario(std::string_view json_text, const Config& config);
Scenario rotate_sources(const Scenario& scenario, unsigned shift);
bool has_source_faults(const Scenario& scenario);
Scenario load_scenario(const std::filesystem::path& path, const Config& config);

}
