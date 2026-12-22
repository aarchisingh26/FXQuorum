#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace fxq {

using Nanos = std::chrono::nanoseconds;
using Millis = std::chrono::milliseconds;
using Timestamp = std::chrono::sys_time<Nanos>;

class Clock {
public:
    virtual ~Clock() = default;
    virtual Timestamp now() const = 0;
};

class SystemClock final : public Clock {
public:
    SystemClock();
    Timestamp now() const override;

private:
    Timestamp anchor_wall_;
    std::chrono::steady_clock::time_point anchor_steady_;
};

class ManualClock final : public Clock {
public:
    explicit ManualClock(Timestamp start = Timestamp{}) : ns_(start.time_since_epoch().count()) {}

    Timestamp now() const override { return Timestamp{Nanos{ns_.load(std::memory_order_acquire)}}; }
    void set(Timestamp t) { ns_.store(t.time_since_epoch().count(), std::memory_order_release); }
    void advance(Nanos d) { ns_.fetch_add(d.count(), std::memory_order_acq_rel); }

private:
    std::atomic<std::int64_t> ns_;
};

}
