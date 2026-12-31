#include "lvp/srt_transport.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <srt/srt.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <mutex>

namespace lvp {

namespace {

std::once_flag g_srt_init_flag;
int g_srt_init_result = -1;

void ensureSrtStartup() {
    std::call_once(g_srt_init_flag, []() { g_srt_init_result = srt_startup(); });
}

TimestampNs steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool makeSockaddr(const std::string& host, uint16_t port, sockaddr_in* out) {
    std::memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    return inet_pton(AF_INET, host.c_str(), &out->sin_addr) == 1;
}

template <typename T>
Result<void> setOption(SRTSOCKET sock, SRT_SOCKOPT opt, T value) {
    if (srt_setsockflag(sock, opt, &value, sizeof(value)) == -1) {
        return makeError(ErrorCode::SrtError,
                         std::string("srt_setsockflag option ") + std::to_string(static_cast<int>(opt)) +
                             " failed: " + srt_getlasterror_str());
    }
    return {};
}

Result<void> setStringOption(SRTSOCKET sock, SRT_SOCKOPT opt, const std::string& value) {
    if (srt_setsockflag(sock, opt, value.data(), static_cast<int>(value.size())) == -1) {
        return makeError(ErrorCode::SrtError,
                         std::string("srt_setsockflag string option ") + std::to_string(static_cast<int>(opt)) +
                             " failed: " + srt_getlasterror_str());
    }
    return {};
}

Result<void> applyCommonOptions(SRTSOCKET sock, int latency_ms, int payload_size, const std::string& passphrase,
                                int pbkeylen, const std::string& packet_filter) {
    auto r = setOption<int32_t>(sock, SRTO_TRANSTYPE, SRTT_LIVE);
    if (!r) return r;
    r = setOption<bool>(sock, SRTO_TSBPDMODE, true);
    if (!r) return r;
    r = setOption<int32_t>(sock, SRTO_LATENCY, latency_ms);
    if (!r) return r;
    r = setOption<int32_t>(sock, SRTO_PAYLOADSIZE, payload_size);
    if (!r) return r;
    r = setOption<bool>(sock, SRTO_TLPKTDROP, true);
    if (!r) return r;
    if (!passphrase.empty()) {
        r = setStringOption(sock, SRTO_PASSPHRASE, passphrase);
        if (!r) return r;
        r = setOption<int32_t>(sock, SRTO_PBKEYLEN, pbkeylen);
        if (!r) return r;
    }
    if (!packet_filter.empty()) {
        r = setStringOption(sock, SRTO_PACKETFILTER, packet_filter);
        if (!r) return r;
    }
    return {};
}

SrtStats readStats(SRTSOCKET sock) {
    SrtStats out{};
    out.sampled_ns = steadyNowNs();
    if (sock == SRT_INVALID_SOCK) {
        return out;
    }
    SRT_TRACEBSTATS perf{};
    if (srt_bstats(sock, &perf, 0) == -1) {
        return out;
    }
    out.rtt_ms = perf.msRTT;
    out.bandwidth_mbps = perf.mbpsBandwidth;
    out.send_rate_mbps = perf.mbpsSendRate;
    out.recv_rate_mbps = perf.mbpsRecvRate;
    out.avg_belated_time_ms = perf.pktRcvAvgBelatedTime;
    out.pkt_sent = perf.pktSentTotal;
    out.pkt_recv = perf.pktRecvTotal;
    out.pkt_retrans = perf.pktRetransTotal;
    out.pkt_rcv_retrans = perf.pktRcvRetrans;
    out.pkt_snd_drop = perf.pktSndDropTotal;
    out.pkt_rcv_drop = perf.pktRcvDropTotal;
    out.pkt_rcv_belated = perf.pktRcvBelated;
    out.pkt_snd_loss = perf.pktSndLossTotal;
    out.pkt_rcv_loss = perf.pktRcvLossTotal;
    out.byte_sent = static_cast<int64_t>(perf.byteSentTotal);
    out.byte_recv = static_cast<int64_t>(perf.byteRecvTotal);
    out.byte_snd_buf = perf.byteSndBuf;
    out.byte_rcv_buf = perf.byteRcvBuf;
    out.ms_snd_buf = perf.msSndBuf;
    out.ms_rcv_buf = perf.msRcvBuf;
    out.ms_snd_tsbpd_delay = perf.msSndTsbPdDelay;
    out.ms_rcv_tsbpd_delay = perf.msRcvTsbPdDelay;
    out.byte_mss = perf.byteMSS;
    out.pkt_snd_filter_extra = perf.pktSndFilterExtraTotal;
    out.pkt_rcv_filter_extra = perf.pktRcvFilterExtraTotal;
    out.pkt_rcv_filter_supply = perf.pktRcvFilterSupplyTotal;
    out.pkt_rcv_filter_loss = perf.pktRcvFilterLossTotal;
    return out;
}

Result<size_t> recvInternal(SRTSOCKET sock, int epoll, std::vector<uint8_t>& out, int timeout_ms) {
    if (sock == SRT_INVALID_SOCK) {
        return makeError(ErrorCode::Closed, "no SRT connection");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::vector<uint8_t> buffer(4096);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return makeError(ErrorCode::Timeout, "SRT recv timeout");
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        SRT_EPOLL_EVENT events[4]{};
        const int n = srt_epoll_uwait(epoll, events, 4, remaining > 0 ? remaining : 1);
        if (n > 0) {
            bool has_input = false;
            for (int i = 0; i < n; ++i) {
                if ((events[i].events & SRT_EPOLL_IN) != 0) {
                    has_input = true;
                }
            }
            if (!has_input) {
                continue;
            }
            SRT_MSGCTRL ctrl = srt_msgctrl_default;
            const int ret = srt_recvmsg2(sock, reinterpret_cast<char*>(buffer.data()),
                                         static_cast<int>(buffer.size()), &ctrl);
            if (ret > 0) {
                out.assign(buffer.begin(), buffer.begin() + ret);
                return static_cast<size_t>(ret);
            }
            if (ret < 0) {
                const int err = srt_getlasterror(nullptr);
                if (err == SRT_EASYNCRCV) {
                    continue;
                }
                return makeError(ErrorCode::SrtError, std::string("srt_recvmsg2 failed: ") +
                                                          srt_getlasterror_str());
            }
            continue;
        }
        if (n < 0) {
            const int err = srt_getlasterror(nullptr);
            if (err == SRT_ETIMEOUT) {
                return makeError(ErrorCode::Timeout, "SRT recv timeout");
            }
            return makeError(ErrorCode::SrtError,
                             std::string("srt_epoll_uwait failed: ") + srt_getlasterror_str());
        }
        // n == 0: timeout occurred in this round; loop checks absolute deadline.
    }
}

}  // namespace

SrtSender::SrtSender() = default;

SrtSender::~SrtSender() { close(); }

Result<void> SrtSender::open(const SrtSenderConfig& config) {
    ensureSrtStartup();
    close();
    if (config.remote_port == 0 || config.latency_ms < 0 || config.payload_size <= 0) {
        return makeError(ErrorCode::InvalidArgument, "invalid SRT sender config");
    }
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) {
        return makeError(ErrorCode::SrtError, std::string("srt_create_socket failed: ") +
                                                  srt_getlasterror_str());
    }
    auto fail = [&](Error err) {
        srt_close(sock);
        return Result<void>(std::move(err));
    };

    auto r = applyCommonOptions(sock, config.latency_ms, config.payload_size, config.passphrase,
                                config.pbkeylen, config.packet_filter);
    if (!r) return fail(r.error());
    if (!config.bind_device.empty()) {
        r = setStringOption(sock, SRTO_BINDTODEVICE, config.bind_device);
        if (!r) return fail(r.error());
    }
    r = setOption<bool>(sock, SRTO_SENDER, true);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_SNDSYN, false);
    if (!r) return fail(r.error());
    r = setOption<int32_t>(sock, SRTO_CONNTIMEO, config.connect_timeout_ms);
    if (!r) return fail(r.error());
    if (config.maxbw_bps > 0) {
        const int64_t maxbw_bytes_per_sec = static_cast<int64_t>(config.maxbw_bps / 8);
        r = setOption<int64_t>(sock, SRTO_MAXBW, maxbw_bytes_per_sec);
        if (!r) return fail(r.error());
    }
    if (!config.streamid.empty()) {
        r = setStringOption(sock, SRTO_STREAMID, config.streamid);
        if (!r) return fail(r.error());
    }

    sockaddr_in addr{};
    if (!makeSockaddr(config.remote_host, config.remote_port, &addr)) {
        return fail(makeError(ErrorCode::InvalidArgument, "invalid remote address"));
    }
    if (srt_connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == -1) {
        return fail(makeError(ErrorCode::SrtError,
                              std::string("srt_connect failed: ") + srt_getlasterror_str()));
    }

    const int epoll = srt_epoll_create();
    if (epoll == -1) {
        return fail(makeError(ErrorCode::SrtError, "srt_epoll_create failed"));
    }
    const int events = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    if (srt_epoll_add_usock(epoll, sock, &events) == -1) {
        srt_epoll_release(epoll);
        return fail(makeError(ErrorCode::SrtError, "srt_epoll_add_usock failed"));
    }

    socket_ = static_cast<int32_t>(sock);
    epoll_ = epoll;
    return {};
}

Result<size_t> SrtSender::sendMessage(std::span<const uint8_t> payload, int msg_ttl_ms) {
    if (socket_ == SRT_INVALID_SOCK) {
        return makeError(ErrorCode::Closed, "SRT sender not open");
    }
    SRT_MSGCTRL ctrl = srt_msgctrl_default;
    ctrl.msgttl = msg_ttl_ms;
    const int ret = srt_sendmsg2(static_cast<SRTSOCKET>(socket_),
                                 reinterpret_cast<const char*>(payload.data()),
                                 static_cast<int>(payload.size()), &ctrl);
    if (ret >= 0) {
        return static_cast<size_t>(ret);
    }
    const int err = srt_getlasterror(nullptr);
    if (err == SRT_EASYNCSND) {
        return makeError(ErrorCode::WouldBlock, "SRT send buffer full");
    }
    return makeError(ErrorCode::SrtError, std::string("srt_sendmsg2 failed: ") + srt_getlasterror_str());
}

Result<void> SrtSender::waitWritable(int timeout_ms) {
    if (socket_ == SRT_INVALID_SOCK || epoll_ == -1) {
        return makeError(ErrorCode::Closed, "SRT sender not open");
    }
    SRT_EPOLL_EVENT events[4]{};
    const int n = srt_epoll_uwait(epoll_, events, 4, timeout_ms);
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            if ((events[i].events & SRT_EPOLL_ERR) != 0) {
                return makeError(ErrorCode::SrtError, "SRT socket error event");
            }
        }
        return {};
    }
    if (n == 0) {
        return makeError(ErrorCode::Timeout, "SRT wait writable timeout");
    }
    const int err = srt_getlasterror(nullptr);
    if (err == SRT_ETIMEOUT) {
        return makeError(ErrorCode::Timeout, "SRT wait writable timeout");
    }
    return makeError(ErrorCode::SrtError, std::string("srt_epoll_uwait failed: ") + srt_getlasterror_str());
}

bool SrtSender::connected() const {
    return socket_ != SRT_INVALID_SOCK && srt_getsockstate(static_cast<SRTSOCKET>(socket_)) == SRTS_CONNECTED;
}

SrtStats SrtSender::stats() const {
    return readStats(static_cast<SRTSOCKET>(socket_));
}

void SrtSender::close() {
    if (epoll_ != -1) {
        srt_epoll_release(epoll_);
        epoll_ = -1;
    }
    if (socket_ != SRT_INVALID_SOCK) {
        srt_close(static_cast<SRTSOCKET>(socket_));
        socket_ = -1;
    }
}

SrtListenerSender::SrtListenerSender() = default;

SrtListenerSender::~SrtListenerSender() { close(); }

Result<void> SrtListenerSender::open(const SrtListenerSenderConfig& config) {
    ensureSrtStartup();
    close();
    if (config.local_port == 0 || config.latency_ms < 0 || config.payload_size <= 0) {
        return makeError(ErrorCode::InvalidArgument, "invalid SRT listener sender config");
    }
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) {
        return makeError(ErrorCode::SrtError, std::string("srt_create_socket failed: ") + srt_getlasterror_str());
    }
    auto fail = [&](Error err) {
        srt_close(sock);
        return Result<void>(std::move(err));
    };
    auto r = applyCommonOptions(sock, config.latency_ms, config.payload_size, config.passphrase,
                                config.pbkeylen, "");
    if (!r) return fail(r.error());
    if (!config.bind_device.empty()) {
        r = setStringOption(sock, SRTO_BINDTODEVICE, config.bind_device);
        if (!r) return fail(r.error());
    }
    // Listener acts as the sender side for an egress pull service: clients
    // connect as SRT callers (standard srtsrc/ffmpeg pulling TS over SRT).
    r = setOption<bool>(sock, SRTO_SENDER, true);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_REUSEADDR, true);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_RCVSYN, false);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_SNDSYN, false);
    if (!r) return fail(r.error());
    sockaddr_in addr{};
    if (!makeSockaddr(config.local_host, config.local_port, &addr)) {
        return fail(makeError(ErrorCode::InvalidArgument, "invalid SRT listener local address"));
    }
    if (srt_bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == -1) {
        return fail(makeError(ErrorCode::SrtError, std::string("srt_bind failed: ") + srt_getlasterror_str()));
    }
    if (srt_listen(sock, config.backlog) == -1) {
        return fail(makeError(ErrorCode::SrtError, std::string("srt_listen failed: ") + srt_getlasterror_str()));
    }
    const int epoll = srt_epoll_create();
    if (epoll == -1) return fail(makeError(ErrorCode::SrtError, "srt_epoll_create failed"));
    const int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    if (srt_epoll_add_usock(epoll, sock, &events) == -1) {
        srt_epoll_release(epoll);
        return fail(makeError(ErrorCode::SrtError, "srt_epoll_add_usock failed"));
    }
    listener_ = static_cast<int32_t>(sock);
    epoll_ = epoll;
    connection_ = -1;
    return {};
}

Result<void> SrtListenerSender::accept(int timeout_ms) {
    if (listener_ == SRT_INVALID_SOCK || epoll_ == -1) {
        return makeError(ErrorCode::Closed, "SRT listener sender not open");
    }
    if (connection_ != SRT_INVALID_SOCK) {
        if (connected()) return {};
        srt_close(static_cast<SRTSOCKET>(connection_));
        connection_ = -1;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (timeout_ms > 0 && now >= deadline) {
            return makeError(ErrorCode::Timeout, "SRT listener accept timeout");
        }
        const auto remaining =
            timeout_ms > 0 ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count() : 0;
        SRT_EPOLL_EVENT events[4]{};
        const int n = srt_epoll_uwait(epoll_, events, 4, remaining > 0 ? static_cast<int>(remaining) : 0);
        if (n > 0) {
            sockaddr_in peer{};
            int peer_len = sizeof(peer);
            const SRTSOCKET conn = srt_accept(static_cast<SRTSOCKET>(listener_),
                                              reinterpret_cast<sockaddr*>(&peer), &peer_len);
            if (conn == SRT_INVALID_SOCK) {
                const int err = srt_getlasterror(nullptr);
                if (err == SRT_EASYNCRCV) continue;
                return makeError(ErrorCode::SrtError,
                                 std::string("srt_accept failed: ") + srt_getlasterror_str());
            }
            connection_ = static_cast<int32_t>(conn);
            return {};
        }
        if (n < 0) {
            const int err = srt_getlasterror(nullptr);
            if (err == SRT_ETIMEOUT) return makeError(ErrorCode::Timeout, "SRT listener accept timeout");
            return makeError(ErrorCode::SrtError,
                             std::string("srt_epoll_uwait failed: ") + srt_getlasterror_str());
        }
        if (timeout_ms == 0) return makeError(ErrorCode::Timeout, "SRT listener accept timeout");
    }
}

bool SrtListenerSender::connected() const {
    return connection_ != SRT_INVALID_SOCK &&
           srt_getsockstate(static_cast<SRTSOCKET>(connection_)) == SRTS_CONNECTED;
}

Result<size_t> SrtListenerSender::sendMessage(std::span<const uint8_t> payload, int msg_ttl_ms) {
    if (connection_ == SRT_INVALID_SOCK) return makeError(ErrorCode::Closed, "no SRT listener client");
    SRT_MSGCTRL ctrl = srt_msgctrl_default;
    ctrl.msgttl = msg_ttl_ms;
    const int ret = srt_sendmsg2(static_cast<SRTSOCKET>(connection_),
                                 reinterpret_cast<const char*>(payload.data()),
                                 static_cast<int>(payload.size()), &ctrl);
    if (ret >= 0) return static_cast<size_t>(ret);
    const int err = srt_getlasterror(nullptr);
    if (err == SRT_EASYNCSND) return makeError(ErrorCode::WouldBlock, "SRT listener send buffer full");
    srt_close(static_cast<SRTSOCKET>(connection_));
    connection_ = -1;
    return makeError(ErrorCode::SrtError, std::string("srt_sendmsg2 failed: ") + srt_getlasterror_str());
}

SrtStats SrtListenerSender::stats() const {
    return readStats(static_cast<SRTSOCKET>(connection_));
}

void SrtListenerSender::close() {
    if (connection_ != SRT_INVALID_SOCK) {
        srt_close(static_cast<SRTSOCKET>(connection_));
        connection_ = -1;
    }
    if (epoll_ != -1) {
        srt_epoll_release(epoll_);
        epoll_ = -1;
    }
    if (listener_ != SRT_INVALID_SOCK) {
        srt_close(static_cast<SRTSOCKET>(listener_));
        listener_ = -1;
    }
}

SrtReceiver::SrtReceiver() = default;

SrtReceiver::~SrtReceiver() { close(); }

Result<void> SrtReceiver::open(const SrtReceiverConfig& config) {
    ensureSrtStartup();
    close();
    if (config.local_port == 0 || config.latency_ms < 0 || config.payload_size <= 0) {
        return makeError(ErrorCode::InvalidArgument, "invalid SRT receiver config");
    }
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) {
        return makeError(ErrorCode::SrtError, std::string("srt_create_socket failed: ") +
                                                  srt_getlasterror_str());
    }
    auto fail = [&](Error err) {
        srt_close(sock);
        return Result<void>(std::move(err));
    };
    auto r = applyCommonOptions(sock, config.latency_ms, config.payload_size, config.passphrase,
                                config.pbkeylen, config.packet_filter);
    if (!r) return fail(r.error());
    if (!config.bind_device.empty()) {
        r = setStringOption(sock, SRTO_BINDTODEVICE, config.bind_device);
        if (!r) return fail(r.error());
    }
    r = setOption<bool>(sock, SRTO_SENDER, false);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_REUSEADDR, true);
    if (!r) return fail(r.error());
    r = setOption<bool>(sock, SRTO_RCVSYN, false);
    if (!r) return fail(r.error());

    sockaddr_in addr{};
    if (!makeSockaddr(config.local_host, config.local_port, &addr)) {
        return fail(makeError(ErrorCode::InvalidArgument, "invalid local address"));
    }
    if (srt_bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == -1) {
        return fail(makeError(ErrorCode::SrtError, std::string("srt_bind failed: ") +
                                                       srt_getlasterror_str()));
    }
    if (srt_listen(sock, config.backlog) == -1) {
        return fail(makeError(ErrorCode::SrtError, std::string("srt_listen failed: ") +
                                                       srt_getlasterror_str()));
    }
    const int epoll = srt_epoll_create();
    if (epoll == -1) {
        return fail(makeError(ErrorCode::SrtError, "srt_epoll_create failed"));
    }
    const int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    if (srt_epoll_add_usock(epoll, sock, &events) == -1) {
        srt_epoll_release(epoll);
        return fail(makeError(ErrorCode::SrtError, "srt_epoll_add_usock failed"));
    }
    listener_ = static_cast<int32_t>(sock);
    epoll_ = epoll;
    return {};
}

Result<void> SrtReceiver::waitForConnection(int timeout_ms) {
    if (listener_ == SRT_INVALID_SOCK || epoll_ == -1) {
        return makeError(ErrorCode::Closed, "SRT receiver not open");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return makeError(ErrorCode::Timeout, "SRT accept timeout");
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        SRT_EPOLL_EVENT events[4]{};
        const int n = srt_epoll_uwait(epoll_, events, 4, remaining > 0 ? remaining : 1);
        if (n > 0) {
            for (int i = 0; i < n; ++i) {
                if (events[i].fd == static_cast<SRTSOCKET>(listener_)) {
                    sockaddr_in peer{};
                    int peer_len = sizeof(peer);
                    const SRTSOCKET conn = srt_accept(static_cast<SRTSOCKET>(listener_),
                                                      reinterpret_cast<sockaddr*>(&peer),
                                                      &peer_len);
                    if (conn == SRT_INVALID_SOCK) {
                        const int err = srt_getlasterror(nullptr);
                        if (err == SRT_EASYNCRCV) {
                            continue;
                        }
                        return makeError(ErrorCode::SrtError,
                                         std::string("srt_accept failed: ") + srt_getlasterror_str());
                    }
                    const int conn_events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    if (srt_epoll_add_usock(epoll_, conn, &conn_events) == -1) {
                        srt_close(conn);
                        return makeError(ErrorCode::SrtError, "srt_epoll_add_usock(conn) failed");
                    }
                    srt_epoll_remove_usock(epoll_, static_cast<SRTSOCKET>(listener_));
                    connection_ = static_cast<int32_t>(conn);
                    return {};
                }
            }
            continue;
        }
        if (n < 0) {
            const int err = srt_getlasterror(nullptr);
            if (err == SRT_ETIMEOUT) {
                return makeError(ErrorCode::Timeout, "SRT accept timeout");
            }
            return makeError(ErrorCode::SrtError,
                             std::string("srt_epoll_uwait failed: ") + srt_getlasterror_str());
        }
    }
}

Result<size_t> SrtReceiver::recvMessage(std::vector<uint8_t>& out, int timeout_ms) {
    return recvInternal(static_cast<SRTSOCKET>(connection_), epoll_, out, timeout_ms);
}

bool SrtReceiver::connected() const {
    return connection_ != SRT_INVALID_SOCK &&
           srt_getsockstate(static_cast<SRTSOCKET>(connection_)) == SRTS_CONNECTED;
}

SrtStats SrtReceiver::stats() const {
    return readStats(static_cast<SRTSOCKET>(connection_));
}

void SrtReceiver::close() {
    if (connection_ != SRT_INVALID_SOCK) {
        if (epoll_ != -1) {
            srt_epoll_remove_usock(epoll_, static_cast<SRTSOCKET>(connection_));
        }
        srt_close(static_cast<SRTSOCKET>(connection_));
        connection_ = -1;
    }
    if (epoll_ != -1) {
        srt_epoll_release(epoll_);
        epoll_ = -1;
    }
    if (listener_ != SRT_INVALID_SOCK) {
        srt_close(static_cast<SRTSOCKET>(listener_));
        listener_ = -1;
    }
}

const char* srtVersionString() {
    return SRT_VERSION_STRING;
}

}  // namespace lvp
