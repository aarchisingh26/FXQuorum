#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/provider/tracker.hpp"

#include <array>
#include <string_view>
#include <vector>

namespace fxq {

enum class SpotPolicy : std::uint8_t { StrictQuorum, ValidatedSingleFeed, PriorityFailover };

std::string_view to_string(SpotPolicy p);
std::optional<SpotPolicy> spot_policy_from_string(std::string_view s);

struct Contributor {
    SourceIndex source = 0;
    std::string session_id;
    std::uint64_t sequence = 0;

    bool operator==(const Contributor&) const = default;
};

struct Exclusion {
    SourceIndex source = 0;
    Reason reason = Reason::None;

    bool operator==(const Exclusion&) const = default;
};

struct SpotDecision {
    Status status = Status::Unavailable;
    Reason reason = Reason::InsufficientCandidates;
    std::int64_t bid = 0;
    std::int64_t ask = 0;
    Timestamp valid_until{};
    std::size_t fresh_count = 0;
    std::int64_t agreement_centi_bps = 0;
    std::vector<Contributor> contributors;
    std::vector<Exclusion> excluded;

    bool available() const { return status != Status::Unavailable; }
    bool operator==(const SpotDecision&) const = default;
};

struct CandidateSet {
    std::array<const Candidate*, kSourceCount> fresh{};
    std::array<Reason, kSourceCount> stale_reason{};
};

CandidateSet collect_candidates(const ProviderTracker& tracker, PairIndex pair, Timestamp now);

SpotDecision evaluate_strict_quorum(const CandidateSet& set, const PairConfig& pair);
SpotDecision evaluate_strict_quorum(const CandidateSet& set, const PairConfig& pair,
                                    std::int64_t agreement_centi_bps);
SpotDecision evaluate_single_source(const CandidateSet& set, const PairConfig& pair,
                                    bool allow_failover);
SpotDecision evaluate_spot(SpotPolicy policy, const CandidateSet& set, const PairConfig& pair);
SpotDecision evaluate_spot(SpotPolicy policy, const CandidateSet& set, const PairConfig& pair,
                           std::int64_t agreement_centi_bps);

}
