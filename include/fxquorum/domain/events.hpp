#pragma once

#include "fxquorum/clock/clock.hpp"
#include "fxquorum/domain/reason.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace fxq {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

using SourceIndex = std::size_t;
using PairIndex = std::size_t;
inline constexpr std::size_t kSourceCount = 3;

struct Quote {
    SourceIndex source = 0;
    PairIndex pair = 0;
    std::string session_id;
    std::uint64_t sequence = 0;
    Timestamp source_time{};
    Timestamp received_at{};
    std::int64_t bid = 0;
    std::int64_t ask = 0;

    std::int64_t twice_mid() const { return bid + ask; }
};

struct SourceConnected {
    SourceIndex source = 0;
    std::string session_id;
    Timestamp received_at{};
};

struct SourceDisconnected {
    SourceIndex source = 0;
    std::string session_id;
    Timestamp received_at{};
    std::string cause;
};

struct QuoteReceived {
    Quote quote;
};

struct QuoteRejected {
    SourceIndex source = 0;
    PairIndex pair = 0;
    std::string session_id;
    std::uint64_t sequence = 0;
    Timestamp received_at{};
    Reason reason = Reason::MalformedMessage;
};

struct RateSnapshot {
    std::uint64_t version = 0;
    Timestamp as_of{};
    std::vector<std::pair<std::string, std::int64_t>> rates;

    std::optional<std::int64_t> rate(std::string_view currency) const {
        for (const auto& [ccy, r] : rates) {
            if (ccy == currency) {
                return r;
            }
        }
        return std::nullopt;
    }
};

struct RateReceived {
    RateSnapshot snapshot;
    Timestamp received_at{};
};

struct RateRejected {
    std::optional<std::uint64_t> version;
    Timestamp received_at{};
    Reason reason = Reason::InvalidRateSnapshot;
};

struct ExpiryTick {
    Timestamp at{};
};

using Event = std::variant<SourceConnected, SourceDisconnected, QuoteReceived, QuoteRejected,
                           RateReceived, RateRejected, ExpiryTick>;

std::string_view event_kind(const Event& e);
Timestamp event_received_at(const Event& e);

}
