#include "fxquorum/api/server.hpp"
#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/engine/engine.hpp"
#include "fxquorum/engine/runner.hpp"
#include "fxquorum/feed/live_feed.hpp"
#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/forward.hpp"
#include "fxquorum/telemetry/audit.hpp"
#include "fxquorum/telemetry/metrics.hpp"

#include <array>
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

struct ChaosStep {
    std::int64_t at_s;
    std::string_view label;
    int source;
    bool frozen;
    bool connected;
    bool rates_frozen;
};

constexpr std::int64_t kChaosCycleS = 240;
constexpr std::array<ChaosStep, 8> kChaos{{
    {30, "freeze feed-c", 2, true, true, false},
    {50, "thaw feed-c", 2, false, true, false},
    {80, "disconnect feed-b", 1, false, false, false},
    {90, "disconnect feed-c", 2, false, false, false},
    {110, "reconnect feed-b", 1, false, true, false},
    {115, "reconnect feed-c", 2, false, true, false},
    {150, "freeze rates", -1, false, true, true},
    {240, "thaw rates", -1, false, true, false},
}};

struct Options {
    std::string config_path = "configs/default.json";
    bool check_only = false;
    std::optional<std::int64_t> duration_ms;
    std::optional<std::uint64_t> seed;
    std::string instance_id = "local";
    std::optional<std::string> listen;
    std::optional<std::string> agreement;
    bool quiet = false;
    bool chaos = false;
};

void usage(std::ostream& out) {
    out << "usage: fxquorum [--config PATH] [--check-config] [--duration-ms N] [--seed N]\n"
           "                [--instance-id ID] [--listen HOST:PORT] [--agreement static|adaptive]\n"
           "                [--quiet] [--chaos]\n";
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
        if (arg == "--chaos") {
            o.chaos = true;
            continue;
        }
        if (arg == "--quiet") {
            o.quiet = true;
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
            } else if (arg == "--listen") {
                o.listen = *v;
            } else if (arg == "--agreement" && (*v == "static" || *v == "adaptive")) {
                o.agreement = *v;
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
    if (opts->agreement) {
        config.agreement.mode = *opts->agreement == "adaptive" ? fxq::AgreementMode::Adaptive
                                                               : fxq::AgreementMode::Static;
    }
    std::cout << "config ok: " << fxq::describe(config) << "\n";
    if (opts->check_only) {
        return 0;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    if (opts->listen) {
        auto colon = opts->listen->rfind(':');
        if (colon == std::string::npos) {
            usage(std::cerr);
            return 2;
        }
        config.http.host = opts->listen->substr(0, colon);
        config.http.port = static_cast<std::uint16_t>(std::stoi(opts->listen->substr(colon + 1)));
    }

    fxq::SystemClock clock;
    fxq::SnapshotStore store;
    fxq::ApiCounters api_counters;
    fxq::Logger logger(std::cerr);
    fxq::Metrics metrics(config);
    fxq::AuditLog audit(config, logger);
    fxq::EngineRunner* runner_ptr = nullptr;
    fxq::HttpServer* server_ptr = nullptr;

    fxq::ApiContext api{config, store, clock};
    api.heartbeat_limit =
        std::max<fxq::Nanos>(std::chrono::seconds(1), config.engine.expiry_tick * 40);
    api.counters = &api_counters;
    api.ready = [&] {
        return runner_ptr && runner_ptr->running();
    };
    api.heartbeat = [&] {
        return runner_ptr ? runner_ptr->heartbeat() : fxq::Timestamp{};
    };
    api.metrics = [&] {
        fxq::ScrapeInputs in;
        in.bundle = store.load();
        in.now = clock.now();
        if (runner_ptr) {
            in.queue_depth = runner_ptr->queue_depth();
            in.overloads = runner_ptr->overloads();
        }
        in.expired_spot_reads = api_counters.expired_spot_reads.load();
        in.expired_forward_reads = api_counters.expired_forward_reads.load();
        if (server_ptr) {
            in.server = server_ptr->stats();
        }
        return metrics.scrape(in);
    };

    fxq::ServerOptions server_opts;
    server_opts.host = config.http.host;
    server_opts.port = config.http.port;
    server_opts.max_sse_subscribers = config.engine.max_sse_subscribers;
    server_opts.read_header_timeout = config.http.read_header_timeout;
    server_opts.idle_timeout = config.http.idle_timeout;
    fxq::HttpServer server(api, server_opts, &metrics);
    server_ptr = &server;

    fxq::ObserverList observers;
    observers.add(&metrics);
    observers.add(&audit);
    observers.add(&server);
    fxq::Engine engine(config, fxq::SpotPolicy::StrictQuorum, opts->instance_id, store, &observers);
    fxq::EngineRunner runner(engine, clock, config.engine.queue_capacity, config.engine.expiry_tick,
                             256, &observers);
    runner_ptr = &runner;
    fxq::LiveFeeds feeds(config, runner, clock, opts->seed.value_or(config.simulation.seed),
                         &metrics);

    try {
        server.start();
    } catch (const std::exception& e) {
        std::cerr << "cannot listen on " << config.http.host << ":" << config.http.port << ": "
                  << e.what() << "\n";
        return 1;
    }
    std::cout << "listening on http://" << config.http.host << ":" << server.port() << "\n"
              << std::flush;
    logger.log(fxq::LogLevel::Info, "engine_started",
               {{"instance", opts->instance_id},
                {"listen", config.http.host + ":" + std::to_string(server.port())},
                {"config", fxq::describe(config)},
                {"agreement",
                 config.agreement.mode == fxq::AgreementMode::Adaptive ? "adaptive" : "static"}});
    runner.start();
    feeds.start();

    auto duration = fxq::Millis{opts->duration_ms.value_or(config.simulation.duration.count())};
    auto deadline = std::chrono::steady_clock::now() + duration;
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto started = std::chrono::steady_clock::now();
    std::int64_t chaos_done = 0;
    while (!g_interrupted.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (opts->chaos) {
            auto elapsed_s = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
            while (true) {
                auto cycle = chaos_done / static_cast<std::int64_t>(kChaos.size());
                const auto& step = kChaos[static_cast<std::size_t>(chaos_done) % kChaos.size()];
                if (cycle * kChaosCycleS + step.at_s > elapsed_s) {
                    break;
                }
                if (step.source < 0) {
                    feeds.set_rates_frozen(step.rates_frozen);
                } else {
                    auto src = static_cast<fxq::SourceIndex>(step.source);
                    feeds.set_frozen(src, step.frozen);
                    feeds.set_connected(src, step.connected);
                }
                logger.log(fxq::LogLevel::Warn, "chaos_step",
                           {{"step", step.label}, {"cycle", cycle}, {"synthetic", true}});
                ++chaos_done;
            }
        }
        if (!opts->quiet && std::chrono::steady_clock::now() >= next_report) {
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
    server.stop();
    logger.log(fxq::LogLevel::Info, "engine_stopped",
               {{"processed", runner.processed()},
                {"overloads", runner.overloads()},
                {"log_dropped", logger.dropped()}});
    logger.flush();
    std::cout << "stopped: processed=" << runner.processed() << " overloads=" << runner.overloads()
              << "\n";
    return 0;
}
