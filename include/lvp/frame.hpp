#pragma once

#include <cstdint>

#include "lvp/buffer_pool.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct EncodedFrame {
    StreamId stream_id{};
    FrameId frame_id{};
    TimestampNs capture_ns = 0;
    TimestampNs encode_done_ns = 0;
    TimestampNs frame_deadline_ns = 0;
    TimestampNs send_by_ns = 0;
    FrameType type = FrameType::Unknown;
    bool is_reference = true;
    bool disposable = false;
    MediaKind kind = MediaKind::Video;
    CodecType codec = CodecType::Unknown;
    TimestampNs pts_ns = 0;
    TimestampNs dts_ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    uint32_t sample_rate = 0;
    uint8_t channels = 0;
    BufferRef payload;

    uint32_t sizeBytes() const { return static_cast<uint32_t>(payload.size()); }
    bool keyframe() const { return type == FrameType::Idr || type == FrameType::I; }
};

}  // namespace lvp
