#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/simulation/random.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <cstdio>
#include <fstream>
#include <limits>

namespace fxq {

namespace {

using nlohmann::ordered_json;

constexpr std::array<std::string_view, 5> kKindNames{"lifecycle", "rate", "quote", "tick",
                                                     "sample"};

std::optional<RecordKind> kind_from(std::string_view s) {
    for (std::size_t i = 0; i < kKindNames.size(); ++i) {
        if (kKindNames[i] == s) {
            return static_cast<RecordKind>(i);
        }
    }
    return std::nullopt;
}

[[noreturn]] void bad_trace(const std::string& msg) {
    throw ConfigError("trace: " + msg);
}

}

std::string_view to_string(RecordKind k) {
    return kKindNames[static_cast<std::size_t>(k)];
}

std::string config_hash(const Config& c) {
    ordered_json j;
    j["sources"] = c.engine.sources;
    j["min_quorum"] = c.engine.min_quorum;
    j["recovery"] = c.engine.recovery_consecutive_quotes;
    j["expiry_tick_ms"] = c.engine.expiry_tick.count();
    j["max_queue_age_ms"] = c.engine.max_queue_age.count();
    j["max_future_skew_ms"] = c.engine.max_future_skew.count();
    j["max_source_age_ms"] = c.engine.max_source_age.count();
    j["max_ingress_age_ms"] = c.engine.max_ingress_age.count();
    j["max_rate_age_ms"] = c.engine.max_rate_age.count();
    for (const auto& p : c.pairs) {
        j["pairs"].push_back({p.symbol, p.scale, p.pip_ticks, p.max_spread_bps, p.agreement_bps});
    }
    j["tenors"] = c.pricing.tenors_days;
    j["rate_bounds"] = {c.pricing.rate_min, c.pricing.rate_max};
    if (c.agreement.mode == AgreementMode::Adaptive) {
        const auto& a = c.agreement;
        j["agreement"] = {a.z,
                          a.horizon.count(),
                          a.floor_bps,
                          a.cap_bps,
                          a.half_life.count(),
                          a.warmup_returns,
                          a.max_quiet.count(),
                          a.max_return_gap.count(),
                          a.aggregate == VolatilityAggregate::Mean ? "mean" : "lower_median"};
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "fnv1a64:%016llx",
                  static_cast<unsigned long long>(fnv1a64(j.dump())));
    return buf;
}

ordered_json manifest_json(const Config& config, const TraceManifest& m) {
    ordered_json faults = ordered_json::array();
    for (const auto& f : m.faults) {
        ordered_json sources = ordered_json::array();
        for (auto s : f.sources) {
            sources.push_back(config.engine.sources[s]);
        }
        constexpr auto kNoPair = std::numeric_limits<PairIndex>::max();
        PairIndex p = f.pair.value_or(kNoPair);
        ordered_json pair =
            p == kNoPair ? ordered_json(nullptr) : ordered_json(config.pairs[p].symbol);
        faults.push_back({{"kind", f.kind},
                          {"label", f.label},
                          {"sources", sources},
                          {"pair", pair},
                          {"start_ms", f.start_ms},
                          {"end_ms", f.end_ms}});
    }
    ordered_json pairs = ordered_json::array();
    for (auto p : m.pairs) {
        pairs.push_back(config.pairs[p].symbol);
    }
    return {{"trace_schema_version", kTraceSchemaVersion},
            {"trace_id", m.trace_id},
            {"seed", m.seed},
            {"scenario", m.scenario},
            {"generator_version", kGeneratorVersion},
            {"latent_model", "gbm_1ms_mu0"},
            {"time_origin", format_utc(m.time_origin)},
            {"config_hash", m.config_hash},
            {"duration_ms", m.duration_ms},
            {"sample_interval_ms", m.sample_interval_ms},
            {"warmup_ms", m.warmup_ms},
            {"pairs", pairs},
            {"expected_fault_windows", faults}};
}

std::string record_line(const Config& config, const TraceRecord& r) {
    ordered_json j{{"event_index", r.index},
                   {"processing_offset_ns", r.processing_ns},
                   {"ingress_offset_ns", r.ingress_ns},
                   {"kind", to_string(r.kind)}};
    switch (r.kind) {
    case RecordKind::Lifecycle:
        j["payload"] = {{"event", r.connect ? "connect" : "disconnect"},
                        {"source_id", config.engine.sources[r.source]},
                        {"session_id", r.session_id}};
        break;
    case RecordKind::Quote:
        j["adapter_source"] = config.engine.sources[r.source];
        j["payload"] = ordered_json::parse(r.frame);
        break;
    case RecordKind::Rate:
        j["payload"] = ordered_json::parse(r.frame);
        break;
    case RecordKind::Tick:
    case RecordKind::Sample:
        break;
    }
    return j.dump();
}

std::string truth_line(const Config& config, const TruthRecord& t) {
    ordered_json j{{"offset_ns", t.offset_ns},
                   {"pair", config.pairs[t.pair].symbol},
                   {"reference_mid_ticks", t.reference_mid_ticks},
                   {"active_faults", t.active_faults}};
    return j.dump();
}

void write_trace(const Config& config, const Trace& trace, const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    std::ofstream manifest(dir / "manifest.json");
    manifest << manifest_json(config, trace.manifest).dump(2) << "\n";
    std::ofstream input(dir / "input_trace.ndjson");
    for (const auto& r : trace.records) {
        input << record_line(config, r) << "\n";
    }
    std::ofstream truth(dir / "truth.ndjson");
    for (const auto& t : trace.truth) {
        truth << truth_line(config, t) << "\n";
    }
    if (!manifest || !input || !truth) {
        throw ConfigError("failed writing trace to " + dir.string());
    }
}

Trace read_trace(const Config& config, const std::filesystem::path& dir, bool require_truth,
                 bool check_config_hash) {
    Trace trace;
    std::ifstream mf(dir / "manifest.json");
    if (!mf) {
        bad_trace("missing " + (dir / "manifest.json").string());
    }
    auto m = ordered_json::parse(mf, nullptr, false);
    if (m.is_discarded() || m.value("trace_schema_version", 0) != kTraceSchemaVersion) {
        bad_trace("manifest is invalid or has an unsupported schema version");
    }
    auto& man = trace.manifest;
    man.trace_id = m.value("trace_id", "");
    man.scenario = m.value("scenario", "");
    man.seed = m.value("seed", std::uint64_t{0});
    man.config_hash = m.value("config_hash", "");
    man.duration_ms = m.value("duration_ms", std::int64_t{0});
    man.sample_interval_ms = m.value("sample_interval_ms", std::int64_t{10});
    man.warmup_ms = m.value("warmup_ms", std::int64_t{0});
    auto origin = parse_utc(m.value("time_origin", ""));
    if (!origin || man.trace_id.empty()) {
        bad_trace("manifest lacks trace_id or time_origin");
    }
    man.time_origin = *origin;
    if (check_config_hash && man.config_hash != config_hash(config)) {
        bad_trace("config hash " + man.config_hash + " does not match current config " +
                  config_hash(config));
    }
    for (const auto& p : m.value("pairs", ordered_json::array())) {
        auto idx = config.pair_index(p.get<std::string>());
        if (!idx) {
            bad_trace("unknown pair in manifest");
        }
        man.pairs.push_back(*idx);
    }
    for (const auto& f : m.value("expected_fault_windows", ordered_json::array())) {
        FaultWindow w;
        w.kind = f.value("kind", "");
        w.label = f.value("label", "");
        for (const auto& s : f.value("sources", ordered_json::array())) {
            if (auto idx = config.source_index(s.get<std::string>())) {
                w.sources.push_back(*idx);
            }
        }
        if (f.contains("pair") && f["pair"].is_string()) {
            w.pair = config.pair_index(f["pair"].get<std::string>());
        }
        w.start_ms = f.value("start_ms", std::int64_t{0});
        w.end_ms = f.value("end_ms", std::int64_t{0});
        man.faults.push_back(std::move(w));
    }

    std::ifstream in(dir / "input_trace.ndjson");
    if (!in) {
        bad_trace("missing input_trace.ndjson");
    }
    std::string line;
    std::int64_t last_processing = std::numeric_limits<std::int64_t>::min();
    std::uint64_t expected_index = 0;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        auto j = ordered_json::parse(line, nullptr, false);
        if (j.is_discarded()) {
            bad_trace("unparsable record at index " + std::to_string(expected_index));
        }
        TraceRecord r;
        r.index = j.value("event_index", std::uint64_t{0});
        r.processing_ns = j.value("processing_offset_ns", std::int64_t{0});
        r.ingress_ns = j.value("ingress_offset_ns", r.processing_ns);
        auto kind = kind_from(j.value("kind", ""));
        if (!kind || r.index != expected_index++ || r.processing_ns < last_processing) {
            bad_trace("record " + std::to_string(r.index) +
                      " breaks ordering or has an unknown kind");
        }
        last_processing = r.processing_ns;
        r.kind = *kind;
        if (r.kind == RecordKind::Lifecycle) {
            const auto& p = j.at("payload");
            auto src = config.source_index(p.value("source_id", ""));
            if (!src) {
                bad_trace("lifecycle record for unknown source");
            }
            r.source = *src;
            r.session_id = p.value("session_id", "");
            r.connect = p.value("event", "") == "connect";
        } else if (r.kind == RecordKind::Quote) {
            auto src = config.source_index(j.value("adapter_source", ""));
            if (!src) {
                bad_trace("quote record for unknown adapter");
            }
            r.source = *src;
            r.frame = j.at("payload").dump();
        } else if (r.kind == RecordKind::Rate) {
            r.frame = j.at("payload").dump();
        }
        trace.records.push_back(std::move(r));
    }

    std::ifstream truth(dir / "truth.ndjson");
    if (!truth) {
        if (require_truth) {
            bad_trace("missing truth.ndjson");
        }
        return trace;
    }
    while (std::getline(truth, line)) {
        if (line.empty()) {
            continue;
        }
        auto j = ordered_json::parse(line, nullptr, false);
        if (j.is_discarded()) {
            bad_trace("unparsable truth record");
        }
        TruthRecord t;
        t.offset_ns = j.value("offset_ns", std::int64_t{0});
        auto pair = config.pair_index(j.value("pair", ""));
        if (!pair) {
            bad_trace("truth record for unknown pair");
        }
        t.pair = *pair;
        t.reference_mid_ticks = j.value("reference_mid_ticks", 0.0);
        t.active_faults = j.value("active_faults", std::vector<std::string>{});
        trace.truth.push_back(std::move(t));
    }
    return trace;
}

}
