#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

// LVP frame header carried inside an SRT message payload.
// Wire layout is frozen by ADR-0001; golden tests guard byte order and bounds.
inline constexpr uint8_t kFrameHeaderVersion = 1;
inline constexpr size_t kFrameHeaderSize = 24;
inline constexpr uint16_t kMaxFragmentsPerFrame = 2048;

enum FrameFlags : uint8_t {
    kFlagKeyframe = 0x01,
    kFlagDisposable = 0x02,
    kFlagReference = 0x04,
    kFlagAudio = 0x08,  // AUDIO EXTENSION (backward-compatible within v1 flags)
};
inline constexpr uint8_t kFlagValidMask = kFlagKeyframe | kFlagDisposable | kFlagReference | kFlagAudio;

struct LvpFrameHeader {
    uint8_t version = kFrameHeaderVersion;
    uint8_t flags = 0;
    uint16_t stream_id = 0;
    FrameType frame_type = FrameType::Unknown;
    uint16_t fragment_index = 0;
    uint16_t fragment_count = 0;
    uint64_t frame_id = 0;
    uint64_t reserved = 0;

    bool keyframe() const noexcept { return (flags & kFlagKeyframe) != 0; }
    bool disposable() const noexcept { return (flags & kFlagDisposable) != 0; }
    bool reference() const noexcept { return (flags & kFlagReference) != 0; }
    bool audio() const noexcept { return (flags & kFlagAudio) != 0; }
};

using FrameHeaderBytes = std::array<uint8_t, kFrameHeaderSize>;

Result<FrameHeaderBytes> encodeFrameHeader(const LvpFrameHeader& header);
Result<LvpFrameHeader> decodeFrameHeader(std::span<const uint8_t> bytes);

// Convenience helpers used by tests and packet builders.
uint16_t readBe16(std::span<const uint8_t> bytes, size_t offset);
uint64_t readBe64(std::span<const uint8_t> bytes, size_t offset);
void writeBe16(std::span<uint8_t> bytes, size_t offset, uint16_t value);
void writeBe64(std::span<uint8_t> bytes, size_t offset, uint64_t value);

}  // namespace lvp
