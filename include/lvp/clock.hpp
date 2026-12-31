#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include "lvp/types.hpp"

namespace lvp {

class IClock {
public:
    virtual ~IClock() = default;
    virtual TimestampNs nowNs() const = 0;
};

class SteadyClock final : public IClock {
public:
    TimestampNs nowNs() const override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
};

class VirtualClock final : public IClock {
public:
    VirtualClock() = default;
    explicit VirtualClock(TimestampNs start_ns) : now_ns_(start_ns) {}

    TimestampNs nowNs() const override { return now_ns_.load(std::memory_order_acquire); }

    void advanceNs(TimestampNs delta_ns) {
        if (delta_ns > 0) {
            now_ns_.fetch_add(delta_ns, std::memory_order_acq_rel);
        }
    }

    void setNs(TimestampNs value_ns) { now_ns_.store(value_ns, std::memory_order_release); }

private:
    std::atomic<TimestampNs> now_ns_{0};
};

}  // namespace lvp
