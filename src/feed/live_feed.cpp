#include "fxquorum/feed/live_feed.hpp"

#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/feed/decoder.hpp"
#include "fxquorum/pricing/decimal.hpp"

#include <cmath>
#include <nlohmann/json.hpp>

namespace fxq {

std::int64_t default_start_ticks(const PairConfig& pair) {
    if (pair.symbol == "EUR/USD") {
        return 108'500 * pair.scale / 100'000;
    }
    if (pair.symbol == "USD/CAD") {
        return 135'000 * pair.scale / 100'000;
    }
    if (pair.symbol == "USD/JPY") {
        return 150 * pair.scale;
    }
    return pair.scale;
}

LiveFeeds::LiveFeeds(const Config& config, EngineRunner& runner, const Clock& clock,
                     std::uint64_t seed, IngressObserver* ingress)
    : config_(config), runner_(runner), clock_(clock), seed_(seed), ingress_(ingress),
      origin_(clock.now()) {}

LiveFeeds::~LiveFeeds() {
    stop();
}

void LiveFeeds::start() {
    if (!threads_.empty()) {
        return;
    }
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        threads_.emplace_back([this, s](const std::stop_token& stop) { run_source(s, stop); });
    }
    threads_.emplace_back([this](const std::stop_token& stop) { run_rates(stop); });
}

void LiveFeeds::stop() {
    for (auto& t : threads_) {
        t.request_stop();
    }
    threads_.clear();
}

void LiveFeeds::set_frozen(SourceIndex source, bool frozen) {
    controls_[source].frozen.store(frozen, std::memory_order_relaxed);
}

void LiveFeeds::set_connected(SourceIndex source, bool connected) {
    controls_[source].connected.store(connected, std::memory_order_relaxed);
}

std::string LiveFeeds::make_frame(SourceIndex source, PairIndex pair, const std::string& session,
                                  std::uint64_t sequence, Timestamp now,
                                  std::mt19937_64& rng) const {
    const auto& pc = config_.pairs[pair];
    double seconds = std::chrono::duration<double>(now - origin_).count();
    double start = static_cast<double>(default_start_ticks(pc));
    double reference = start * (1.0 + 0.0002 * std::sin(seconds / 7.0 + static_cast<double>(pair)));
    std::uniform_int_distribution<int> noise(-1, 1);
    auto mid = static_cast<std::int64_t>(std::llround(reference)) + noise(rng);
    std::int64_t half_spread = 2 + static_cast<std::int64_t>(source);

    nlohmann::json frame{{"type", "quote"},
                         {"schema_version", 1},
                         {"source_id", config_.engine.sources[source]},
                         {"session_id", session},
                         {"pair", pc.symbol},
                         {"sequence", sequence},
                         {"source_timestamp", format_utc(now)},
                         {"bid", format_decimal(mid - half_spread, pc.decimals)},
                         {"ask", format_decimal(mid + half_spread, pc.decimals)}};
    return frame.dump();
}

void LiveFeeds::run_rates(const std::stop_token& stop) {
    std::uint64_t version = 0;
    std::mutex m;
    std::condition_variable_any cv;
    while (!stop.stop_requested()) {
        if (!rates_frozen_.load(std::memory_order_relaxed)) {
            Timestamp now = clock_.now();
            nlohmann::json frame{{"type", "rate_snapshot"},
                                 {"schema_version", 1},
                                 {"version", ++version},
                                 {"as_of", format_utc(now)},
                                 {"rates", nlohmann::json::object()}};
            std::vector<std::string> ccys;
            for (const auto& p : config_.pairs) {
                ccys.push_back(p.base);
                ccys.push_back(p.quote);
            }
            for (const auto& ccy : ccys) {
                std::string r = ccy == "EUR"   ? "0.0250"
                                : ccy == "USD" ? "0.0400"
                                : ccy == "CAD" ? "0.0300"
                                : ccy == "JPY" ? "0.0050"
                                               : "0.0200";
                frame["rates"][ccy] = r;
            }
            auto decoded = decode_rate_snapshot(frame.dump(), clock_.now(), config_);
            note(0, "rate");
            std::visit([&](auto& e) { runner_.submit_for(std::move(e), Millis{100}, stop); },
                       decoded);
        }
        std::unique_lock lock(m);
        cv.wait_for(lock, stop, config_.simulation.rate_refresh, [] { return false; });
    }
}

void LiveFeeds::run_source(SourceIndex source, const std::stop_token& stop) {
    std::mt19937_64 rng(seed_ * 1'000'003 + source);
    auto& control = controls_[source];
    int generation = 0;
    bool online = false;
    std::string session;
    std::vector<std::uint64_t> sequences(config_.pairs.size(), 0);
    auto next = std::chrono::steady_clock::now();

    while (!stop.stop_requested()) {
        bool want_online = control.connected.load(std::memory_order_relaxed);
        if (want_online && !online) {
            session = config_.engine.sources[source] + "-" + std::to_string(++generation);
            std::fill(sequences.begin(), sequences.end(), 0);
            online = runner_.submit_for(SourceConnected{source, session, clock_.now()}, Millis{100},
                                        stop);
        } else if (!want_online && online) {
            runner_.submit_for(SourceDisconnected{source, session, clock_.now(), "operator"},
                               Millis{100}, stop);
            note(source, "disconnect");
            online = false;
        }

        if (online) {
            bool frozen = control.frozen.load(std::memory_order_relaxed);
            for (PairIndex p = 0; p < config_.pairs.size(); ++p) {
                std::uint64_t seq = ++sequences[p];
                if (frozen) {
                    continue;
                }
                Timestamp now = clock_.now();
                auto frame = make_frame(source, p, session, seq, now, rng);
                auto decoded = decode_quote(frame, source, clock_.now(), config_);
                if (auto* q = std::get_if<QuoteReceived>(&decoded)) {
                    note(source, "quote");
                    runner_.submit(std::move(*q));
                } else if (auto* r = std::get_if<QuoteRejected>(&decoded)) {
                    note(source, "quote");
                    runner_.submit(std::move(*r));
                } else {
                    note(source, "adapter_reject");
                    adapter_rejects_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        next += config_.simulation.quote_interval;
        std::mutex m;
        std::unique_lock lock(m);
        std::condition_variable_any cv;
        cv.wait_until(lock, stop, next, [] { return false; });
    }
}

}
