#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <stop_token>
#include <vector>

namespace fxq {

template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {}

    bool try_push(T value) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || items_.size() >= capacity_) {
                return false;
            }
            items_.push_back(std::move(value));
        }
        not_empty_.notify_one();
        return true;
    }

    template <class Rep, class Period>
    bool push_for(T value, std::chrono::duration<Rep, Period> timeout, std::stop_token stop) {
        {
            std::unique_lock lock(mutex_);
            bool ready = not_full_.wait_for(lock, std::move(stop), timeout,
                                            [&] { return closed_ || items_.size() < capacity_; });
            if (!ready || closed_) {
                return false;
            }
            items_.push_back(std::move(value));
        }
        not_empty_.notify_one();
        return true;
    }

    template <class Rep, class Period>
    std::size_t pop_batch(std::vector<T>& out, std::size_t max_items,
                          std::chrono::duration<Rep, Period> timeout, std::stop_token stop) {
        std::size_t taken = 0;
        {
            std::unique_lock lock(mutex_);
            not_empty_.wait_for(lock, std::move(stop), timeout,
                                [&] { return closed_ || !items_.empty(); });
            while (taken < max_items && !items_.empty()) {
                out.push_back(std::move(items_.front()));
                items_.pop_front();
                ++taken;
            }
        }
        if (taken > 0) {
            not_full_.notify_all();
        }
        return taken;
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return items_.size();
    }

    std::size_t capacity() const { return capacity_; }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable_any not_empty_;
    std::condition_variable_any not_full_;
    std::deque<T> items_;
    bool closed_ = false;
};

}
