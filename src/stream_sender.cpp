#include "lvp/stream_sender.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "lvp/clock.hpp"
#include "lvp/frame_header.hpp"

namespace lvp {

Result<void> StreamSender::open(const StreamSenderConfig& config) {
    close();
    config_ = config;
    stats_ = {};
    dependency_broken_ = false;
    if (config_.remote_port == 0 || config_.payload_size <= static_cast<int>(kFrameHeaderSize)) {
        return makeError(ErrorCode::InvalidArgument, "invalid stream sender config");
    }
    SrtSenderConfig sc{};
    sc.remote_host = config_.remote_host;
    sc.remote_port = config_.remote_port;
    sc.latency_ms = config_.latency_ms;
    sc.maxbw_bps = config_.maxbw_bps;
    sc.payload_size = config_.payload_size;
    sc.streamid = config_.streamid;
    sc.passphrase = config_.passphrase;
    sc.packet_filter = config_.packet_filter;
    sc.bind_device = config_.bind_device;
    sc.connect_timeout_ms = config_.connect_timeout_ms;
    auto r = transport_.open(sc);
    if (!r) return r;
    return {};
}

bool StreamSender::connected() const { return transport_.connected(); }

void StreamSender::close() { transport_.close(); }

bool StreamSender::sendFrame(const EncodedFrame& frame, TimestampNs now_ns, TimestampNs frame_deadline_ns,
                             const std::atomic<bool>* stop_flag) {
    ++stats_.frames_submitted;
    const bool key = frame.keyframe();
    const bool audio = frame.kind == MediaKind::Audio;
    // Only reference video frames participate in the dependency chain; audio
    // access units are independently decodable and must not break video state.
    const bool causal = frame.is_reference && !audio;

    if (dependency_broken_ && !audio) {
        if (!key) {
            ++stats_.dependency_drops;
            return false;
        }
    }

    TimestampNs send_by_ns = 0;
    if (frame_deadline_ns > 0) {
        send_by_ns = frame_deadline_ns - static_cast<TimestampNs>(config_.latency_ms) * 1'000'000LL -
                     config_.receiver_reserve_ns - config_.safety_margin_ns;
        if (now_ns >= send_by_ns - config_.drop_guard_ns) {
            ++stats_.pre_deadline_drops;
            if (causal) dependency_broken_ = true;
            return false;
        }
    }

    const size_t payload_size = frame.payload.size();
    const size_t fragment_capacity = static_cast<size_t>(config_.payload_size) - kFrameHeaderSize;
    if (payload_size == 0 || fragment_capacity == 0) {
        ++stats_.send_errors;
        if (causal) dependency_broken_ = true;
        return false;
    }
    const size_t fragment_count_raw = (payload_size + fragment_capacity - 1) / fragment_capacity;
    if (fragment_count_raw > kMaxFragmentsPerFrame) {
        ++stats_.send_errors;
        if (causal) dependency_broken_ = true;
        return false;
    }
    const auto fragment_count = static_cast<uint16_t>(fragment_count_raw);

    const TimestampNs retry_deadline_ns =
        send_by_ns > 0 ? send_by_ns : now_ns + 100'000'000LL;  // 100ms bounded retry when no deadline
    // Reuse a single wire buffer across fragments (size only grows to one fragment).
    std::vector<uint8_t> wire(kFrameHeaderSize + fragment_capacity);
    size_t offset = 0;
    for (uint16_t idx = 0; idx < fragment_count; ++idx) {
        if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire)) {
            ++stats_.partial_send_drops;
            if (causal) dependency_broken_ = true;
            return false;
        }
        const size_t part_len = std::min(fragment_capacity, payload_size - offset);
        LvpFrameHeader header{};
        header.version = kFrameHeaderVersion;
        header.stream_id = frame.stream_id.valid() ? frame.stream_id.value() : 0;
        header.frame_type = frame.type;
        header.fragment_index = idx;
        header.fragment_count = fragment_count;
        header.frame_id = frame.frame_id.value();
        uint8_t flags = 0;
        if (key) flags |= kFlagKeyframe;
        if (frame.disposable) flags |= kFlagDisposable;
        if (frame.is_reference) flags |= kFlagReference;
        if (audio) flags |= kFlagAudio;
        header.flags = flags;
        auto encoded = encodeFrameHeader(header);
        if (!encoded) {
            ++stats_.send_errors;
            if (causal) dependency_broken_ = true;
            return false;
        }
        std::memcpy(wire.data(), encoded.value().data(), kFrameHeaderSize);
        std::memcpy(wire.data() + kFrameHeaderSize, frame.payload.data() + offset, part_len);
        offset += part_len;

        while (true) {
            auto sent = transport_.sendMessage(
                std::span<const uint8_t>(wire.data(), kFrameHeaderSize + part_len));
            if (sent) {
                ++stats_.fragments_sent;
                break;
            }
            if (sent.error().code == ErrorCode::WouldBlock) {
                ++stats_.would_block_retries;
                const TimestampNs before_wait = SteadyClock().nowNs();
                if (before_wait >= retry_deadline_ns) {
                    ++stats_.partial_send_drops;
                    if (causal) dependency_broken_ = true;
                    return false;
                }
                auto w = transport_.waitWritable(5);
                if (!w && w.error().code != ErrorCode::Timeout) {
                    ++stats_.send_errors;
                    if (causal) dependency_broken_ = true;
                    return false;
                }
                continue;
            }
            ++stats_.send_errors;
            if (causal) dependency_broken_ = true;
            return false;
        }
    }

    ++stats_.frames_sent;
    if (key && !audio) dependency_broken_ = false;
    return true;
}

SrtStats StreamSender::srtStats() const { return transport_.stats(); }

}  // namespace lvp
