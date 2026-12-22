#include "fxquorum/quorum/agreement.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace fxq {

namespace {

double seconds(Nanos d) {
    return std::chrono::duration<double>(d).count();
}

}

std::int64_t static_threshold_centi_bps(const PairConfig& pair) {
    return pair.agreement_bps * 100;
}

AgreementEstimator::AgreementEstimator(const Config& config)
    : config_(config), state_(config.pairs.size()) {}

void AgreementEstimator::observe(const Quote& quote, Timestamp now) {
    if (config_.agreement.mode != AgreementMode::Adaptive) {
        return;
    }
    auto& st = state_[quote.pair][quote.source];
    std::int64_t mid = quote.twice_mid();
    if (st.last_twice_mid && quote.source_time > st.last_time) {
        Nanos gap = quote.source_time - st.last_time;
        if (gap <= config_.agreement.max_return_gap) {
            double dt = seconds(gap);
            double r = 10'000.0 * static_cast<double>(mid - *st.last_twice_mid) /
                       static_cast<double>(*st.last_twice_mid);
            double rate = r * r / dt;
            double half_life = seconds(config_.agreement.half_life);
            double alpha = 1.0 - std::exp(-dt * std::numbers::ln2 / half_life);
            st.variance_rate =
                st.returns == 0 ? rate : st.variance_rate + alpha * (rate - st.variance_rate);
            ++st.returns;
            st.updated_at = now;
        }
    }
    if (!st.last_twice_mid || quote.source_time > st.last_time) {
        st.last_twice_mid = mid;
        st.last_time = quote.source_time;
    }
}

void AgreementEstimator::reset_source(SourceIndex source) {
    for (auto& pair : state_) {
        pair[source] = SourceState{};
    }
}

std::optional<double> AgreementEstimator::source_sigma(SourceIndex source, PairIndex pair,
                                                       Timestamp now) const {
    const auto& st = state_[pair][source];
    if (st.returns < config_.agreement.warmup_returns ||
        now - st.updated_at > config_.agreement.max_quiet) {
        return std::nullopt;
    }
    return std::sqrt(st.variance_rate);
}

AgreementThreshold AgreementEstimator::threshold(PairIndex pair, Timestamp now) const {
    AgreementThreshold t;
    t.centi_bps = static_threshold_centi_bps(config_.pairs[pair]);
    if (config_.agreement.mode != AgreementMode::Adaptive) {
        return t;
    }
    std::array<double, kSourceCount> sigmas{};
    int n = 0;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        if (auto sigma = source_sigma(s, pair, now)) {
            sigmas[static_cast<std::size_t>(n++)] = *sigma;
        }
    }
    t.sources_used = n;
    if (n < 2) {
        return t;
    }
    std::sort(sigmas.begin(), sigmas.begin() + n);
    double sigma = 0.0;
    if (config_.agreement.aggregate == VolatilityAggregate::Mean) {
        for (int i = 0; i < n; ++i) {
            sigma += sigmas[static_cast<std::size_t>(i)];
        }
        sigma /= n;
    } else {
        sigma = sigmas[static_cast<std::size_t>((n - 1) / 2)];
    }
    const auto& a = config_.agreement;
    double bps = std::clamp(a.z * sigma * std::sqrt(seconds(a.horizon)), a.floor_bps, a.cap_bps);
    t.centi_bps = std::llround(bps * 100.0);
    t.sigma_bps_per_sqrt_s = sigma;
    t.fallback = false;
    return t;
}

}
