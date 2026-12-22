#include "fxquorum/config/config.hpp"
#include "fxquorum/engine/engine.hpp"
#include "fxquorum/engine/runner.hpp"
#include "fxquorum/telemetry/metrics.hpp"
#include "fxquorum/telemetry/process.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

using json = nlohmann::ordered_json;
using Clock = std::chrono::steady_clock;

namespace {

struct Options {
    std::string config_path = "configs/default.json";
    std::vector<double> rates{1'000, 5'000, 10'000, 25'000, 50'000, 100'000, 200'000, 400'000};
    double duration_s = 5.0;
    double warmup_s = 1.0;
    std::size_t queue_capacity = 0;
    std::string out;
    int trials = 1;
    bool record = true;
};

std::vector<double> parse_list(const std::string& s) {
    std::vector<double> out;
    std::stringstream in(s);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (!item.empty()) {
            out.push_back(std::stod(item));
        }
    }
    return out;
}

std::optional<Options> parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        std::string v = argv[i + 1];
        if (a == "--config") {
            o.config_path = v;
        } else if (a == "--rates") {
            o.rates = parse_list(v);
        } else if (a == "--duration-s") {
            o.duration_s = std::stod(v);
        } else if (a == "--warmup-s") {
            o.warmup_s = std::stod(v);
        } else if (a == "--queue-capacity") {
            o.queue_capacity = std::stoul(v);
        } else if (a == "--trials") {
            o.trials = std::max(1, std::stoi(v));
        } else if (a == "--record-latency") {
            o.record = v != "0";
        } else if (a == "--out") {
            o.out = v;
        } else {
            return std::nullopt;
        }
    }
    if (argc % 2 == 0) {
        return std::nullopt;
    }
    return o;
}

class Recorder final : public fxq::EngineObserver {
public:
    Recorder(fxq::EngineObserver& next, std::size_t capacity) : next_(next) {
        processing_.reserve(capacity);
        queue_wait_.reserve(capacity);
    }

    std::atomic<bool> recording{false};

    void on_event(std::string_view kind, fxq::Nanos d) override {
        next_.on_event(kind, d);
        if (kind == "quote" && recording.load(std::memory_order_relaxed)) {
            keep(processing_, d.count());
        }
    }
    void on_queue_wait(std::string_view kind, fxq::Nanos d) override {
        next_.on_queue_wait(kind, d);
        if (kind == "quote" && recording.load(std::memory_order_relaxed)) {
            keep(queue_wait_, d.count());
        }
    }
    void on_quote(fxq::SourceIndex s, fxq::PairIndex p, fxq::Outcome o, fxq::Reason r) override {
        next_.on_quote(s, p, o, r);
        if (o != fxq::Outcome::Accepted) {
            not_accepted_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void on_decision(fxq::PairIndex p, const fxq::SpotDecision& d) override {
        next_.on_decision(p, d);
    }
    void on_publish(const std::shared_ptr<const fxq::SnapshotBundle>& b) override {
        next_.on_publish(b);
        publications_.fetch_add(1, std::memory_order_relaxed);
    }

    std::vector<std::int64_t>& processing() { return processing_; }
    std::vector<std::int64_t>& queue_wait() { return queue_wait_; }
    std::uint64_t dropped_records() const { return dropped_; }
    std::uint64_t not_accepted() const { return not_accepted_.load(); }
    std::uint64_t publications() const { return publications_.load(); }

private:
    void keep(std::vector<std::int64_t>& v, std::int64_t ns) {
        if (v.size() < v.capacity()) {
            v.push_back(ns);
        } else {
            ++dropped_;
        }
    }

    fxq::EngineObserver& next_;
    std::vector<std::int64_t> processing_;
    std::vector<std::int64_t> queue_wait_;
    std::uint64_t dropped_ = 0;
    std::atomic<std::uint64_t> not_accepted_{0};
    std::atomic<std::uint64_t> publications_{0};
};

json exact_percentiles(std::vector<std::int64_t>& v) {
    if (v.empty()) {
        return nullptr;
    }
    std::sort(v.begin(), v.end());
    auto rank = [&](double q) {
        auto idx = static_cast<std::size_t>(std::ceil(q * static_cast<double>(v.size())));
        return static_cast<double>(v[std::clamp<std::size_t>(idx, 1, v.size()) - 1]) / 1e3;
    };
    return {{"samples", v.size()},    {"p50_us", rank(0.5)},
            {"p95_us", rank(0.95)},   {"p99_us", rank(0.99)},
            {"p999_us", rank(0.999)}, {"max_us", static_cast<double>(v.back()) / 1e3}};
}

std::map<double, double> quote_buckets(const std::string& scrape, const std::string& metric) {
    std::map<double, double> out;
    std::istringstream in(scrape);
    std::string line;
    std::string prefix = metric + "_bucket{kind=\"quote\",le=\"";
    while (std::getline(in, line)) {
        if (line.rfind(prefix, 0) != 0) {
            continue;
        }
        auto le_end = line.find('"', prefix.size());
        std::string le = line.substr(prefix.size(), le_end - prefix.size());
        double bound = le == "+Inf" ? INFINITY : std::stod(le);
        out[bound] = std::stod(line.substr(line.rfind(' ') + 1));
    }
    return out;
}

json histogram_estimate(const std::map<double, double>& before,
                        const std::map<double, double>& after) {
    std::vector<std::pair<double, double>> cum;
    for (const auto& [le, count] : after) {
        auto it = before.find(le);
        cum.emplace_back(le, count - (it == before.end() ? 0 : it->second));
    }
    if (cum.empty() || cum.back().second <= 0) {
        return nullptr;
    }
    double total = cum.back().second;
    auto quantile = [&](double q) -> json {
        double target = q * total;
        double prev_le = 0;
        double prev_count = 0;
        for (const auto& [le, count] : cum) {
            if (count >= target) {
                if (std::isinf(le)) {
                    return std::string("> ") + std::to_string(prev_le * 1e6) + " us";
                }
                double frac =
                    count == prev_count ? 1.0 : (target - prev_count) / (count - prev_count);
                return (prev_le + (le - prev_le) * frac) * 1e6;
            }
            prev_le = le;
            prev_count = count;
        }
        return nullptr;
    };
    return {{"method", "linear interpolation within Prometheus buckets"},
            {"p50_us", quantile(0.5)},
            {"p95_us", quantile(0.95)},
            {"p99_us", quantile(0.99)}};
}

json run_step(const fxq::Config& config, double rate, const Options& opt) {
    fxq::SystemClock clock;
    fxq::SnapshotStore store;
    fxq::Metrics metrics(config);
    auto expected = opt.record ? static_cast<std::size_t>(rate * opt.duration_s * 1.5) + 1'000 : 0;
    Recorder recorder(metrics, expected);
    fxq::Engine engine(config, fxq::SpotPolicy::StrictQuorum, "loadtest", store, &recorder);
    auto capacity = opt.queue_capacity ? opt.queue_capacity : config.engine.queue_capacity;
    fxq::EngineRunner runner(engine, clock, capacity, config.engine.expiry_tick, 256, &recorder);
    runner.start();

    for (fxq::SourceIndex s = 0; s < fxq::kSourceCount; ++s) {
        runner.submit_for(fxq::SourceConnected{s, config.engine.sources[s] + "-load", clock.now()},
                          fxq::Millis{1'000}, std::stop_token{});
    }

    auto rates_at = [&](std::uint64_t version) {
        fxq::RateSnapshot snap;
        snap.version = version;
        snap.as_of = clock.now();
        for (const auto& pc : config.pairs) {
            for (const auto& ccy : {pc.base, pc.quote}) {
                if (!snap.rate(ccy)) {
                    snap.rates.emplace_back(ccy, ccy == "JPY" ? 50'000 : 3'000'000);
                }
            }
        }
        return fxq::RateReceived{snap, snap.as_of};
    };
    runner.submit_for(rates_at(1), fxq::Millis{1'000}, std::stop_token{});

    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> offered{0};
    std::atomic<std::uint64_t> refused{0};
    static constexpr std::array<std::int64_t, 3> kMids{108500, 136000, 150000};
    auto pairs = config.pairs.size();
    auto producer = [&](fxq::SourceIndex source) {
        double per_source = rate / fxq::kSourceCount;
        std::string session = config.engine.sources[source] + "-load";
        std::vector<std::uint64_t> seq(pairs, 0);
        while (!go.load()) {
            std::this_thread::yield();
        }
        auto start = Clock::now();
        std::uint64_t sent = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
            auto due = static_cast<std::uint64_t>(elapsed * per_source);
            while (sent < due && !stop.load(std::memory_order_relaxed)) {
                auto p = static_cast<fxq::PairIndex>(sent % pairs);
                auto t = clock.now();
                fxq::Quote q;
                q.source = source;
                q.pair = p;
                q.session_id = session;
                q.sequence = ++seq[p];
                q.source_time = t;
                q.received_at = t;
                std::int64_t mid =
                    kMids[p % kMids.size()] + static_cast<std::int64_t>((sent + source) % 3) - 1;
                q.bid = mid - 2;
                q.ask = mid + 2;
                offered.fetch_add(1, std::memory_order_relaxed);
                if (!runner.submit(fxq::QuoteReceived{std::move(q)})) {
                    refused.fetch_add(1, std::memory_order_relaxed);
                }
                ++sent;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    std::vector<std::jthread> producers;
    producers.reserve(fxq::kSourceCount);
    for (fxq::SourceIndex s = 0; s < fxq::kSourceCount; ++s) {
        producers.emplace_back(producer, s);
    }
    go.store(true);
    std::this_thread::sleep_for(std::chrono::duration<double>(opt.warmup_s));

    auto scrape_before = metrics.scrape({});
    auto offered0 = offered.load();
    auto refused0 = refused.load();
    auto processed0 = runner.processed();
    auto cpu0 = fxq::process_stats().cpu_seconds;
    auto rss0 = fxq::process_stats().resident_bytes;
    recorder.recording.store(true);
    auto t0 = Clock::now();
    std::size_t max_depth = 0;
    double rss_max = rss0;
    json rss_series = json::array();
    json heap_series = json::array();
    auto next_rss = t0;
    auto next_rates = t0 + std::chrono::seconds(10);
    std::uint64_t rate_version = 1;
    while (Clock::now() - t0 < std::chrono::duration<double>(opt.duration_s)) {
        max_depth = std::max(max_depth, runner.queue_depth());
        if (Clock::now() >= next_rss) {
            auto now_stats = fxq::process_stats();
            rss_series.push_back(now_stats.resident_bytes / 1e6);
            heap_series.push_back(now_stats.heap_in_use_bytes / 1e6);
            rss_max = std::max(rss_max, now_stats.resident_bytes);
            next_rss += std::chrono::seconds(5);
        }
        if (Clock::now() >= next_rates) {
            runner.submit_for(rates_at(++rate_version), fxq::Millis{100}, std::stop_token{});
            next_rates += std::chrono::seconds(10);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    recorder.recording.store(false);
    double seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    auto offered_n = offered.load() - offered0;
    auto refused_n = refused.load() - refused0;
    auto processed_n = runner.processed() - processed0;
    auto stats = fxq::process_stats();
    rss_max = std::max(rss_max, stats.resident_bytes);
    auto scrape_after = metrics.scrape({});
    stop.store(true);
    producers.clear();
    runner.stop();

    auto bucket_before = quote_buckets(scrape_before, "fxq_event_processing_seconds");
    auto bucket_after = quote_buckets(scrape_after, "fxq_event_processing_seconds");
    auto wait_before = quote_buckets(scrape_before, "fxq_queue_wait_seconds");
    auto wait_after = quote_buckets(scrape_after, "fxq_queue_wait_seconds");
    return {{"target_rate", rate},
            {"measured_seconds", seconds},
            {"offered", offered_n},
            {"offered_rate", static_cast<double>(offered_n) / seconds},
            {"refused_overload", refused_n},
            {"processed_events", processed_n},
            {"achieved_rate", static_cast<double>(processed_n) / seconds},
            {"refused_fraction",
             offered_n ? static_cast<double>(refused_n) / static_cast<double>(offered_n) : 0.0},
            {"queue_capacity", capacity},
            {"max_queue_depth", max_depth},
            {"publications", recorder.publications()},
            {"not_accepted_quotes", recorder.not_accepted()},
            {"processing_exact", exact_percentiles(recorder.processing())},
            {"processing_histogram", histogram_estimate(bucket_before, bucket_after)},
            {"queue_wait_exact", exact_percentiles(recorder.queue_wait())},
            {"queue_wait_histogram", histogram_estimate(wait_before, wait_after)},
            {"dropped_latency_records", recorder.dropped_records()},
            {"cpu_seconds", stats.cpu_seconds - cpu0},
            {"cpu_cores_used", (stats.cpu_seconds - cpu0) / seconds},
            {"rss_start_mb", rss0 / 1e6},
            {"rss_end_mb", stats.resident_bytes / 1e6},
            {"rss_max_mb", rss_max / 1e6},
            {"rss_every_5s_mb", rss_series},
            {"heap_in_use_every_5s_mb", heap_series}};
}

std::string cell(const json& j, const char* key) {
    if (j.is_null() || !j.contains(key)) {
        return "n/a";
    }
    std::ostringstream o;
    if (j[key].is_string()) {
        o << j[key].get<std::string>();
    } else {
        o << std::fixed << std::setprecision(2) << j[key].get<double>();
    }
    return o.str();
}

}

int main(int argc, char** argv) {
    auto opt = parse_args(argc, argv);
    if (!opt) {
        std::cerr
            << "usage: fxq_loadtest [--config PATH] [--rates 1000,5000,...] [--duration-s 5]\n"
               "                    [--warmup-s 1] [--trials 1] [--queue-capacity N] [--out "
               "FILE]\n";
        return 2;
    }
    auto config = fxq::load_config(opt->config_path);
    json steps = json::array();
    std::cout << std::left << std::setw(9) << "offered/s" << std::setw(11) << "achieved/s"
              << std::setw(10) << "refused%" << std::setw(8) << "maxQ" << std::setw(26)
              << "proc us p50/p99 (exact)" << std::setw(20) << "proc p99 (hist)" << std::setw(24)
              << "wait us p50/p99 (exact)" << "cores\n";
    for (double rate : opt->rates) {
        for (int trial = 0; trial < opt->trials; ++trial) {
            auto r = run_step(config, rate, *opt);
            r["trial"] = trial + 1;
            const auto& pe = r["processing_exact"];
            const auto& ph = r["processing_histogram"];
            const auto& we = r["queue_wait_exact"];
            std::ostringstream row;
            row << std::fixed << std::setprecision(0) << std::left << std::setw(9)
                << r["offered_rate"].get<double>() << std::setw(11)
                << r["achieved_rate"].get<double>() << std::setprecision(2) << std::setw(10)
                << r["refused_fraction"].get<double>() * 100 << std::setw(8)
                << r["max_queue_depth"].get<std::size_t>() << std::setw(26)
                << (cell(pe, "p50_us") + " / " + cell(pe, "p99_us")) << std::setw(20)
                << cell(ph, "p99_us") << std::setw(24)
                << (cell(we, "p50_us") + " / " + cell(we, "p99_us"))
                << r["cpu_cores_used"].get<double>();
            std::cout << row.str() << "\n" << std::flush;
            steps.push_back(std::move(r));
        }
    }
    if (!opt->out.empty()) {
        std::ofstream out(opt->out);
        out << json{{"workload",
                     "3 sources, all configured pairs, fresh agreeing quotes, strict quorum, "
                     "metrics observer attached; excludes JSON decode and HTTP"},
                    {"duration_s", opt->duration_s},
                    {"warmup_s", opt->warmup_s},
                    {"trials", opt->trials},
                    {"steps", steps}}
                   .dump(2)
            << "\n";
    }
    return 0;
}
