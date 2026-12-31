#pragma once

#include <cstdint>
#include <string>

#include "lvp/clock.hpp"
#include "lvp/srt_transport.hpp"

namespace lvp {

struct BudgetConfig {
    uint32_t min_bitrate_bps = 1'500'000;
    uint32_t max_bitrate_bps = 6'000'000;
    uint32_t initial_bitrate_bps = 4'000'000;
    double loss_decrease_threshold = 0.05;
    double retrans_decrease_threshold = 0.03;
    int snd_buf_decrease_ms = 50;
    double loss_increase_threshold = 0.01;
    int snd_buf_increase_ms = 10;
    double decrease_max_percent = 20.0;
    double increase_max_percent = 10.0;
    TimestampNs min_change_interval_ns = 500'000'000;
    TimestampNs stable_hold_ns = 2'000'000'000;
};

// Single budget controller: maps SRT observations to one target encoder bitrate.
// V1 only controls bitrate; rate change bounds and hysteresis prevent oscillation.
class BudgetController {
public:
    BudgetController(BudgetConfig config, TimestampNs start_ns);

    struct Update {
        uint32_t bitrate_bps = 0;
        bool changed = false;
        std::string reason;
    };

    Update update(TimestampNs now_ns, const SrtStats& stats);
    uint32_t currentBitrate() const { return current_bps_; }
    uint64_t changeCount() const { return changes_; }

private:
    BudgetConfig config_;
    uint32_t current_bps_ = 0;
    TimestampNs last_change_ns_ = 0;
    uint64_t changes_ = 0;
    bool has_prev_ = false;
    SrtStats prev_{};
};

}  // namespace lvp
