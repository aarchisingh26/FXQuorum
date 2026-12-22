#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/experiment/policies.hpp"
#include "fxquorum/experiment/replay.hpp"
#include "fxquorum/simulation/scenario.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

constexpr std::int64_t kMs = 1'000'000;
constexpr double kErrorThresholdBps = 5.0;

struct Options {
    std::string config_path = "configs/default.json";
    std::string scenario_dir = "configs/scenarios";
    std::vector<std::string> scenarios;
    std::uint64_t seed = 42;
    std::string origin = "2026-01-01T12:00:00Z";
    std::string out_dir = "site/data";
};

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream in(s);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (!item.empty()) {
            out.push_back(item);
        }
    }
    return out;
}

std::optional<Options> parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string arg = argv[i];
        std::string v = argv[i + 1];
        if (arg == "--config") {
            o.config_path = v;
        } else if (arg == "--scenario-dir") {
            o.scenario_dir = v;
        } else if (arg == "--scenarios") {
            o.scenarios = split(v);
        } else if (arg == "--seed") {
            o.seed = std::stoull(v);
        } else if (arg == "--origin") {
            o.origin = v;
        } else if (arg == "--out") {
            o.out_dir = v;
        } else {
            return std::nullopt;
        }
    }
    if (argc % 2 == 0 || o.scenarios.empty()) {
        return std::nullopt;
    }
    return o;
}

class ReasonTable {
public:
    int index(fxq::Reason r) {
        auto [it, inserted] = ids_.try_emplace(r, static_cast<int>(names_.size()));
        if (inserted) {
            names_.emplace_back(fxq::to_string(r));
        }
        return it->second;
    }
    const std::vector<std::string>& names() const { return names_; }

private:
    std::map<fxq::Reason, int> ids_;
    std::vector<std::string> names_;
};

int status_code(fxq::Status s) {
    switch (s) {
    case fxq::Status::Healthy:
        return 0;
    case fxq::Status::Degraded:
        return 1;
    case fxq::Status::Unavailable:
        return 2;
    }
    return 2;
}

int quality(const fxq::SampleRow& s, double truth) {
    if (!s.available) {
        return 0;
    }
    double mid = static_cast<double>(s.bid + s.ask) / 2.0;
    double error = 10'000.0 * std::abs(mid - truth) / truth;
    bool bad = error > kErrorThresholdBps || s.offset_ns >= s.valid_until_ns || s.bid <= 0 ||
               s.ask <= s.bid;
    return bad ? 2 : 1;
}

json policy_columns(const std::vector<const fxq::SampleRow*>& rows,
                    const std::vector<double>& truth, std::int64_t origin_ns,
                    ReasonTable& reasons) {
    json status = json::array();
    json reason = json::array();
    json bid = json::array();
    json ask = json::array();
    json valid = json::array();
    json contrib = json::array();
    json source_reason = json::array({json::array(), json::array(), json::array()});
    json threshold = json::array();
    json fwd_mid = json::array();
    json fwd_points = json::array();
    json q = json::array();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& s = *rows[i];
        status.push_back(status_code(s.available ? s.status : fxq::Status::Unavailable));
        reason.push_back(reasons.index(s.reason));
        bid.push_back(s.available ? s.bid : 0);
        ask.push_back(s.available ? s.ask : 0);
        valid.push_back(s.available ? (s.valid_until_ns - origin_ns) / 100'000 : -1);
        unsigned mask = 0;
        for (fxq::SourceIndex src = 0; src < fxq::kSourceCount; ++src) {
            if (s.contributes[src]) {
                mask |= 1U << src;
            }
            source_reason[src].push_back(reasons.index(s.source_reason[src]));
        }
        contrib.push_back(mask);
        threshold.push_back(s.agreement_centi_bps);
        fwd_mid.push_back(s.forward_available ? s.forward_mid : 0);
        fwd_points.push_back(s.forward_available ? s.forward_points_milli_pips : 0);
        q.push_back(quality(s, truth[i]));
    }
    return {{"status", status},
            {"reason", reason},
            {"bid", bid},
            {"ask", ask},
            {"valid_until_100us", valid},
            {"contributors", contrib},
            {"source_reason", source_reason},
            {"threshold_centi_bps", threshold},
            {"forward_mid", fwd_mid},
            {"forward_points_milli_pips", fwd_points},
            {"quality", q}};
}

std::vector<const fxq::SampleRow*> rows_for(const fxq::ReplayResult& r, fxq::PairIndex pair,
                                            std::int64_t warmup_ns) {
    std::vector<const fxq::SampleRow*> out;
    for (const auto& s : r.samples) {
        if (s.pair == pair && s.offset_ns >= warmup_ns) {
            out.push_back(&s);
        }
    }
    return out;
}

json export_scenario(const fxq::Config& config, const fxq::Config& adaptive,
                     const std::string& name, const fxq::Scenario& scenario, const Options& opt,
                     fxq::Timestamp origin) {
    auto trace = fxq::generate_trace(config, scenario, opt.seed, origin);
    const auto& m = trace.manifest;
    const std::int64_t warmup_ns = m.warmup_ms * kMs;
    std::vector<std::pair<std::string, fxq::ReplayResult>> runs;
    runs.emplace_back("strict_quorum_v1",
                      fxq::replay_trace(config, trace, fxq::SpotPolicy::StrictQuorum));
    runs.emplace_back("strict_quorum_adaptive",
                      fxq::replay_trace(adaptive, trace, fxq::SpotPolicy::StrictQuorum));
    runs.emplace_back("optional_priority_failover_v1",
                      fxq::replay_trace(config, trace, fxq::SpotPolicy::PriorityFailover));
    runs.emplace_back("naive_single_feed_v1", fxq::replay_naive(config, trace));

    std::map<std::pair<std::int64_t, fxq::PairIndex>, double> truth;
    for (const auto& t : trace.truth) {
        truth[{t.offset_ns, t.pair}] = t.reference_mid_ticks;
    }

    ReasonTable reasons;
    json pairs = json::array();
    for (fxq::PairIndex p : m.pairs) {
        const auto& pc = config.pairs[p];
        auto base = rows_for(runs.front().second, p, warmup_ns);
        json t = json::array();
        json truth_tenths = json::array();
        std::vector<double> truth_values;
        json feed_mid = json::array({json::array(), json::array(), json::array()});
        json feed_age = json::array({json::array(), json::array(), json::array()});
        for (const auto* s : base) {
            t.push_back(s->offset_ns / kMs);
            auto it = truth.find({s->offset_ns, p});
            if (it == truth.end()) {
                throw std::runtime_error("no truth at " + std::to_string(s->offset_ns));
            }
            truth_values.push_back(it->second);
            truth_tenths.push_back(std::llround(it->second * 10.0));
            for (fxq::SourceIndex src = 0; src < fxq::kSourceCount; ++src) {
                bool seen = s->feed_source_ns[src] >= 0;
                feed_mid[src].push_back(seen ? s->feed_twice_mid[src] : 0);
                feed_age[src].push_back(seen ? (s->offset_ns - s->feed_source_ns[src]) / kMs : -1);
            }
        }
        json policies = json::object();
        for (const auto& [policy, result] : runs) {
            auto rows = rows_for(result, p, warmup_ns);
            if (rows.size() != base.size()) {
                throw std::runtime_error(policy + " sampled a different number of rows");
            }
            for (std::size_t i = 0; i < rows.size(); ++i) {
                if (rows[i]->offset_ns != base[i]->offset_ns) {
                    throw std::runtime_error(policy + " sampled at different times");
                }
            }
            policies[policy] = policy_columns(rows, truth_values, 0, reasons);
        }
        pairs.push_back({{"symbol", pc.symbol},
                         {"decimals", pc.decimals},
                         {"pip_ticks", pc.pip_ticks},
                         {"forward_days", 90},
                         {"t_ms", t},
                         {"truth_tenth_ticks", truth_tenths},
                         {"feed_twice_mid", feed_mid},
                         {"feed_age_ms", feed_age},
                         {"policies", policies}});
    }
    json faults = json::array();
    for (const auto& f : m.faults) {
        json pair_symbol = nullptr;
        if (const auto& fp = f.pair) {
            pair_symbol = config.pairs[*fp].symbol;
        }
        json sources = json::array();
        for (auto s : f.sources) {
            sources.push_back(config.engine.sources[s]);
        }
        faults.push_back({{"kind", f.kind},
                          {"label", f.label},
                          {"sources", sources},
                          {"pair", pair_symbol},
                          {"start_ms", f.start_ms},
                          {"end_ms", f.end_ms}});
    }
    return {{"scenario", name},
            {"description", scenario.description},
            {"seed", opt.seed},
            {"trace_id", m.trace_id},
            {"config_hash", m.config_hash},
            {"duration_ms", m.duration_ms},
            {"sample_ms", m.sample_interval_ms},
            {"warmup_ms", m.warmup_ms},
            {"error_threshold_bps", kErrorThresholdBps},
            {"sources", config.engine.sources},
            {"statuses", {"HEALTHY", "DEGRADED", "UNAVAILABLE"}},
            {"reasons", reasons.names()},
            {"faults", faults},
            {"pairs", pairs}};
}

}

int main(int argc, char** argv) {
    auto opts = parse_args(argc, argv);
    if (!opts) {
        std::cerr
            << "usage: fxq_webexport --scenarios a,b,... [--config PATH] [--scenario-dir DIR]\n"
               "                     [--seed 42] [--origin ISO8601] [--out site/data]\n";
        return 2;
    }
    auto origin = fxq::parse_utc(opts->origin);
    if (!origin) {
        std::cerr << "bad --origin\n";
        return 2;
    }
    try {
        auto config = fxq::load_config(opts->config_path);
        auto adaptive = config;
        adaptive.agreement.mode = fxq::AgreementMode::Adaptive;
        fs::create_directories(opts->out_dir);
        json index = json::array();
        for (const auto& spec : opts->scenarios) {
            auto at = spec.find('@');
            std::string name = spec.substr(0, at);
            unsigned rotation = at == std::string::npos
                                    ? 0
                                    : static_cast<unsigned>(std::stoul(spec.substr(at + 1)));
            auto scenario = fxq::rotate_sources(
                fxq::load_scenario(fs::path(opts->scenario_dir) / (name + ".json"), config),
                rotation);
            auto doc = export_scenario(config, adaptive, name, scenario, *opts, *origin);
            doc["rotation"] = rotation;
            if (rotation != 0) {
                doc["description"] = nullptr;
            }
            std::ofstream out(fs::path(opts->out_dir) / (name + ".json"), std::ios::binary);
            out << doc.dump() << "\n";
            if (!out) {
                throw std::runtime_error("cannot write " + name + ".json");
            }
            json symbols = json::array();
            for (const auto& p : doc["pairs"]) {
                symbols.push_back(p["symbol"]);
            }
            index.push_back({{"scenario", name},
                             {"rotation", rotation},
                             {"description", doc["description"]},
                             {"duration_ms", doc["duration_ms"]},
                             {"pairs", symbols}});
        }
        std::ofstream out(fs::path(opts->out_dir) / "index.json", std::ios::binary);
        out << json{{"seed", opts->seed}, {"scenarios", index}}.dump(2) << "\n";
        std::cout << "exported " << index.size() << " scenarios to " << opts->out_dir << "\n";
    } catch (const std::exception& e) {
        std::cerr << "webexport failed: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
