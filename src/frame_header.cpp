#include "lvp/frame_header.hpp"

#include <algorithm>
#include <string>

namespace lvp {

uint16_t readBe16(std::span<const uint8_t> bytes, size_t offset) {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[offset]) << 8) | bytes[offset + 1]);
}

uint64_t readBe64(std::span<const uint8_t> bytes, size_t offset) {
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value = (value << 8) | bytes[offset + i];
    }
    return value;
}

void writeBe16(std::span<uint8_t> bytes, size_t offset, uint16_t value) {
    bytes[offset] = static_cast<uint8_t>((value >> 8) & 0xFF);
    bytes[offset + 1] = static_cast<uint8_t>(value & 0xFF);
}

void writeBe64(std::span<uint8_t> bytes, size_t offset, uint64_t value) {
    for (size_t i = 0; i < 8; ++i) {
        bytes[offset + i] = static_cast<uint8_t>((value >> (56 - 8 * i)) & 0xFF);
    }
}

Result<FrameHeaderBytes> encodeFrameHeader(const LvpFrameHeader& header) {
    if (header.version != kFrameHeaderVersion) {
        return makeError(ErrorCode::InvalidArgument, "unsupported frame header version");
    }
    if ((header.flags & ~kFlagValidMask) != 0) {
        return makeError(ErrorCode::InvalidArgument, "unknown frame flags set");
    }
    if (header.fragment_count == 0 || header.fragment_index >= header.fragment_count) {
        return makeError(ErrorCode::InvalidArgument, "invalid fragment index/count");
    }
    if (header.fragment_count > kMaxFragmentsPerFrame) {
        return makeError(ErrorCode::InvalidArgument, "fragment count exceeds maximum");
    }
    if (header.reserved != 0) {
        return makeError(ErrorCode::InvalidArgument, "reserved field must be zero");
    }
    static_cast<void>(header.frame_type);

    FrameHeaderBytes out{};
    out.fill(0);
    out[0] = static_cast<uint8_t>((header.version << 4) | (header.flags & 0x0F));
    writeBe16(out, 1, header.stream_id);
    out[3] = static_cast<uint8_t>(header.frame_type);
    writeBe16(out, 4, header.fragment_index);
    writeBe16(out, 6, header.fragment_count);
    writeBe64(out, 8, header.frame_id);
    writeBe64(out, 16, header.reserved);
    return out;
}

Result<LvpFrameHeader> decodeFrameHeader(std::span<const uint8_t> bytes) {
    if (bytes.size() < kFrameHeaderSize) {
        return makeError(ErrorCode::InvalidArgument, "frame header truncated");
    }
    LvpFrameHeader header{};
    header.version = static_cast<uint8_t>((bytes[0] >> 4) & 0x0F);
    header.flags = static_cast<uint8_t>(bytes[0] & 0x0F);
    header.stream_id = readBe16(bytes, 1);
    const uint8_t raw_type = bytes[3];
    if (raw_type > static_cast<uint8_t>(FrameType::B)) {
        return makeError(ErrorCode::InvalidArgument, "unknown frame type");
    }
    header.frame_type = static_cast<FrameType>(raw_type);
    header.fragment_index = readBe16(bytes, 4);
    header.fragment_count = readBe16(bytes, 6);
    header.frame_id = readBe64(bytes, 8);
    header.reserved = readBe64(bytes, 16);

    if (header.version != kFrameHeaderVersion) {
        return makeError(ErrorCode::InvalidArgument, "unsupported frame header version");
    }
    if ((header.flags & ~kFlagValidMask) != 0) {
        return makeError(ErrorCode::InvalidArgument, "unknown frame flags set");
    }
    if (header.reserved != 0) {
        return makeError(ErrorCode::InvalidArgument, "reserved field must be zero");
    }
    if (header.fragment_count == 0 || header.fragment_index >= header.fragment_count) {
        return makeError(ErrorCode::InvalidArgument, "invalid fragment index/count");
    }
    if (header.fragment_count > kMaxFragmentsPerFrame) {
        return makeError(ErrorCode::InvalidArgument, "fragment count exceeds maximum");
    }
    return header;
}

}  // namespace lvp
