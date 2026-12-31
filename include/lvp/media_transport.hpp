#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include "lvp/media_adapter.hpp"
#include "lvp/qos.hpp"
#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

enum class TransportKind : uint8_t {
    WebRtc = 0,
    NativeRtpUdp = 1,
    Srt = 2,
    Mock = 3,
};

inline const char* transportKindName(TransportKind kind) {
    switch (kind) {
        case TransportKind::WebRtc:
            return "webrtc";
        case TransportKind::NativeRtpUdp:
            return "native_rtp_udp";
        case TransportKind::Srt:
            return "srt";
        case TransportKind::Mock:
            return "mock";
        default:
            return "unknown";
    }
}

struct TransportConfig {
    TransportKind kind = TransportKind::WebRtc;
    std::string local_id;
    std::string remote_id;
    CodecType preferred_codec = CodecType::H265;
    int latency_ms = 40;
    bool enable_datachannel = true;
    bool enable_nack = true;
    bool enable_fec = false;
    bool enable_gcc = true;
};

struct TransportStats {
    TimestampNs sampled_ns = 0;
    uint64_t frames_sent = 0;
    uint64_t frames_received = 0;
    uint64_t bytes_sent = 0;
    uint64_t bytes_received = 0;
    uint64_t data_messages_sent = 0;
    uint64_t data_messages_received = 0;
    uint64_t send_drops = 0;
    uint64_t receive_drops = 0;
    uint64_t nack_requests = 0;
    uint64_t retransmits = 0;
    double rtt_ms = 0.0;
    double loss_rate = 0.0;
    uint64_t bandwidth_estimate_bps = 0;
};

// Transport adapter boundary (ADR-0017). WebRTC is the primary implementation;
// SRT remains a gateway/compatibility adapter, and NativeRtpUdp is reserved for
// cases where the standard stack cannot meet link-layer requirements.
class MediaTransport {
public:
    using FrameCallback = std::function<void(const CompleteFrame&)>;
    using DataCallback = std::function<void(TrafficClass, std::span<const uint8_t>)>;

    virtual ~MediaTransport() = default;
    virtual TransportKind kind() const = 0;
    virtual Result<void> open(const TransportConfig& config) = 0;
    virtual void close() = 0;
    virtual bool connected() const = 0;
    virtual Result<void> sendFrame(const MediaFrame& frame) = 0;
    virtual Result<void> sendData(TrafficClass tc, std::span<const uint8_t> payload) = 0;
    virtual void setFrameCallback(FrameCallback cb) = 0;
    virtual void setDataCallback(DataCallback cb) = 0;
    virtual Result<void> poll(int timeout_ms) = 0;
    virtual TransportStats stats() const = 0;
};

}  // namespace lvp
