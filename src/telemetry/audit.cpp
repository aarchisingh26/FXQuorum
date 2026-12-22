#include "fxquorum/telemetry/audit.hpp"

#include "fxquorum/clock/time_format.hpp"

#include <chrono>

namespace fxq {

namespace {
using json = nlohmann::ordered_json;
}

std::string_view to_string(LogLevel l) {
    switch (l) {
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warn:
        return "WARN";
    case LogLevel::Error:
        return "ERROR";
    }
    return "INFO";
}

Logger::Logger(std::ostream& out, std::size_t capacity, LogLevel min_level)
    : out_(out), min_level_(min_level), queue_(capacity),
      thread_([this](const std::stop_token& stop) { run(stop); }) {}

Logger::~Logger() {
    thread_.request_stop();
    queue_.close();
    thread_.join();
}

void Logger::log(LogLevel level, std::string_view event, json fields) {
    if (level < min_level_) {
        return;
    }
    auto now = std::chrono::time_point_cast<Nanos>(std::chrono::system_clock::now());
    json line{{"ts", format_utc(now)}, {"level", to_string(level)}, {"event", event}};
    for (auto& [k, v] : fields.items()) {
        line[k] = std::move(v);
    }
    if (queue_.try_push(line.dump())) {
        enqueued_.fetch_add(1, std::memory_order_relaxed);
    } else {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

void Logger::flush() {
    auto target = enqueued_.load();
    while (written_.load() < target && thread_.joinable()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void Logger::run(const std::stop_token& stop) {
    std::vector<std::string> batch;
    while (true) {
        batch.clear();
        queue_.pop_batch(batch, 256, std::chrono::milliseconds(50), std::stop_token{});
        for (const auto& line : batch) {
            out_ << line << '\n';
        }
        if (!batch.empty()) {
            out_.flush();
            written_.fetch_add(batch.size(), std::memory_order_relaxed);
        }
        if (stop.stop_requested() && queue_.size() == 0) {
            return;
        }
    }
}

void AuditLog::on_decision(PairIndex pair, const SpotDecision& decision) {
    if (decision.reason == Reason::InternalError) {
        logger_.log(LogLevel::Error, "invariant_violation",
                    {{"pair", config_.pairs[pair].symbol}, {"reason", to_string(decision.reason)}});
    }
}

void AuditLog::on_transition(PairIndex pair, Status from, const PairSnapshot& ps) {
    json contributors = json::array();
    for (const auto& c : ps.spot.contributors) {
        contributors.push_back(config_.engine.sources[c.source]);
    }
    json excluded = json::array();
    for (const auto& e : ps.spot.excluded) {
        excluded.push_back(
            {{"source", config_.engine.sources[e.source]}, {"reason", to_string(e.reason)}});
    }
    LogLevel level = ps.spot.status == Status::Healthy ? LogLevel::Info : LogLevel::Warn;
    logger_.log(level, "quorum_state_transition",
                {{"pair", config_.pairs[pair].symbol},
                 {"from", to_string(from)},
                 {"to", to_string(ps.spot.status)},
                 {"reason", to_string(ps.spot.reason)},
                 {"contributors", contributors},
                 {"excluded", excluded},
                 {"spot_version", ps.version}});
}

void AuditLog::on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) {
    const auto& b = *bundle;
    if (last_providers_.size() == b.providers.size()) {
        for (std::size_t i = 0; i < b.providers.size(); ++i) {
            const auto& now = b.providers[i];
            const auto& was = last_providers_[i];
            if (now.same_status(was)) {
                continue;
            }
            LogLevel level = now.state == ProviderState::Active ? LogLevel::Info : LogLevel::Warn;
            logger_.log(level, "provider_state_change",
                        {{"source", config_.engine.sources[now.source]},
                         {"pair", config_.pairs[now.pair].symbol},
                         {"from", to_string(was.state)},
                         {"to", to_string(now.state)},
                         {"reason", to_string(now.reason)},
                         {"session_id", now.session_id},
                         {"connected", now.connected}});
        }
    }
    last_providers_ = b.providers;

    std::uint64_t version = b.rates.current ? b.rates.current->snapshot.version : 0;
    if (version != last_rate_version_ || b.rates.reason != last_rate_reason_) {
        if (b.rates.current) {
            logger_.log(LogLevel::Info, "rate_snapshot_applied",
                        {{"rate_version", version},
                         {"as_of", format_utc(b.rates.current->snapshot.as_of)}});
        } else {
            logger_.log(LogLevel::Warn, "rate_snapshot_unavailable",
                        {{"highest_version", b.rates.highest_version},
                         {"reason", to_string(b.rates.reason)}});
        }
        last_rate_version_ = version;
        last_rate_reason_ = b.rates.reason;
    }
}

}
