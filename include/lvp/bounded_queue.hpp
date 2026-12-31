#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace lvp {

// Thread-safe bounded queue with count and optional byte limits.
// Overflow policy is explicit; no silent unbounded growth.
template <typename T>
class BoundedQueue {
public:
    enum class OverflowPolicy {
        DropOldest,
        DropNewest,
    };

    struct Stats {
        uint64_t pushed = 0;
        uint64_t popped = 0;
        uint64_t dropped_oldest = 0;
        uint64_t dropped_newest = 0;
        size_t max_size_seen = 0;
        size_t max_bytes_seen = 0;
    };

    using CostFn = std::function<size_t(const T&)>;

    BoundedQueue(size_t max_count, size_t max_bytes = 0, OverflowPolicy policy = OverflowPolicy::DropOldest,
                 CostFn cost = {})
        : max_count_(max_count), max_bytes_(max_bytes), policy_(policy), cost_(std::move(cost)) {}

    bool tryPush(T&& item) {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t item_bytes = cost_ ? cost_(item) : 0;
        if (max_count_ == 0) {
            ++stats_.dropped_newest;
            return false;
        }
        if (max_bytes_ > 0 && item_bytes > max_bytes_) {
            ++stats_.dropped_newest;
            return false;
        }
        while (!queue_.empty() &&
               (queue_.size() >= max_count_ || (max_bytes_ > 0 && bytes_ + item_bytes > max_bytes_))) {
            if (policy_ == OverflowPolicy::DropOldest) {
                bytes_ -= cost_ ? cost_(queue_.front()) : 0;
                queue_.pop_front();
                ++stats_.dropped_oldest;
            } else {
                ++stats_.dropped_newest;
                return false;
            }
        }
        if (queue_.size() >= max_count_ || (max_bytes_ > 0 && bytes_ + item_bytes > max_bytes_)) {
            ++stats_.dropped_newest;
            return false;
        }
        bytes_ += item_bytes;
        queue_.push_back(std::move(item));
        ++stats_.pushed;
        stats_.max_size_seen = queue_.size() > stats_.max_size_seen ? queue_.size() : stats_.max_size_seen;
        stats_.max_bytes_seen = bytes_ > stats_.max_bytes_seen ? bytes_ : stats_.max_bytes_seen;
        return true;
    }

    std::optional<T> tryPop() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        T item = std::move(queue_.front());
        bytes_ -= cost_ ? cost_(item) : 0;
        queue_.pop_front();
        ++stats_.popped;
        return item;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        bytes_ = 0;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

    size_t bytes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return bytes_;
    }

    Stats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    mutable std::mutex mutex_;
    size_t max_count_ = 0;
    size_t max_bytes_ = 0;
    OverflowPolicy policy_ = OverflowPolicy::DropOldest;
    CostFn cost_;
    std::deque<T> queue_;
    size_t bytes_ = 0;
    Stats stats_{};
};

}  // namespace lvp
