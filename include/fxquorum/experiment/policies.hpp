#pragma once

#include "fxquorum/experiment/replay.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace fxq {

enum class ExperimentPolicy : std::uint8_t {
    NaiveSingleFeed,
    ValidatedSingleFeed,
    StrictQuorum,
    PriorityFailover
};

inline constexpr std::array<ExperimentPolicy, 4> kAllExperimentPolicies{
    ExperimentPolicy::NaiveSingleFeed, ExperimentPolicy::ValidatedSingleFeed,
    ExperimentPolicy::StrictQuorum, ExperimentPolicy::PriorityFailover};

std::string_view to_string(ExperimentPolicy p);
std::optional<ExperimentPolicy> experiment_policy_from_string(std::string_view s);

ReplayResult replay_naive(const Config& config, const Trace& trace);
ReplayResult run_policy(const Config& config, const Trace& trace, ExperimentPolicy policy);

}
