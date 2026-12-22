#pragma once

#include "fxquorum/clock/clock.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fxq {

class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct PairConfig {
    std::string symbol;
    std::string base;
    std::string quote;
    std::int64_t scale = 0;
    int decimals = 0;
    std::int64_t pip_ticks = 0;
    std::int64_t max_spread_bps = 0;
    std::int64_t agreement_bps = 0;
};

struct EngineConfig {
    std::size_t queue_capacity = 0;
    Millis expiry_tick{0};
    std::vector<std::string> sources;
    int min_quorum = 0;
    int recovery_consecutive_quotes = 0;
    Millis max_queue_age{0};
    Millis max_future_skew{0};
    Millis max_source_age{0};
    Millis max_ingress_age{0};
    Millis max_rate_age{0};
    std::size_t max_sse_subscribers = 0;
    std::size_t max_frame_bytes = 0;
};

enum class AgreementMode : std::uint8_t { Static, Adaptive };
enum class VolatilityAggregate : std::uint8_t { LowerMedian, Mean };

struct AgreementConfig {
    AgreementMode mode = AgreementMode::Static;
    double z = 4.0;
    Millis horizon{100};
    double floor_bps = 1.0;
    double cap_bps = 10.0;
    Millis half_life{2'000};
    int warmup_returns = 20;
    Millis max_quiet{2'000};
    Millis max_return_gap{1'000};
    VolatilityAggregate aggregate = VolatilityAggregate::LowerMedian;
};

struct PricingConfig {
    std::vector<int> tenors_days;
    std::int64_t rate_min = 0;
    std::int64_t rate_max = 0;
};

struct HttpConfig {
    std::string host;
    std::uint16_t port = 0;
    Millis read_header_timeout{0};
    Millis idle_timeout{0};
};

struct SimulationConfig {
    std::uint64_t seed = 0;
    Millis quote_interval{0};
    Millis rate_refresh{0};
    Millis duration{0};
};

struct Config {
    EngineConfig engine;
    std::vector<PairConfig> pairs;
    PricingConfig pricing;
    HttpConfig http;
    SimulationConfig simulation;
    AgreementConfig agreement;

    const PairConfig* find_pair(std::string_view symbol) const;
    std::optional<std::size_t> pair_index(std::string_view symbol) const;
    std::optional<std::size_t> source_index(std::string_view id) const;
};

Config parse_config(std::string_view json_text);
Config load_config(const std::filesystem::path& path);
std::string describe(const Config& config);

}
