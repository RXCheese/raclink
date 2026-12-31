#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

#include "lvp/link_monitor.hpp"
#include "lvp/qos.hpp"
#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

// Transport feedback sent by the receiver (RTCP RR/TWCC-like fields plus
// optional radio telemetry). Encoded over the encrypted control channel.
struct TransportFeedback {
    uint64_t sequence = 1;
    TimestampNs timestamp_ns = 0;
    double packet_loss_rate = 0.0;   // 0.0 .. 1.0
    double rtt_ms = 0.0;
    double jitter_ms = 0.0;
    double queue_delay_ms = 0.0;
    uint64_t recv_bitrate_bps = 0;
    uint64_t bandwidth_estimate_bps = 0;
    uint64_t packets_received = 0;
    uint64_t packets_lost = 0;
    double snr_db = 0.0;
    double rssi_dbm = 0.0;
    bool radio_available = false;
    bool link_available = true;
};

std::vector<uint8_t> encodeTransportFeedback(const TransportFeedback& feedback);
Result<TransportFeedback> decodeTransportFeedback(std::span<const uint8_t> bytes);

// Minimal RFC3550 Receiver Report block codec for RTCP-based feedback paths.
struct RtcpReceiverReport {
    uint32_t sender_ssrc = 0;
    uint32_t source_ssrc = 0;
    uint8_t fraction_lost = 0;
    uint32_t cumulative_lost = 0;
    uint32_t extended_highest_seq = 0;
    uint32_t jitter = 0;
    uint32_t lsr = 0;
    uint32_t dlsr = 0;
};

std::vector<uint8_t> encodeRtcpReceiverReport(const RtcpReceiverReport& report);
Result<RtcpReceiverReport> decodeRtcpReceiverReport(std::span<const uint8_t> bytes);

enum class RefreshMode : uint8_t {
    Idr = 0,
    Gdr = 1,
};

inline const char* refreshModeName(RefreshMode mode) {
    return mode == RefreshMode::Gdr ? "gdr" : "idr";
}

struct MediaBudget {
    uint32_t bitrate_bps = 800'000;
    int width = 320;
    int height = 180;
    int fps = 30;
    RefreshMode refresh_mode = RefreshMode::Gdr;
    int gdr_period_frames = 30;
    int fec_percentage = 30;
    uint64_t bandwidth_estimate_bps = 0;
    bool request_idr = false;
    std::string reason = "init";
};

struct MediaControllerConfig {
    uint32_t min_bitrate_bps = 300'000;
    uint32_t max_bitrate_bps = 4'000'000;
    uint32_t initial_bitrate_bps = 800'000;
    int min_width = 160;
    int min_height = 90;
    int max_width = 640;
    int max_height = 360;
    int initial_width = 320;
    int initial_height = 180;
    int min_fps = 10;
    int max_fps = 30;
    int initial_fps = 30;
    bool enable_gdr = true;
    int gdr_min_period_frames = 10;
    int gdr_max_period_frames = 30;
    int initial_gdr_period_frames = 30;
    int min_fec_percentage = 20;
    int max_fec_percentage = 100;
    double loss_high = 0.10;
    double loss_mid = 0.04;
    double loss_low = 0.02;
    double rtt_high_ms = 250.0;
    double queue_high_ms = 80.0;
    double snr_low_db = 10.0;
    double snr_good_db = 18.0;
    double bandwidth_utilization = 0.8;
    TimestampNs min_change_interval_ns = 500'000'000;
};

// Single adaptation authority: merges receiver feedback (loss/RTT/jitter/
// throughput) with radio/LinkMetrics and emits a bounded media budget for
// bitrate, resolution, fps, refresh period and FEC.
class MediaController {
public:
    explicit MediaController(MediaControllerConfig config, TimestampNs start_ns = 0);

    MediaBudget update(TimestampNs now_ns, const TransportFeedback& feedback,
                       const LinkMetrics& link);
    MediaBudget current() const { return current_; }
    uint64_t changeCount() const { return changes_; }

private:
    MediaControllerConfig config_;
    MediaBudget current_;
    TimestampNs last_change_ns_ = 0;
    uint64_t changes_ = 0;
};

struct JitterBufferConfig {
    int min_ms = 40;
    int initial_ms = 100;
    int max_ms = 400;
    double jitter_multiplier = 2.0;
    double rtt_factor = 0.5;
    double loss_penalty_ms = 200.0;
    TimestampNs min_change_interval_ns = 500'000'000;
};

class AdaptiveJitterBuffer {
public:
    explicit AdaptiveJitterBuffer(JitterBufferConfig config, TimestampNs start_ns = 0);
    int update(const TransportFeedback& feedback, TimestampNs now_ns);
    int currentMs() const { return current_ms_; }
    uint64_t updates() const { return updates_; }

private:
    JitterBufferConfig config_;
    int current_ms_ = 100;
    TimestampNs last_change_ns_ = 0;
    uint64_t updates_ = 0;
};

// Bounded FIFO used by the sender between capture/encode and pacing transmit.
class BoundedFrameQueue {
public:
    struct Frame {
        uint64_t id = 0;
        size_t bytes = 0;
        bool keyframe = false;
    };

    BoundedFrameQueue(size_t max_frames, size_t max_bytes);
    bool push(const Frame& frame);
    bool pop(Frame* out);

    size_t frames() const { return queue_.size(); }
    size_t bytes() const { return bytes_; }
    uint64_t pushed() const { return pushed_; }
    uint64_t dropped() const { return dropped_; }
    uint64_t dropped_bytes() const { return dropped_bytes_; }

private:
    size_t max_frames_ = 0;
    size_t max_bytes_ = 0;
    size_t bytes_ = 0;
    std::deque<Frame> queue_;
    uint64_t pushed_ = 0;
    uint64_t dropped_ = 0;
    uint64_t dropped_bytes_ = 0;
};

// Token bucket for sender pacing (bytes/s). Non-blocking waitTimeNs allows a
// sender/pad probe to pace bursts without blocking a GStreamer pad indefinitely.
class TokenBucketPacer {
public:
    explicit TokenBucketPacer(uint32_t bitrate_bps, size_t burst_bytes = 0,
                              TimestampNs start_ns = 0);

    void setBitrate(uint32_t bitrate_bps);
    uint32_t bitrateBps() const { return bitrate_bps_; }
    uint64_t waitTimeNs(size_t bytes, TimestampNs now_ns);
    bool consume(size_t bytes, TimestampNs now_ns);
    uint64_t pacedPackets() const { return paced_packets_; }

private:
    void refill(TimestampNs now_ns);
    uint32_t bitrate_bps_ = 0;
    size_t burst_bytes_ = 0;
    double tokens_ = 0.0;
    TimestampNs last_refill_ns_ = 0;
    uint64_t paced_packets_ = 0;
};

// Priority queue for the independent control/telemetry data plane.
// Strict priority: Control > Telemetry > Video; bounded bytes with low-priority
// drop on pressure so control/telemetry never starve behind video.
class PriorityQosScheduler {
public:
    struct Packet {
        TrafficClass tc = TrafficClass::Video;
        std::vector<uint8_t> payload;
    };

    explicit PriorityQosScheduler(size_t max_bytes);
    bool enqueue(TrafficClass tc, std::vector<uint8_t> payload);
    bool dequeue(Packet* out);
    size_t bytes() const { return bytes_; }
    uint64_t enqueued(TrafficClass tc) const;
    uint64_t dropped(TrafficClass tc) const;

private:
    size_t max_bytes_ = 0;
    size_t bytes_ = 0;
    std::deque<std::vector<uint8_t>> queues_[3];
    uint64_t enqueued_[3] = {0, 0, 0};
    uint64_t dropped_[3] = {0, 0, 0};
};

}  // namespace lvp
