#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace fxq {

struct AgreementThreshold {
    std::int64_t centi_bps = 0;
    double sigma_bps_per_sqrt_s = 0.0;
    int sources_used = 0;
    bool fallback = true;
};

class AgreementEstimator {
public:
    explicit AgreementEstimator(const Config& config);

    void observe(const Quote& quote, Timestamp now);
    void reset_source(SourceIndex source);
    AgreementThreshold threshold(PairIndex pair, Timestamp now) const;
    std::optional<double> source_sigma(SourceIndex source, PairIndex pair, Timestamp now) const;

private:
    struct SourceState {
        std::optional<std::int64_t> last_twice_mid;
        Timestamp last_time{};
        double variance_rate = 0.0;
        int returns = 0;
        Timestamp updated_at{};
    };

    const Config& config_;
    std::vector<std::array<SourceState, kSourceCount>> state_;
};

std::int64_t static_threshold_centi_bps(const PairConfig& pair);

}
