#include "lvp/control_channel.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

#include "lvp/frame_header.hpp"

namespace lvp {

namespace {

constexpr size_t kControlHeaderSize = 48;
constexpr size_t kControlTagSize = 16;
constexpr uint8_t kControlVersion = 1;
constexpr uint8_t kControlMagic0 = 'L';
constexpr uint8_t kControlMagic1 = 'V';

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), out.data(), &len, EVP_sha256(), nullptr);
    return out;
}

std::array<uint8_t, 32> sha256String(const std::string& s) {
    return sha256(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

uint32_t readBe32(std::span<const uint8_t> bytes, size_t offset) {
    return (static_cast<uint32_t>(bytes[offset]) << 24) | (static_cast<uint32_t>(bytes[offset + 1]) << 16) |
           (static_cast<uint32_t>(bytes[offset + 2]) << 8) | bytes[offset + 3];
}

void writeBe32(std::span<uint8_t> bytes, size_t offset, uint32_t value) {
    bytes[offset] = static_cast<uint8_t>((value >> 24) & 0xFF);
    bytes[offset + 1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    bytes[offset + 2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    bytes[offset + 3] = static_cast<uint8_t>(value & 0xFF);
}

std::array<uint8_t, 32> deriveKey(const std::array<uint8_t, 32>& master, const std::string& session_name,
                                  const char* direction) {
    std::string material(reinterpret_cast<const char*>(master.data()), master.size());
    material += "|";
    material += session_name;
    material += "|";
    material += direction;
    return sha256String(material);
}

bool aesGcmEncrypt(const std::array<uint8_t, 32>& key, const std::array<uint8_t, 12>& nonce,
                   std::span<const uint8_t> aad, std::span<const uint8_t> plain,
                   std::vector<uint8_t>* out_cipher, std::array<uint8_t, 16>* tag) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    do {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1) break;
        if (EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce.data()) != 1) break;
        int len = 0;
        if (!aad.empty() && EVP_EncryptUpdate(ctx, nullptr, &len, aad.data(), static_cast<int>(aad.size())) != 1)
            break;
        out_cipher->resize(plain.size());
        int out_len = 0;
        if (!plain.empty() &&
            EVP_EncryptUpdate(ctx, out_cipher->data(), &len, plain.data(), static_cast<int>(plain.size())) != 1)
            break;
        out_len += len;
        if (EVP_EncryptFinal_ex(ctx, out_cipher->data() + out_len, &len) != 1) break;
        out_len += len;
        out_cipher->resize(static_cast<size_t>(out_len));
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag->data()) != 1) break;
        ok = true;
    } while (false);
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

bool aesGcmDecrypt(const std::array<uint8_t, 32>& key, const std::array<uint8_t, 12>& nonce,
                   std::span<const uint8_t> aad, std::span<const uint8_t> cipher,
                   const std::array<uint8_t, 16>& tag, std::vector<uint8_t>* out_plain) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    do {
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) break;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1) break;
        if (EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce.data()) != 1) break;
        int len = 0;
        if (!aad.empty() && EVP_DecryptUpdate(ctx, nullptr, &len, aad.data(), static_cast<int>(aad.size())) != 1)
            break;
        out_plain->resize(cipher.size());
        int out_len = 0;
        if (!cipher.empty() &&
            EVP_DecryptUpdate(ctx, out_plain->data(), &len, cipher.data(), static_cast<int>(cipher.size())) != 1)
            break;
        out_len += len;
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<uint8_t*>(tag.data())) != 1) break;
        if (EVP_DecryptFinal_ex(ctx, out_plain->data() + out_len, &len) != 1) break;
        out_len += len;
        out_plain->resize(static_cast<size_t>(out_len));
        ok = true;
    } while (false);
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

}  // namespace

bool ControlEndpoint::SessionState::checkAndMark(uint64_t counter) {
    if (counter == 0) return false;
    if (counter > highest_counter) {
        const uint64_t shift = counter - highest_counter;
        if (shift >= 1024) {
            seen_bits.fill(0);
        } else {
            // Left shift the 1024-bit bitmap by `shift` bits (bit 0 = newest).
            const uint64_t word_shift = shift / 64;
            const uint64_t bit_shift = shift % 64;
            std::array<uint64_t, 16> next{};
            for (size_t i = 0; i < seen_bits.size(); ++i) {
                if (i + word_shift >= seen_bits.size()) break;
                next[i] = seen_bits[i + word_shift] << bit_shift;
                if (bit_shift != 0 && i + word_shift + 1 < seen_bits.size()) {
                    next[i] |= seen_bits[i + word_shift + 1] >> (64 - bit_shift);
                }
            }
            seen_bits = next;
        }
        highest_counter = counter;
        seen_bits[0] |= 1ULL;
        return true;
    }
    const uint64_t delta = highest_counter - counter;
    if (delta >= 1024) return false;
    const uint64_t word = delta / 64;
    const uint64_t bit = delta % 64;
    if ((seen_bits[word] & (1ULL << bit)) != 0) return false;
    seen_bits[word] |= (1ULL << bit);
    return true;
}

ControlEndpoint::ControlEndpoint() = default;
ControlEndpoint::~ControlEndpoint() { close(); }

Result<void> ControlEndpoint::open(uint16_t local_port, const std::string& bind_device) {
    close();
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return makeError(ErrorCode::Internal, "control socket create failed");
    }
    if (!bind_device.empty()) {
        if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bind_device.c_str(),
                         static_cast<socklen_t>(bind_device.size() + 1)) != 0) {
            ::close(fd);
            return makeError(ErrorCode::Internal, "control socket bind device failed");
        }
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(local_port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return makeError(ErrorCode::Internal, "control socket bind failed");
    }
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    fd_ = fd;
    local_port_ = ntohs(addr.sin_port);
    return {};
}

SessionId ControlEndpoint::computeSessionId(const std::string& session_name) {
    const auto digest = sha256String("lvp-session|" + session_name);
    SessionId::ValueType value{};
    std::copy(digest.begin(), digest.begin() + 16, value.begin());
    return SessionId(value);
}

Result<SessionId> ControlEndpoint::addSession(const std::string& session_name, ControlSide local_side,
                                              const std::string& test_key) {
    SessionState state{};
    state.id = computeSessionId(session_name);
    state.local_side = local_side;
    const auto master = sha256String(test_key);
    const std::string name = session_name;
    if (local_side == ControlSide::A) {
        state.key_tx = deriveKey(master, name, "A2B");
        state.key_rx = deriveKey(master, name, "B2A");
    } else {
        state.key_tx = deriveKey(master, name, "B2A");
        state.key_rx = deriveKey(master, name, "A2B");
    }
    sessions_[state.id] = state;
    return state.id;
}

ControlEndpoint::SessionState* ControlEndpoint::findSession(const SessionId& id) {
    auto it = sessions_.find(id);
    return it == sessions_.end() ? nullptr : &it->second;
}

Result<void> ControlEndpoint::send(const SessionId& session_id, const std::string& host, uint16_t port,
                                   ControlMessageType type, std::span<const uint8_t> payload) {
    if (fd_ < 0) return makeError(ErrorCode::Closed, "control endpoint not open");
    SessionState* session = findSession(session_id);
    if (!session) return makeError(ErrorCode::InvalidArgument, "unknown control session");
    if (payload.size() + kControlHeaderSize + kControlTagSize > 1400) {
        return makeError(ErrorCode::InvalidArgument, "control payload too large");
    }

    std::array<uint8_t, kControlHeaderSize> header{};
    header[0] = kControlMagic0;
    header[1] = kControlMagic1;
    header[2] = kControlVersion;
    header[3] = static_cast<uint8_t>(type);
    writeBe16(header, 4, 0);  // flags
    writeBe16(header, 6, 1);  // key epoch
    const auto sid = session_id.value();
    std::copy(sid.begin(), sid.end(), header.begin() + 8);
    const uint64_t counter = ++session->tx_counter;
    writeBe64(header, 24, counter);  // message_id
    writeBe64(header, 32, counter);  // tx_counter
    writeBe32(header, 40, static_cast<uint32_t>(payload.size()));
    writeBe32(header, 44, 0);

    std::array<uint8_t, 12> nonce{};
    std::copy(sid.begin(), sid.begin() + 4, nonce.begin());
    writeBe64(nonce, 4, counter);

    std::vector<uint8_t> cipher;
    std::array<uint8_t, 16> tag{};
    if (!aesGcmEncrypt(session->key_tx, nonce, header, payload, &cipher, &tag)) {
        return makeError(ErrorCode::Internal, "control encryption failed");
    }

    std::vector<uint8_t> datagram;
    datagram.reserve(kControlHeaderSize + cipher.size() + kControlTagSize);
    datagram.insert(datagram.end(), header.begin(), header.end());
    datagram.insert(datagram.end(), cipher.begin(), cipher.end());
    datagram.insert(datagram.end(), tag.begin(), tag.end());

    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &peer.sin_addr) != 1) {
        return makeError(ErrorCode::InvalidArgument, "invalid control peer host");
    }
    const ssize_t sent = ::sendto(fd_, datagram.data(), datagram.size(), 0,
                                  reinterpret_cast<sockaddr*>(&peer), sizeof(peer));
    if (sent != static_cast<ssize_t>(datagram.size())) {
        return makeError(ErrorCode::Internal, "control sendto failed");
    }
    return {};
}

Result<void> ControlEndpoint::sendKeepalive(const SessionId& session_id, const ControlPeer& peer,
                                            uint64_t now_ms) {
    std::array<uint8_t, 8> payload{};
    writeBe64(payload, 0, now_ms);
    return send(session_id, peer.host, peer.port, ControlMessageType::Keepalive, payload);
}

Result<void> ControlEndpoint::sendFrameReport(const SessionId& session_id, const ControlPeer& peer,
                                              const FrameReport& report) {
    const auto payload = encodeFrameReport(report);
    return send(session_id, peer.host, peer.port, ControlMessageType::FrameReport, payload);
}

Result<void> ControlEndpoint::sendIdrRequest(const SessionId& session_id, const ControlPeer& peer,
                                             const IdrRequest& request) {
    const auto payload = encodeIdrRequest(request);
    return send(session_id, peer.host, peer.port, ControlMessageType::IdrRequest, payload);
}

Result<ControlReceived> ControlEndpoint::receive(int timeout_ms) {
    if (fd_ < 0) return makeError(ErrorCode::Closed, "control endpoint not open");
    pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, timeout_ms);
    if (pr == 0) return makeError(ErrorCode::Timeout, "control receive timeout");
    if (pr < 0) return makeError(ErrorCode::Internal, "control poll failed");

    std::array<uint8_t, 2048> buffer{};
    sockaddr_in from{};
    socklen_t from_len = sizeof(from);
    const ssize_t n = ::recvfrom(fd_, buffer.data(), buffer.size(), 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
    if (n < 0) return makeError(ErrorCode::Internal, "control recvfrom failed");
    const size_t size = static_cast<size_t>(n);
    if (size < kControlHeaderSize + kControlTagSize) {
        return makeError(ErrorCode::InvalidArgument, "control datagram too short");
    }
    std::span<const uint8_t> header(buffer.data(), kControlHeaderSize);
    if (buffer[0] != kControlMagic0 || buffer[1] != kControlMagic1 || buffer[2] != kControlVersion) {
        return makeError(ErrorCode::InvalidArgument, "bad control magic/version");
    }
    const uint8_t raw_type = buffer[3];
    if (raw_type < static_cast<uint8_t>(ControlMessageType::Keepalive) ||
        raw_type > static_cast<uint8_t>(ControlMessageType::BitrateCommand)) {
        return makeError(ErrorCode::InvalidArgument, "unknown control message type");
    }
    if (readBe16(header, 4) != 0 || readBe16(header, 6) != 1 || readBe32(header, 44) != 0) {
        return makeError(ErrorCode::InvalidArgument, "invalid control flags/epoch/reserved");
    }
    SessionId::ValueType sid_value{};
    std::copy(buffer.begin() + 8, buffer.begin() + 24, sid_value.begin());
    const SessionId session_id(sid_value);
    SessionState* session = findSession(session_id);
    if (!session) return makeError(ErrorCode::InvalidArgument, "unknown control session id");
    const uint32_t payload_len = readBe32(header, 40);
    if (size != kControlHeaderSize + payload_len + kControlTagSize) {
        return makeError(ErrorCode::InvalidArgument, "control length mismatch");
    }
    const uint64_t counter = readBe64(header, 32);
    if (counter == 0 || readBe64(header, 24) != counter) {
        return makeError(ErrorCode::InvalidArgument, "invalid control counter");
    }

    std::array<uint8_t, 12> nonce{};
    std::copy(sid_value.begin(), sid_value.begin() + 4, nonce.begin());
    writeBe64(nonce, 4, counter);
    std::span<const uint8_t> cipher(buffer.data() + kControlHeaderSize, payload_len);
    std::array<uint8_t, 16> tag{};
    std::copy_n(buffer.begin() + kControlHeaderSize + payload_len, kControlTagSize, tag.begin());
    std::vector<uint8_t> plain;
    if (!aesGcmDecrypt(session->key_rx, nonce, header, cipher, tag, &plain)) {
        return makeError(ErrorCode::InvalidArgument, "control authentication failed");
    }
    if (!session->checkAndMark(counter)) {
        return makeError(ErrorCode::InvalidArgument, "control replay/duplicate counter");
    }

    ControlReceived received{};
    received.session_id = session_id;
    received.type = static_cast<ControlMessageType>(raw_type);
    received.counter = counter;
    received.payload = std::move(plain);
    std::array<char, INET_ADDRSTRLEN> host_buf{};
    ::inet_ntop(AF_INET, &from.sin_addr, host_buf.data(), host_buf.size());
    received.peer_host = host_buf.data();
    received.peer_port = ntohs(from.sin_port);
    return received;
}

void ControlEndpoint::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    local_port_ = 0;
    sessions_.clear();
}

std::vector<uint8_t> encodeFrameReport(const FrameReport& report) {
    std::vector<uint8_t> out(48, 0);
    writeBe64(out, 0, report.frames_completed);
    writeBe64(out, 8, report.frames_incomplete);
    writeBe64(out, 16, report.idr_requests);
    writeBe64(out, 24, report.last_frame_id);
    writeBe64(out, 32, report.recv_messages);
    writeBe64(out, 40, report.reserved);
    return out;
}

Result<FrameReport> decodeFrameReport(std::span<const uint8_t> bytes) {
    if (bytes.size() != 48) return makeError(ErrorCode::InvalidArgument, "frame report size invalid");
    FrameReport report{};
    report.frames_completed = readBe64(bytes, 0);
    report.frames_incomplete = readBe64(bytes, 8);
    report.idr_requests = readBe64(bytes, 16);
    report.last_frame_id = readBe64(bytes, 24);
    report.recv_messages = readBe64(bytes, 32);
    report.reserved = readBe64(bytes, 40);
    return report;
}

std::vector<uint8_t> encodeIdrRequest(const IdrRequest& request) {
    std::vector<uint8_t> out(12, 0);
    writeBe16(out, 0, request.stream_id);
    out[2] = request.reason;
    out[3] = request.reserved;
    writeBe64(out, 4, request.last_frame_id);
    return out;
}

Result<IdrRequest> decodeIdrRequest(std::span<const uint8_t> bytes) {
    if (bytes.size() != 12) return makeError(ErrorCode::InvalidArgument, "idr request size invalid");
    IdrRequest request{};
    request.stream_id = readBe16(bytes, 0);
    request.reason = bytes[2];
    request.reserved = bytes[3];
    request.last_frame_id = readBe64(bytes, 4);
    return request;
}

std::vector<uint8_t> encodeBitrateCommand(const BitrateCommand& command) {
    std::vector<uint8_t> out(8, 0);
    writeBe16(out, 0, command.stream_id);
    out[2] = command.mode;
    out[3] = command.reserved;
    writeBe32(out, 4, command.bitrate_bps);
    return out;
}

Result<BitrateCommand> decodeBitrateCommand(std::span<const uint8_t> bytes) {
    if (bytes.size() != 8) return makeError(ErrorCode::InvalidArgument, "bitrate command size invalid");
    BitrateCommand command{};
    command.stream_id = readBe16(bytes, 0);
    command.mode = bytes[2];
    command.reserved = bytes[3];
    command.bitrate_bps = readBe32(bytes, 4);
    if (command.reserved != 0 || command.mode > 1) {
        return makeError(ErrorCode::InvalidArgument, "invalid bitrate command");
    }
    return command;
}

}  // namespace lvp
