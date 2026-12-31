#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

enum class ControlMessageType : uint8_t {
    Keepalive = 1,
    FrameReport = 2,
    IdrRequest = 3,
    SessionClose = 4,
    BitrateCommand = 5,
    TransportFeedback = 6,
    ControlData = 7,
    TelemetryData = 8,
};

// A = media sender side (sender app upstream, relay downstream)
// B = media receiver side (relay upstream, receiver app)
enum class ControlSide : uint8_t {
    A = 0,
    B = 1,
};

// Aggregated frame-level telemetry sent from receiver side to sender side.
struct FrameReport {
    uint64_t frames_completed = 0;
    uint64_t frames_incomplete = 0;
    uint64_t idr_requests = 0;
    uint64_t last_frame_id = 0;
    uint64_t recv_messages = 0;
    uint64_t reserved = 0;
};

struct IdrRequest {
    uint16_t stream_id = 0;
    uint8_t reason = 0;       // 1=incomplete, 2=dependency, 3=decode-error, 4=relay-fanout
    uint8_t reserved = 0;
    uint64_t last_frame_id = 0;
};

// Manual/adaptive bitrate control for one encoder lane.
// mode 0 = manual fixed bitrate; mode 1 = adaptive (budget controller).
struct BitrateCommand {
    uint16_t stream_id = 1;
    uint8_t mode = 0;
    uint8_t reserved = 0;
    uint32_t bitrate_bps = 0;
};

struct ControlPeer {
    std::string host;
    uint16_t port = 0;
};

struct ControlReceived {
    SessionId session_id{};
    ControlMessageType type = ControlMessageType::Keepalive;
    std::string peer_host;
    uint16_t peer_port = 0;
    uint64_t counter = 0;
    std::vector<uint8_t> payload;
};

// Lab TestKey authenticated/encrypted control channel over UDP.
// Wire format: 48B header + AES-256-GCM ciphertext + 16B tag.
// Production key management is owned by ADR-0004; this class is Phase 1 TestKey only.
class ControlEndpoint {
public:
    ControlEndpoint();
    ~ControlEndpoint();
    ControlEndpoint(const ControlEndpoint&) = delete;
    ControlEndpoint& operator=(const ControlEndpoint&) = delete;

    Result<void> open(uint16_t local_port, const std::string& bind_device = "");
    uint16_t localPort() const { return local_port_; }
    int socketFd() const { return fd_; }

    Result<SessionId> addSession(const std::string& session_name, ControlSide local_side,
                                 const std::string& test_key);
    static SessionId computeSessionId(const std::string& session_name);

    Result<void> send(const SessionId& session_id, const std::string& host, uint16_t port,
                      ControlMessageType type, std::span<const uint8_t> payload);
    Result<void> sendKeepalive(const SessionId& session_id, const ControlPeer& peer, uint64_t now_ms);
    Result<void> sendFrameReport(const SessionId& session_id, const ControlPeer& peer,
                                 const FrameReport& report);
    Result<void> sendIdrRequest(const SessionId& session_id, const ControlPeer& peer,
                                const IdrRequest& request);

    // timeout_ms=0 is non-blocking. Returns ErrorCode::Timeout when no datagram is ready.
    Result<ControlReceived> receive(int timeout_ms);
    void close();

private:
    struct SessionState {
        SessionId id{};
        ControlSide local_side = ControlSide::A;
        std::array<uint8_t, 32> key_tx{};
        std::array<uint8_t, 32> key_rx{};
        uint64_t tx_counter = 0;
        // 1024-bit sliding replay window over incoming counters.
        uint64_t highest_counter = 0;
        std::array<uint64_t, 16> seen_bits{};
        bool checkAndMark(uint64_t counter);
    };

    int fd_ = -1;
    uint16_t local_port_ = 0;
    std::map<SessionId, SessionState> sessions_;

    SessionState* findSession(const SessionId& id);
    Result<void> ensureSession(const std::string& name, ControlSide local_side, const std::string& test_key,
                               SessionId* out_id);
};

std::vector<uint8_t> encodeFrameReport(const FrameReport& report);
Result<FrameReport> decodeFrameReport(std::span<const uint8_t> bytes);
std::vector<uint8_t> encodeIdrRequest(const IdrRequest& request);
Result<IdrRequest> decodeIdrRequest(std::span<const uint8_t> bytes);
std::vector<uint8_t> encodeBitrateCommand(const BitrateCommand& command);
Result<BitrateCommand> decodeBitrateCommand(std::span<const uint8_t> bytes);

}  // namespace lvp
