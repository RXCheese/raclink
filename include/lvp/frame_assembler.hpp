#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "lvp/clock.hpp"
#include "lvp/frame_header.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct AssembledFrame {
    FrameId frame_id;
    StreamId stream_id;
    MediaKind kind = MediaKind::Video;
    FrameType frame_type = FrameType::Unknown;
    uint16_t fragment_count = 0;
    bool keyframe = false;
    bool disposable = false;
    TimestampNs first_fragment_ns = 0;
    TimestampNs complete_ns = 0;
};

// Bounded, time-limited per-frame fragment assembly.
// SRT guarantees ordered delivery; this component protects against incomplete
// frames, out-of-order event handling, and stale data reaching the decoder.
class FrameAssembler {
public:
    enum class InsertResult {
        Incomplete,
        Completed,
        Duplicate,
        Stale,
        Rejected,
    };

    FrameAssembler(IClock& clock, size_t max_frames, size_t max_bytes, TimestampNs assembly_window_ns);

    // payload is the fragment payload (without the 24B LVP frame header).
    // If the frame completes and assembled_payload is non-null, fragments are
    // concatenated in fragment_index order.
    InsertResult insert(const LvpFrameHeader& header, std::span<const uint8_t> payload, TimestampNs arrival_ns,
                        AssembledFrame* completed, std::vector<uint8_t>* assembled_payload = nullptr,
                        size_t* evicted_incomplete = nullptr);

    size_t expire(TimestampNs now_ns);
    size_t inFlightFrames() const { return frames_.size(); }
    size_t inFlightBytes() const { return total_bytes_; }
    uint64_t expiredCount() const { return expired_; }
    uint64_t rejectedCount() const { return rejected_; }
    uint64_t staleCount() const { return stale_; }

private:
    struct Pending {
        FrameId frame_id;
        StreamId stream_id;
        MediaKind kind = MediaKind::Video;
        FrameType frame_type = FrameType::Unknown;
        uint16_t fragment_count = 0;
        uint16_t received = 0;
        bool keyframe = false;
        bool disposable = false;
        TimestampNs first_ns = 0;
        size_t bytes = 0;
        std::vector<uint8_t> seen;
        std::vector<std::vector<uint8_t>> parts;
    };

    using FrameKey = std::pair<uint16_t, uint64_t>;  // (stream_id, frame_id)

    size_t evictOlderIncomplete(uint16_t stream_id, uint64_t before_frame_id, bool count_as_expired);

    IClock& clock_;
    size_t max_frames_ = 0;
    size_t max_bytes_ = 0;
    TimestampNs window_ns_ = 0;
    std::map<FrameKey, Pending> frames_;
    size_t total_bytes_ = 0;
    std::map<uint16_t, uint64_t> last_completed_by_stream_;
    uint64_t expired_ = 0;
    uint64_t rejected_ = 0;
    uint64_t stale_ = 0;
};

}  // namespace lvp
