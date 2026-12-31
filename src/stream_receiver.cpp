#include "lvp/stream_receiver.hpp"

#include <chrono>

#include "lvp/frame_header.hpp"

namespace lvp {

Result<void> StreamReceiver::open(const StreamReceiverConfig& config) {
    close();
    config_ = config;
    stats_ = {};
    if (config_.local_port == 0) {
        return makeError(ErrorCode::InvalidArgument, "stream receiver local port required");
    }
    SrtReceiverConfig rc{};
    rc.local_host = config_.local_host;
    rc.local_port = config_.local_port;
    rc.latency_ms = config_.latency_ms;
    rc.payload_size = config_.payload_size;
    rc.passphrase = config_.passphrase;
    rc.packet_filter = config_.packet_filter;
    rc.bind_device = config_.bind_device;
    rc.backlog = config_.backlog;
    auto r = transport_.open(rc);
    if (!r) return r;
    assembler_ = std::make_unique<FrameAssembler>(clock_, config_.max_frames, config_.max_bytes,
                                                   config_.assembly_window_ns);
    open_ = true;
    return {};
}

Result<void> StreamReceiver::accept(int timeout_ms) {
    if (!open_) return makeError(ErrorCode::InvalidState, "stream receiver not open");
    return transport_.waitForConnection(timeout_ms);
}

bool StreamReceiver::connected() const { return open_ && transport_.connected(); }

void StreamReceiver::close() {
    transport_.close();
    assembler_.reset();
    open_ = false;
}

Result<ReceiverEvent> StreamReceiver::receive(int timeout_ms) {
    if (!open_) return makeError(ErrorCode::InvalidState, "stream receiver not open");
    std::vector<uint8_t> message;
    auto got = transport_.recvMessage(message, timeout_ms);
    ReceiverEvent event{};
    if (!got) {
        if (got.error().code == ErrorCode::Timeout) {
            const size_t expired = assembler_ ? assembler_->expire(clock_.nowNs()) : 0;
            if (expired > 0) {
                stats_.frames_incomplete += expired;
                event.kind = ReceiverEvent::Kind::Incomplete;
                event.evicted_or_expired = static_cast<uint32_t>(expired);
                return event;
            }
            event.kind = ReceiverEvent::Kind::Timeout;
            return event;
        }
        return got.error();
    }

    ++stats_.messages;
    if (message.size() < kFrameHeaderSize) {
        ++stats_.parse_errors;
        return makeError(ErrorCode::InvalidArgument, "message shorter than LVP frame header");
    }
    auto decoded = decodeFrameHeader(message);
    if (!decoded) {
        ++stats_.parse_errors;
        return makeError(ErrorCode::InvalidArgument, "invalid LVP frame header");
    }
    const LvpFrameHeader& header = decoded.value();
    std::span<const uint8_t> payload(message.data() + kFrameHeaderSize, message.size() - kFrameHeaderSize);
    AssembledFrame completed{};
    std::vector<uint8_t> assembled;
    size_t evicted = 0;
    const auto res = assembler_->insert(header, payload, clock_.nowNs(), &completed, &assembled, &evicted);
    stats_.bytes_received += message.size();
    if (evicted > 0) {
        stats_.frames_incomplete += evicted;
    }
    switch (res) {
        case FrameAssembler::InsertResult::Duplicate:
            ++stats_.duplicates;
            return makeError(ErrorCode::InvalidArgument, "duplicate fragment");
        case FrameAssembler::InsertResult::Stale:
            ++stats_.stale;
            return makeError(ErrorCode::InvalidArgument, "stale frame fragment");
        case FrameAssembler::InsertResult::Rejected:
            ++stats_.parse_errors;
            return makeError(ErrorCode::InvalidArgument, "fragment rejected");
        case FrameAssembler::InsertResult::Incomplete:
            if (evicted > 0) {
                event.kind = ReceiverEvent::Kind::Incomplete;
                event.evicted_or_expired = static_cast<uint32_t>(evicted);
                return event;
            }
            event.kind = ReceiverEvent::Kind::Timeout;
            return event;
        case FrameAssembler::InsertResult::Completed:
            ++stats_.frames_completed;
            event.kind = ReceiverEvent::Kind::Complete;
            event.frame = completed;
            event.payload = std::move(assembled);
            event.evicted_or_expired = static_cast<uint32_t>(evicted);
            return event;
    }
    return makeError(ErrorCode::Internal, "unexpected frame assembler state");
}

SrtStats StreamReceiver::srtStats() const { return open_ ? transport_.stats() : SrtStats{}; }

}  // namespace lvp
