#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "lvp/clock.hpp"
#include "lvp/frame_assembler.hpp"
#include "lvp/frame_header.hpp"
#include "lvp/srt_transport.hpp"

namespace {

using namespace lvp;

struct Options {
    std::string label = "baseline";
    double duration_s = 3.0;
    int fps = 30;
    uint32_t bitrate_bps = 4000000;
    int latency_ms = 40;
    uint32_t maxbw_bps = 6000000;
    int payload_size = 1316;
    int msg_ttl_ms = -1;
    int gop_frames = 30;
    int port = 0;
    std::string passphrase;
    std::string packet_filter;
};

struct SharedState {
    std::mutex mutex;
    std::unordered_map<uint64_t, int64_t> frame_start_ns;
    std::vector<double> complete_latency_ms;
    std::atomic<uint64_t> fragments_received{0};
    std::atomic<uint64_t> parse_errors{0};
    std::atomic<uint64_t> duplicates{0};
    std::atomic<uint64_t> expired_fragments{0};
    std::atomic<uint64_t> rx_messages{0};
    std::atomic<bool> stop{false};
    SrtStats receiver_stats{};
    bool receiver_ok = false;
    std::string receiver_error;
};

uint16_t pickFreeUdpPort() {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

void parseArgs(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", arg.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--label") opt.label = next();
        else if (arg == "--duration-s") opt.duration_s = std::atof(next().c_str());
        else if (arg == "--fps") opt.fps = std::atoi(next().c_str());
        else if (arg == "--bitrate-bps") opt.bitrate_bps = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 10));
        else if (arg == "--latency-ms") opt.latency_ms = std::atoi(next().c_str());
        else if (arg == "--maxbw-bps") opt.maxbw_bps = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 10));
        else if (arg == "--payload-size") opt.payload_size = std::atoi(next().c_str());
        else if (arg == "--msg-ttl-ms") opt.msg_ttl_ms = std::atoi(next().c_str());
        else if (arg == "--gop-frames") opt.gop_frames = std::atoi(next().c_str());
        else if (arg == "--port") opt.port = std::atoi(next().c_str());
        else if (arg == "--passphrase") opt.passphrase = next();
        else if (arg == "--packet-filter") opt.packet_filter = next();
        else {
            std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
            std::exit(2);
        }
    }
}

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double pos = p * static_cast<double>(sorted.size() - 1);
    const size_t idx = static_cast<size_t>(std::floor(pos));
    const size_t next = std::min(idx + 1, sorted.size() - 1);
    const double frac = pos - static_cast<double>(idx);
    return sorted[idx] * (1.0 - frac) + sorted[next] * frac;
}

void receiverLoop(int port, int latency_ms, const Options& opt, SharedState& state) {
    SrtReceiver receiver;
    SrtReceiverConfig cfg{};
    cfg.local_host = "127.0.0.1";
    cfg.local_port = static_cast<uint16_t>(port);
    cfg.latency_ms = latency_ms;
    cfg.payload_size = opt.payload_size;
    cfg.passphrase = opt.passphrase;
    cfg.packet_filter = opt.packet_filter;
    auto r = receiver.open(cfg);
    if (!r) {
        state.receiver_error = "receiver open: " + r.error().message;
        return;
    }
    r = receiver.waitForConnection(5000);
    if (!r) {
        state.receiver_error = "receiver accept: " + r.error().message;
        receiver.close();
        return;
    }

    SteadyClock clock;
    const TimestampNs window_ns = static_cast<TimestampNs>(std::max(latency_ms * 4, 200)) * 1000000LL;
    FrameAssembler assembler(clock, 64, 16 * 1024 * 1024, window_ns);
    std::vector<uint8_t> message;
    TimestampNs drain_deadline_ns = 0;

    while (true) {
        const TimestampNs now = clock.nowNs();
        const bool stopping = state.stop.load(std::memory_order_acquire);
        if (stopping && drain_deadline_ns == 0) {
            drain_deadline_ns = now + window_ns;
        }
        if (drain_deadline_ns != 0 && now >= drain_deadline_ns) {
            break;
        }
        auto recv = receiver.recvMessage(message, 50);
        if (!recv) {
            if (recv.error().code == ErrorCode::Timeout) {
                continue;
            }
            if (stopping) {
                break;
            }
            state.receiver_error = "receiver recv: " + recv.error().message;
            break;
        }
        const TimestampNs arrival_ns = clock.nowNs();
        state.rx_messages.fetch_add(1, std::memory_order_relaxed);

        if (message.size() < kFrameHeaderSize) {
            state.parse_errors.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        auto decoded = decodeFrameHeader(message);
        if (!decoded) {
            state.parse_errors.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const LvpFrameHeader& header = decoded.value();
        state.fragments_received.fetch_add(1, std::memory_order_relaxed);

        AssembledFrame completed{};
        size_t evicted = 0;
        const size_t payload_bytes = message.size() - kFrameHeaderSize;
        std::span<const uint8_t> fragment_payload(message.data() + kFrameHeaderSize, payload_bytes);
        const auto res =
            assembler.insert(header, fragment_payload, arrival_ns, &completed, nullptr, &evicted);
        if (evicted > 0) {
            state.expired_fragments.fetch_add(evicted, std::memory_order_relaxed);
        }
        if (res == FrameAssembler::InsertResult::Duplicate) {
            state.duplicates.fetch_add(1, std::memory_order_relaxed);
        } else if (res == FrameAssembler::InsertResult::Completed) {
            int64_t start_ns = 0;
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                auto it = state.frame_start_ns.find(completed.frame_id.value());
                if (it != state.frame_start_ns.end()) {
                    start_ns = it->second;
                    state.frame_start_ns.erase(it);
                }
            }
            if (start_ns > 0) {
                const double latency_ms = static_cast<double>(arrival_ns - start_ns) / 1e6;
                std::lock_guard<std::mutex> lock(state.mutex);
                state.complete_latency_ms.push_back(latency_ms);
            }
        }
    }

    state.receiver_stats = receiver.stats();
    state.receiver_ok = state.receiver_error.empty();
    receiver.close();
}

void printJson(const Options& opt, int port, uint64_t frames_started, uint64_t frames_fully_sent,
               uint64_t fragments_sent, uint64_t would_block, uint64_t pre_srt_drops,
               uint64_t frames_completed, double elapsed_s, const SharedState& state,
               const SrtStats& sender_stats) {
    std::vector<double> lat;
    {
        std::lock_guard<std::mutex> lock(const_cast<SharedState&>(state).mutex);
        lat = state.complete_latency_ms;
    }
    std::sort(lat.begin(), lat.end());
    const uint64_t incomplete = frames_started > frames_completed ? frames_started - frames_completed : 0;

    std::printf("{");
    std::printf("\"label\":\"%s\",", opt.label.c_str());
    std::printf("\"srt_version\":\"%s\",", srtVersionString());
    std::printf("\"config\":{\"duration_s\":%.3f,\"fps\":%d,\"bitrate_bps\":%u,\"latency_ms\":%d,"
                "\"maxbw_bps\":%u,\"payload_size\":%d,\"msg_ttl_ms\":%d,\"encrypted\":%s,"
                "\"packet_filter\":\"%s\",\"port\":%d},",
                opt.duration_s, opt.fps, opt.bitrate_bps, opt.latency_ms, opt.maxbw_bps, opt.payload_size,
                opt.msg_ttl_ms, opt.passphrase.empty() ? "false" : "true", opt.packet_filter.c_str(), port);
    std::printf("\"app\":{\"frames_started\":%llu,\"frames_fully_sent\":%llu,\"fragments_sent\":%llu,"
                "\"would_block_retries\":%llu,\"pre_srt_drops\":%llu,\"frames_completed\":%llu,"
                "\"incomplete_frames\":%llu,\"complete_rate\":%.6f,\"elapsed_s\":%.3f},",
                static_cast<unsigned long long>(frames_started),
                static_cast<unsigned long long>(frames_fully_sent),
                static_cast<unsigned long long>(fragments_sent),
                static_cast<unsigned long long>(would_block),
                static_cast<unsigned long long>(pre_srt_drops),
                static_cast<unsigned long long>(frames_completed),
                static_cast<unsigned long long>(incomplete),
                frames_started ? static_cast<double>(frames_completed) / static_cast<double>(frames_started) : 0.0,
                elapsed_s);
    std::printf("\"latency_ms\":{\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,\"samples\":%zu},",
                percentile(lat, 0.50), percentile(lat, 0.95), percentile(lat, 0.99),
                lat.empty() ? 0.0 : lat.back(), lat.size());
    std::printf("\"receiver\":{\"ok\":%s,\"error\":\"%s\",\"messages\":%llu,\"fragments\":%llu,"
                "\"parse_errors\":%llu,\"duplicates\":%llu,\"expired\":%llu},",
                state.receiver_ok ? "true" : "false", state.receiver_error.c_str(),
                static_cast<unsigned long long>(state.rx_messages.load()),
                static_cast<unsigned long long>(state.fragments_received.load()),
                static_cast<unsigned long long>(state.parse_errors.load()),
                static_cast<unsigned long long>(state.duplicates.load()),
                static_cast<unsigned long long>(state.expired_fragments.load()));
    std::printf("\"sender_stats\":{\"rtt_ms\":%.3f,\"bandwidth_mbps\":%.3f,\"send_rate_mbps\":%.3f,"
                "\"pkt_sent\":%lld,\"pkt_retrans\":%lld,\"pkt_snd_drop\":%lld,\"byte_snd_buf\":%d,"
                "\"ms_snd_buf\":%d,\"ms_snd_tsbpd_delay\":%d,\"pkt_snd_filter_extra\":%d},",
                sender_stats.rtt_ms, sender_stats.bandwidth_mbps, sender_stats.send_rate_mbps,
                static_cast<long long>(sender_stats.pkt_sent),
                static_cast<long long>(sender_stats.pkt_retrans),
                static_cast<long long>(sender_stats.pkt_snd_drop), sender_stats.byte_snd_buf,
                sender_stats.ms_snd_buf, sender_stats.ms_snd_tsbpd_delay, sender_stats.pkt_snd_filter_extra);
    std::printf("\"receiver_stats\":{\"rtt_ms\":%.3f,\"recv_rate_mbps\":%.3f,\"pkt_recv\":%lld,"
                "\"pkt_rcv_retrans\":%lld,\"pkt_rcv_drop\":%lld,\"pkt_rcv_belated\":%lld,"
                "\"byte_rcv_buf\":%d,\"ms_rcv_buf\":%d,\"ms_rcv_tsbpd_delay\":%d,"
                "\"pkt_rcv_filter_supply\":%d,\"pkt_rcv_filter_loss\":%d}}\n",
                state.receiver_stats.rtt_ms, state.receiver_stats.recv_rate_mbps,
                static_cast<long long>(state.receiver_stats.pkt_recv),
                static_cast<long long>(state.receiver_stats.pkt_rcv_retrans),
                static_cast<long long>(state.receiver_stats.pkt_rcv_drop),
                static_cast<long long>(state.receiver_stats.pkt_rcv_belated),
                state.receiver_stats.byte_rcv_buf, state.receiver_stats.ms_rcv_buf,
                state.receiver_stats.ms_rcv_tsbpd_delay, state.receiver_stats.pkt_rcv_filter_supply,
                state.receiver_stats.pkt_rcv_filter_loss);
}

}  // namespace

int main(int argc, char** argv) {
    Options opt{};
    parseArgs(argc, argv, opt);
    if (opt.port == 0) {
        opt.port = pickFreeUdpPort();
    }
    if (opt.port == 0) {
        std::fprintf(stderr, "failed to pick a UDP port\n");
        return 1;
    }
    const int fragment_capacity = opt.payload_size - static_cast<int>(kFrameHeaderSize);
    if (fragment_capacity <= 0) {
        std::fprintf(stderr, "payload size must exceed frame header (%zu)\n", kFrameHeaderSize);
        return 2;
    }
    if (opt.fps <= 0 || opt.duration_s <= 0) {
        std::fprintf(stderr, "invalid fps/duration\n");
        return 2;
    }

    SharedState state;
    std::thread rx_thread(receiverLoop, opt.port, opt.latency_ms, std::cref(opt), std::ref(state));

    SrtSender sender;
    SrtSenderConfig sender_cfg{};
    sender_cfg.remote_host = "127.0.0.1";
    sender_cfg.remote_port = static_cast<uint16_t>(opt.port);
    sender_cfg.latency_ms = opt.latency_ms;
    sender_cfg.maxbw_bps = opt.maxbw_bps;
    sender_cfg.payload_size = opt.payload_size;
    sender_cfg.passphrase = opt.passphrase;
    sender_cfg.packet_filter = opt.packet_filter;
    sender_cfg.streamid = "lvp-spike-" + opt.label;

    auto opened = sender.open(sender_cfg);
    if (!opened) {
        state.stop.store(true);
        rx_thread.join();
        std::fprintf(stderr, "sender open failed: %s %s\n", opened.error().message.c_str(), state.receiver_error.c_str());
        return 1;
    }

    using Clock = std::chrono::steady_clock;
    const auto start_tp = Clock::now();
    const auto start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(start_tp.time_since_epoch()).count();
    const auto duration_ns = static_cast<int64_t>(opt.duration_s * 1e9);
    const int64_t frame_period_ns = 1000000000LL / opt.fps;
    const int64_t frame_size = std::max<int64_t>(1, static_cast<int64_t>(
                                                         static_cast<double>(opt.bitrate_bps) / 8.0 / opt.fps));

    uint64_t frames_started = 0;
    uint64_t frames_fully_sent = 0;
    uint64_t fragments_sent = 0;
    uint64_t would_block = 0;
    uint64_t pre_srt_drops = 0;

    while (true) {
        const auto now_tp = Clock::now();
        const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now_tp.time_since_epoch()).count();
        if (now_ns - start_ns >= duration_ns) {
            break;
        }
        const int64_t due_ns = start_ns + static_cast<int64_t>(frames_started) * frame_period_ns;
        if (now_ns < due_ns) {
            std::this_thread::sleep_until(start_tp + std::chrono::nanoseconds(due_ns - start_ns));
        }
        const FrameId frame_id{++frames_started};
        const bool keyframe = ((frames_started - 1) % static_cast<uint64_t>(opt.gop_frames)) == 0;
        const uint16_t fragment_count = static_cast<uint16_t>((frame_size + fragment_capacity - 1) / fragment_capacity);
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.frame_start_ns[frame_id.value()] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        }

        int64_t remaining = frame_size;
        bool frame_failed = false;
        for (uint16_t idx = 0; idx < fragment_count; ++idx) {
            const uint32_t payload_len = static_cast<uint32_t>(
                std::min<int64_t>(remaining, fragment_capacity));
            remaining -= payload_len;
            LvpFrameHeader header{};
            header.stream_id = 1;
            header.frame_type = keyframe ? FrameType::Idr : FrameType::P;
            header.fragment_index = idx;
            header.fragment_count = fragment_count;
            header.frame_id = frame_id.value();
            header.flags = keyframe ? static_cast<uint8_t>(kFlagKeyframe | kFlagReference)
                                    : static_cast<uint8_t>(kFlagReference);
            auto encoded = encodeFrameHeader(header);
            if (!encoded) {
                frame_failed = true;
                break;
            }
            std::vector<uint8_t> wire(kFrameHeaderSize + payload_len);
            std::memcpy(wire.data(), encoded.value().data(), kFrameHeaderSize);
            for (uint32_t i = 0; i < payload_len; ++i) {
                wire[kFrameHeaderSize + i] = static_cast<uint8_t>((frame_id.value() + idx + i * 31u) & 0xFF);
            }

            const int64_t drop_at_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           Clock::now().time_since_epoch())
                                           .count() +
                                       200000000LL;
            while (true) {
                auto sent = sender.sendMessage(wire, opt.msg_ttl_ms);
                if (sent) {
                    ++fragments_sent;
                    break;
                }
                if (sent.error().code == ErrorCode::WouldBlock) {
                    ++would_block;
                    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            Clock::now().time_since_epoch())
                                            .count();
                    if (now >= drop_at_ns) {
                        frame_failed = true;
                        break;
                    }
                    auto w = sender.waitWritable(5);
                    if (!w && w.error().code != ErrorCode::Timeout) {
                        frame_failed = true;
                        break;
                    }
                    continue;
                }
                std::fprintf(stderr, "send error: %s\n", sent.error().message.c_str());
                frame_failed = true;
                break;
            }
            if (frame_failed) {
                ++pre_srt_drops;
                break;
            }
        }
        if (!frame_failed) {
            ++frames_fully_sent;
        }
    }

    const double elapsed_s =
        std::chrono::duration_cast<std::chrono::duration<double>>(Clock::now() - start_tp).count();
    const SrtStats sender_stats = sender.stats();
    // Let the receiver drain in-flight frames while the SRT connection stays open.
    state.stop.store(true, std::memory_order_release);
    rx_thread.join();
    sender.close();

    uint64_t frames_completed = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        frames_completed = state.complete_latency_ms.size();
    }
    printJson(opt, opt.port, frames_started, frames_fully_sent, fragments_sent, would_block, pre_srt_drops,
              frames_completed, elapsed_s, state, sender_stats);
    return 0;
}
