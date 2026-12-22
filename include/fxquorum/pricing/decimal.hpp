#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace fxq {

inline constexpr std::int64_t kMaxPriceTicks = 1'000'000'000'000;
inline constexpr int kRateDecimals = 8;
inline constexpr std::int64_t kRateScale = 100'000'000;

std::optional<std::int64_t> parse_decimal(std::string_view text, int decimals, bool allow_negative,
                                          std::int64_t max_abs);

std::optional<std::int64_t> parse_price_ticks(std::string_view text, int decimals);
std::optional<std::int64_t> parse_rate(std::string_view text);

std::string format_decimal(std::int64_t value, int decimals);
std::string format_half_units(std::int64_t twice_value, int decimals);

int decimals_for_scale(std::int64_t scale);

}
