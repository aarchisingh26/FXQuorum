#pragma once

#include "fxquorum/engine/bounded_queue.hpp"
#include "fxquorum/engine/observer.hpp"

#include <atomic>
#include <nlohmann/json.hpp>
#include <ostream>
#include <thread>

namespace fxq {

enum class LogLevel : std::uint8_t { Debug, Info, Warn, Error };
std::string_view to_string(LogLevel l);

class Logger {
public:
    Logger(std::ostream& out, std::size_t capacity = 4096, LogLevel min_level = LogLevel::Info);
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void log(LogLevel level, std::string_view event, nlohmann::ordered_json fields = {});
    void flush();
    std::uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
    std::uint64_t written() const { return written_.load(std::memory_order_relaxed); }

private:
    void run(const std::stop_token& stop);

    std::ostream& out_;
    LogLevel min_level_;
    BoundedQueue<std::string> queue_;
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> written_{0};
    std::atomic<std::uint64_t> enqueued_{0};
    std::jthread thread_;
};

class AuditLog final : public EngineObserver {
public:
    AuditLog(const Config& config, Logger& logger) : config_(config), logger_(logger) {}

    void on_decision(PairIndex pair, const SpotDecision& decision) override;
    void on_transition(PairIndex pair, Status from, const PairSnapshot& snapshot) override;
    void on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) override;

private:
    const Config& config_;
    Logger& logger_;
    std::vector<ProviderDiag> last_providers_;
    std::uint64_t last_rate_version_ = 0;
    Reason last_rate_reason_ = Reason::RateMissing;
};

}
