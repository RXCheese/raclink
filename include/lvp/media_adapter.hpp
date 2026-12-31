#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

// Adapter-normalized encoded access unit (ADR-0016). LVP Core maps this to
// EncodedFrame when pushing to the transport path; codec payload stays opaque.
struct MediaFrame {
    StreamId stream_id{};
    MediaKind kind = MediaKind::Video;
    CodecType codec = CodecType::Unknown;
    bool keyframe = false;
    bool is_reference = true;
    bool disposable = false;
    TimestampNs pts_ns = 0;  // source time domain, opaque to transport
    TimestampNs dts_ns = 0;
    TimestampNs arrival_ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    uint32_t sample_rate = 0;
    uint8_t channels = 0;
    std::vector<uint8_t> payload;
};

struct SourceFrame {
    MediaFrame frame;
    bool eos = false;
};

// Complete, dependency-valid frame delivered to Sink/Egress adapters.
struct CompleteFrame {
    StreamId stream_id{};
    FrameId frame_id{};
    MediaKind kind = MediaKind::Video;
    CodecType codec = CodecType::Unknown;
    bool keyframe = false;
    TimestampNs complete_ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    uint32_t sample_rate = 0;
    uint8_t channels = 0;
    std::vector<uint8_t> payload;
};

// Ingress adapter: external stream/encoder -> normalized access units.
// next() returns ErrorCode::Timeout when no frame is ready; eos=true at end.
class IFrameSource {
public:
    virtual ~IFrameSource() = default;
    virtual Result<SourceFrame> next(int timeout_ms) = 0;
    virtual void stop() = 0;
    virtual void setCodec(CodecType) {}
};

// Egress/business adapter: receives only complete frames. Implementations must
// not block the receiver loop indefinitely; heavy work belongs to their own
// bounded queue/thread.
class IFrameSink {
public:
    virtual ~IFrameSink() = default;
    virtual Result<void> onCompleteFrame(const CompleteFrame& frame) = 0;
    virtual void stop() {}
};

// Per-lane encoder command sink for embedded SDK users (ADR-0015/0016).
class IEncoderControl {
public:
    virtual ~IEncoderControl() = default;
    virtual Result<void> setBitrate(StreamId stream_id, uint32_t bitrate_bps) = 0;
    virtual Result<void> requestKeyframe(StreamId stream_id) = 0;
};

inline const char* codecTypeName(CodecType codec) {
    switch (codec) {
        case CodecType::H264:
            return "h264";
        case CodecType::H265:
            return "h265";
        case CodecType::VP8:
            return "vp8";
        case CodecType::VP9:
            return "vp9";
        case CodecType::AV1:
            return "av1";
        case CodecType::AAC:
            return "aac";
        case CodecType::OPUS:
            return "opus";
        default:
            return "unknown";
    }
}

inline CodecType codecTypeFromString(const std::string& value) {
    if (value == "h264" || value == "H264") return CodecType::H264;
    if (value == "h265" || value == "H265" || value == "hevc") return CodecType::H265;
    if (value == "vp8" || value == "VP8") return CodecType::VP8;
    if (value == "vp9" || value == "VP9") return CodecType::VP9;
    if (value == "av1" || value == "AV1") return CodecType::AV1;
    if (value == "aac" || value == "AAC") return CodecType::AAC;
    if (value == "opus" || value == "OPUS") return CodecType::OPUS;
    return CodecType::Unknown;
}

inline bool isAudioCodec(CodecType codec) {
    return codec == CodecType::AAC || codec == CodecType::OPUS;
}

}  // namespace lvp
