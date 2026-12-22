#include "fxquorum/engine/runner.hpp"

namespace fxq {

EngineRunner::EngineRunner(Engine& engine, const Clock& clock, std::size_t queue_capacity,
                           Millis tick, std::size_t batch_size, EngineObserver* observer)
    : engine_(engine), clock_(clock), queue_(queue_capacity), tick_(tick), batch_size_(batch_size),
      observer_(observer) {}

EngineRunner::~EngineRunner() {
    stop();
}

void EngineRunner::start() {
    if (thread_.joinable()) {
        return;
    }
    heartbeat_.store(clock_.now().time_since_epoch().count(), std::memory_order_release);
    thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
}

void EngineRunner::stop() {
    if (!thread_.joinable()) {
        return;
    }
    thread_.request_stop();
    queue_.close();
    thread_.join();
}

bool EngineRunner::submit(Event event) {
    if (queue_.try_push(std::move(event))) {
        return true;
    }
    overloads_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool EngineRunner::submit_for(Event event, Millis timeout, std::stop_token stop) {
    if (queue_.push_for(std::move(event), timeout, std::move(stop))) {
        return true;
    }
    overloads_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void EngineRunner::run(const std::stop_token& stop) {
    std::vector<Event> batch;
    batch.reserve(batch_size_);
    Timestamp next_tick = clock_.now() + tick_;
    while (!stop.stop_requested()) {
        batch.clear();
        queue_.pop_batch(batch, batch_size_, tick_, stop);
        for (auto& event : batch) {
            Timestamp started = clock_.now();
            if (observer_) {
                observer_->on_queue_wait(event_kind(event), started - event_received_at(event));
            }
            engine_.apply(event, started);
        }
        processed_.fetch_add(batch.size(), std::memory_order_relaxed);
        Timestamp now = clock_.now();
        if (now >= next_tick) {
            engine_.apply(ExpiryTick{now}, now);
            next_tick = now + tick_;
        }
        heartbeat_.store(now.time_since_epoch().count(), std::memory_order_release);
    }
}

}
