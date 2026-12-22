#pragma once

#include <cstdint>

namespace fxq {

inline bool spread_within_bps(std::int64_t bid, std::int64_t ask, std::int64_t max_bps) {
    return 20'000 * (ask - bid) <= max_bps * (ask + bid);
}

inline bool mids_within_bps(std::int64_t twice_mid_a, std::int64_t twice_mid_b, std::int64_t bps) {
    std::int64_t diff =
        twice_mid_a > twice_mid_b ? twice_mid_a - twice_mid_b : twice_mid_b - twice_mid_a;
    return 20'000 * diff <= bps * (twice_mid_a + twice_mid_b);
}

inline bool mids_within_centi_bps(std::int64_t twice_mid_a, std::int64_t twice_mid_b,
                                  std::int64_t centi_bps) {
    std::int64_t diff =
        twice_mid_a > twice_mid_b ? twice_mid_a - twice_mid_b : twice_mid_b - twice_mid_a;
    return 2'000'000 * diff <= centi_bps * (twice_mid_a + twice_mid_b);
}

inline double spread_bps(std::int64_t bid, std::int64_t ask) {
    return 20'000.0 * static_cast<double>(ask - bid) / static_cast<double>(ask + bid);
}

}
