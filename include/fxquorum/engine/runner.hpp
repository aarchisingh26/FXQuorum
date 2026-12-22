#pragma once

#include "fxquorum/engine/bounded_queue.hpp"
#include "fxquorum/engine/engine.hpp"

#include <atomic>
#include <thread>

namespace fxq {

class EngineRunner {
public:
    EngineRunner(Engine& engine, const Clock& clock, std::size_t queue_capacity, Millis tick,
                 std::size_t batch_size = 256, EngineObserver* observer = nullptr);
    ~EngineRunner();

    EngineRunner(const EngineRunner&) = delete;
    EngineRunner& operator=(const EngineRunner&) = delete;

    void start();
    void stop();

    bool submit(Event event);
    bool submit_for(Event event, Millis timeout, std::stop_token stop);

    Timestamp heartbeat() const {
        return Timestamp{Nanos{heartbeat_.load(std::memory_order_acquire)}};
    }
    std::uint64_t overloads() const { return overloads_.load(std::memory_order_relaxed); }
    std::uint64_t processed() const { return processed_.load(std::memory_order_relaxed); }
    std::size_t queue_depth() const { return queue_.size(); }
    bool running() const { return thread_.joinable(); }

private:
    void run(const std::stop_token& stop);

    Engine& engine_;
    const Clock& clock_;
    BoundedQueue<Event> queue_;
    Millis tick_;
    std::size_t batch_size_;
    EngineObserver* observer_;
    std::atomic<std::int64_t> heartbeat_{0};
    std::atomic<std::uint64_t> overloads_{0};
    std::atomic<std::uint64_t> processed_{0};
    std::jthread thread_;
};

}
