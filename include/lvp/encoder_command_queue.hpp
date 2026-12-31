#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

// Encoder control commands submitted through a single serialized worker
// (ADR-0002/ADR-0015). Only the worker invokes the encoder handler, and every
// command carries an apply receipt (success/failure, latency, sequence).
enum class EncoderCommandType : uint8_t {
    SetBitrate = 1,
    RequestKeyframe = 2,
};

struct EncoderCommand {
    uint64_t seq = 0;
    uint32_t lane = 0;
    EncoderCommandType type = EncoderCommandType::SetBitrate;
    uint32_t bitrate_bps = 0;
    TimestampNs submitted_ns = 0;
};

struct EncoderCommandReceipt {
    uint64_t seq = 0;
    bool ok = false;
    ErrorCode error = ErrorCode::Ok;
    std::string message;
    TimestampNs applied_ns = 0;
    uint64_t apply_latency_ns = 0;
};

struct EncoderCommandQueueConfig {
    size_t max_pending = 32;
    size_t max_receipts = 128;
};

struct EncoderCommandQueueStats {
    uint64_t submitted = 0;
    uint64_t applied = 0;
    uint64_t failed = 0;
    uint64_t rejected = 0;  // queue full
    uint64_t timeouts = 0;
    uint64_t max_pending_seen = 0;
    uint64_t total_apply_latency_ns = 0;
    uint64_t max_apply_latency_ns = 0;
};

class EncoderCommandQueue {
public:
    using Handler = std::function<Result<void>(const EncoderCommand&)>;

    EncoderCommandQueue();
    ~EncoderCommandQueue();
    EncoderCommandQueue(const EncoderCommandQueue&) = delete;
    EncoderCommandQueue& operator=(const EncoderCommandQueue&) = delete;

    Result<void> start(Handler handler, EncoderCommandQueueConfig config = {});
    void stop();

    // Non-blocking enqueue; returns the assigned sequence number.
    Result<uint64_t> submitAsync(EncoderCommand cmd);
    // Enqueue and wait for the serialized worker's apply receipt.
    Result<EncoderCommandReceipt> submitSync(EncoderCommand cmd, int timeout_ms = 500);
    // Wait for an async command's receipt (consumes the stored receipt).
    Result<EncoderCommandReceipt> waitReceipt(uint64_t seq, int timeout_ms);

    EncoderCommandQueueStats stats() const;
    bool running() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lvp
