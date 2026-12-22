#pragma once

#include "fxquorum/clock/clock.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <boost/multiprecision/cpp_int.hpp>
#include <cstdint>
#include <optional>
#include <variant>

namespace fxq {

using Rational = boost::multiprecision::cpp_rational;

inline constexpr std::string_view kForwardModel = "simple_cip_act365f_v1";
inline constexpr int kPointsDecimals = 3;

struct ForwardPrice {
    std::int64_t bid = 0;
    std::int64_t ask = 0;
    std::int64_t mid = 0;
    std::int64_t points_milli_pips = 0;

    bool operator==(const ForwardPrice&) const = default;
};

Rational theoretical_forward(const Rational& spot, std::int64_t rate_base, std::int64_t rate_quote,
                             int days);

std::variant<ForwardPrice, Reason> price_forward(std::int64_t spot_bid, std::int64_t spot_ask,
                                                 std::int64_t rate_base, std::int64_t rate_quote,
                                                 int days, std::int64_t pip_ticks);

struct RateView {
    RateSnapshot snapshot;
    Timestamp received_at{};
    Timestamp expiry{};
};

struct RateBookState {
    std::optional<RateView> current;
    std::uint64_t highest_version = 0;
    Reason reason = Reason::RateMissing;

    bool operator==(const RateBookState& o) const {
        return highest_version == o.highest_version && reason == o.reason &&
               current.has_value() == o.current.has_value() &&
               (!current || current->snapshot.version == o.current->snapshot.version);
    }
};

Reason rate_availability(const RateBookState& state, Timestamp now);

class RateBook {
public:
    explicit RateBook(const EngineConfig& engine) : engine_(engine) {}

    bool on_snapshot(const RateReceived& e);
    bool on_rejected(const RateRejected& e);

    const RateBookState& state() const { return state_; }
    Reason availability(Timestamp now) const { return rate_availability(state_, now); }

private:
    const EngineConfig& engine_;
    RateBookState state_;
};

struct ForwardSnapshot {
    int days = 0;
    Status status = Status::Unavailable;
    Reason reason = Reason::SpotUnavailable;
    std::optional<ForwardPrice> price;
    std::uint64_t spot_version = 0;
    std::optional<std::uint64_t> rate_version;
    Timestamp valid_until{};

    bool available() const { return price.has_value(); }
    bool operator==(const ForwardSnapshot&) const = default;
};

struct SpotDecision;

class ForwardMemo {
public:
    std::variant<ForwardPrice, Reason> price(std::int64_t spot_bid, std::int64_t spot_ask,
                                             std::int64_t base_rate, std::int64_t quote_rate,
                                             int days, std::int64_t pip_ticks);
    std::uint64_t hits() const { return hits_; }
    std::uint64_t misses() const { return misses_; }

private:
    struct Key {
        std::int64_t spot_bid;
        std::int64_t spot_ask;
        std::int64_t base_rate;
        std::int64_t quote_rate;
        int days;
        std::int64_t pip_ticks;
        bool operator==(const Key&) const = default;
    };
    std::optional<Key> key_;
    std::variant<ForwardPrice, Reason> value_ = Reason::None;
    std::uint64_t hits_ = 0;
    std::uint64_t misses_ = 0;
};

ForwardSnapshot build_forward(const PairConfig& pair, const SpotDecision& spot,
                              std::uint64_t spot_version, const RateBookState& rates, int days,
                              Timestamp now, ForwardMemo* memo = nullptr);

}
