#pragma once

#include <cmath>
#include <cstdint>
#include <random>
#include <string_view>

namespace fxq {

inline std::uint64_t splitmix64(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31U);
}

inline std::uint64_t fnv1a64(std::string_view text, std::uint64_t h = 0xcbf29ce484222325ULL) {
    for (unsigned char c : text) {
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

class Stream {
public:
    Stream(std::uint64_t seed, std::string_view name) : rng_(splitmix64(seed ^ fnv1a64(name))) {}

    double unit() { return static_cast<double>(rng_() >> 11U) * 0x1.0p-53; }

    std::int64_t between(std::int64_t lo, std::int64_t hi) {
        auto span = static_cast<std::uint64_t>(hi - lo) + 1;
        return lo + static_cast<std::int64_t>(rng_() % span);
    }

    double normal() {
        if (spare_) {
            spare_ = false;
            return cached_;
        }
        double u1 = unit();
        while (u1 <= 0.0) {
            u1 = unit();
        }
        double u2 = unit();
        double r = std::sqrt(-2.0 * std::log(u1));
        cached_ = r * std::sin(6.283185307179586 * u2);
        spare_ = true;
        return r * std::cos(6.283185307179586 * u2);
    }

private:
    std::mt19937_64 rng_;
    bool spare_ = false;
    double cached_ = 0.0;
};

}
