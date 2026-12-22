#pragma once

#include "fxquorum/simulation/scenario.hpp"

#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace fxq {

inline constexpr int kTraceSchemaVersion = 1;
inline constexpr std::string_view kGeneratorVersion = "v1";

enum class RecordKind : std::uint8_t { Lifecycle, Rate, Quote, Tick, Sample };
std::string_view to_string(RecordKind k);

struct TraceRecord {
    std::uint64_t index = 0;
    std::int64_t processing_ns = 0;
    std::int64_t ingress_ns = 0;
    RecordKind kind = RecordKind::Tick;
    SourceIndex source = 0;
    std::string session_id;
    bool connect = false;
    std::string frame;
};

struct TruthRecord {
    std::int64_t offset_ns = 0;
    PairIndex pair = 0;
    double reference_mid_ticks = 0.0;
    std::vector<std::string> active_faults;
};

struct FaultWindow {
    std::string kind;
    std::string label;
    std::vector<SourceIndex> sources;
    std::optional<PairIndex> pair;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
};

struct TraceManifest {
    std::string trace_id;
    std::string scenario;
    std::uint64_t seed = 0;
    Timestamp time_origin{};
    std::string config_hash;
    std::int64_t duration_ms = 0;
    std::int64_t sample_interval_ms = 10;
    std::int64_t warmup_ms = 500;
    std::vector<PairIndex> pairs;
    std::vector<FaultWindow> faults;
};

struct Trace {
    TraceManifest manifest;
    std::vector<TraceRecord> records;
    std::vector<TruthRecord> truth;
};

std::string config_hash(const Config& config);

Trace generate_trace(const Config& config, const Scenario& scenario, std::uint64_t seed,
                     Timestamp origin);

nlohmann::ordered_json manifest_json(const Config& config, const TraceManifest& m);
std::string record_line(const Config& config, const TraceRecord& r);
std::string truth_line(const Config& config, const TruthRecord& t);

void write_trace(const Config& config, const Trace& trace, const std::filesystem::path& dir);
Trace read_trace(const Config& config, const std::filesystem::path& dir, bool require_truth,
                 bool check_config_hash);

}
