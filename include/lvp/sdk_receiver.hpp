#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "lvp/media_adapter.hpp"
#include "lvp/result.hpp"
#include "lvp/srt_transport.hpp"
#include "lvp/stream_receiver.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct LvpReceiverConfig {
    std::string listen_host = "0.0.0.0";
    uint16_t media_port = 0;
    uint16_t control_port = 0;
    std::string session_name = "r1";
    std::string test_key = "lvp-lab-test-key";  // Production key mgmt: ADR-0004
    int latency_ms = 40;
    int payload_size = 1316;
    int assembly_window_ms = 60;
    std::string passphrase;
    std::string bind_device;
    uint16_t stream_id = 1;
    CodecType codec = CodecType::H264;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    // Audio stream metadata (audio access units are routed by LVP header kind).
    CodecType audio_codec = CodecType::OPUS;
    uint32_t audio_sample_rate = 48000;
    uint8_t audio_channels = 1;
};

struct LvpReceiverStats {
    bool connected = false;
    uint64_t frames_completed = 0;
    uint64_t video_frames_completed = 0;
    uint64_t audio_frames_completed = 0;
    uint64_t incomplete_frames = 0;
    uint64_t parse_errors = 0;
    uint64_t messages = 0;
    uint64_t bytes_received = 0;
    uint64_t idr_requests_sent = 0;
    uint64_t idr_requests_skipped_no_peer = 0;
    uint64_t reconnects = 0;
    uint64_t control_rx = 0;
    uint64_t sink_failures = 0;
    uint64_t last_frame_id = 0;
    SrtStats srt{};
};

// Embedded SDK receiver. Runs its own listener/control loop and delivers only
// complete, dependency-valid frames to the registered IFrameSink.
class LvpReceiver {
public:
    LvpReceiver();
    ~LvpReceiver();
    LvpReceiver(const LvpReceiver&) = delete;
    LvpReceiver& operator=(const LvpReceiver&) = delete;

    Result<void> start(const LvpReceiverConfig& config, IFrameSink* sink = nullptr);
    void stop();
    void setFrameSink(IFrameSink* sink);
    // Optional dedicated sink for complete audio access units. When unset,
    // complete audio frames are delivered to the main frame sink.
    void setAudioSink(IFrameSink* sink);

    // Sends a video-layer BitrateCommand to the sender lane's control endpoint.
    // mode 0 = manual fixed bitrate; mode 1 = adaptive.
    Result<void> setRemoteBitrate(uint8_t mode, uint32_t bitrate_bps);
    Result<void> requestKeyframe(uint8_t reason = 1);

    bool connected() const;
    LvpReceiverStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lvp
