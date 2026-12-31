#pragma once

#include <cstdint>

#include "lvp/types.hpp"

namespace lvp {

// Budget split: controller side deadline model only. SRT owns the fixed
// connection-level delay; the controller owns pre-drop and budget accounting.
struct DeadlineConfig {
    TimestampNs stream_budget_ns = 0;        // capture -> decoder input ready
    TimestampNs srt_latency_ns = 0;          // SRT connection latency
    TimestampNs receiver_reserve_ns = 0;     // receiver assembly + decode input margin
    TimestampNs safety_margin_ns = 0;
    TimestampNs drop_guard_ns = 0;
};

struct DeadlineDecision {
    TimestampNs frame_deadline_ns = 0;
    TimestampNs send_by_ns = 0;
    bool should_drop = false;
};

inline DeadlineDecision evaluateDeadline(TimestampNs capture_ns, TimestampNs now_ns,
                                         const DeadlineConfig& cfg) {
    DeadlineDecision d{};
    d.frame_deadline_ns = capture_ns + cfg.stream_budget_ns;
    d.send_by_ns = d.frame_deadline_ns - cfg.srt_latency_ns - cfg.receiver_reserve_ns - cfg.safety_margin_ns;
    d.should_drop = now_ns >= (d.send_by_ns - cfg.drop_guard_ns);
    return d;
}

}  // namespace lvp
