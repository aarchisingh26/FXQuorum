#include "fxquorum/clock/clock.hpp"

namespace fxq {

SystemClock::SystemClock()
    : anchor_wall_(std::chrono::time_point_cast<Nanos>(std::chrono::system_clock::now())),
      anchor_steady_(std::chrono::steady_clock::now()) {}

Timestamp SystemClock::now() const {
    auto elapsed = std::chrono::steady_clock::now() - anchor_steady_;
    return anchor_wall_ + std::chrono::duration_cast<Nanos>(elapsed);
}

}
