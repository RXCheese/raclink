// Isolated GStreamer decode/encode bridge process (ADR-0016).
// Runs a GStreamer pipeline in its own address space so plugins that link a
// different libsrt (e.g. libgstlibav -> libavformat -> libsrt-gnutls 1.4) do
// not collide with LVP's locked libsrt 1.5.7. This process links no libsrt.
//
// Wire protocol (same host, little-endian):
//   argv: <pipeline> <lane_count> [<enc_element> <bitrate_prop> <bitrate_scale>]...
//   stdout: 20-byte record header [u32 lane][u32 flags][i64 pts_ns][u32 size]
//           followed by <size> payload bytes. flags: bit0 keyframe, bit1 eos.
//   stdin:  lines "B <lane> <bps>", "K <lane>", "Q" (quit).

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "lvp/gst_media.hpp"

namespace {

bool writeExact(int fd, const uint8_t* data, size_t size) {
    size_t off = 0;
    while (off < size) {
        const ssize_t n = ::write(fd, data + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

void writeFrameRecord(uint32_t lane, uint32_t flags, int64_t pts_ns, const std::vector<uint8_t>& payload) {
    uint8_t hdr[20];
    const uint32_t size = static_cast<uint32_t>(payload.size());
    std::memcpy(hdr + 0, &lane, 4);
    std::memcpy(hdr + 4, &flags, 4);
    std::memcpy(hdr + 8, &pts_ns, 8);
    std::memcpy(hdr + 16, &size, 4);
    if (!writeExact(STDOUT_FILENO, hdr, sizeof(hdr))) std::_Exit(0);
    if (size > 0 && !writeExact(STDOUT_FILENO, payload.data(), size)) std::_Exit(0);
}

}  // namespace

int main(int argc, char** argv) {
    using namespace lvp;
    if (argc < 3) {
        std::fprintf(stderr, "lvp_gst_bridge: usage: <pipeline> <lane_count> [enc prop scale]...\n");
        return 2;
    }
    const std::string pipeline = argv[1];
    const int lane_count = std::atoi(argv[2]);
    if (lane_count <= 0 || argc < 3 + lane_count * 3) {
        std::fprintf(stderr, "lvp_gst_bridge: invalid lane arguments\n");
        return 2;
    }
    GstMultiLaneConfig config{};
    config.pipeline = pipeline;
    for (int i = 0; i < lane_count; ++i) {
        const int base = 3 + i * 3;
        config.encoder_elements.emplace_back(argv[base]);
        config.bitrate_properties.emplace_back(argv[base + 1]);
        config.bitrate_scales.push_back(std::atof(argv[base + 2]));
    }
    GstMultiEncodedSource source;
    auto started = source.start(config);
    if (!started) {
        std::fprintf(stderr, "lvp_gst_bridge: pipeline start failed: %s\n", started.error().message.c_str());
        return 1;
    }

    const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    std::string stdin_buf;
    bool stdin_eof = false;
    bool quit = false;
    std::vector<bool> lane_done(static_cast<size_t>(lane_count), false);

    while (!quit) {
        // Control commands from parent (bitrate/keyframe/quit).
        char cmd[512];
        while (true) {
            const ssize_t n = ::read(STDIN_FILENO, cmd, sizeof(cmd));
            if (n > 0) {
                stdin_buf.append(cmd, static_cast<size_t>(n));
                continue;
            }
            if (n == 0) stdin_eof = true;
            break;
        }
        size_t pos = 0;
        while ((pos = stdin_buf.find('\n')) != std::string::npos) {
            std::string line = stdin_buf.substr(0, pos);
            stdin_buf.erase(0, pos + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line.empty()) continue;
            if (line == "Q") {
                quit = true;
                break;
            }
            if (line.rfind("B ", 0) == 0 || line.rfind("K ", 0) == 0) {
                const bool is_bitrate = line[0] == 'B';
                // B <seq> <lane> <bps>  |  K <seq> <lane>
                char* end = nullptr;
                const char* p = line.c_str() + 2;
                const uint64_t seq = std::strtoull(p, &end, 10);
                if (end == p) continue;
                p = end;
                const long lane = std::strtol(p, &end, 10);
                if (end == p) continue;
                Result<void> r{};
                if (is_bitrate) {
                    p = end;
                    const unsigned long bps = std::strtoul(p, &end, 10);
                    r = source.setBitrate(static_cast<int>(lane), static_cast<uint32_t>(bps));
                } else {
                    r = source.requestKeyframe(static_cast<int>(lane));
                }
                if (!r) {
                    std::fprintf(stderr, "lvp_gst_bridge: %s lane %ld failed: %s\n",
                                 is_bitrate ? "setBitrate" : "keyframe", lane, r.error().message.c_str());
                }
                // Acknowledge apply receipt: lane=0xFFFFFFFF, flags bit0=ok, pts_ns=seq.
                const uint32_t ack_lane = 0xFFFFFFFFu;
                const uint32_t ack_flags = r.hasValue() ? 1u : 0u;
                uint8_t ack_hdr[20];
                const uint32_t zero = 0;
                const int64_t ack_seq = static_cast<int64_t>(seq);
                std::memcpy(ack_hdr + 0, &ack_lane, 4);
                std::memcpy(ack_hdr + 4, &ack_flags, 4);
                std::memcpy(ack_hdr + 8, &ack_seq, 8);
                std::memcpy(ack_hdr + 16, &zero, 4);
                if (!writeExact(STDOUT_FILENO, ack_hdr, sizeof(ack_hdr))) std::_Exit(0);
            }
        }
        if (stdin_eof) break;

        bool any_active = false;
        for (int i = 0; i < lane_count; ++i) {
            if (lane_done[static_cast<size_t>(i)]) continue;
            any_active = true;
            auto r = source.pull(i, 1);
            if (!r) {
                if (r.error().code == ErrorCode::Timeout) continue;
                std::fprintf(stderr, "lvp_gst_bridge: pull lane %d error: %s\n", i, r.error().message.c_str());
                quit = true;
                break;
            }
            if (r.value().eos) {
                lane_done[static_cast<size_t>(i)] = true;
                writeFrameRecord(static_cast<uint32_t>(i), 2u, 0, {});
                continue;
            }
            const uint32_t rec_flags = r.value().keyframe ? 1u : 0u;
            writeFrameRecord(static_cast<uint32_t>(i), rec_flags, r.value().pts_ns, r.value().payload);
        }
        if (!any_active) break;
    }

    source.stop();
    return 0;
}
