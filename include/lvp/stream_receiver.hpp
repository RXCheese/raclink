#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "lvp/clock.hpp"
#include "lvp/frame_assembler.hpp"
#include "lvp/srt_transport.hpp"

namespace lvp {

struct StreamReceiverConfig {
    std::string local_host = "0.0.0.0";
    uint16_t local_port = 0;
    int latency_ms = 40;
    int payload_size = 1316;
    std::string passphrase;
    std::string packet_filter;
    std::string bind_device;
    int backlog = 8;
    TimestampNs assembly_window_ns = 60'000'000;
    size_t max_frames = 64;
    size_t max_bytes = 16 * 1024 * 1024;
};

struct ReceiverEvent {
    enum class Kind {
        Timeout,
        Complete,
        Incomplete,
    };
    Kind kind = Kind::Timeout;
    AssembledFrame frame{};
    std::vector<uint8_t> payload;
    uint32_t evicted_or_expired = 0;
};

class StreamReceiver {
public:
    struct Stats {
        uint64_t messages = 0;
        uint64_t parse_errors = 0;
        uint64_t duplicates = 0;
        uint64_t stale = 0;
        uint64_t frames_completed = 0;
        uint64_t frames_incomplete = 0;
        uint64_t bytes_received = 0;
    };

    StreamReceiver() = default;

    Result<void> open(const StreamReceiverConfig& config);
    Result<void> accept(int timeout_ms);
    bool connected() const;
    void close();

    Result<ReceiverEvent> receive(int timeout_ms);
    SrtStats srtStats() const;
    Stats stats() const { return stats_; }
    const StreamReceiverConfig& config() const { return config_; }

private:
    SrtReceiver transport_;
    StreamReceiverConfig config_{};
    SteadyClock clock_;
    std::unique_ptr<FrameAssembler> assembler_;
    Stats stats_{};
    bool open_ = false;
};

}  // namespace lvp
