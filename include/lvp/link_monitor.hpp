#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "lvp/types.hpp"

namespace lvp {

// Wireless link telemetry shared by radio adapters and LVP controllers.
// RF/PHY fields may be zero/unavailable when only an IP link is present.
enum class LinkState : uint8_t {
    Down = 0,
    Degraded = 1,
    Up = 2,
    Switching = 3,
};

inline const char* linkStateName(LinkState state) {
    switch (state) {
        case LinkState::Down:
            return "down";
        case LinkState::Degraded:
            return "degraded";
        case LinkState::Up:
            return "up";
        case LinkState::Switching:
            return "switching";
        default:
            return "unknown";
    }
}

struct LinkMetrics {
    TimestampNs timestamp_ns = 0;
    uint32_t link_id = 0;
    bool available = false;

    // RF/PHY metrics (filled by a radio module adapter when available).
    double rssi_dbm = 0.0;
    double snr_db = 0.0;
    double noise_dbm = 0.0;
    double signal_quality = 0.0;  // 0.0 .. 1.0
    int mcs = -1;
    uint64_t phy_rate_bps = 0;

    // IP/link metrics.
    double per = 0.0;
    double loss_rate = 0.0;
    double rtt_ms = 0.0;
    uint64_t bandwidth_estimate_bps = 0;
    double queue_delay_ms = 0.0;
    LinkState state = LinkState::Down;
};

// Radio/link telemetry adapter boundary (ADR-0017).
class ILinkMonitor {
public:
    using Callback = std::function<void(const LinkMetrics&)>;

    virtual ~ILinkMonitor() = default;
    virtual void start() = 0;
    virtual void stop() = 0;
    virtual LinkMetrics latest(uint32_t link_id) const = 0;
    virtual void setCallback(Callback cb) = 0;
};

// Default monitor when no radio/IP telemetry source is attached.
class NullLinkMonitor final : public ILinkMonitor {
public:
    void start() override {}
    void stop() override {}
    LinkMetrics latest(uint32_t link_id) const override {
        LinkMetrics metrics{};
        metrics.link_id = link_id;
        return metrics;
    }
    void setCallback(Callback) override {}
};

struct LinkScenarioStep {
    uint64_t after_ms = 0;
    LinkMetrics metrics;
};

struct SimulatedLinkConfig {
    uint32_t link_id = 1;
    uint32_t tick_ms = 20;
    bool auto_thread = true;
    LinkMetrics initial{};
    std::vector<LinkScenarioStep> scenario;
};

// Deterministic link telemetry simulator used before real radio hardware exists.
// advance() is deterministic for unit tests; start() optionally ticks in a thread.
class SimulatedLinkMonitor final : public ILinkMonitor {
public:
    explicit SimulatedLinkMonitor(SimulatedLinkConfig config = {});
    ~SimulatedLinkMonitor() override;

    void start() override;
    void stop() override;
    LinkMetrics latest(uint32_t link_id) const override;
    void setCallback(Callback cb) override;

    // Advance simulated time, apply due scenario steps and emit the latest metrics.
    void advance(uint64_t elapsed_ms);
    void setMetrics(const LinkMetrics& metrics);

private:
    void emitCurrent();
    SimulatedLinkConfig config_;
    mutable std::mutex mu_;
    LinkMetrics current_{};
    Callback callback_;
    std::thread thread_;
    bool running_ = false;
    bool stop_requested_ = false;
    uint64_t elapsed_ms_ = 0;
    size_t next_step_ = 0;
};

}  // namespace lvp
