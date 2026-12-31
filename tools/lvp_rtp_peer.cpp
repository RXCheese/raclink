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
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "lvp/adaptive_media.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/qos.hpp"
#include "lvp/security_identity.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using lvp::ControlEndpoint;
using lvp::ControlMessageType;
using lvp::ControlPeer;
using lvp::ControlReceived;
using lvp::ControlSide;
using lvp::IdrRequest;
using lvp::AdaptiveJitterBuffer;
using lvp::certificateIdentityFromPem;
using lvp::decodeTransportFeedback;
using lvp::fingerprintMatches;
using lvp::loadCertificateIdentityFile;
using lvp::DscpQosMapper;
using lvp::encodeTransportFeedback;
using lvp::JitterBufferConfig;
using lvp::LinkMetrics;
using lvp::LinkState;
using lvp::MediaBudget;
using lvp::MediaController;
using lvp::MediaControllerConfig;
using lvp::SessionId;
using lvp::TimestampNs;
using lvp::TokenBucketPacer;
using lvp::TrafficClass;
using lvp::TransportFeedback;

uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

double clamp01(double v) { return std::max(0.0, std::min(1.0, v)); }

enum class Role { Sender, Receiver };

struct Config {
    Role role = Role::Sender;
    std::string codec = "h264";
    int width = 320;
    int height = 180;
    int fps = 30;
    int bitrate_kbps = 800;
    int key_int_max = 30;
    int gdr_period_frames = 0;  // GDR mode: explicit refresh period; 0 = key_int_max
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

    // Adaptive congestion/transport options (opt-in; default keeps GDR test
    // behavior stable).
    bool adaptive = false;
    int min_bitrate_kbps = 300;
    int max_bitrate_kbps = 2000;
    int min_fps = 10;
    int max_fps = 30;
    int min_width = 160;
    int min_height = 90;
    int max_width = 640;
    int max_height = 360;
    int gdr_min_period_frames = 10;
    int gdr_max_period_frames = 30;
    bool adaptive_jitter = true;
    double radio_snr_db = 25.0;
    double radio_rssi_dbm = -55.0;
    double radio_loss = 0.0;
    double radio_rtt_ms = 0.0;
    double radio_queue_delay_ms = 0.0;
    int radio_bandwidth_kbps = 0;

    // DTLS-SRTP secure transport + certificate identity verification.
    bool dtls_srtp = false;
    int dtls_local_port = 0;       // sender: local port for returned DTLS/SRTP
    std::string dtls_peer_host = "127.0.0.1";
    int dtls_peer_port = 0;        // receiver: destination of returned DTLS/SRTP
    std::string dtls_cert_path;    // combined cert+key PEM; default built-in cert
    std::string expected_peer_fingerprint;
    std::string dtls_connection_id;  // default: session_name
};

double percentile(std::vector<double> values, double p);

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
    GstElement* jitter = nullptr;
    GstElement* rescaps = nullptr;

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
    std::atomic<uint64_t> gdr_cycles{0};
    std::atomic<uint64_t> gdr_restarts{0};
    std::atomic<uint64_t> forced_keyframes{0};
    std::atomic<uint64_t> idr_requests_received{0};
    std::atomic<uint64_t> idr_requests_throttled{0};
    std::atomic<uint64_t> idr_requests_sent{0};
    std::atomic<uint64_t> manual_keyframe_requests{0};
    std::atomic<uint64_t> qoe_idr_requests{0};
    std::atomic<uint64_t> control_rx{0};
    std::atomic<uint64_t> latency_samples{0};
    std::atomic<uint64_t> received_bytes{0};
    std::atomic<double> latency_jitter_ms{0.0};

    // Adaptive transport / QoS / control-plane data metrics.
    std::atomic<uint64_t> feedback_sent{0};
    std::atomic<uint64_t> feedback_rx{0};
    std::atomic<uint64_t> control_data_tx{0};
    std::atomic<uint64_t> control_data_rx{0};
    std::atomic<uint64_t> telemetry_tx{0};
    std::atomic<uint64_t> telemetry_rx{0};
    std::atomic<uint64_t> budget_changes{0};
    std::atomic<uint64_t> bitrate_applies{0};
    std::atomic<uint64_t> resolution_applies{0};
    std::atomic<uint64_t> jitter_updates{0};
    std::atomic<uint64_t> pacer_delays{0};
    std::atomic<uint64_t> idr_fallback_requests{0};
    std::atomic<int> target_fps{30};
    std::atomic<int> target_width{320};
    std::atomic<int> target_height{180};
    std::atomic<uint32_t> target_bitrate_bps{0};
    std::atomic<int> budget_gdr_period{0};
    std::atomic<int> budget_fec_percentage{0};
    std::atomic<int> budget_width{0};
    std::atomic<int> budget_height{0};
    std::atomic<int> budget_fps{0};
    std::atomic<uint32_t> budget_bitrate_bps{0};
    std::atomic<uint64_t> jitter_latency_ms{100};
    std::string budget_reason = "init";
    std::mutex rtt_mu;
    std::vector<double> control_rtt_ms;
    std::vector<uint8_t> pending_control_ping;
    uint64_t control_seq = 0;
    TimestampNs last_feedback_ns = 0;
    TimestampNs last_control_data_ns = 0;
    TimestampNs last_telemetry_ns = 0;
    uint64_t feedback_seq = 0;
    uint64_t telemetry_seq = 0;
    std::unique_ptr<MediaController> media_controller;
    std::unique_ptr<AdaptiveJitterBuffer> jitter_controller;
    DscpQosMapper qos_mapper;
    std::unique_ptr<TokenBucketPacer> pacer;

    // DTLS-SRTP state / identity.
    GstElement* dtls_enc = nullptr;
    GstElement* dtls_dec = nullptr;
    std::string dtls_pem;
    std::string dtls_connection_id;
    std::string own_fingerprint;
    std::string remote_fingerprint;
    std::atomic<bool> dtls_connected{false};
    std::atomic<bool> dtls_failed{false};
    std::atomic<bool> identity_verified{false};
    std::atomic<bool> identity_failed{false};
    std::atomic<int> dtls_state{0};
    bool identity_checked = false;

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
        if (st->cfg.refresh_mode == "gdr" && (facts.idr || facts.recovery_point)) {
            st->gdr_cycles.fetch_add(1);
        }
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

LinkMetrics makeRadioMetrics(const Config& cfg) {
    LinkMetrics m{};
    m.available = true;
    m.state = LinkState::Up;
    m.snr_db = cfg.radio_snr_db;
    m.rssi_dbm = cfg.radio_rssi_dbm;
    m.loss_rate = cfg.radio_loss;
    m.rtt_ms = cfg.radio_rtt_ms;
    m.queue_delay_ms = cfg.radio_queue_delay_ms;
    m.bandwidth_estimate_bps =
        cfg.radio_bandwidth_kbps > 0 ? static_cast<uint64_t>(cfg.radio_bandwidth_kbps) * 1000ULL
                                     : 0ULL;
    return m;
}

void applyBudget(PeerState* st, const MediaBudget& budget) {
    st->budget_bitrate_bps.store(budget.bitrate_bps);
    st->budget_fps.store(budget.fps);
    st->budget_width.store(budget.width);
    st->budget_height.store(budget.height);
    st->budget_gdr_period.store(budget.gdr_period_frames);
    st->budget_fec_percentage.store(budget.fec_percentage);
    st->budget_reason = budget.reason;
    st->budget_changes.store(st->media_controller ? st->media_controller->changeCount() : 0);

    if (st->encoder) {
        const int kbps = std::max(1, static_cast<int>(budget.bitrate_bps / 1000));
        g_object_set(st->encoder, "bitrate", kbps, nullptr);
        st->bitrate_applies.fetch_add(1);
        st->target_bitrate_bps.store(budget.bitrate_bps);
    }
    if (st->cfg.adaptive) {
        const int fps = std::max(1, budget.fps);
        st->target_fps.store(fps);
        if (st->rescaps && (budget.width != st->target_width.load() ||
                            budget.height != st->target_height.load())) {
            GstCaps* caps = gst_caps_new_simple(
                "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT,
                budget.width, "height", G_TYPE_INT, budget.height, nullptr);
            g_object_set(st->rescaps, "caps", caps, nullptr);
            gst_caps_unref(caps);
            st->target_width.store(budget.width);
            st->target_height.store(budget.height);
            st->resolution_applies.fetch_add(1);
        }
    }
    if (st->pacer) st->pacer->setBitrate(budget.bitrate_bps);
    if (budget.request_idr) {
        st->idr_fallback_requests.fetch_add(1);
        std::fprintf(stderr, "[rtp] budget requested IDR fallback (reason=%s)\n",
                     budget.reason.c_str());
    }
}

void sendControlDataPing(PeerState* st, TimestampNs now_ns) {
    if (st->peer_control.port == 0 || !st->cfg.adaptive) return;
    std::vector<uint8_t> payload(16, 0);
    const uint64_t seq = ++st->control_seq;
    for (int i = 0; i < 8; ++i) {
        payload[static_cast<size_t>(i)] = static_cast<uint8_t>((seq >> (56 - i * 8)) & 0xff);
        payload[8 + static_cast<size_t>(i)] =
            static_cast<uint8_t>((static_cast<uint64_t>(now_ns) >> (56 - i * 8)) & 0xff);
    }
    auto r = st->control.send(st->session_id, st->peer_control.host,
                              st->peer_control.port, ControlMessageType::ControlData, payload);
    if (r) st->control_data_tx.fetch_add(1);
}

void sendTelemetrySample(PeerState* st, TimestampNs now_ns) {
    if (st->peer_control.port == 0 || !st->cfg.adaptive) return;
    std::vector<uint8_t> payload(16, 0);
    const uint64_t seq = ++st->telemetry_seq;
    for (int i = 0; i < 8; ++i) {
        payload[static_cast<size_t>(i)] = static_cast<uint8_t>((seq >> (56 - i * 8)) & 0xff);
        payload[8 + static_cast<size_t>(i)] =
            static_cast<uint8_t>((static_cast<uint64_t>(now_ns) >> (56 - i * 8)) & 0xff);
    }
    auto r = st->control.send(st->session_id, st->peer_control.host,
                              st->peer_control.port, ControlMessageType::TelemetryData, payload);
    if (r) st->telemetry_tx.fetch_add(1);
}

TransportFeedback buildReceiverFeedback(PeerState* st, TimestampNs now_ns) {
    TransportFeedback fb{};
    fb.sequence = ++st->feedback_seq;
    fb.timestamp_ns = now_ns;
    const uint64_t decoded = st->frames_decoded.load();
    const uint64_t invalid = st->invalid_frames.load();
    fb.packets_received = decoded;
    fb.packets_lost = invalid;
    fb.packet_loss_rate =
        decoded > 0 ? clamp01(static_cast<double>(invalid) / static_cast<double>(decoded)) : 0.0;
    std::vector<double> values;
    {
        std::lock_guard<std::mutex> lock(st->latency_mu);
        values = st->latency_ms;
    }
    double jitter = 0.0;
    double queue_delay = 0.0;
    if (values.size() >= 2) {
        std::sort(values.begin(), values.end());
        const double p50 = percentile(values, 0.50);
        const double p95 = percentile(values, 0.95);
        jitter = std::max(0.0, p95 - p50);
        queue_delay = std::max(0.0, p95 - p50);
        st->latency_jitter_ms.store(jitter);
    }
    fb.jitter_ms = jitter;
    fb.queue_delay_ms = queue_delay;
    const double elapsed_s =
        std::chrono::duration<double>(Clock::now() - st->start_time).count();
    fb.recv_bitrate_bps = elapsed_s > 0.1
                              ? static_cast<uint64_t>(st->received_bytes.load() * 8.0 / elapsed_s)
                              : 0;
    fb.bandwidth_estimate_bps = 0;
    fb.link_available = true;
    return fb;
}

void serviceReceiverAdaptive(PeerState* st, TimestampNs now_ns) {
    if (!st->cfg.adaptive) return;
    const TimestampNs period = 200'000'000LL;
    // Echo/control plane data: receiver handles sender control pings and echoes.
    while (auto cr = st->control.receive(0)) {
        const auto& msg = cr.value();
        st->control_rx.fetch_add(1);
        if (msg.type == ControlMessageType::ControlData) {
            st->control_data_rx.fetch_add(1);
            if (st->control.send(st->session_id, msg.peer_host, msg.peer_port,
                                 ControlMessageType::ControlData, msg.payload)) {
                st->control_data_tx.fetch_add(1);
            }
        }
    }
    if (now_ns - st->last_telemetry_ns >= 100'000'000LL) {
        st->last_telemetry_ns = now_ns;
        sendTelemetrySample(st, now_ns);
    }
    if (now_ns - st->last_feedback_ns >= period) {
        st->last_feedback_ns = now_ns;
        const TransportFeedback fb = buildReceiverFeedback(st, now_ns);
        const std::vector<uint8_t> payload = encodeTransportFeedback(fb);
        auto r = st->control.send(st->session_id, st->peer_control.host, st->peer_control.port,
                                  ControlMessageType::TransportFeedback, payload);
        if (r) st->feedback_sent.fetch_add(1);
        if (st->jitter_controller) {
            const int target = st->jitter_controller->update(fb, now_ns);
            if (static_cast<uint64_t>(target) != st->jitter_latency_ms.load()) {
                if (st->jitter) {
                    g_object_set(st->jitter, "latency", static_cast<guint>(target), nullptr);
                }
                st->jitter_latency_ms.store(target);
                st->jitter_updates.fetch_add(1);
            }
        }
    }
}

void pollSenderControl(PeerState* st) {
    while (auto cr = st->control.receive(0)) {
        const auto& msg = cr.value();
        st->control_rx.fetch_add(1);
        const TimestampNs now = static_cast<TimestampNs>(nowNs());
        if (msg.type == ControlMessageType::IdrRequest) {
            auto req = lvp::decodeIdrRequest(msg.payload);
            if (!req) continue;
            st->idr_requests_received.fetch_add(1);
            const TimestampNs min_interval =
                static_cast<TimestampNs>(st->cfg.idr_min_interval_ms) * 1'000'000LL;
            if (now - st->last_force_key_ns < min_interval) {
                st->idr_requests_throttled.fetch_add(1);
                continue;
            }
            if (sendForceKeyUnit(st)) {
                st->last_force_key_ns = now;
                if (st->cfg.refresh_mode == "gdr") {
                    // In GDR mode x264enc turns force-key-unit into a GDR cycle
                    // restart (new recovery point), not an IDR.
                    st->gdr_restarts.fetch_add(1);
                    std::fprintf(stderr, "[rtp] GDR_RESTART sent (recovery point restart)\n");
                } else {
                    st->forced_keyframes.fetch_add(1);
                }
            }
        } else if (msg.type == ControlMessageType::TransportFeedback) {
            auto fb = decodeTransportFeedback(msg.payload);
            if (!fb) continue;
            st->feedback_rx.fetch_add(1);
            if (st->media_controller) {
                const MediaBudget budget =
                    st->media_controller->update(now, fb.value(), makeRadioMetrics(st->cfg));
                applyBudget(st, budget);
            }
        } else if (msg.type == ControlMessageType::ControlData) {
            st->control_data_rx.fetch_add(1);
            if (msg.payload.size() >= 16) {
                uint64_t sent_ns = 0;
                for (int i = 0; i < 8; ++i) {
                    sent_ns = (sent_ns << 8) | msg.payload[8 + static_cast<size_t>(i)];
                }
                const double rtt_ms =
                    static_cast<double>(now - static_cast<TimestampNs>(sent_ns)) / 1e6;
                if (rtt_ms >= 0.0 && rtt_ms < 60000.0) {
                    std::lock_guard<std::mutex> lock(st->rtt_mu);
                    st->control_rtt_ms.push_back(rtt_ms);
                }
            }
        } else if (msg.type == ControlMessageType::TelemetryData) {
            st->telemetry_rx.fetch_add(1);
        }
    }
}

void serviceSenderAdaptive(PeerState* st, TimestampNs now_ns) {
    if (!st->cfg.adaptive) return;
    if (now_ns - st->last_control_data_ns >= 100'000'000LL) {
        st->last_control_data_ns = now_ns;
        sendControlDataPing(st, now_ns);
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
    serviceReceiverAdaptive(st, now);
}

void serviceDtlsState(PeerState* st);

gboolean onTimer(gpointer data) {
    auto* st = static_cast<PeerState*>(data);
    if (st->stop.load()) return G_SOURCE_REMOVE;
    if (st->cfg.role == Role::Sender) {
        pollSenderControl(st);
        serviceSenderAdaptive(st, static_cast<TimestampNs>(nowNs()));
    } else {
        serviceReceiverRequests(st);
    }
    serviceDtlsState(st);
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
    const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t uv_size = y_size / 4;
    const int cell_w = std::max(1, w / 16);
    const int cell_h = std::max(1, (h / 2) / 3);
    const auto start = Clock::now();
    TimestampNs next_due_ns = 0;
    while (!st->stop.load()) {
        const int fps = std::max(1, st->target_fps.load());
        TimestampNs now_abs = static_cast<TimestampNs>(nowNs());
        if (next_due_ns == 0) next_due_ns = now_abs;
        if (now_abs < next_due_ns) {
            const TimestampNs wait_ns = next_due_ns - now_abs;
            std::this_thread::sleep_for(
                std::chrono::nanoseconds(std::min<TimestampNs>(wait_ns, 20'000'000LL)));
            if (st->stop.load()) break;
            continue;
        }
        const auto elapsed_d = std::chrono::duration<double>(Clock::now() - start).count();
        if (st->cfg.duration_s > 0 && elapsed_d >= st->cfg.duration_s) break;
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
        // Resolution-independent 48-bit pattern/magic in the top half: low 32
        // bits timestamp, high 16 bits 0xA5C3, 3 rows x 16 columns.
        const uint64_t pattern = static_cast<uint64_t>(ts_ms) |
                                 (static_cast<uint64_t>(0xA5C3u) << 32);
        for (int bit = 0; bit < 48; ++bit) {
            const int row = bit / 16;
            const int col = bit % 16;
            const uint8_t val = ((pattern >> bit) & 1u) ? 255 : 0;
            const int x0 = col * cell_w;
            const int y0 = row * cell_h;
            for (int yy = 0; yy < cell_h; ++yy) {
                std::memset(y + (y0 + yy) * w + x0, val, static_cast<size_t>(cell_w));
            }
        }
        gst_buffer_unmap(buf, &map);
        const TimestampNs pts_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        GST_BUFFER_PTS(buf) = static_cast<GstClockTime>(pts_ns);
        GST_BUFFER_DTS(buf) = GST_BUFFER_PTS(buf);
        GST_BUFFER_DURATION(buf) = static_cast<GstClockTime>(1'000'000'000LL / fps);
        GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(st->appsrc), buf);
        if (fr != GST_FLOW_OK) {
            std::fprintf(stderr, "[rtp] appsrc push failed: %d\n", static_cast<int>(fr));
            break;
        }
        writeReadyMarker(st);
        st->frames_pushed.fetch_add(1);
        next_due_ns += 1'000'000'000LL / fps;
        if (next_due_ns < now_abs) next_due_ns = now_abs + 1'000'000'000LL / fps;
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
        GstCaps* caps = gst_sample_get_caps(sample);
        if (caps) {
            GstVideoInfo new_info{};
            if (gst_video_info_from_caps(&new_info, caps)) {
                info = new_info;
                info_ok = true;
            }
        }
        if (buf && info_ok) {
            st->received_bytes.fetch_add(gst_buffer_get_size(buf));
            GstVideoFrame frame{};
            if (gst_video_frame_map(&frame, &info, buf, GST_MAP_READ)) {
                const uint8_t* y = static_cast<const uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
                const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
                const int cell_w = std::max(1, info.width / 16);
                const int cell_h = std::max(1, (info.height / 2) / 3);
                uint64_t pattern = 0;
                for (int bit = 0; bit < 48; ++bit) {
                    const int row = bit / 16;
                    const int col = bit % 16;
                    const int x0 = col * cell_w + cell_w / 4;
                    const int y0 = row * cell_h + cell_h / 4;
                    const int sw = std::max(1, cell_w / 2);
                    const int sh = std::max(1, cell_h / 2);
                    uint32_t sum = 0;
                    uint32_t count = 0;
                    for (int yy = 0; yy < sh; ++yy) {
                        for (int xx = 0; xx < sw; ++xx) {
                            sum += y[(y0 + yy) * stride + x0 + xx];
                            ++count;
                        }
                    }
                    if (count > 0 && sum > count * 127u) pattern |= (1ULL << bit);
                }
                const uint32_t ts_ms = static_cast<uint32_t>(pattern & 0xFFFFFFFFULL);
                const uint16_t magic = static_cast<uint16_t>((pattern >> 32) & 0xFFFFULL);
                if (magic == 0xA5C3u) {
                    st->valid_frames.fetch_add(1);
                    uint64_t err_sum = 0;
                    uint64_t count = 0;
                    for (int yy = info.height / 2; yy < info.height; ++yy) {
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

std::string controlRttJson(PeerState* st) {
    std::vector<double> values;
    {
        std::lock_guard<std::mutex> lock(st->rtt_mu);
        values = st->control_rtt_ms;
    }
    double sum = 0.0;
    for (double v : values) sum += v;
    const double avg = values.empty() ? 0.0 : sum / static_cast<double>(values.size());
    std::ostringstream os;
    os.precision(2);
    os << std::fixed;
    os << "\"control_rtt_samples\":" << values.size() << ","
       << "\"control_rtt_ms_avg\":" << avg << ","
       << "\"control_rtt_ms_p95\":" << percentile(values, 0.95);
    return os.str();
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
        "  [--gdr-period-frames N] [--duration-s N] [--latency-ms N] [--refresh-mode idr|gdr]\n"
        "  [--adaptive] [--min/max-bitrate-kbps N] [--min/max-fps N] [--min/max-width N]\n"
        "  [--min/max-height N] [--gdr-min/max-period-frames N] [--no-adaptive-jitter]\n"
        "  [--radio-snr-db X] [--radio-rssi-dbm X] [--radio-loss F] [--radio-rtt-ms X]\n"
        "  [--radio-queue-delay-ms X] [--radio-bandwidth-kbps N]\n"
        "  [--dtls-srtp] [--dtls-local-port N] [--dtls-peer-host H] [--dtls-peer-port N]\n"
        "  [--dtls-cert PATH] [--expected-peer-fingerprint FP] [--dtls-connection-id ID]\n"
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
        } else if (arg == "--gdr-period-frames") {
            const char* v = next();
            if (!v) return false;
            cfg.gdr_period_frames = std::atoi(v);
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
        } else if (arg == "--adaptive") {
            cfg.adaptive = true;
        } else if (arg == "--min-bitrate-kbps") {
            const char* v = next();
            if (!v) return false;
            cfg.min_bitrate_kbps = std::atoi(v);
        } else if (arg == "--max-bitrate-kbps") {
            const char* v = next();
            if (!v) return false;
            cfg.max_bitrate_kbps = std::atoi(v);
        } else if (arg == "--min-fps") {
            const char* v = next();
            if (!v) return false;
            cfg.min_fps = std::atoi(v);
        } else if (arg == "--max-fps") {
            const char* v = next();
            if (!v) return false;
            cfg.max_fps = std::atoi(v);
        } else if (arg == "--min-width") {
            const char* v = next();
            if (!v) return false;
            cfg.min_width = std::atoi(v);
        } else if (arg == "--min-height") {
            const char* v = next();
            if (!v) return false;
            cfg.min_height = std::atoi(v);
        } else if (arg == "--max-width") {
            const char* v = next();
            if (!v) return false;
            cfg.max_width = std::atoi(v);
        } else if (arg == "--max-height") {
            const char* v = next();
            if (!v) return false;
            cfg.max_height = std::atoi(v);
        } else if (arg == "--gdr-min-period-frames") {
            const char* v = next();
            if (!v) return false;
            cfg.gdr_min_period_frames = std::atoi(v);
        } else if (arg == "--gdr-max-period-frames") {
            const char* v = next();
            if (!v) return false;
            cfg.gdr_max_period_frames = std::atoi(v);
        } else if (arg == "--no-adaptive-jitter") {
            cfg.adaptive_jitter = false;
        } else if (arg == "--radio-snr-db") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_snr_db = std::atof(v);
        } else if (arg == "--radio-rssi-dbm") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_rssi_dbm = std::atof(v);
        } else if (arg == "--radio-loss") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_loss = std::atof(v);
        } else if (arg == "--radio-rtt-ms") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_rtt_ms = std::atof(v);
        } else if (arg == "--radio-queue-delay-ms") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_queue_delay_ms = std::atof(v);
        } else if (arg == "--radio-bandwidth-kbps") {
            const char* v = next();
            if (!v) return false;
            cfg.radio_bandwidth_kbps = std::atoi(v);
        } else if (arg == "--dtls-srtp") {
            cfg.dtls_srtp = true;
        } else if (arg == "--dtls-local-port") {
            const char* v = next();
            if (!v) return false;
            cfg.dtls_local_port = std::atoi(v);
        } else if (arg == "--dtls-peer-host") {
            const char* v = next();
            if (!v) return false;
            cfg.dtls_peer_host = v;
        } else if (arg == "--dtls-peer-port") {
            const char* v = next();
            if (!v) return false;
            cfg.dtls_peer_port = std::atoi(v);
        } else if (arg == "--dtls-cert") {
            const char* v = next();
            if (!v) return false;
            cfg.dtls_cert_path = v;
        } else if (arg == "--expected-peer-fingerprint") {
            const char* v = next();
            if (!v) return false;
            cfg.expected_peer_fingerprint = v;
        } else if (arg == "--dtls-connection-id") {
            const char* v = next();
            if (!v) return false;
            cfg.dtls_connection_id = v;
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

GstPadProbeReturn pacerPadProbe(GstPad*, GstPadProbeInfo* info, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf || !st->pacer) return GST_PAD_PROBE_OK;
    const size_t bytes = gst_buffer_get_size(buf);
    const TimestampNs now = static_cast<TimestampNs>(nowNs());
    const uint64_t wait_ns = st->pacer->waitTimeNs(bytes, now);
    if (wait_ns > 0) {
        const uint64_t capped = std::min<uint64_t>(wait_ns, 20'000'000ULL);
        g_usleep(static_cast<gulong>(capped / 1000));
        st->pacer_delays.fetch_add(1);
    }
    st->pacer->consume(bytes, static_cast<TimestampNs>(nowNs()));
    return GST_PAD_PROBE_OK;
}

int effectiveGdrPeriod(const Config& cfg) {
    if (cfg.refresh_mode != "gdr") return 0;
    return cfg.gdr_period_frames > 0 ? cfg.gdr_period_frames : cfg.key_int_max;
}

void setupSenderPipeline(PeerState* st) {
    const int key_int_max =
        st->cfg.refresh_mode == "gdr" ? effectiveGdrPeriod(st->cfg) : st->cfg.key_int_max;
    std::ostringstream desc;
    desc << "appsrc name=vsrc is-live=true format=time ! "
         << "videoscale name=vdscale ! capsfilter name=rescfg caps=video/x-raw,format=I420,width="
         << st->cfg.width << ",height=" << st->cfg.height << " ! "
         << "x264enc name=enc tune=zerolatency speed-preset=ultrafast key-int-max="
         << key_int_max << " bitrate=" << st->cfg.bitrate_kbps << " ! "
         << "h264parse config-interval=-1 ! rtph264pay name=pay config-interval=-1 pt=96 ! "
         << "udpsink name=rtpsink host=" << st->cfg.rtp_host << " port=" << st->cfg.rtp_port
         << " qos-dscp=34 sync=false async=false";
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
    st->rescaps = gst_bin_get_by_name(GST_BIN(st->pipeline), "rescfg");
    st->target_fps.store(st->cfg.fps > 0 ? st->cfg.fps : 30);
    st->target_width.store(st->cfg.width);
    st->target_height.store(st->cfg.height);
    if (st->cfg.adaptive) {
        st->pacer = std::make_unique<TokenBucketPacer>(
            static_cast<uint32_t>(std::max(1, st->cfg.bitrate_kbps)) * 1000u);
        GstElement* pay = gst_bin_get_by_name(GST_BIN(st->pipeline), "pay");
        if (pay) {
            GstPad* src = gst_element_get_static_pad(pay, "src");
            if (src) {
                gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, pacerPadProbe, st, nullptr);
                gst_object_unref(src);
            }
            gst_object_unref(pay);
        }
    }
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
            std::fprintf(stderr,
                         "[rtp] encoder refresh-mode=gdr intra-refresh=true "
                         "gdr-period-frames=%d\n",
                         key_int_max);
        } else {
            std::fprintf(stderr, "[rtp] encoder refresh-mode=idr key-int-max=%d\n",
                         st->cfg.key_int_max);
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
    st->jitter = jitter;
    st->jitter_latency_ms.store(st->cfg.latency_ms);
    if (st->cfg.adaptive && st->cfg.adaptive_jitter) {
        JitterBufferConfig jcfg{};
        jcfg.initial_ms = st->cfg.latency_ms;
        jcfg.min_ms = std::min(40, st->cfg.latency_ms);
        jcfg.max_ms = 400;
        st->jitter_controller = std::make_unique<AdaptiveJitterBuffer>(
            jcfg, static_cast<TimestampNs>(nowNs()));
    }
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

bool linkSrcToRequest(GstElement* src, GstElement* dst, const char* req_pad) {
    GstPad* sp = gst_element_get_static_pad(src, "src");
    if (!sp) return false;
    GstPad* dp = gst_element_request_pad_simple(dst, req_pad);
    if (!dp) {
        gst_object_unref(sp);
        return false;
    }
    const GstPadLinkReturn r = gst_pad_link(sp, dp);
    gst_object_unref(sp);
    gst_object_unref(dp);
    return r == GST_PAD_LINK_OK;
}

bool linkStatic(GstElement* src, GstElement* dst) {
    GstPad* sp = gst_element_get_static_pad(src, "src");
    GstPad* dp = gst_element_get_static_pad(dst, "sink");
    if (!sp || !dp) {
        if (sp) gst_object_unref(sp);
        if (dp) gst_object_unref(dp);
        return false;
    }
    const GstPadLinkReturn r = gst_pad_link(sp, dp);
    gst_object_unref(sp);
    gst_object_unref(dp);
    return r == GST_PAD_LINK_OK;
}

bool linkNamedStatic(GstElement* src, const char* src_pad, GstElement* dst) {
    GstPad* sp = gst_element_get_static_pad(src, src_pad);
    GstPad* dp = gst_element_get_static_pad(dst, "sink");
    if (!sp || !dp) {
        if (sp) gst_object_unref(sp);
        if (dp) gst_object_unref(dp);
        return false;
    }
    const GstPadLinkReturn r = gst_pad_link(sp, dp);
    gst_object_unref(sp);
    gst_object_unref(dp);
    return r == GST_PAD_LINK_OK;
}

void computeOwnFingerprint(PeerState* st) {
    if (!st->cfg.dtls_srtp || st->own_fingerprint.size() > 0) return;
    if (!st->dtls_dec) return;
    gchar* pem = nullptr;
    g_object_get(st->dtls_dec, "pem", &pem, nullptr);
    if (pem) {
        auto id = certificateIdentityFromPem(pem);
        if (id) st->own_fingerprint = id.value().fingerprint_sha256;
        g_free(pem);
    }
}

void setupSenderPipelineSecure(PeerState* st) {
    const int key_int_max =
        st->cfg.refresh_mode == "gdr" ? effectiveGdrPeriod(st->cfg) : st->cfg.key_int_max;
    st->pipeline = gst_pipeline_new("secure-sender");
    GstElement* appsrc = gst_element_factory_make("appsrc", "vsrc");
    GstElement* scale = gst_element_factory_make("videoscale", "vdscale");
    GstElement* rescfg = gst_element_factory_make("capsfilter", "rescfg");
    GstElement* enc = gst_element_factory_make("x264enc", "enc");
    GstElement* parse = gst_element_factory_make("h264parse", "parse");
    GstElement* pay = gst_element_factory_make("rtph264pay", "pay");
    GstElement* dtlse = gst_element_factory_make("dtlssrtpenc", "dtlse");
    GstElement* dtlsd = gst_element_factory_make("dtlssrtpdec", "dtlsd_in");
    GstElement* rtpsink = gst_element_factory_make("udpsink", "rtpsink");
    GstElement* udpin = gst_element_factory_make("udpsrc", "dtlsin");
    GstElement* fake1 = gst_element_factory_make("fakesink", "f1");
    GstElement* fake2 = gst_element_factory_make("fakesink", "f2");
    if (!st->pipeline || !appsrc || !scale || !rescfg || !enc || !parse || !pay || !dtlse ||
        !dtlsd || !rtpsink || !udpin || !fake1 || !fake2) {
        std::fprintf(stderr, "[rtp] secure sender elements missing (dtlssrtp plugin?)\n");
        return;
    }
    GstCaps* rescaps = gst_caps_new_simple(
        "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, st->cfg.width,
        "height", G_TYPE_INT, st->cfg.height, nullptr);
    g_object_set(rescfg, "caps", rescaps, nullptr);
    gst_caps_unref(rescaps);
    GstCaps* raw = gst_caps_new_simple(
        "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, st->cfg.width,
        "height", G_TYPE_INT, st->cfg.height, "framerate", GST_TYPE_FRACTION, st->cfg.fps, 1,
        nullptr);
    g_object_set(appsrc, "caps", raw, "is-live", TRUE, "format", GST_FORMAT_TIME,
                 "do-timestamp", FALSE, nullptr);
    gst_caps_unref(raw);
    gst_util_set_object_arg(G_OBJECT(enc), "tune", "zerolatency");
    gst_util_set_object_arg(G_OBJECT(enc), "speed-preset", "ultrafast");
    g_object_set(enc, "key-int-max", key_int_max, "bitrate", st->cfg.bitrate_kbps, nullptr);
    if (st->cfg.refresh_mode == "gdr") {
        g_object_set(enc, "intra-refresh", TRUE, nullptr);
        std::fprintf(stderr, "[rtp] encoder refresh-mode=gdr intra-refresh=true (DTLS-SRTP)\n");
    }
    g_object_set(parse, "config-interval", -1, nullptr);
    g_object_set(pay, "pt", 96, "config-interval", -1, nullptr);
    g_object_set(dtlse, "is-client", TRUE, "connection-id",
                 st->dtls_connection_id.c_str(), nullptr);
    g_object_set(dtlsd, "connection-id", st->dtls_connection_id.c_str(), nullptr);
    if (!st->dtls_pem.empty()) g_object_set(dtlsd, "pem", st->dtls_pem.c_str(), nullptr);
    g_object_set(rtpsink, "host", st->cfg.rtp_host.c_str(), "port", st->cfg.rtp_port,
                 "qos-dscp", 34, "sync", FALSE, "async", FALSE, nullptr);
    g_object_set(udpin, "port", st->cfg.dtls_local_port, nullptr);
    g_object_set(fake1, "sync", FALSE, "async", FALSE, nullptr);
    g_object_set(fake2, "sync", FALSE, "async", FALSE, nullptr);
    gst_bin_add_many(GST_BIN(st->pipeline), appsrc, scale, rescfg, enc, parse, pay, dtlse, dtlsd,
                     rtpsink, udpin, fake1, fake2, nullptr);
    if (!gst_element_link_many(appsrc, scale, rescfg, enc, parse, pay, nullptr) ||
        !linkSrcToRequest(pay, dtlse, "rtp_sink_0") || !linkStatic(dtlse, rtpsink) ||
        !linkStatic(udpin, dtlsd) || !linkNamedStatic(dtlsd, "rtp_src", fake1) ||
        !linkNamedStatic(dtlsd, "rtcp_src", fake2)) {
        std::fprintf(stderr, "[rtp] failed to link secure sender chain\n");
        return;
    }
    st->appsrc = appsrc;
    st->encoder = enc;
    st->rescaps = rescfg;
    st->dtls_enc = dtlse;
    st->dtls_dec = dtlsd;
    st->target_fps.store(st->cfg.fps > 0 ? st->cfg.fps : 30);
    st->target_width.store(st->cfg.width);
    st->target_height.store(st->cfg.height);
    attachEncoderProbe(st);
    if (st->cfg.adaptive) {
        st->pacer = std::make_unique<TokenBucketPacer>(
            static_cast<uint32_t>(std::max(1, st->cfg.bitrate_kbps)) * 1000u);
        GstPad* psrc = gst_element_get_static_pad(pay, "src");
        if (psrc) {
            gst_pad_add_probe(psrc, GST_PAD_PROBE_TYPE_BUFFER, pacerPadProbe, st, nullptr);
            gst_object_unref(psrc);
        }
    }
    computeOwnFingerprint(st);
}

void setupReceiverPipelineSecure(PeerState* st) {
    st->pipeline = gst_pipeline_new("secure-receiver");
    GstElement* udpsrc = gst_element_factory_make("udpsrc", "rtpsrc");
    GstElement* dtlsd = gst_element_factory_make("dtlssrtpdec", "dtlsd");
    GstElement* rtpcap = gst_element_factory_make("capsfilter", "rtpcap");
    GstElement* jitter = gst_element_factory_make("rtpjitterbuffer", "jitter");
    GstElement* depay = gst_element_factory_make("rtph264depay", "depay");
    GstElement* parse = gst_element_factory_make("h264parse", "parse");
    GstElement* dec = gst_element_factory_make("avdec_h264", "dec");
    GstElement* conv = gst_element_factory_make("videoconvert", "conv");
    GstElement* capsf = gst_element_factory_make("capsfilter", "capsf");
    st->appsink = gst_element_factory_make("appsink", "vsink");
    GstElement* rtcp_sink = gst_element_factory_make("fakesink", "rtcp_sink");
    GstElement* dtlse = gst_element_factory_make("dtlssrtpenc", "dtlse_out");
    GstElement* reply_sink = gst_element_factory_make("udpsink", "dtls_reply");
    if (!st->pipeline || !udpsrc || !dtlsd || !rtpcap || !jitter || !depay || !parse || !dec ||
        !conv || !capsf || !st->appsink || !rtcp_sink || !dtlse || !reply_sink) {
        std::fprintf(stderr, "[rtp] secure receiver elements missing (dtlssrtp plugin?)\n");
        return;
    }
    GstCaps* rtp_caps = gst_caps_from_string(
        "application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000");
    g_object_set(rtpcap, "caps", rtp_caps, nullptr);
    gst_caps_unref(rtp_caps);
    GstCaps* i420 = gst_caps_from_string("video/x-raw,format=I420");
    g_object_set(capsf, "caps", i420, nullptr);
    gst_caps_unref(i420);
    g_object_set(udpsrc, "port", st->cfg.rtp_port, nullptr);
    g_object_set(dtlsd, "connection-id", st->dtls_connection_id.c_str(), nullptr);
    if (!st->dtls_pem.empty()) g_object_set(dtlsd, "pem", st->dtls_pem.c_str(), nullptr);
    g_object_set(dtlse, "is-client", FALSE, "connection-id", st->dtls_connection_id.c_str(),
                 nullptr);
    g_object_set(reply_sink, "host", st->cfg.dtls_peer_host.c_str(), "port",
                 st->cfg.dtls_peer_port, "sync", FALSE, "async", FALSE, nullptr);
    g_object_set(jitter, "latency", static_cast<guint>(st->cfg.latency_ms), "do-retransmission",
                 FALSE, nullptr);
    g_object_set(rtcp_sink, "sync", FALSE, "async", FALSE, nullptr);
    g_object_set(st->appsink, "emit-signals", FALSE, "sync", FALSE, "max-buffers", 8, "drop", TRUE,
                 nullptr);
    gst_bin_add_many(GST_BIN(st->pipeline), udpsrc, dtlsd, rtpcap, jitter, depay, parse, dec, conv,
                     capsf, st->appsink, rtcp_sink, dtlse, reply_sink, nullptr);
    if (!linkStatic(udpsrc, dtlsd) || !linkStatic(dtlse, reply_sink) ||
        !linkNamedStatic(dtlsd, "rtcp_src", rtcp_sink)) {
        std::fprintf(stderr, "[rtp] failed to link secure receiver DTLS pads\n");
        return;
    }
    GstPad* rtp_src = gst_element_get_static_pad(dtlsd, "rtp_src");
    GstPad* cap_sink = gst_element_get_static_pad(rtpcap, "sink");
    if (!rtp_src || !cap_sink || gst_pad_link(rtp_src, cap_sink) != GST_PAD_LINK_OK) {
        if (rtp_src) gst_object_unref(rtp_src);
        if (cap_sink) gst_object_unref(cap_sink);
        std::fprintf(stderr, "[rtp] failed to link dtls rtp_src\n");
        return;
    }
    gst_object_unref(rtp_src);
    gst_object_unref(cap_sink);
    if (!gst_element_link_many(rtpcap, jitter, depay, parse, dec, conv, capsf, st->appsink,
                               nullptr)) {
        std::fprintf(stderr, "[rtp] failed to link secure receiver media chain\n");
        return;
    }
    st->jitter = jitter;
    st->jitter_latency_ms.store(st->cfg.latency_ms);
    if (st->cfg.adaptive && st->cfg.adaptive_jitter) {
        JitterBufferConfig jcfg{};
        jcfg.initial_ms = st->cfg.latency_ms;
        jcfg.min_ms = std::min(40, st->cfg.latency_ms);
        jcfg.max_ms = 400;
        st->jitter_controller = std::make_unique<AdaptiveJitterBuffer>(
            jcfg, static_cast<TimestampNs>(nowNs()));
    }
    st->dtls_dec = dtlsd;
    st->dtls_enc = dtlse;
    computeOwnFingerprint(st);
}

void serviceDtlsState(PeerState* st) {
    if (!st->cfg.dtls_srtp || !st->dtls_dec) return;
    gint state = 0;
    g_object_get(st->dtls_dec, "connection-state", &state, nullptr);
    st->dtls_state.store(state);
    if (state == 4 && !st->dtls_connected.load()) {
        st->dtls_connected.store(true);
        gchar* peer_pem = nullptr;
        g_object_get(st->dtls_dec, "peer-pem", &peer_pem, nullptr);
        if (peer_pem) {
            auto id = certificateIdentityFromPem(peer_pem);
            if (id) st->remote_fingerprint = id.value().fingerprint_sha256;
            g_free(peer_pem);
        }
        const bool need_verify = !st->cfg.expected_peer_fingerprint.empty();
        if (need_verify) {
            const bool ok =
                fingerprintMatches(st->cfg.expected_peer_fingerprint, st->remote_fingerprint);
            st->identity_verified.store(ok);
            st->identity_failed.store(!ok);
            st->identity_checked = true;
            if (ok) {
                std::fprintf(stderr, "[dtls] connected, peer identity verified: %s\n",
                             st->remote_fingerprint.c_str());
            } else {
                std::fprintf(stderr, "[dtls] identity mismatch: expected=%s actual=%s\n",
                             st->cfg.expected_peer_fingerprint.c_str(),
                             st->remote_fingerprint.c_str());
                st->stop.store(true);
                if (st->loop) g_main_loop_quit(st->loop);
            }
        } else {
            std::fprintf(stderr, "[dtls] connected, peer fingerprint=%s (not verified: no expected)\n",
                         st->remote_fingerprint.c_str());
        }
    } else if (state == 2 && !st->dtls_connected.load()) {
        st->dtls_failed.store(true);
        std::fprintf(stderr, "[dtls] connection failed\n");
        st->stop.store(true);
        if (st->loop) g_main_loop_quit(st->loop);
    }
}

std::string securityJson(PeerState* st, bool secure) {
    std::ostringstream os;
    os << "\"secure\":" << (secure ? "true" : "false") << ","
       << "\"dtls_connected\":" << (st->dtls_connected.load() ? "true" : "false") << ","
       << "\"identity_verified\":" << (st->identity_verified.load() ? "true" : "false") << ","
       << "\"identity_failed\":" << (st->identity_failed.load() ? "true" : "false") << ","
       << "\"dtls_state\":" << st->dtls_state.load() << ","
       << "\"own_fingerprint\":\"" << st->own_fingerprint << "\","
       << "\"remote_fingerprint\":\"" << st->remote_fingerprint << "\"";
    return os.str();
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
    if (cfg.dtls_srtp) {
        if (cfg.role == Role::Sender && cfg.dtls_local_port <= 0) {
            std::fprintf(stderr, "sender --dtls-srtp requires --dtls-local-port\n");
            return 2;
        }
        if (cfg.role == Role::Receiver && cfg.dtls_peer_port <= 0) {
            std::fprintf(stderr, "receiver --dtls-srtp requires --dtls-peer-port\n");
            return 2;
        }
        st.dtls_connection_id =
            cfg.dtls_connection_id.empty() ? cfg.session_name : cfg.dtls_connection_id;
        if (!cfg.dtls_cert_path.empty()) {
            auto id = loadCertificateIdentityFile(cfg.dtls_cert_path);
            if (!id) {
                std::fprintf(stderr, "dtls cert load failed: %s\n", id.error().message.c_str());
                return 2;
            }
            st.dtls_pem = id.value().pem;
            st.own_fingerprint = id.value().fingerprint_sha256;
            std::fprintf(stderr, "[dtls] identity certificate loaded: %s\n",
                         st.own_fingerprint.c_str());
        }
    }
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
    (void)st.qos_mapper.apply(TrafficClass::Control, st.control.socketFd());

    if (cfg.role == Role::Sender && cfg.adaptive) {
        MediaControllerConfig mc{};
        mc.min_bitrate_bps = static_cast<uint32_t>(std::max(1, cfg.min_bitrate_kbps)) * 1000u;
        mc.max_bitrate_bps = static_cast<uint32_t>(std::max(1, cfg.max_bitrate_kbps)) * 1000u;
        mc.initial_bitrate_bps =
            static_cast<uint32_t>(std::max(1, cfg.bitrate_kbps)) * 1000u;
        mc.min_width = std::max(2, cfg.min_width);
        mc.min_height = std::max(2, cfg.min_height);
        mc.max_width = std::max(mc.min_width, cfg.max_width);
        mc.max_height = std::max(mc.min_height, cfg.max_height);
        mc.initial_width = cfg.width;
        mc.initial_height = cfg.height;
        mc.min_fps = std::max(1, cfg.min_fps);
        mc.max_fps = std::max(mc.min_fps, cfg.max_fps);
        mc.initial_fps = cfg.fps;
        mc.enable_gdr = cfg.refresh_mode == "gdr";
        mc.gdr_min_period_frames = std::max(1, cfg.gdr_min_period_frames);
        mc.gdr_max_period_frames =
            std::max(mc.gdr_min_period_frames, cfg.gdr_max_period_frames);
        mc.initial_gdr_period_frames =
            std::max(mc.gdr_min_period_frames,
                     std::min(mc.gdr_max_period_frames, effectiveGdrPeriod(cfg) > 0
                                                           ? effectiveGdrPeriod(cfg)
                                                           : cfg.key_int_max));
        st.media_controller =
            std::make_unique<MediaController>(mc, static_cast<TimestampNs>(nowNs()));
    }

    if (cfg.role == Role::Sender) {
        if (cfg.dtls_srtp) {
            setupSenderPipelineSecure(&st);
        } else {
            setupSenderPipeline(&st);
        }
    } else {
        if (cfg.dtls_srtp) {
            setupReceiverPipelineSecure(&st);
        } else {
            setupReceiverPipeline(&st);
        }
    }
    if (!st.pipeline) {
        std::fprintf(stderr, "[rtp] pipeline setup failed\n");
        return 1;
    }
    if (cfg.role == Role::Sender && st.media_controller) {
        applyBudget(&st, st.media_controller->current());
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
            "\"idr_frames\":%llu,\"recovery_point_frames\":%llu,\"gdr_cycles\":%llu,"
            "\"gdr_restarts\":%llu,\"forced_keyframes\":%llu,"
            "\"idr_requests_received\":%llu,\"idr_requests_throttled\":%llu,"
            "\"control_rx\":%llu,\"refresh_mode\":\"%s\",\"key_int_max\":%d,"
            "\"gdr_period_frames\":%d,%s"
            "\"adaptive\":%s,\"feedback_rx\":%llu,\"feedback_sent\":%llu,"
            "\"budget_changes\":%llu,\"budget_reason\":\"%s\",\"budget_bitrate_bps\":%u,"
            "\"budget_fps\":%d,\"budget_width\":%d,\"budget_height\":%d,"
            "\"budget_gdr_period_frames\":%d,\"budget_fec_percentage\":%d,"
            "\"bitrate_applies\":%llu,\"resolution_applies\":%llu,\"pacer_delays\":%llu,"
            "\"idr_fallback_requests\":%llu,\"control_data_tx\":%llu,"
            "\"control_data_rx\":%llu,\"telemetry_tx\":%llu,\"telemetry_rx\":%llu,"
            "\"qos_dscp_control\":%d,\"qos_dscp_video\":34,%s,%s,\"elapsed_s\":%.2f}\n",
            static_cast<unsigned long long>(st.frames_pushed.load()),
            static_cast<unsigned long long>(st.encoded_frames.load()),
            static_cast<unsigned long long>(st.idr_frames.load()),
            static_cast<unsigned long long>(st.recovery_point_frames.load()),
            static_cast<unsigned long long>(st.gdr_cycles.load()),
            static_cast<unsigned long long>(st.gdr_restarts.load()),
            static_cast<unsigned long long>(st.forced_keyframes.load()),
            static_cast<unsigned long long>(st.idr_requests_received.load()),
            static_cast<unsigned long long>(st.idr_requests_throttled.load()),
            static_cast<unsigned long long>(st.control_rx.load()),
            cfg.refresh_mode.c_str(), cfg.key_int_max, effectiveGdrPeriod(cfg),
            frameBytesJson(&st).c_str(), cfg.adaptive ? "true" : "false",
            static_cast<unsigned long long>(st.feedback_rx.load()),
            static_cast<unsigned long long>(st.feedback_sent.load()),
            static_cast<unsigned long long>(st.budget_changes.load()),
            st.budget_reason.c_str(), st.budget_bitrate_bps.load(), st.budget_fps.load(),
            st.budget_width.load(), st.budget_height.load(), st.budget_gdr_period.load(),
            st.budget_fec_percentage.load(),
            static_cast<unsigned long long>(st.bitrate_applies.load()),
            static_cast<unsigned long long>(st.resolution_applies.load()),
            static_cast<unsigned long long>(st.pacer_delays.load()),
            static_cast<unsigned long long>(st.idr_fallback_requests.load()),
            static_cast<unsigned long long>(st.control_data_tx.load()),
            static_cast<unsigned long long>(st.control_data_rx.load()),
            static_cast<unsigned long long>(st.telemetry_tx.load()),
            static_cast<unsigned long long>(st.telemetry_rx.load()),
            st.qos_mapper.policy(TrafficClass::Control).dscp, controlRttJson(&st).c_str(),
            securityJson(&st, cfg.dtls_srtp).c_str(), elapsed);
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
            "\"qoe_idr_requests\":%llu,\"first_frame_ms\":%.2f,%s,"
            "\"adaptive\":%s,\"feedback_sent\":%llu,\"jitter_latency_ms\":%llu,"
            "\"jitter_updates\":%llu,\"control_data_rx\":%llu,\"control_data_tx\":%llu,"
            "\"telemetry_tx\":%llu,\"telemetry_rx\":%llu,\"qos_dscp_control\":%d,"
            "%s,\"elapsed_s\":%.2f}\n",
            static_cast<unsigned long long>(decoded), static_cast<unsigned long long>(valid),
            static_cast<unsigned long long>(invalid), valid_ratio,
            static_cast<unsigned long long>(clean), clean_ratio, bg_mae_avg,
            static_cast<unsigned long long>(st.idr_requests_sent.load()),
            static_cast<unsigned long long>(st.manual_keyframe_requests.load()),
            static_cast<unsigned long long>(st.qoe_idr_requests.load()), first_frame_ms,
            latencyJson(&st).c_str(), cfg.adaptive ? "true" : "false",
            static_cast<unsigned long long>(st.feedback_sent.load()),
            static_cast<unsigned long long>(st.jitter_latency_ms.load()),
            static_cast<unsigned long long>(st.jitter_updates.load()),
            static_cast<unsigned long long>(st.control_data_rx.load()),
            static_cast<unsigned long long>(st.control_data_tx.load()),
            static_cast<unsigned long long>(st.telemetry_tx.load()),
            static_cast<unsigned long long>(st.telemetry_rx.load()),
            st.qos_mapper.policy(TrafficClass::Control).dscp,
            securityJson(&st, cfg.dtls_srtp).c_str(), elapsed);
    }
    std::fflush(stdout);
    if (cfg.dtls_srtp &&
        (st.dtls_failed.load() || st.identity_failed.load() || !st.dtls_connected.load())) {
        return 3;
    }
    return 0;
}
