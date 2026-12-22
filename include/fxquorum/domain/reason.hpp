#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace fxq {

enum class Reason : std::uint8_t {
    None,
    Accepted,
    MalformedMessage,
    UnknownSource,
    SourceIdMismatch,
    UnknownPair,
    UnsupportedSchema,
    InactiveSession,
    DuplicateOrOldSequence,
    SequenceGap,
    InvalidInitialSequence,
    InvalidPrice,
    CrossedMarket,
    ExcessiveSpread,
    SourceTimestampFuture,
    SourceTimestampStale,
    SourceTimestampRegression,
    IngressTimestampInvalid,
    IngressQueueStale,
    SourceDisconnected,
    SourceRecovering,
    SourceStale,
    NoQuote,
    OutlierRelativeToQuorum,
    FreshNotSelected,
    NoAgreeingQuorum,
    AmbiguousQuorum,
    InsufficientCandidates,
    QuorumHealthy,
    QuorumDegraded,
    SingleSourceSelected,
    SnapshotExpired,
    SpotUnavailable,
    RateStale,
    RateMissing,
    InvalidRateSnapshot,
    InvalidMaturity,
    InvalidAccrualFactor,
    TheoreticalPriceAvailable,
    QueueOverload,
    EngineNotReady,
    InternalError,
};

inline constexpr std::size_t kReasonCount = static_cast<std::size_t>(Reason::InternalError) + 1;

std::string_view to_string(Reason r);
std::optional<Reason> reason_from_string(std::string_view s);

enum class Status : std::uint8_t { Healthy, Degraded, Unavailable };
std::string_view to_string(Status s);

enum class ProviderState : std::uint8_t { Disconnected, Recovering, Active };
std::string_view to_string(ProviderState s);

enum class Outcome : std::uint8_t { Accepted, Rejected, Ignored };
std::string_view to_string(Outcome o);

}
