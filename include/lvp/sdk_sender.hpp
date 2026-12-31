#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lvp/budget_controller.hpp"
#include "lvp/media_adapter.hpp"
#include "lvp/result.hpp"
#include "lvp/srt_transport.hpp"
#include "lvp/stream_sender.hpp"
#include "lvp/types.hpp"

namespace lvp {

// Per-lane embedded sender config (ADR-0015/0016). The application owns the
// encoder and pushes already-encoded access units; the SDK owns SRT framing,
// gating, control/telemetry, per-lane adaptive bitrate and IDR orchestration.
struct SdkLaneConfig {
    std::string name;
    std::string session_name;
    StreamSenderConfig srt{};
    uint16_t control_port = 0;       // receiver/remote video control UDP port
    uint16_t local_control_port = 0; // 0 = ephemeral
    uint16_t stream_id = 1;
    int budget_ms = 120;
    bool adaptive = true;
    uint32_t initial_bitrate_bps = 4'000'000;
    uint32_t min_bitrate_bps = 1'500'000;
    uint32_t max_bitrate_bps = 6'000'000;
    IEncoderControl* encoder_control = nullptr;
    CodecType codec = CodecType::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    std::string bind_device;
};

struct LvpSenderConfig {
    std::vector<SdkLaneConfig> lanes;
    std::string test_key = "lvp-lab-test-key";  // Production key mgmt: ADR-0004
};

struct LvpSenderLaneStats {
    std::string name;
    bool connected = false;
    bool adaptive = true;
    uint32_t target_bitrate_bps = 0;
    uint64_t frames_pushed = 0;
    uint64_t frames_sent = 0;
    uint64_t queue_drops = 0;
    uint64_t send_drops = 0;
    uint64_t reconnects = 0;
    uint64_t idr_requests_received = 0;
    uint64_t encoder_idr_requests = 0;
    uint64_t encoder_control_failures = 0;
    uint64_t encoder_commands_applied = 0;
    uint64_t encoder_command_max_latency_ns = 0;
    uint64_t bitrate_changes = 0;
    uint64_t report_complete = 0;
    uint64_t report_incomplete = 0;
    uint64_t report_last_frame_id = 0;
    uint64_t pre_deadline_drops = 0;
    uint64_t dependency_drops = 0;
    uint64_t send_errors = 0;
    SrtStats srt{};
};

struct LvpSenderStats {
    std::vector<LvpSenderLaneStats> lanes;
};

// Embedded SDK sender. One instance manages one or multiple independent lanes
// (dual-link fan-out), each with its own SRT connection and control session.
class LvpSender {
public:
    LvpSender();
    ~LvpSender();
    LvpSender(const LvpSender&) = delete;
    LvpSender& operator=(const LvpSender&) = delete;

    // Starts per-lane control endpoints and worker threads. Connections are
    // established asynchronously; use waitForConnection() if needed.
    Result<void> start(const LvpSenderConfig& config);
    void stop();

    // Thread-safe; copies payload into the lane's bounded frame queue.
    Result<void> pushEncodedFrame(const std::string& lane_name, const MediaFrame& frame);
    Result<void> setBitrate(const std::string& lane_name, uint32_t bitrate_bps, bool adaptive = false);
    Result<void> requestKeyframe(const std::string& lane_name);

    bool connected(const std::string& lane_name) const;
    bool waitForConnection(int timeout_ms) const;
    LvpSenderStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lvp
