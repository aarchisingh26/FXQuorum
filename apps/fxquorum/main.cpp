#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/engine/engine.hpp"
#include "fxquorum/engine/runner.hpp"
#include "fxquorum/feed/live_feed.hpp"
#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/forward.hpp"

#include <csignal>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_interrupted{false};

void on_signal(int) {
    g_interrupted.store(true);
}

struct Options {
    std::string config_path = "configs/default.json";
    bool check_only = false;
    std::optional<std::int64_t> duration_ms;
    std::optional<std::uint64_t> seed;
    std::string instance_id = "local";
};

void usage(std::ostream& out) {
    out << "usage: fxquorum [--config PATH] [--check-config] [--duration-ms N] [--seed N]\n"
           "                [--instance-id ID]\n";
}

std::optional<Options> parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> std::optional<std::string> {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            return std::string(argv[++i]);
        };
        if (arg == "--check-config") {
            o.check_only = true;
            continue;
        }
        auto v = value();
        if (!v) {
            return std::nullopt;
        }
        try {
            if (arg == "--config") {
                o.config_path = *v;
            } else if (arg == "--duration-ms") {
                o.duration_ms = std::stoll(*v);
            } else if (arg == "--seed") {
                o.seed = std::stoull(*v);
            } else if (arg == "--instance-id") {
                o.instance_id = *v;
            } else {
                return std::nullopt;
            }
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    return o;
}

std::string summary_line(const fxq::Config& config, const fxq::PairSnapshot& ps) {
    const auto& pc = config.pairs[ps.pair];
    std::ostringstream out;
    out << pc.symbol << " " << fxq::to_string(ps.spot.status) << " v" << ps.version;
    if (ps.spot.available()) {
        out << " " << fxq::format_decimal(ps.spot.bid, pc.decimals) << "/"
            << fxq::format_decimal(ps.spot.ask, pc.decimals) << " [";
        for (std::size_t i = 0; i < ps.spot.contributors.size(); ++i) {
            out << (i ? "," : "") << config.engine.sources[ps.spot.contributors[i].source];
        }
        out << "]";
        if (const auto* f = ps.forward(90); f && f->price) {
            out << " fwd90=" << fxq::format_decimal(f->price->mid, pc.decimals) << " ("
                << fxq::format_decimal(f->price->points_milli_pips, fxq::kPointsDecimals)
                << " pips)";
        }
    } else {
        out << " " << fxq::to_string(ps.spot.reason);
    }
    return out.str();
}

}

int main(int argc, char** argv) {
    auto opts = parse_args(argc, argv);
    if (!opts) {
        usage(std::cerr);
        return 2;
    }

    fxq::Config config;
    try {
        config = fxq::load_config(opts->config_path);
    } catch (const fxq::ConfigError& e) {
        std::cerr << "config error: " << e.what() << "\n";
        return 1;
    }
    std::cout << "config ok: " << fxq::describe(config) << "\n";
    if (opts->check_only) {
        return 0;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    fxq::SystemClock clock;
    fxq::SnapshotStore store;
    fxq::Engine engine(config, fxq::SpotPolicy::StrictQuorum, opts->instance_id, store);
    fxq::EngineRunner runner(engine, clock, config.engine.queue_capacity,
                             config.engine.expiry_tick);
    fxq::LiveFeeds feeds(config, runner, clock, opts->seed.value_or(config.simulation.seed));

    runner.start();
    feeds.start();

    auto duration = fxq::Millis{opts->duration_ms.value_or(config.simulation.duration.count())};
    auto deadline = std::chrono::steady_clock::now() + duration;
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!g_interrupted.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (std::chrono::steady_clock::now() >= next_report) {
            next_report += std::chrono::seconds(1);
            auto bundle = store.load();
            std::cout << fxq::format_utc(clock.now()) << " rev=" << bundle->revision
                      << " queue=" << runner.queue_depth() << "\n";
            for (const auto& ps : bundle->pairs) {
                std::cout << "  " << summary_line(config, ps) << "\n";
            }
        }
    }

    feeds.stop();
    runner.stop();
    std::cout << "stopped: processed=" << runner.processed() << " overloads=" << runner.overloads()
              << "\n";
    return 0;
}
