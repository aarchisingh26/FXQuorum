#include "fxquorum/experiment/replay.hpp"
#include "fxquorum/pricing/decimal.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <tuple>

namespace {

void usage(std::ostream& out) {
    out << "usage: fxq_replay --trace DIR [--config PATH] [--policy NAME] [--out FILE]\n"
           "                  [--timeline] [--skip-hash-check]\n"
           "policies: strict_quorum_v1 validated_single_feed_v1 optional_priority_failover_v1\n";
}

void print_timeline(const fxq::Config& config, const fxq::ReplayResult& r) {
    std::map<fxq::PairIndex,
             std::tuple<fxq::Status, fxq::Reason, std::array<bool, fxq::kSourceCount>>>
        last;
    for (const auto& s : r.samples) {
        auto key = std::make_tuple(s.status, s.reason, s.contributes);
        auto it = last.find(s.pair);
        if (it != last.end() && it->second == key) {
            continue;
        }
        last[s.pair] = key;
        std::cout << "  t=" << static_cast<double>(s.offset_ns) / 1e6 << "ms "
                  << config.pairs[s.pair].symbol << " " << fxq::to_string(s.status) << " "
                  << fxq::to_string(s.reason);
        if (s.available) {
            std::cout << " [";
            const char* sep = "";
            for (fxq::SourceIndex i = 0; i < fxq::kSourceCount; ++i) {
                if (s.contributes[i]) {
                    std::cout << sep << config.engine.sources[i];
                    sep = ",";
                }
            }
            std::cout << "]";
        }
        std::cout << "\n";
    }
}

}

int main(int argc, char** argv) {
    std::string config_path = "configs/default.json";
    std::string trace_dir;
    std::string out_file;
    std::string policy_name = "strict_quorum_v1";
    bool timeline = false;
    bool check_hash = true;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--timeline") {
            timeline = true;
            continue;
        }
        if (arg == "--skip-hash-check") {
            check_hash = false;
            continue;
        }
        if (i + 1 >= argc) {
            usage(std::cerr);
            return 2;
        }
        std::string v = argv[++i];
        if (arg == "--config") {
            config_path = v;
        } else if (arg == "--trace") {
            trace_dir = v;
        } else if (arg == "--policy") {
            policy_name = v;
        } else if (arg == "--out") {
            out_file = v;
        } else {
            usage(std::cerr);
            return 2;
        }
    }
    auto policy = fxq::spot_policy_from_string(policy_name);
    if (trace_dir.empty() || !policy) {
        usage(std::cerr);
        return 2;
    }
    try {
        auto config = fxq::load_config(config_path);
        auto trace = fxq::read_trace(config, trace_dir, false, check_hash);
        auto result = fxq::replay_trace(config, trace, *policy);

        std::size_t available = 0;
        std::size_t eligible = 0;
        auto warmup_ns = trace.manifest.warmup_ms * 1'000'000;
        for (const auto& s : result.samples) {
            if (s.offset_ns < warmup_ns) {
                continue;
            }
            ++eligible;
            available += s.available ? 1 : 0;
        }
        std::cout << trace.manifest.trace_id << " policy=" << result.policy
                  << " events=" << result.events << " samples=" << eligible
                  << " available=" << available << " adapter_rejects=" << result.adapter_rejects
                  << "\n";
        if (timeline) {
            print_timeline(config, result);
        }
        if (!out_file.empty()) {
            std::ofstream out(out_file);
            out << fxq::samples_csv_header() << "\n";
            for (const auto& s : result.samples) {
                out << fxq::sample_csv_row(config, result.policy, s) << "\n";
            }
            if (!out) {
                std::cerr << "error: cannot write " << out_file << "\n";
                return 1;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
