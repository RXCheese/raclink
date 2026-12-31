// Minimal controllable native RTP path (H.264 + UDP + LVP control channel).
//
// Why this exists: GStreamer webrtcbin turns remote PLI into an immediate IDR
// with no public control API, which breaks GDR refresh cadence. This peer
// removes WebRTC ICE/DTLS/SDP from the path and keeps only the pieces needed to
// validate GDR/refresh control:
//   - sender: appsrc -> x264enc -> h264parse -> rtph264pay -> udpsink
//   - receiver: udpsrc -> rtpjitterbuffer -> rtph264depay -> h264parse
//               -> avdec_h264 -> appsink
//   - IDR requests travel over the existing encrypted LVP ControlEndpoint
//     (IdrRequest); only this explicit control path requests IDR.
//   - no ICE/DTLS/SRTP, no automatic RTCP PLI/FIR, no NACK/FEC in this minimal
//     milestone. Loopback/private-link validation only.
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/video-event.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "lvp/control_channel.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using lvp::ControlEndpoint;
using lvp::ControlMessageType;
using lvp::ControlPeer;
using lvp::ControlReceived;
using lvp::ControlSide;
using lvp::IdrRequest;
using lvp::SessionId;
using lvp::TimestampNs;

uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

enum class Role { Sender, Receiver };

struct Config {
    Role role = Role::Sender;
    std::string codec = "h264";
    int width = 320;
    int height = 180;
    int fps = 30;
    int bitrate_kbps = 800;
    int key_int_max = 30;
    int duration_s = 4;
    int latency_ms = 100;
    std::string refresh_mode = "idr";  // idr | gdr
    bool qoe_idr = true;
    int idr_min_interval_ms = 500;
    std::string rtp_host = "127.0.0.1";
    int rtp_port = 0;
    int control_port = 0;
    std::string peer_control_host = "127.0.0.1";
    int peer_control_port = 0;
    std::string session_name = "rtp1";
    std::string test_key = "lvp-lab-test-key";
    std::vector<int> request_keyframes_ms;
    std::string connected_marker;
};

struct EncodedFacts {
    bool idr = false;
    bool recovery_point = false;
};

void parseSeiPayloads(const uint8_t* nal, size_t size, bool* recovery_point) {
    size_t i = 1;
    while (i + 2 <= size) {
        uint32_t pt = 0;
        while (i < size && nal[i] == 0xff) {
            pt += 255;
            ++i;
        }
        if (i >= size) break;
        pt += nal[i++];
        uint32_t payload_size = 0;
        while (i < size && nal[i] == 0xff) {
            payload_size += 255;
            ++i;
        }
        if (i >= size) break;
        payload_size += nal[i++];
        if (pt == 6) *recovery_point = true;  // H.264 recovery point SEI
        if (i + payload_size > size) break;
        i += payload_size;
        if (i < size && nal[i] == 0x80) break;
    }
}

EncodedFacts scanH264AccessUnit(const uint8_t* data, size_t size) {
    EncodedFacts facts{};
    auto inspectNal = [&](const uint8_t* nal, size_t len) {
        if (len == 0) return;
        const uint8_t type = nal[0] & 0x1f;
        if (type == 5) facts.idr = true;
        if (type == 6) parseSeiPayloads(nal, len, &facts.recovery_point);
    };
    // Try length-prefixed AVC first (x264enc default), then Annex-B.
    size_t off = 0;
    bool lp_ok = size >= 4;
    while (lp_ok && off + 4 <= size) {
        const uint32_t len = (static_cast<uint32_t>(data[off]) << 24) |
                             (static_cast<uint32_t>(data[off + 1]) << 16) |
                             (static_cast<uint32_t>(data[off + 2]) << 8) |
                             static_cast<uint32_t>(data[off + 3]);
        if (len == 0 || off + 4 + len > size) {
            lp_ok = false;
            break;
        }
        inspectNal(data + off + 4, len);
        off += 4 + len;
    }
    if (lp_ok && off == size) return facts;

    facts = EncodedFacts{};
    for (size_t i = 0; i + 3 < size; ++i) {
        size_t start = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            start = i + 3;
        } else if (i + 4 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 &&
                   data[i + 3] == 1) {
            start = i + 4;
        } else {
            continue;
        }
        if (start >= size) break;
        size_t end = size;
        for (size_t j = start; j + 2 < size; ++j) {
            if (data[j] == 0 && data[j + 1] == 0 &&
                (data[j + 2] == 1 || (j + 3 < size && data[j + 2] == 0 && data[j + 3] == 1))) {
                end = j;
                break;
            }
        }
        inspectNal(data + start, end - start);
        i = end > start ? end - 1 : start - 1;
    }
    return facts;
}

struct PeerState {
    Config cfg{};
    GMainLoop* loop = nullptr;
    GstElement* pipeline = nullptr;
    GstElement* appsrc = nullptr;
    GstElement* appsink = nullptr;
    GstElement* encoder = nullptr;

    ControlEndpoint control;
    SessionId session_id{};
    ControlPeer peer_control{};

    std::atomic<bool> stop{false};
    std::atomic<bool> source_started{false};
    std::atomic<bool> marker_written{false};

    std::atomic<uint64_t> frames_pushed{0};
    std::atomic<uint64_t> frames_decoded{0};
    std::atomic<uint64_t> valid_frames{0};
    std::atomic<uint64_t> invalid_frames{0};
    std::atomic<uint64_t> clean_frames{0};
    std::atomic<uint64_t> bg_error_sum_milli{0};
    std::atomic<uint64_t> encoded_frames{0};
    std::atomic<uint64_t> idr_frames{0};
    std::atomic<uint64_t> recovery_point_frames{0};
    std::atomic<uint64_t> forced_keyframes{0};
    std::atomic<uint64_t> idr_requests_received{0};
    std::atomic<uint64_t> idr_requests_throttled{0};
    std::atomic<uint64_t> idr_requests_sent{0};
    std::atomic<uint64_t> manual_keyframe_requests{0};
    std::atomic<uint64_t> qoe_idr_requests{0};
    std::atomic<uint64_t> control_rx{0};
    std::atomic<uint64_t> latency_samples{0};

    std::atomic<TimestampNs> first_decoded_ns{0};
    std::mutex latency_mu;
    std::vector<double> latency_ms;
    std::mutex frame_bytes_mu;
    std::vector<uint32_t> frame_bytes;
    std::atomic<bool> qoe_idr_pending{false};

    std::vector<bool> manual_sent;
    TimestampNs last_force_key_ns = 0;
    TimestampNs last_qoe_request_ns = 0;

    std::thread source_thread;
    std::thread sink_thread;
    Clock::time_point start_time{};
    guint timer_id = 0;
};

GstPadProbeReturn encoderSrcProbe(GstPad*, GstPadProbeInfo* info, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) return GST_PAD_PROBE_OK;
    st->encoded_frames.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(st->frame_bytes_mu);
        st->frame_bytes.push_back(static_cast<uint32_t>(gst_buffer_get_size(buf)));
    }
    GstMapInfo map{};
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
        const EncodedFacts facts = scanH264AccessUnit(map.data, map.size);
        if (facts.idr) st->idr_frames.fetch_add(1);
        if (facts.recovery_point) st->recovery_point_frames.fetch_add(1);
        gst_buffer_unmap(buf, &map);
    }
    return GST_PAD_PROBE_OK;
}

void attachEncoderProbe(PeerState* st) {
    if (!st->encoder) return;
    GstPad* src = gst_element_get_static_pad(st->encoder, "src");
    if (src) {
        gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, encoderSrcProbe, st, nullptr);
        gst_object_unref(src);
    }
}

bool sendIdrRequest(PeerState* st, uint8_t reason) {
    if (st->peer_control.port == 0) return false;
    IdrRequest req{};
    req.stream_id = 1;
    req.reason = reason;
    auto r = st->control.sendIdrRequest(st->session_id, st->peer_control, req);
    if (!r) {
        std::fprintf(stderr, "[rtp] sendIdrRequest failed: %s\n", r.error().message.c_str());
        return false;
    }
    st->idr_requests_sent.fetch_add(1);
    return true;
}

bool sendForceKeyUnit(PeerState* st) {
    if (!st->encoder) return false;
    // In GDR mode x264enc turns this event into a GDR-cycle restart/recovery
    // point, not an IDR. True IDR fallback under GDR needs encoder restart and
    // is tracked by the GDR comparison report rather than faked here.
    GstEvent* ev = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0);
    const gboolean ok = gst_element_send_event(st->encoder, ev);
    if (!ok) {
        std::fprintf(stderr, "[rtp] force-key-unit event failed\n");
    }
    return ok != FALSE;
}

void pollSenderControl(PeerState* st) {
    while (auto cr = st->control.receive(0)) {
        const auto& msg = cr.value();
        st->control_rx.fetch_add(1);
        if (msg.type != ControlMessageType::IdrRequest) continue;
        auto req = lvp::decodeIdrRequest(msg.payload);
        if (!req) continue;
        st->idr_requests_received.fetch_add(1);
        const TimestampNs now = static_cast<TimestampNs>(nowNs());
        const TimestampNs min_interval =
            static_cast<TimestampNs>(st->cfg.idr_min_interval_ms) * 1'000'000LL;
        if (now - st->last_force_key_ns < min_interval) {
            st->idr_requests_throttled.fetch_add(1);
            continue;
        }
        if (sendForceKeyUnit(st)) {
            st->last_force_key_ns = now;
            st->forced_keyframes.fetch_add(1);
        }
    }
}

void serviceReceiverRequests(PeerState* st) {
    const TimestampNs first = st->first_decoded_ns.load();
    if (first == 0) return;
    const TimestampNs now = static_cast<TimestampNs>(nowNs());
    for (size_t i = 0; i < st->cfg.request_keyframes_ms.size(); ++i) {
        if (st->manual_sent[i]) continue;
        const TimestampNs due =
            first + static_cast<TimestampNs>(st->cfg.request_keyframes_ms[i]) * 1'000'000LL;
        if (now < due) continue;
        if (sendIdrRequest(st, 0)) {
            st->manual_sent[i] = true;
            st->manual_keyframe_requests.fetch_add(1);
            std::fprintf(stderr, "[rtp] manual IDR request sent\n");
        }
    }
    const TimestampNs min_interval = 500'000'000LL;
    if (st->qoe_idr_pending.load() && now - st->last_qoe_request_ns >= min_interval) {
        if (sendIdrRequest(st, 3)) {
            st->qoe_idr_pending.store(false);
            st->last_qoe_request_ns = now;
            st->qoe_idr_requests.fetch_add(1);
            std::fprintf(stderr, "[rtp] QoE IDR request sent\n");
        }
    }
}

gboolean onTimer(gpointer data) {
    auto* st = static_cast<PeerState*>(data);
    if (st->stop.load()) return G_SOURCE_REMOVE;
    if (st->cfg.role == Role::Sender) {
        pollSenderControl(st);
    } else {
        serviceReceiverRequests(st);
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - st->start_time).count();
    const double limit = st->cfg.duration_s + (st->cfg.role == Role::Sender ? 1.5 : 0.0);
    if (elapsed >= limit) {
        st->stop.store(true);
        st->timer_id = 0;
        if (st->loop) g_main_loop_quit(st->loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

void writeReadyMarker(PeerState* st) {
    if (st->cfg.connected_marker.empty()) return;
    if (st->marker_written.exchange(true)) return;
    FILE* f = std::fopen(st->cfg.connected_marker.c_str(), "w");
    if (f) {
        std::fputs("started\n", f);
        std::fclose(f);
    }
}

void sourceThread(PeerState* st) {
    const int w = st->cfg.width;
    const int h = st->cfg.height;
    const int fps = st->cfg.fps > 0 ? st->cfg.fps : 30;
    const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t uv_size = y_size / 4;
    auto start = Clock::now();
    int64_t idx = 0;
    while (!st->stop.load()) {
        const auto target = start + std::chrono::nanoseconds(
            static_cast<int64_t>(idx) * 1'000'000'000LL / fps);
        const auto now = Clock::now();
        if (now < target) {
            std::this_thread::sleep_until(target);
            if (st->stop.load()) break;
        }
        const uint32_t ts_ms = static_cast<uint32_t>((nowNs() / 1'000'000ULL) & 0xFFFFFFFFULL);
        GstBuffer* buf = gst_buffer_new_allocate(nullptr, y_size + 2 * uv_size, nullptr);
        if (!buf) break;
        GstMapInfo map{};
        if (!gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
            gst_buffer_unref(buf);
            break;
        }
        std::memset(map.data, 128, y_size + 2 * uv_size);
        uint8_t* y = map.data;
        // Same 48-bit pattern/magic as lvp_webrtc_peer: low 32 bits timestamp,
        // high 16 bits 0xA5C3 magic, 48 blocks (3 rows x 16 columns).
        const uint64_t pattern = static_cast<uint64_t>(ts_ms) |
                                 (static_cast<uint64_t>(0xA5C3u) << 32);
        for (int bit = 0; bit < 48; ++bit) {
            const int row = bit / 16;
            const int col = bit % 16;
            const uint8_t val = ((pattern >> bit) & 1u) ? 255 : 0;
            const int x0 = col * 16;
            const int y0 = row * 16;
            for (int yy = 0; yy < 16; ++yy) {
                std::memset(y + (y0 + yy) * w + x0, val, 16);
            }
        }
        gst_buffer_unmap(buf, &map);
        GST_BUFFER_PTS(buf) = gst_util_uint64_scale(idx, GST_SECOND, fps);
        GST_BUFFER_DTS(buf) = GST_BUFFER_PTS(buf);
        GST_BUFFER_DURATION(buf) = gst_util_uint64_scale(1, GST_SECOND, fps);
        GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(st->appsrc), buf);
        if (fr != GST_FLOW_OK) {
            std::fprintf(stderr, "[rtp] appsrc push failed: %d\n", static_cast<int>(fr));
            break;
        }
        writeReadyMarker(st);
        st->frames_pushed.fetch_add(1);
        ++idx;
        if (st->cfg.duration_s > 0 && idx >= static_cast<int64_t>(st->cfg.duration_s) * fps) {
            break;
        }
    }
}

void sinkThread(PeerState* st) {
    GstVideoInfo info{};
    bool info_ok = false;
    while (!st->stop.load()) {
        GstSample* sample =
            gst_app_sink_try_pull_sample(GST_APP_SINK(st->appsink), 100 * GST_MSECOND);
        if (!sample) {
            if (gst_app_sink_is_eos(GST_APP_SINK(st->appsink))) break;
            continue;
        }
        if (st->first_decoded_ns.load() == 0) {
            st->first_decoded_ns.store(static_cast<TimestampNs>(nowNs()));
        }
        GstBuffer* buf = gst_sample_get_buffer(sample);
        if (!info_ok) {
            GstCaps* caps = gst_sample_get_caps(sample);
            if (caps && gst_video_info_from_caps(&info, caps)) info_ok = true;
        }
        if (buf && info_ok) {
            GstVideoFrame frame{};
            if (gst_video_frame_map(&frame, &info, buf, GST_MAP_READ)) {
                const uint8_t* y = static_cast<const uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
                const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
                uint64_t pattern = 0;
                for (int bit = 0; bit < 48; ++bit) {
                    const int row = bit / 16;
                    const int col = bit % 16;
                    const int x0 = col * 16;
                    const int y0 = row * 16;
                    uint32_t sum = 0;
                    for (int yy = 0; yy < 16; ++yy) {
                        for (int xx = 0; xx < 16; ++xx) {
                            sum += y[(y0 + yy) * stride + x0 + xx];
                        }
                    }
                    if (sum > 16u * 16u * 127u) pattern |= (1ULL << bit);
                }
                const uint32_t ts_ms = static_cast<uint32_t>(pattern & 0xFFFFFFFFULL);
                const uint16_t magic = static_cast<uint16_t>((pattern >> 32) & 0xFFFFULL);
                if (magic == 0xA5C3u) {
                    st->valid_frames.fetch_add(1);
                    uint64_t err_sum = 0;
                    uint64_t count = 0;
                    for (int yy = 48; yy < info.height; ++yy) {
                        const uint8_t* row = y + yy * stride;
                        for (int xx = 0; xx < info.width; ++xx) {
                            err_sum += static_cast<uint64_t>(
                                std::abs(static_cast<int>(row[xx]) - 128));
                            ++count;
                        }
                    }
                    const double bg_mae =
                        count ? static_cast<double>(err_sum) / static_cast<double>(count) : 0.0;
                    st->bg_error_sum_milli.fetch_add(static_cast<uint64_t>(bg_mae * 1000.0));
                    if (bg_mae <= 2.0) st->clean_frames.fetch_add(1);
                    const uint32_t now_ms =
                        static_cast<uint32_t>((nowNs() / 1'000'000ULL) & 0xFFFFFFFFULL);
                    const uint32_t diff = now_ms - ts_ms;
                    if (diff < 10000u) {
                        std::lock_guard<std::mutex> lock(st->latency_mu);
                        st->latency_ms.push_back(static_cast<double>(diff));
                        st->latency_samples.fetch_add(1);
                    }
                } else {
                    st->invalid_frames.fetch_add(1);
                    if (st->cfg.qoe_idr) st->qoe_idr_pending.store(true);
                }
                gst_video_frame_unmap(&frame);
            }
        }
        st->frames_decoded.fetch_add(1);
        gst_sample_unref(sample);
    }
}

double percentile(std::vector<double> values, double p) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double rank = p * static_cast<double>(values.size() - 1);
    const size_t idx = static_cast<size_t>(std::floor(rank));
    const double frac = rank - static_cast<double>(idx);
    if (idx + 1 < values.size()) {
        return values[idx] * (1.0 - frac) + values[idx + 1] * frac;
    }
    return values[idx];
}

std::string latencyJson(PeerState* st) {
    std::vector<double> values;
    {
        std::lock_guard<std::mutex> lock(st->latency_mu);
        values = st->latency_ms;
    }
    double sum = 0.0;
    for (double v : values) sum += v;
    const double avg = values.empty() ? 0.0 : sum / static_cast<double>(values.size());
    std::ostringstream os;
    os.precision(2);
    os << std::fixed;
    os << "\"latency_samples\":" << values.size() << ","
       << "\"latency_ms_avg\":" << avg << ","
       << "\"latency_ms_p50\":" << percentile(values, 0.50) << ","
       << "\"latency_ms_p95\":" << percentile(values, 0.95) << ","
       << "\"latency_ms_p99\":" << percentile(values, 0.99) << ","
       << "\"latency_ms_max\":" << percentile(values, 1.0);
    return os.str();
}

std::string frameBytesJson(PeerState* st) {
    std::vector<uint32_t> values;
    {
        std::lock_guard<std::mutex> lock(st->frame_bytes_mu);
        values = st->frame_bytes;
    }
    std::vector<uint32_t> steady;
    if (values.size() > 1) steady.assign(values.begin() + 1, values.end());
    auto pct = [](std::vector<uint32_t> v, double p) -> uint32_t {
        if (v.empty()) return 0;
        std::sort(v.begin(), v.end());
        const double rank = p * static_cast<double>(v.size() - 1);
        const size_t idx = static_cast<size_t>(std::floor(rank));
        return v[idx];
    };
    uint64_t sum = 0;
    uint32_t vmin = values.empty() ? 0 : values.front();
    uint32_t vmax = 0;
    for (uint32_t v : values) {
        sum += v;
        vmin = std::min(vmin, v);
        vmax = std::max(vmax, v);
    }
    const double avg = values.empty() ? 0.0 : static_cast<double>(sum) / values.size();
    std::ostringstream os;
    os.precision(1);
    os << std::fixed;
    os << "\"frame_bytes_min\":" << vmin << ","
       << "\"frame_bytes_avg\":" << avg << ","
       << "\"frame_bytes_p50\":" << pct(values, 0.50) << ","
       << "\"frame_bytes_p95\":" << pct(values, 0.95) << ","
       << "\"frame_bytes_p99\":" << pct(values, 0.99) << ","
       << "\"frame_bytes_max\":" << vmax << ","
       << "\"steady_frames\":" << steady.size() << ","
       << "\"steady_frame_bytes_p99\":" << pct(steady, 0.99) << ","
       << "\"steady_frame_bytes_max\":" << (steady.empty() ? 0u : *std::max_element(steady.begin(), steady.end())) << ",";
    return os.str();
}

void printUsage(const char* argv0) {
    std::fprintf(stderr,
        "Usage: %s --role sender|receiver --rtp-port P --control-port C [options]\n"
        "  [--codec h264] (minimal native RTP path is H.264 only)\n"
        "  [--rtp-host H] [--peer-control-host H] [--peer-control-port P]\n"
        "  [--width W] [--height H] [--fps N] [--bitrate-kbps N] [--key-int-max N]\n"
        "  [--duration-s N] [--latency-ms N] [--refresh-mode idr|gdr]\n"
        "  [--qoe-idr|--no-qoe-idr] [--idr-min-interval-ms N] [--session-name S]\n"
        "  [--request-keyframes-ms M1,M2] [--connected-marker PATH]\n",
        argv0);
}

bool parseArgs(int argc, char** argv, Config& cfg) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) return nullptr;
            return argv[++i];
        };
        if (arg == "--role") {
            const char* v = next();
            if (!v) return false;
            cfg.role = std::string(v) == "receiver" ? Role::Receiver : Role::Sender;
        } else if (arg == "--codec") {
            const char* v = next();
            if (!v) return false;
            cfg.codec = v;
        } else if (arg == "--width") {
            const char* v = next();
            if (!v) return false;
            cfg.width = std::atoi(v);
        } else if (arg == "--height") {
            const char* v = next();
            if (!v) return false;
            cfg.height = std::atoi(v);
        } else if (arg == "--fps") {
            const char* v = next();
            if (!v) return false;
            cfg.fps = std::atoi(v);
        } else if (arg == "--bitrate-kbps") {
            const char* v = next();
            if (!v) return false;
            cfg.bitrate_kbps = std::atoi(v);
        } else if (arg == "--key-int-max") {
            const char* v = next();
            if (!v) return false;
            cfg.key_int_max = std::atoi(v);
        } else if (arg == "--duration-s") {
            const char* v = next();
            if (!v) return false;
            cfg.duration_s = std::atoi(v);
        } else if (arg == "--latency-ms") {
            const char* v = next();
            if (!v) return false;
            cfg.latency_ms = std::atoi(v);
        } else if (arg == "--refresh-mode") {
            const char* v = next();
            if (!v) return false;
            cfg.refresh_mode = v;
        } else if (arg == "--qoe-idr") {
            cfg.qoe_idr = true;
        } else if (arg == "--no-qoe-idr") {
            cfg.qoe_idr = false;
        } else if (arg == "--idr-min-interval-ms") {
            const char* v = next();
            if (!v) return false;
            cfg.idr_min_interval_ms = std::atoi(v);
        } else if (arg == "--rtp-host") {
            const char* v = next();
            if (!v) return false;
            cfg.rtp_host = v;
        } else if (arg == "--rtp-port") {
            const char* v = next();
            if (!v) return false;
            cfg.rtp_port = std::atoi(v);
        } else if (arg == "--control-port") {
            const char* v = next();
            if (!v) return false;
            cfg.control_port = std::atoi(v);
        } else if (arg == "--peer-control-host") {
            const char* v = next();
            if (!v) return false;
            cfg.peer_control_host = v;
        } else if (arg == "--peer-control-port") {
            const char* v = next();
            if (!v) return false;
            cfg.peer_control_port = std::atoi(v);
        } else if (arg == "--session-name") {
            const char* v = next();
            if (!v) return false;
            cfg.session_name = v;
        } else if (arg == "--test-key") {
            const char* v = next();
            if (!v) return false;
            cfg.test_key = v;
        } else if (arg == "--request-keyframes-ms") {
            const char* v = next();
            if (!v) return false;
            std::istringstream iss(v);
            std::string item;
            while (std::getline(iss, item, ',')) {
                if (!item.empty()) cfg.request_keyframes_ms.push_back(std::atoi(item.c_str()));
            }
        } else if (arg == "--connected-marker") {
            const char* v = next();
            if (!v) return false;
            cfg.connected_marker = v;
        } else if (arg == "--help" || arg == "-h") {
            return false;
        } else {
            std::fprintf(stderr, "unknown arg: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

void setupSenderPipeline(PeerState* st) {
    std::ostringstream desc;
    desc << "appsrc name=vsrc is-live=true format=time ! "
         << "x264enc name=enc tune=zerolatency speed-preset=ultrafast key-int-max="
         << st->cfg.key_int_max << " bitrate=" << st->cfg.bitrate_kbps << " ! "
         << "h264parse config-interval=-1 ! rtph264pay name=pay config-interval=-1 pt=96 ! "
         << "udpsink name=rtpsink host=" << st->cfg.rtp_host << " port=" << st->cfg.rtp_port
         << " sync=false async=false";
    GError* err = nullptr;
    st->pipeline = gst_parse_launch(desc.str().c_str(), &err);
    if (!st->pipeline) {
        std::fprintf(stderr, "[rtp] parse sender pipeline failed: %s\n",
                     err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }
    if (err) {
        std::fprintf(stderr, "[rtp] sender pipeline warning: %s\n", err->message);
        g_error_free(err);
    }
    st->appsrc = gst_bin_get_by_name(GST_BIN(st->pipeline), "vsrc");
    st->encoder = gst_bin_get_by_name(GST_BIN(st->pipeline), "enc");
    if (st->appsrc) {
        GstCaps* raw = gst_caps_new_simple(
            "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, st->cfg.width,
            "height", G_TYPE_INT, st->cfg.height, "framerate", GST_TYPE_FRACTION, st->cfg.fps, 1,
            nullptr);
        g_object_set(st->appsrc, "caps", raw, "is-live", TRUE, "format", GST_FORMAT_TIME,
                     "do-timestamp", FALSE, nullptr);
        gst_caps_unref(raw);
    }
    if (st->encoder) {
        if (st->cfg.refresh_mode == "gdr") {
            g_object_set(st->encoder, "intra-refresh", TRUE, nullptr);
            std::fprintf(stderr, "[rtp] encoder refresh-mode=gdr intra-refresh=true\n");
        } else {
            std::fprintf(stderr, "[rtp] encoder refresh-mode=idr\n");
        }
        attachEncoderProbe(st);
    }
}

void setupReceiverPipeline(PeerState* st) {
    st->pipeline = gst_pipeline_new("native-rtp-receiver");
    GstElement* udpsrc = gst_element_factory_make("udpsrc", "rtpsrc");
    GstElement* jitter = gst_element_factory_make("rtpjitterbuffer", "jitter");
    GstElement* depay = gst_element_factory_make("rtph264depay", "depay");
    GstElement* parse = gst_element_factory_make("h264parse", "parse");
    GstElement* dec = gst_element_factory_make("avdec_h264", "dec");
    GstElement* conv = gst_element_factory_make("videoconvert", "conv");
    GstElement* capsf = gst_element_factory_make("capsfilter", "capsf");
    st->appsink = gst_element_factory_make("appsink", "vsink");
    if (!st->pipeline || !udpsrc || !jitter || !depay || !parse || !dec || !conv || !capsf ||
        !st->appsink) {
        std::fprintf(stderr, "[rtp] failed to create receiver elements\n");
        return;
    }
    GstCaps* rtp_caps = gst_caps_new_simple(
        "application/x-rtp", "media", G_TYPE_STRING, "video", "encoding-name", G_TYPE_STRING,
        "H264", "payload", G_TYPE_INT, 96, "clock-rate", G_TYPE_INT, 90000, nullptr);
    g_object_set(udpsrc, "port", st->cfg.rtp_port, "caps", rtp_caps, nullptr);
    gst_caps_unref(rtp_caps);
    g_object_set(jitter, "latency", static_cast<guint>(st->cfg.latency_ms), "do-retransmission",
                 FALSE, nullptr);
    GstCaps* i420 = gst_caps_from_string("video/x-raw,format=I420");
    g_object_set(capsf, "caps", i420, nullptr);
    gst_caps_unref(i420);
    g_object_set(st->appsink, "emit-signals", FALSE, "sync", FALSE, "max-buffers", 8, "drop", TRUE,
                 nullptr);
    gst_bin_add_many(GST_BIN(st->pipeline), udpsrc, jitter, depay, parse, dec, conv, capsf,
                     st->appsink, nullptr);
    if (!gst_element_link_many(udpsrc, jitter, depay, parse, dec, conv, capsf, st->appsink,
                               nullptr)) {
        std::fprintf(stderr, "[rtp] failed to link receiver chain\n");
    }
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg{};
    if (!parseArgs(argc, argv, cfg)) {
        printUsage(argv[0]);
        return 1;
    }
    if (cfg.codec != "h264") {
        std::fprintf(stderr, "native RTP minimal path supports --codec h264 only\n");
        return 2;
    }
    if (cfg.rtp_port <= 0 || cfg.control_port <= 0) {
        std::fprintf(stderr, "--rtp-port and --control-port are required\n");
        return 2;
    }
    if (cfg.role == Role::Receiver && cfg.peer_control_port <= 0) {
        std::fprintf(stderr, "receiver requires --peer-control-port\n");
        return 2;
    }
    if (cfg.refresh_mode != "idr" && cfg.refresh_mode != "gdr") {
        std::fprintf(stderr, "--refresh-mode must be idr or gdr\n");
        return 2;
    }
    gst_init(&argc, &argv);

    PeerState st;
    st.cfg = cfg;
    st.manual_sent.assign(cfg.request_keyframes_ms.size(), false);
    st.peer_control = ControlPeer{cfg.peer_control_host, static_cast<uint16_t>(cfg.peer_control_port)};
    auto co = st.control.open(static_cast<uint16_t>(cfg.control_port));
    if (!co) {
        std::fprintf(stderr, "[rtp] control open failed: %s\n", co.error().message.c_str());
        return 1;
    }
    auto sid = st.control.addSession(
        cfg.session_name, cfg.role == Role::Sender ? ControlSide::A : ControlSide::B,
        cfg.test_key);
    if (!sid) {
        std::fprintf(stderr, "[rtp] control session failed: %s\n", sid.error().message.c_str());
        return 1;
    }
    st.session_id = sid.value();

    if (cfg.role == Role::Sender) {
        setupSenderPipeline(&st);
    } else {
        setupReceiverPipeline(&st);
    }
    if (!st.pipeline) {
        std::fprintf(stderr, "[rtp] pipeline setup failed\n");
        return 1;
    }

    GstBus* bus = gst_element_get_bus(st.pipeline);
    gst_bus_add_watch(
        bus,
        [](GstBus*, GstMessage* msg, gpointer user_data) -> gboolean {
            auto* s = static_cast<PeerState*>(user_data);
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError* err = nullptr;
                gchar* debug = nullptr;
                gst_message_parse_error(msg, &err, &debug);
                std::fprintf(stderr, "[rtp] bus error: %s%s%s\n", err ? err->message : "?",
                             debug ? " | " : "", debug ? debug : "");
                if (err) g_error_free(err);
                g_free(debug);
                s->stop.store(true);
                if (s->loop) g_main_loop_quit(s->loop);
            }
            return G_SOURCE_CONTINUE;
        },
        &st);
    gst_object_unref(bus);

    if (gst_element_set_state(st.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        std::fprintf(stderr, "[rtp] pipeline failed to enter PLAYING\n");
        return 1;
    }

    st.loop = g_main_loop_new(nullptr, FALSE);
    st.start_time = Clock::now();
    st.timer_id = g_timeout_add(20, onTimer, &st);
    if (cfg.role == Role::Sender) {
        st.source_started.store(true);
        st.source_thread = std::thread(sourceThread, &st);
    } else {
        st.sink_thread = std::thread(sinkThread, &st);
    }

    g_main_loop_run(st.loop);

    st.stop.store(true);
    if (st.timer_id != 0 && g_main_context_find_source_by_id(nullptr, st.timer_id)) {
        g_source_remove(st.timer_id);
    }
    if (st.source_thread.joinable()) st.source_thread.join();
    if (st.sink_thread.joinable()) st.sink_thread.join();
    gst_element_set_state(st.pipeline, GST_STATE_NULL);
    gst_object_unref(st.pipeline);
    g_main_loop_unref(st.loop);
    st.control.close();

    const double elapsed = std::chrono::duration<double>(Clock::now() - st.start_time).count();
    if (cfg.role == Role::Sender) {
        std::printf(
            "{\"role\":\"sender\",\"frames_pushed\":%llu,\"encoded_frames\":%llu,"
            "\"idr_frames\":%llu,\"recovery_point_frames\":%llu,\"forced_keyframes\":%llu,"
            "\"idr_requests_received\":%llu,\"idr_requests_throttled\":%llu,"
            "\"control_rx\":%llu,\"refresh_mode\":\"%s\",\"key_int_max\":%d,%s"
            "\"elapsed_s\":%.2f}\n",
            static_cast<unsigned long long>(st.frames_pushed.load()),
            static_cast<unsigned long long>(st.encoded_frames.load()),
            static_cast<unsigned long long>(st.idr_frames.load()),
            static_cast<unsigned long long>(st.recovery_point_frames.load()),
            static_cast<unsigned long long>(st.forced_keyframes.load()),
            static_cast<unsigned long long>(st.idr_requests_received.load()),
            static_cast<unsigned long long>(st.idr_requests_throttled.load()),
            static_cast<unsigned long long>(st.control_rx.load()),
            cfg.refresh_mode.c_str(), cfg.key_int_max, frameBytesJson(&st).c_str(), elapsed);
    } else {
        const uint64_t decoded = st.frames_decoded.load();
        const uint64_t valid = st.valid_frames.load();
        const uint64_t invalid = st.invalid_frames.load();
        const uint64_t clean = st.clean_frames.load();
        const double valid_ratio =
            decoded > 0 ? static_cast<double>(valid) / static_cast<double>(decoded) : 0.0;
        const double clean_ratio =
            valid > 0 ? static_cast<double>(clean) / static_cast<double>(valid) : 0.0;
        const double bg_mae_avg =
            valid > 0 ? static_cast<double>(st.bg_error_sum_milli.load()) / 1000.0 /
                            static_cast<double>(valid)
                      : 0.0;
        const TimestampNs first = st.first_decoded_ns.load();
        const double first_frame_ms =
            first > 0 ? static_cast<double>(first - static_cast<TimestampNs>(
                                                   st.start_time.time_since_epoch().count()))
                            / 1'000'000.0
                      : 0.0;
        std::printf(
            "{\"role\":\"receiver\",\"frames_decoded\":%llu,\"valid_frames\":%llu,"
            "\"invalid_frames\":%llu,\"valid_frame_ratio\":%.3f,\"clean_frames\":%llu,"
            "\"clean_frame_ratio\":%.3f,\"bg_mae_avg\":%.3f,"
            "\"idr_requests_sent\":%llu,\"manual_keyframe_requests\":%llu,"
            "\"qoe_idr_requests\":%llu,\"first_frame_ms\":%.2f,%s,\"elapsed_s\":%.2f}\n",
            static_cast<unsigned long long>(decoded), static_cast<unsigned long long>(valid),
            static_cast<unsigned long long>(invalid), valid_ratio,
            static_cast<unsigned long long>(clean), clean_ratio, bg_mae_avg,
            static_cast<unsigned long long>(st.idr_requests_sent.load()),
            static_cast<unsigned long long>(st.manual_keyframe_requests.load()),
            static_cast<unsigned long long>(st.qoe_idr_requests.load()), first_frame_ms,
            latencyJson(&st).c_str(), elapsed);
    }
    std::fflush(stdout);
    return 0;
}
