#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

#include "runi/core/error.hpp"
#include "runi/core/result.hpp"

namespace runi::tui {

template <typename T>
class EventQueue {
public:
    explicit EventQueue(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {}

    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;

    [[nodiscard]] Result<void> push(T value, std::stop_token stop_token = {}) {
        std::unique_lock lock(mutex_);
        const bool ready = not_full_.wait(lock, stop_token, [&] {
            return closed_ || values_.size() < capacity_;
        });
        if (!ready) return Result<void>::failure(make_error(
            ErrorCategory::ToolExecution, "event_queue_cancelled", "TUI event enqueue was cancelled."));
        if (closed_) return Result<void>::failure(make_error(
            ErrorCategory::Validation, "event_queue_closed", "TUI event queue is closed."));
        values_.push_back(std::move(value));
        not_empty_.notify_one();
        return Result<void>::success();
    }

    template <typename Rep, typename Period>
    [[nodiscard]] std::optional<T> pop_for(
        std::chrono::duration<Rep, Period> timeout,
        std::stop_token stop_token = {}) {
        std::unique_lock lock(mutex_);
        const bool ready = not_empty_.wait_for(lock, stop_token, timeout, [&] {
            return closed_ || !values_.empty();
        });
        if (!ready || values_.empty()) return std::nullopt;
        auto value = std::move(values_.front());
        values_.pop_front();
        not_full_.notify_one();
        return value;
    }

    void close() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    [[nodiscard]] bool closed() const {
        std::lock_guard lock(mutex_);
        return closed_;
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard lock(mutex_);
        return values_.size();
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable_any not_empty_;
    std::condition_variable_any not_full_;
    std::deque<T> values_;
    bool closed_{false};
};

}  // namespace runi::tui
