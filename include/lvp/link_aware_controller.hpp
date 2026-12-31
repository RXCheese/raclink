#pragma once

#include <cstdint>
#include <string>

#include "lvp/link_monitor.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct LinkAwareConfig {
    uint32_t min_bitrate_bps = 500'000;
    uint32_t max_bitrate_bps = 8'000'000;
    uint32_t initial_bitrate_bps = 4'000'000;

    double loss_decrease_threshold = 0.05;
    double loss_increase_threshold = 0.01;
    double min_snr_db = 12.0;
    double good_snr_db = 18.0;
    double queue_delay_decrease_ms = 80.0;
    double queue_delay_increase_ms = 30.0;

    double decrease_max_percent = 20.0;
    double increase_max_percent = 10.0;
    double bandwidth_utilization = 0.8;

    TimestampNs min_change_interval_ns = 500'000'000;
    TimestampNs stable_hold_ns = 2'000'000'000;
};

// Link-aware bitrate controller. It consumes LinkMetrics (simulated or from a
// radio adapter) and is the single final bitrate decision maker for a link.
class LinkAwareController {
public:
    explicit LinkAwareController(LinkAwareConfig config, TimestampNs start_ns = 0);

    struct Update {
        uint32_t bitrate_bps = 0;
        bool changed = false;
        std::string reason;
    };

    Update update(TimestampNs now_ns, const LinkMetrics& metrics);
    uint32_t currentBitrate() const { return current_bps_; }
    uint64_t changeCount() const { return changes_; }

private:
    LinkAwareConfig config_;
    uint32_t current_bps_ = 0;
    TimestampNs last_change_ns_ = 0;
    TimestampNs good_since_ns_ = 0;
    bool good_active_ = false;
    uint64_t changes_ = 0;
};

}  // namespace lvp
