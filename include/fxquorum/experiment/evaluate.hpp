#pragma once

#include "fxquorum/experiment/policies.hpp"

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace fxq {

struct EvaluationOptions {
    double error_threshold_bps = 5.0;
    int recovery_samples = 3;
    std::int64_t healthy_grace_ms = 1'000;
};

struct SampleCounts {
    std::uint64_t eligible = 0;
    std::uint64_t available = 0;
    std::uint64_t bad_available = 0;
    std::uint64_t error_violations = 0;
    std::uint64_t stale_violations = 0;
    std::uint64_t structural_violations = 0;
    std::uint64_t lineage_violations = 0;
    std::vector<double> errors_bps;

    std::uint64_t unavailable() const { return eligible - available; }
};

struct ErrorSummary {
    double median = 0;
    double p95 = 0;
    double p99 = 0;
    double max = 0;
};

std::optional<ErrorSummary> summarize_errors(std::vector<double> errors);

struct WindowEvaluation {
    std::string label;
    std::string kind;
    std::vector<std::string> sources;
    std::string pair;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
    SampleCounts counts;
    bool disrupted = false;
    std::optional<std::int64_t> recovery_ms;
    bool censored = false;
};

struct Confusion {
    std::uint64_t tp = 0;
    std::uint64_t fp = 0;
    std::uint64_t fn = 0;
    std::uint64_t tn = 0;
};

struct PolicyEvaluation {
    std::string policy;
    SampleCounts whole_run;
    SampleCounts healthy;
    std::vector<WindowEvaluation> windows;
    Confusion outlier_detection;
};

PolicyEvaluation evaluate(const Config& config, const Trace& trace, const ReplayResult& result,
                          ExperimentPolicy policy, const EvaluationOptions& options);

nlohmann::ordered_json counts_json(const SampleCounts& c);
nlohmann::ordered_json evaluation_json(const PolicyEvaluation& e);
std::string fault_windows_csv(const std::vector<PolicyEvaluation>& evaluations);

}
