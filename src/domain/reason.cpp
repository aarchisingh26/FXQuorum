#include "fxquorum/domain/reason.hpp"

#include <array>

namespace fxq {

namespace {

constexpr std::array<std::string_view, kReasonCount> kReasonNames{
    "NONE",
    "ACCEPTED",
    "MALFORMED_MESSAGE",
    "UNKNOWN_SOURCE",
    "SOURCE_ID_MISMATCH",
    "UNKNOWN_PAIR",
    "UNSUPPORTED_SCHEMA",
    "INACTIVE_SESSION",
    "DUPLICATE_OR_OLD_SEQUENCE",
    "SEQUENCE_GAP",
    "INVALID_INITIAL_SEQUENCE",
    "INVALID_PRICE",
    "CROSSED_MARKET",
    "EXCESSIVE_SPREAD",
    "SOURCE_TIMESTAMP_FUTURE",
    "SOURCE_TIMESTAMP_STALE",
    "SOURCE_TIMESTAMP_REGRESSION",
    "INGRESS_TIMESTAMP_INVALID",
    "INGRESS_QUEUE_STALE",
    "SOURCE_DISCONNECTED",
    "SOURCE_RECOVERING",
    "SOURCE_STALE",
    "NO_QUOTE",
    "OUTLIER_RELATIVE_TO_QUORUM",
    "FRESH_NOT_SELECTED",
    "NO_AGREEING_QUORUM",
    "AMBIGUOUS_QUORUM",
    "INSUFFICIENT_CANDIDATES",
    "QUORUM_HEALTHY",
    "QUORUM_DEGRADED",
    "SINGLE_SOURCE_SELECTED",
    "SNAPSHOT_EXPIRED",
    "SPOT_UNAVAILABLE",
    "RATE_STALE",
    "RATE_MISSING",
    "INVALID_RATE_SNAPSHOT",
    "INVALID_MATURITY",
    "INVALID_ACCRUAL_FACTOR",
    "THEORETICAL_PRICE_AVAILABLE",
    "QUEUE_OVERLOAD",
    "ENGINE_NOT_READY",
    "INTERNAL_ERROR",
};

}

std::string_view to_string(Reason r) {
    auto i = static_cast<std::size_t>(r);
    return i < kReasonNames.size() ? kReasonNames[i] : "INTERNAL_ERROR";
}

std::optional<Reason> reason_from_string(std::string_view s) {
    for (std::size_t i = 0; i < kReasonNames.size(); ++i) {
        if (kReasonNames[i] == s) {
            return static_cast<Reason>(i);
        }
    }
    return std::nullopt;
}

std::string_view to_string(Status s) {
    switch (s) {
    case Status::Healthy:
        return "HEALTHY";
    case Status::Degraded:
        return "DEGRADED";
    case Status::Unavailable:
        return "UNAVAILABLE";
    }
    return "UNAVAILABLE";
}

std::string_view to_string(ProviderState s) {
    switch (s) {
    case ProviderState::Disconnected:
        return "DISCONNECTED";
    case ProviderState::Recovering:
        return "RECOVERING";
    case ProviderState::Active:
        return "ACTIVE";
    }
    return "DISCONNECTED";
}

std::string_view to_string(Outcome o) {
    switch (o) {
    case Outcome::Accepted:
        return "accepted";
    case Outcome::Rejected:
        return "rejected";
    case Outcome::Ignored:
        return "ignored";
    }
    return "rejected";
}

}
