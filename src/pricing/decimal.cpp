#include "fxquorum/pricing/decimal.hpp"

#include <cstdlib>
#include <limits>

namespace fxq {

std::optional<std::int64_t> parse_decimal(std::string_view s, int decimals, bool allow_negative,
                                          std::int64_t max_abs) {
    if (s.empty() || s.size() > 40 || decimals < 0 || decimals > 18) {
        return std::nullopt;
    }
    bool negative = false;
    std::size_t pos = 0;
    if (s[0] == '-') {
        if (!allow_negative) {
            return std::nullopt;
        }
        negative = true;
        pos = 1;
    }
    std::size_t int_start = pos;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        ++pos;
    }
    std::size_t int_len = pos - int_start;
    if (int_len == 0 || (int_len > 1 && s[int_start] == '0')) {
        return std::nullopt;
    }
    std::size_t frac_start = pos;
    std::size_t frac_len = 0;
    if (pos < s.size()) {
        if (s[pos] != '.') {
            return std::nullopt;
        }
        frac_start = ++pos;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            ++pos;
        }
        frac_len = pos - frac_start;
        if (frac_len == 0 || pos != s.size()) {
            return std::nullopt;
        }
    }
    if (frac_len > static_cast<std::size_t>(decimals)) {
        return std::nullopt;
    }

    constexpr auto limit = std::numeric_limits<std::int64_t>::max();
    std::int64_t value = 0;
    auto push = [&](int digit) {
        if (value > (limit - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
        return true;
    };
    for (std::size_t i = int_start; i < int_start + int_len; ++i) {
        if (!push(s[i] - '0')) {
            return std::nullopt;
        }
    }
    for (int i = 0; i < decimals; ++i) {
        int digit = static_cast<std::size_t>(i) < frac_len ? s[frac_start + i] - '0' : 0;
        if (!push(digit)) {
            return std::nullopt;
        }
    }
    if (value > max_abs) {
        return std::nullopt;
    }
    return negative ? -value : value;
}

std::optional<std::int64_t> parse_price_ticks(std::string_view text, int decimals) {
    return parse_decimal(text, decimals, false, kMaxPriceTicks);
}

std::optional<std::int64_t> parse_rate(std::string_view text) {
    return parse_decimal(text, kRateDecimals, true, 100 * kRateScale);
}

std::string format_decimal(std::int64_t value, int decimals) {
    bool negative = value < 0;
    std::uint64_t magnitude =
        negative ? 0ULL - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
    std::string digits = std::to_string(magnitude);
    if (digits.size() <= static_cast<std::size_t>(decimals)) {
        digits.insert(0, static_cast<std::size_t>(decimals) - digits.size() + 1, '0');
    }
    std::string out;
    out.reserve(digits.size() + 2);
    if (negative) {
        out.push_back('-');
    }
    std::size_t int_len = digits.size() - static_cast<std::size_t>(decimals);
    out.append(digits, 0, int_len);
    if (decimals > 0) {
        out.push_back('.');
        out.append(digits, int_len, std::string::npos);
    }
    return out;
}

std::string format_half_units(std::int64_t twice_value, int decimals) {
    if (twice_value % 2 == 0) {
        return format_decimal(twice_value / 2, decimals);
    }
    return format_decimal(twice_value * 5, decimals + 1);
}

int decimals_for_scale(std::int64_t scale) {
    int d = 0;
    while (scale > 1) {
        if (scale % 10 != 0) {
            return -1;
        }
        scale /= 10;
        ++d;
    }
    return scale == 1 ? d : -1;
}

}
