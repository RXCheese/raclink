#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "lvp/frame.hpp"
#include "lvp/srt_transport.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct StreamSenderConfig {
    std::string remote_host = "127.0.0.1";
    uint16_t remote_port = 0;
    int latency_ms = 40;
    uint32_t maxbw_bps = 6'000'000;
    int payload_size = 1316;
    std::string passphrase;
    std::string packet_filter;
    std::string bind_device;
    std::string streamid = "lvp-stream";
    int connect_timeout_ms = 2000;
    TimestampNs receiver_reserve_ns = 10'000'000;
    TimestampNs safety_margin_ns = 5'000'000;
    TimestampNs drop_guard_ns = 5'000'000;
};

struct StreamSenderStats {
    uint64_t frames_submitted = 0;
    uint64_t frames_sent = 0;
    uint64_t fragments_sent = 0;
    uint64_t pre_deadline_drops = 0;
    uint64_t dependency_drops = 0;
    uint64_t would_block_retries = 0;
    uint64_t partial_send_drops = 0;
    uint64_t send_errors = 0;
};

// Controller-owned pre-SRT frame gate + LVP framing + non-blocking SRT send.
// SRT owns packet ARQ/TSBPD; this class only admits, fragments, drops stale frames,
// and tracks dependency breaks that require an IDR.
class StreamSender {
public:
    StreamSender() = default;
    ~StreamSender() = default;

    Result<void> open(const StreamSenderConfig& config);
    bool connected() const;
    void close();

    bool sendFrame(const EncodedFrame& frame, TimestampNs now_ns, TimestampNs frame_deadline_ns,
                   const std::atomic<bool>* stop_flag = nullptr);

    bool needsIdr() const { return dependency_broken_; }
    void clearNeedsIdr() { dependency_broken_ = false; }
    const StreamSenderConfig& config() const { return config_; }
    SrtStats srtStats() const;
    StreamSenderStats stats() const { return stats_; }

private:
    SrtSender transport_;
    StreamSenderConfig config_{};
    StreamSenderStats stats_{};
    bool dependency_broken_ = false;
};

}  // namespace lvp
