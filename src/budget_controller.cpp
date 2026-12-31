#include "lvp/budget_controller.hpp"

#include <algorithm>
#include <cmath>

namespace lvp {

BudgetController::BudgetController(BudgetConfig config, TimestampNs start_ns) : config_(config) {
    current_bps_ = std::clamp(config_.initial_bitrate_bps, config_.min_bitrate_bps, config_.max_bitrate_bps);
    last_change_ns_ = start_ns;
}

BudgetController::Update BudgetController::update(TimestampNs now_ns, const SrtStats& stats) {
    Update result{};
    result.bitrate_bps = current_bps_;

    if (!has_prev_) {
        prev_ = stats;
        has_prev_ = true;
        return result;
    }
    const int64_t d_sent = stats.pkt_sent - prev_.pkt_sent;
    const int64_t d_retrans = stats.pkt_retrans - prev_.pkt_retrans;
    const int64_t d_loss = stats.pkt_snd_loss - prev_.pkt_snd_loss;
    const int64_t d_rcv_loss = stats.pkt_rcv_loss - prev_.pkt_rcv_loss;
    const int64_t d_rcv_drop = stats.pkt_rcv_drop - prev_.pkt_rcv_drop;
    const int64_t d_pkts = d_sent > 0 ? d_sent : 0;
    const double loss_ratio = d_pkts > 0 ? static_cast<double>(std::max<int64_t>(d_loss, d_rcv_loss + d_rcv_drop)) / d_pkts : 0.0;
    const double retrans_ratio = d_pkts > 0 ? static_cast<double>(d_retrans) / d_pkts : 0.0;
    const int snd_buf_ms = stats.ms_snd_buf;
    prev_ = stats;

    const bool degrade = loss_ratio > config_.loss_decrease_threshold ||
                         retrans_ratio > config_.retrans_decrease_threshold ||
                         snd_buf_ms > config_.snd_buf_decrease_ms;
    const bool stable_ok = loss_ratio < config_.loss_increase_threshold && retrans_ratio < 0.01 &&
                           snd_buf_ms < config_.snd_buf_increase_ms;

    uint32_t next = current_bps_;
    if (degrade) {
        if (now_ns - last_change_ns_ >= config_.min_change_interval_ns) {
            const uint32_t reduction =
                static_cast<uint32_t>(std::lround(current_bps_ * config_.decrease_max_percent / 100.0));
            next = current_bps_ > reduction ? current_bps_ - reduction : 0;
            next = std::max(next, config_.min_bitrate_bps);
            result.reason = "degrade";
        }
    } else if (stable_ok) {
        if (now_ns - last_change_ns_ >= config_.stable_hold_ns) {
            const uint32_t increase =
                static_cast<uint32_t>(std::lround(current_bps_ * config_.increase_max_percent / 100.0));
            next = std::min(current_bps_ + increase, config_.max_bitrate_bps);
            result.reason = "increase";
        }
    }

    if (next != current_bps_) {
        current_bps_ = next;
        last_change_ns_ = now_ns;
        ++changes_;
        result.changed = true;
        result.bitrate_bps = current_bps_;
    }
    return result;
}

}  // namespace lvp
