#pragma once

#include "fxquorum/quorum/policy.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <array>
#include <vector>

namespace fxq {

struct SampleRow {
    std::int64_t offset_ns = 0;
    PairIndex pair = 0;
    Status status = Status::Unavailable;
    Reason reason = Reason::None;
    bool available = false;
    bool expired_view = false;
    std::int64_t bid = 0;
    std::int64_t ask = 0;
    std::int64_t valid_until_ns = 0;
    std::uint64_t version = 0;
    std::int64_t agreement_centi_bps = 0;
    std::array<bool, kSourceCount> contributes{};
    std::array<Reason, kSourceCount> source_reason{};
    bool forward_available = false;
    Reason forward_reason = Reason::None;
    std::int64_t forward_mid = 0;
    std::int64_t forward_points_milli_pips = 0;
    std::array<std::int64_t, kSourceCount> feed_twice_mid{};
    std::array<std::int64_t, kSourceCount> feed_source_ns{};
};

struct QuoteOutcome {
    std::int64_t offset_ns = 0;
    SourceIndex source = 0;
    PairIndex pair = 0;
    Outcome outcome = Outcome::Accepted;
    Reason reason = Reason::None;
};

struct ReplayResult {
    std::string policy;
    std::vector<SampleRow> samples;
    std::vector<QuoteOutcome> outcomes;
    std::uint64_t events = 0;
    std::uint64_t adapter_rejects = 0;
};

ReplayResult replay_trace(const Config& config, const Trace& trace, SpotPolicy policy);

std::string samples_csv_header();
std::string sample_csv_row(const Config& config, const std::string& policy, const SampleRow& row);

}
