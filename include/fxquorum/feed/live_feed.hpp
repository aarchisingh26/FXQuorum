#pragma once

#include "fxquorum/engine/runner.hpp"
#include "fxquorum/feed/ingress.hpp"

#include <array>
#include <atomic>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace fxq {

std::int64_t default_start_ticks(const PairConfig& pair);

class LiveFeeds {
public:
    LiveFeeds(const Config& config, EngineRunner& runner, const Clock& clock, std::uint64_t seed,
              IngressObserver* ingress = nullptr);
    ~LiveFeeds();

    LiveFeeds(const LiveFeeds&) = delete;
    LiveFeeds& operator=(const LiveFeeds&) = delete;

    void start();
    void stop();

    void set_frozen(SourceIndex source, bool frozen);
    void set_connected(SourceIndex source, bool connected);
    void set_rates_frozen(bool frozen) { rates_frozen_.store(frozen, std::memory_order_relaxed); }

    std::uint64_t adapter_rejects() const {
        return adapter_rejects_.load(std::memory_order_relaxed);
    }

private:
    struct Control {
        std::atomic<bool> frozen{false};
        std::atomic<bool> connected{true};
    };

    void run_source(SourceIndex source, const std::stop_token& stop);
    void run_rates(const std::stop_token& stop);
    void note(SourceIndex source, std::string_view kind) {
        if (ingress_) {
            ingress_->on_ingress(source, kind);
        }
    }
    std::string make_frame(SourceIndex source, PairIndex pair, const std::string& session,
                           std::uint64_t sequence, Timestamp now, std::mt19937_64& rng) const;

    const Config& config_;
    EngineRunner& runner_;
    const Clock& clock_;
    std::uint64_t seed_;
    IngressObserver* ingress_;
    Timestamp origin_;
    std::array<Control, kSourceCount> controls_;
    std::atomic<std::uint64_t> adapter_rejects_{0};
    std::atomic<bool> rates_frozen_{false};
    std::vector<std::jthread> threads_;
};

}
