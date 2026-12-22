#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <iostream>
#include <optional>
#include <string>

namespace {

void usage(std::ostream& out) {
    out << "usage: fxq_simulator --scenario PATH --out DIR [--config PATH] [--seed N]\n"
           "                     [--duration-ms N] [--origin RFC3339]\n";
}

}

int main(int argc, char** argv) {
    std::string config_path = "configs/default.json";
    std::string scenario_path;
    std::string out_dir;
    std::optional<std::uint64_t> seed;
    std::optional<std::int64_t> duration;
    std::string origin_text = "2026-01-01T12:00:00Z";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (i + 1 >= argc) {
            usage(std::cerr);
            return 2;
        }
        std::string v = argv[++i];
        try {
            if (arg == "--config") {
                config_path = v;
            } else if (arg == "--scenario") {
                scenario_path = v;
            } else if (arg == "--out") {
                out_dir = v;
            } else if (arg == "--seed") {
                seed = std::stoull(v);
            } else if (arg == "--duration-ms") {
                duration = std::stoll(v);
            } else if (arg == "--origin") {
                origin_text = v;
            } else {
                usage(std::cerr);
                return 2;
            }
        } catch (const std::exception&) {
            usage(std::cerr);
            return 2;
        }
    }
    auto origin = fxq::parse_utc(origin_text);
    if (scenario_path.empty() || out_dir.empty() || !origin) {
        usage(std::cerr);
        return 2;
    }
    try {
        auto config = fxq::load_config(config_path);
        auto scenario = fxq::load_scenario(scenario_path, config);
        if (duration) {
            scenario.duration_ms = *duration;
        }
        auto trace =
            fxq::generate_trace(config, scenario, seed.value_or(config.simulation.seed), *origin);
        fxq::write_trace(config, trace, out_dir);
        std::cout << trace.manifest.trace_id << ": " << trace.records.size() << " records, "
                  << trace.truth.size() << " truth rows -> " << out_dir << "\n";
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
