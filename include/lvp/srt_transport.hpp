#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

// Snapshot mapped from libsrt's SRT_TRACEBSTATS (locked version 1.5.7, ADR-0013).
struct SrtStats {
    TimestampNs sampled_ns = 0;
    double rtt_ms = 0;
    double bandwidth_mbps = 0;
    double send_rate_mbps = 0;
    double recv_rate_mbps = 0;
    double avg_belated_time_ms = 0;

    int64_t pkt_sent = 0;
    int64_t pkt_recv = 0;
    int64_t pkt_retrans = 0;
    int64_t pkt_rcv_retrans = 0;
    int64_t pkt_snd_drop = 0;
    int64_t pkt_rcv_drop = 0;
    int64_t pkt_rcv_belated = 0;
    int64_t pkt_snd_loss = 0;
    int64_t pkt_rcv_loss = 0;
    int64_t byte_sent = 0;
    int64_t byte_recv = 0;

    int byte_snd_buf = 0;
    int byte_rcv_buf = 0;
    int ms_snd_buf = 0;
    int ms_rcv_buf = 0;
    int ms_snd_tsbpd_delay = 0;
    int ms_rcv_tsbpd_delay = 0;
    int byte_mss = 0;

    int pkt_snd_filter_extra = 0;
    int pkt_rcv_filter_extra = 0;
    int pkt_rcv_filter_supply = 0;
    int pkt_rcv_filter_loss = 0;
};

struct SrtSenderConfig {
    std::string remote_host = "127.0.0.1";
    uint16_t remote_port = 0;
    int latency_ms = 40;
    uint32_t maxbw_bps = 0;  // 0 = library default; converted to bytes/s for SRTO_MAXBW
    int payload_size = 1316;
    std::string streamid;
    std::string passphrase;  // optional; lab TestKey only unless ADR-0004 production config
    int pbkeylen = 16;
    std::string bind_device;  // optional SRTO_BINDTODEVICE / SO_BINDTODEVICE for multi-radio links
    std::string packet_filter;  // e.g. "fec,cols:10,rows:2"; empty = disabled
    int connect_timeout_ms = 3000;
};

struct SrtReceiverConfig {
    std::string local_host = "127.0.0.1";
    uint16_t local_port = 0;
    int latency_ms = 40;
    int payload_size = 1316;
    std::string passphrase;
    int pbkeylen = 16;
    std::string bind_device;
    std::string packet_filter;
    int backlog = 8;
};

// Non-blocking SRT message-mode sender. One SRT message carries one LVP fragment.
class SrtSender {
public:
    SrtSender();
    ~SrtSender();
    SrtSender(const SrtSender&) = delete;
    SrtSender& operator=(const SrtSender&) = delete;

    Result<void> open(const SrtSenderConfig& config);
    // Returns ErrorCode::WouldBlock when the SRT send buffer is full.
    Result<size_t> sendMessage(std::span<const uint8_t> payload, int msg_ttl_ms = -1);
    Result<void> waitWritable(int timeout_ms);
    bool connected() const;
    SrtStats stats() const;
    void close();

private:
    int32_t socket_ = -1;
    int32_t epoll_ = -1;
};

// Standard SRT stream listener sender (ADR-0016 egress MPEG-TS over SRT).
// Uses the same locked libsrt as LVP so it never loads GStreamer's srtsink
// plugin (avoids libsrt ABI/symbol conflicts in-process).
struct SrtListenerSenderConfig {
    std::string local_host = "127.0.0.1";
    uint16_t local_port = 0;
    int latency_ms = 60;
    int payload_size = 1316;
    std::string passphrase;
    int pbkeylen = 16;
    std::string bind_device;
    int backlog = 4;
};

class SrtListenerSender {
public:
    SrtListenerSender();
    ~SrtListenerSender();
    SrtListenerSender(const SrtListenerSender&) = delete;
    SrtListenerSender& operator=(const SrtListenerSender&) = delete;

    Result<void> open(const SrtListenerSenderConfig& config);
    Result<void> accept(int timeout_ms);
    bool connected() const;
    Result<size_t> sendMessage(std::span<const uint8_t> payload, int msg_ttl_ms = -1);
    SrtStats stats() const;
    void close();

private:
    int32_t listener_ = -1;
    int32_t connection_ = -1;
    int32_t epoll_ = -1;
};

// Listener + single accepted connection for Phase 0.
class SrtReceiver {
public:
    SrtReceiver();
    ~SrtReceiver();
    SrtReceiver(const SrtReceiver&) = delete;
    SrtReceiver& operator=(const SrtReceiver&) = delete;

    Result<void> open(const SrtReceiverConfig& config);
    Result<void> waitForConnection(int timeout_ms);
    Result<size_t> recvMessage(std::vector<uint8_t>& out, int timeout_ms);
    bool connected() const;
    SrtStats stats() const;
    void close();

private:
    int32_t listener_ = -1;
    int32_t connection_ = -1;
    int32_t epoll_ = -1;
};

const char* srtVersionString();

}  // namespace lvp
