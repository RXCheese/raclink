#include "lvp/link_aware_controller.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace lvp {

namespace {

uint32_t clampBitrate(uint32_t value, uint32_t min_bps, uint32_t max_bps) {
    if (max_bps < min_bps) max_bps = min_bps;
    return std::clamp(value, min_bps, max_bps);
}

}  // namespace

LinkAwareController::LinkAwareController(LinkAwareConfig config, TimestampNs start_ns)
    : config_(std::move(config)) {
    current_bps_ = clampBitrate(config_.initial_bitrate_bps, config_.min_bitrate_bps,
                                config_.max_bitrate_bps);
    last_change_ns_ = start_ns;
    (void)start_ns;
}

LinkAwareController::Update LinkAwareController::update(TimestampNs now_ns,
                                                        const LinkMetrics& metrics) {
    Update out{};
    out.bitrate_bps = current_bps_;

    if (!metrics.available || metrics.state == LinkState::Down) {
        good_active_ = false;
        out.reason = "link_unavailable";
        return out;
    }

    const bool degraded = metrics.loss_rate >= config_.loss_decrease_threshold ||
                          metrics.per >= config_.loss_decrease_threshold ||
                          (metrics.snr_db > 0.0 && metrics.snr_db < config_.min_snr_db) ||
                          metrics.queue_delay_ms >= config_.queue_delay_decrease_ms;

    const bool good = metrics.loss_rate <= config_.loss_increase_threshold &&
                      metrics.per <= config_.loss_increase_threshold &&
                      (metrics.snr_db <= 0.0 || metrics.snr_db >= config_.good_snr_db) &&
                      metrics.queue_delay_ms <= config_.queue_delay_increase_ms;

    const bool can_change =
        now_ns - last_change_ns_ >= config_.min_change_interval_ns;

    if (degraded) {
        good_active_ = false;
        if (!can_change) {
            out.reason = "degrade_suppressed";
            return out;
        }
        const double factor = 1.0 - config_.decrease_max_percent / 100.0;
        const uint32_t next = clampBitrate(
            static_cast<uint32_t>(std::llround(current_bps_ * factor)),
            config_.min_bitrate_bps, config_.max_bitrate_bps);
        if (next != current_bps_) {
            current_bps_ = next;
            last_change_ns_ = now_ns;
            ++changes_;
            out.changed = true;
            out.reason = "degrade";
        } else {
            out.reason = "degrade_floor";
        }
        out.bitrate_bps = current_bps_;
        return out;
    }

    // If link bandwidth is clearly below the current target, cap to it first.
    if (metrics.bandwidth_estimate_bps > 0) {
        const uint64_t cap_raw = static_cast<uint64_t>(
            static_cast<double>(metrics.bandwidth_estimate_bps) * config_.bandwidth_utilization);
        const uint32_t cap = clampBitrate(
            static_cast<uint32_t>(std::min<uint64_t>(cap_raw, 0xFFFFFFFFull)),
            config_.min_bitrate_bps, config_.max_bitrate_bps);
        if (cap < current_bps_) {
            good_active_ = false;
            if (!can_change) {
                out.reason = "bandwidth_cap_suppressed";
                return out;
            }
            current_bps_ = cap;
            last_change_ns_ = now_ns;
            ++changes_;
            out.changed = true;
            out.reason = "bandwidth_cap";
            out.bitrate_bps = current_bps_;
            return out;
        }
    }

    if (!good) {
        good_active_ = false;
        out.reason = "hold";
        return out;
    }

    if (!good_active_) {
        good_active_ = true;
        good_since_ns_ = now_ns;
        out.reason = "good_hold";
        return out;
    }

    if (now_ns - good_since_ns_ < config_.stable_hold_ns || !can_change) {
        out.reason = "increase_suppressed";
        return out;
    }

    const double factor = 1.0 + config_.increase_max_percent / 100.0;
    uint32_t next = clampBitrate(
        static_cast<uint32_t>(std::llround(current_bps_ * factor)),
        config_.min_bitrate_bps, config_.max_bitrate_bps);
    if (metrics.bandwidth_estimate_bps > 0) {
        const uint64_t cap_raw = static_cast<uint64_t>(
            static_cast<double>(metrics.bandwidth_estimate_bps) * config_.bandwidth_utilization);
        const uint32_t cap = clampBitrate(
            static_cast<uint32_t>(std::min<uint64_t>(cap_raw, 0xFFFFFFFFull)),
            config_.min_bitrate_bps, config_.max_bitrate_bps);
        next = std::min(next, cap);
    }
    if (next != current_bps_) {
        current_bps_ = next;
        last_change_ns_ = now_ns;
        good_since_ns_ = now_ns;
        ++changes_;
        out.changed = true;
        out.reason = "increase";
    } else {
        out.reason = "increase_ceiling";
    }
    out.bitrate_bps = current_bps_;
    return out;
}

}  // namespace lvp
