// LVP WebRTC native peer (Phase 0/1 prototype).
// One binary provides both ends: --role sender offers H.265/H.264 video plus a
// DataChannel; --role receiver answers and decodes. Signaling is a minimal
// line-oriented TCP exchange (SDP base64 + trickle ICE candidates) so two
// processes can run on a private IP link without STUN/TURN.
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/webrtc/webrtc.h>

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
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

enum class Role { Sender, Receiver };

struct Config {
    Role role = Role::Sender;
    std::string signal_host = "127.0.0.1";
    int signal_port = 39100;
    std::string codec = "h265";
    int width = 320;
    int height = 180;
    int fps = 30;
    int bitrate_kbps = 800;
    int key_int_max = 30;
    int duration_s = 5;
    int latency_ms = 100;
    int rtp_drop_pct = 0;
    int rtp_delay_ms = 0;
    bool datachannel = true;
    bool enable_nack = true;
    bool enable_fec = true;
    int fec_percentage = 50;
    std::string connected_marker;
    std::vector<int> request_keyframes_ms;
};

std::string b64encode(const std::string& in) {
    gchar* enc = g_base64_encode(reinterpret_cast<const guchar*>(in.data()), in.size());
    std::string out(enc ? enc : "");
    g_free(enc);
    return out;
}

std::string b64decode(const std::string& in) {
    gsize len = 0;
    guchar* dec = g_base64_decode(in.c_str(), &len);
    std::string out(reinterpret_cast<const char*>(dec), len);
    g_free(dec);
    return out;
}

struct SignalLink {
    int fd = -1;
    std::mutex mu;

    bool sendLine(const std::string& line) {
        std::lock_guard<std::mutex> lock(mu);
        if (fd < 0) return false;
        const std::string data = line + "\n";
        size_t off = 0;
        while (off < data.size()) {
            ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mu);
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
        }
    }

    void close() {
        std::lock_guard<std::mutex> lock(mu);
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

bool readLine(int fd, std::string& line) {
    line.clear();
    char c = 0;
    while (true) {
        ssize_t n = ::recv(fd, &c, 1, 0);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (c == '\n') break;
        if (c != '\r') line.push_back(c);
        if (line.size() > 8 * 1024 * 1024) return false;
    }
    return true;
}

struct PeerState {
    Config cfg{};
    GMainLoop* loop = nullptr;
    GstElement* pipeline = nullptr;
    GstElement* webrtc = nullptr;
    GstElement* appsrc = nullptr;
    GstElement* appsink = nullptr;
    GstElement* depay = nullptr;
    GstElement* rtp_entry = nullptr;
    GstElement* encoder = nullptr;
    GstElement* rtpbin = nullptr;
    GstWebRTCDataChannel* dc = nullptr;
    SignalLink sig;

    std::atomic<bool> stop{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> remote_desc_set{false};
    std::atomic<bool> dc_open{false};
    std::atomic<bool> dc_ever_opened{false};
    std::atomic<bool> source_started{false};
    std::atomic<bool> sink_started{false};
    std::atomic<bool> offer_sent{false};
    std::atomic<bool> answer_sent{false};
    std::atomic<bool> answer_started{false};
    std::atomic<bool> pending_answer{false};
    std::atomic<uint64_t> frames_pushed{0};
    std::atomic<uint64_t> frames_decoded{0};
    std::atomic<uint64_t> valid_frames{0};
    std::atomic<uint64_t> clean_frames{0};
    std::atomic<uint64_t> bg_error_sum_milli{0};
    std::atomic<uint64_t> pings_sent{0};
    std::atomic<uint64_t> pings_received{0};
    std::atomic<uint64_t> pongs_received{0};
    std::atomic<uint64_t> control_messages{0};
    std::atomic<uint64_t> latency_samples{0};
    // Gate B / GDR instrumentation: RTCP feedback and encoder refresh facts.
    std::atomic<uint64_t> encoded_frames{0};
    std::atomic<uint64_t> idr_frames{0};
    std::atomic<uint64_t> force_key_events{0};
    std::atomic<uint64_t> manual_keyframe_requests{0};
    std::atomic<uint64_t> rtcp_tx_packets{0};
    std::atomic<uint64_t> rtcp_tx_pli{0};
    std::atomic<uint64_t> rtcp_tx_fir{0};
    std::atomic<uint64_t> rtcp_tx_nack{0};
    std::atomic<uint64_t> rtcp_tx_pli_streaming{0};
    std::atomic<uint64_t> rtcp_tx_fir_streaming{0};
    std::atomic<uint64_t> rtcp_rx_packets{0};
    std::atomic<uint64_t> rtcp_rx_pli{0};
    std::atomic<uint64_t> rtcp_rx_fir{0};
    std::atomic<uint64_t> rtcp_rx_nack{0};
    std::atomic<uint64_t> rtcp_rx_pli_streaming{0};
    std::atomic<uint64_t> rtcp_rx_fir_streaming{0};
    std::atomic<uint64_t> rtcp_parse_errors{0};
    std::atomic<uint64_t> rtcp_probe_pads{0};
    std::atomic<bool> sdp_nack{false};
    std::atomic<bool> sdp_rtx{false};
    std::atomic<bool> sdp_fec{false};

    std::mutex latency_mu;
    std::vector<double> latency_ms;
    std::mutex rtt_mu;
    std::vector<double> control_rtt_ms;

    std::mutex pending_mu;
    std::vector<std::pair<guint, std::string>> pending_candidates;

    std::thread signal_thread;
    std::thread source_thread;
    std::thread sink_thread;
    Clock::time_point start_time{};
    guint timer_id = 0;
    guint ping_id = 0;
    int ping_seq = 0;
};

void parseRtcpPackets(PeerState* st, const guint8* data, size_t size, bool tx) {
    size_t off = 0;
    while (off + 4 <= size) {
        if ((data[off] >> 6) != 2) {
            st->rtcp_parse_errors.fetch_add(1);
            break;
        }
        const uint8_t pt = data[off + 1];
        const uint8_t fmt = data[off] & 0x1f;
        const uint16_t length_words = static_cast<uint16_t>((data[off + 2] << 8) | data[off + 3]);
        const size_t packet_len = (static_cast<size_t>(length_words) + 1u) * 4u;
        if (packet_len < 4 || off + packet_len > size) {
            st->rtcp_parse_errors.fetch_add(1);
            break;
        }
        if (tx) {
            st->rtcp_tx_packets.fetch_add(1);
        } else {
            st->rtcp_rx_packets.fetch_add(1);
        }
        // RTPFB (205) fmt=1 is generic NACK; PSFB (206) fmt=1 PLI, fmt=4 FIR.
        if (pt == 205 && fmt == 1) {
            (tx ? st->rtcp_tx_nack : st->rtcp_rx_nack).fetch_add(1);
        } else if (pt == 206 && fmt == 1) {
            (tx ? st->rtcp_tx_pli : st->rtcp_rx_pli).fetch_add(1);
            if (tx && st->cfg.role == Role::Receiver && st->frames_decoded.load() > 0) {
                st->rtcp_tx_pli_streaming.fetch_add(1);
            }
            if (!tx && st->cfg.role == Role::Sender && st->encoded_frames.load() > 0) {
                st->rtcp_rx_pli_streaming.fetch_add(1);
            }
        } else if (pt == 206 && fmt == 4) {
            (tx ? st->rtcp_tx_fir : st->rtcp_rx_fir).fetch_add(1);
            if (tx && st->cfg.role == Role::Receiver && st->frames_decoded.load() > 0) {
                st->rtcp_tx_fir_streaming.fetch_add(1);
            }
            if (!tx && st->cfg.role == Role::Sender && st->encoded_frames.load() > 0) {
                st->rtcp_rx_fir_streaming.fetch_add(1);
            }
        }
        off += packet_len;
    }
}

GstPadProbeReturn rtcpPadProbe(GstPad* pad, GstPadProbeInfo* info, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) return GST_PAD_PROBE_OK;
    const bool tx = g_str_has_prefix(GST_PAD_NAME(pad), "send_rtcp_src");
    GstMapInfo map{};
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
        parseRtcpPackets(st, map.data, map.size, tx);
        gst_buffer_unmap(buf, &map);
    }
    return GST_PAD_PROBE_OK;
}

void attachRtcpPad(PeerState* st, GstPad* pad) {
    const char* name = GST_PAD_NAME(pad);
    if (!name) return;
    if (!g_str_has_prefix(name, "send_rtcp_src") && !g_str_has_prefix(name, "recv_rtcp_sink")) {
        return;
    }
    if (g_object_get_data(G_OBJECT(pad), "lvp-rtcp-probe")) return;
    g_object_set_data(G_OBJECT(pad), "lvp-rtcp-probe", GINT_TO_POINTER(1));
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, rtcpPadProbe, st, nullptr);
    st->rtcp_probe_pads.fetch_add(1);
    std::fprintf(stderr, "[webrtc] rtcp probe attached: %s\n", name);
}

void onRtpbinPadAdded(GstElement*, GstPad* pad, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    attachRtcpPad(st, pad);
}

void attachRtcpProbes(PeerState* st) {
    if (!st->rtpbin && st->webrtc) {
        st->rtpbin = gst_bin_get_by_name(GST_BIN(st->webrtc), "rtpbin");
        if (st->rtpbin) {
            g_signal_connect(st->rtpbin, "pad-added", G_CALLBACK(onRtpbinPadAdded), st);
            std::fprintf(stderr, "[webrtc] internal rtpbin found\n");
        }
    }
    if (!st->rtpbin) return;
    GstIterator* it = gst_element_iterate_pads(st->rtpbin);
    GValue item = G_VALUE_INIT;
    while (gst_iterator_next(it, &item) == GST_ITERATOR_OK) {
        GstPad* pad = GST_PAD(g_value_get_object(&item));
        if (pad) attachRtcpPad(st, pad);
        g_value_reset(&item);
    }
    g_value_unset(&item);
    gst_iterator_free(it);
}

bool scanEncodedHasIdr(const guint8* data, size_t size, bool h265) {
    // Encoders may emit length-prefixed AVC/HVC (default x264enc) or Annex-B.
    size_t lp_off = 0;
    bool lp_valid = size >= 4;
    bool lp_found = false;
    int lp_nals = 0;
    while (lp_valid && lp_off + 4 <= size) {
        const uint32_t len = (static_cast<uint32_t>(data[lp_off]) << 24) |
                             (static_cast<uint32_t>(data[lp_off + 1]) << 16) |
                             (static_cast<uint32_t>(data[lp_off + 2]) << 8) |
                             static_cast<uint32_t>(data[lp_off + 3]);
        if (len == 0 || lp_off + 4 + len > size) {
            lp_valid = false;
            break;
        }
        const guint8* nal = data + lp_off + 4;
        if (!h265) {
            if ((nal[0] & 0x1f) == 5) lp_found = true;
        } else if (len >= 2) {
            const guint8 t = (nal[0] >> 1) & 0x3f;
            if (t == 19 || t == 20) lp_found = true;
        }
        ++lp_nals;
        lp_off += 4 + len;
    }
    if (lp_valid && lp_nals > 0 && lp_off == size) return lp_found;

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
        if (!h265) {
            const uint8_t nal_type = data[start] & 0x1f;
            if (nal_type == 5) return true;  // H.264 IDR slice
        } else {
            if (start + 1 >= size) break;
            const uint8_t nal_type = (data[start] >> 1) & 0x3f;
            if (nal_type == 19 || nal_type == 20) return true;  // H.265 IDR_W_RADL / IDR_N_LP
        }
        i = start;
    }
    return false;
}

GstPadProbeReturn encoderSrcProbe(GstPad*, GstPadProbeInfo* info, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) return GST_PAD_PROBE_OK;
    st->encoded_frames.fetch_add(1);
    GstMapInfo map{};
    if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
        if (scanEncodedHasIdr(map.data, map.size, st->cfg.codec != "h264")) {
            st->idr_frames.fetch_add(1);
        }
        gst_buffer_unmap(buf, &map);
    }
    return GST_PAD_PROBE_OK;
}

GstPadProbeReturn encoderSinkEventProbe(GstPad*, GstPadProbeInfo* info, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
    if (!event) return GST_PAD_PROBE_OK;
    if (GST_EVENT_TYPE(event) == GST_EVENT_CUSTOM_UPSTREAM) {
        const GstStructure* s = gst_event_get_structure(event);
        if (s && g_strcmp0(gst_structure_get_name(s), "GstForceKeyUnit") == 0) {
            st->force_key_events.fetch_add(1);
        } else if (s && std::getenv("LVP_GATEB_DEBUG")) {
            std::fprintf(stderr, "[webrtc] upstream custom event: %s\n", gst_structure_get_name(s));
        }
    } else if (std::getenv("LVP_GATEB_DEBUG")) {
        std::fprintf(stderr, "[webrtc] encoder sink event type: %s\n",
                     GST_EVENT_TYPE_NAME(event));
    }
    return GST_PAD_PROBE_OK;
}

void attachEncoderProbes(PeerState* st) {
    if (!st->encoder) return;
    GstPad* sink_pad = gst_element_get_static_pad(st->encoder, "sink");
    if (sink_pad) {
        gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, encoderSinkEventProbe, st,
                          nullptr);
        gst_object_unref(sink_pad);
    }
    GstPad* src_pad = gst_element_get_static_pad(st->encoder, "src");
    if (src_pad) {
        gst_pad_add_probe(src_pad, GST_PAD_PROBE_TYPE_BUFFER, encoderSrcProbe, st, nullptr);
        gst_object_unref(src_pad);
    }
}

gboolean onManualKeyframeRequest(gpointer data) {
    auto* st = static_cast<PeerState*>(data);
    if (st->stop.load() || !st->appsink) return G_SOURCE_REMOVE;
    GstStructure* s =
        gst_structure_new("GstForceKeyUnit", "running-time", G_TYPE_UINT64, 0ULL, "all-headers",
                          G_TYPE_BOOLEAN, TRUE, nullptr);
    GstEvent* event = gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM, s);
    const gboolean ok = gst_element_send_event(st->appsink, event);
    if (ok) st->manual_keyframe_requests.fetch_add(1);
    std::fprintf(stderr, "[webrtc] manual keyframe request -> %s\n", ok ? "sent" : "failed");
    return G_SOURCE_REMOVE;
}

void handleSignalLine(PeerState* st, const std::string& line);
void handleSpecialLine(PeerState* st, const std::string& line);

struct MainTask {
    PeerState* st = nullptr;
    std::string line;
};

gboolean onMainTask(gpointer data) {
    auto* task = static_cast<MainTask*>(data);
    if (task->st && !task->st->stop.load()) {
        handleSignalLine(task->st, task->line);
    }
    delete task;
    return G_SOURCE_REMOVE;
}

void scheduleLine(PeerState* st, const std::string& line) {
    auto* task = new MainTask{st, line};
    g_main_context_invoke(nullptr, onMainTask, task);
}

void flushPendingCandidates(PeerState* st) {
    std::vector<std::pair<guint, std::string>> pending;
    {
        std::lock_guard<std::mutex> lock(st->pending_mu);
        pending.swap(st->pending_candidates);
    }
    for (const auto& c : pending) {
        g_signal_emit_by_name(st->webrtc, "add-ice-candidate", c.first, c.second.c_str());
    }
}

void applyRemoteSdp(PeerState* st, const std::string& sdp_text, GstWebRTCSDPType type) {
    GstSDPMessage* sdp = nullptr;
    if (gst_sdp_message_new(&sdp) != GST_SDP_OK) {
        std::fprintf(stderr, "[webrtc] failed to allocate SDP\n");
        return;
    }
    if (gst_sdp_message_parse_buffer(reinterpret_cast<const guint8*>(sdp_text.data()),
                                     sdp_text.size(), sdp) != GST_SDP_OK) {
        std::fprintf(stderr, "[webrtc] failed to parse remote SDP\n");
        gst_sdp_message_free(sdp);
        return;
    }
    GstWebRTCSessionDescription* desc = gst_webrtc_session_description_new(type, sdp);
    g_signal_emit_by_name(st->webrtc, "set-remote-description", desc, nullptr);
    gst_webrtc_session_description_free(desc);
    st->remote_desc_set.store(true);
    flushPendingCandidates(st);
}

void createOffer(PeerState* st);
void createAnswer(PeerState* st);

void configureTransceiver(PeerState* st, GstWebRTCRTPTransceiver* transceiver) {
    if (!transceiver) return;
    if (st->cfg.enable_nack) {
        g_object_set(transceiver, "do-nack", TRUE, nullptr);
    }
    if (st->cfg.enable_fec) {
        g_object_set(transceiver, "fec-type", GST_WEBRTC_FEC_TYPE_ULP_RED, "fec-percentage",
                     static_cast<guint>(st->cfg.fec_percentage), nullptr);
    }
    std::fprintf(stderr, "[webrtc] transceiver configured nack=%d fec=%d fec_pct=%d\n",
                 st->cfg.enable_nack ? 1 : 0, st->cfg.enable_fec ? 1 : 0,
                 st->cfg.fec_percentage);
}

int configureAllTransceivers(PeerState* st) {
    int count = 0;
    for (gint i = 0; i < 4; ++i) {
        GstWebRTCRTPTransceiver* tr = nullptr;
        g_signal_emit_by_name(st->webrtc, "get-transceiver", i, &tr);
        if (!tr) break;
        configureTransceiver(st, tr);
        gst_object_unref(tr);
        ++count;
    }
    return count;
}

void noteSdpFeatures(PeerState* st, const std::string& sdp) {
    std::istringstream iss(sdp);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.find("rtcp-fb") != std::string::npos &&
            line.find("nack") != std::string::npos &&
            line.find("pli") == std::string::npos) {
            st->sdp_nack.store(true);
        }
        if (line.find("rtx") != std::string::npos) st->sdp_rtx.store(true);
        if (line.find("ulpfec") != std::string::npos || line.find("red/") != std::string::npos) {
            st->sdp_fec.store(true);
        }
    }
    if (std::getenv("LVP_DUMP_SDP")) {
        std::fprintf(stderr, "[sdp]\n%s\n[/sdp]\n", sdp.c_str());
    }
}

void onNewTransceiver(GstElement*, GstWebRTCRTPTransceiver* transceiver, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    configureTransceiver(st, transceiver);
}

void onOfferCreated(GstPromise* promise, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    const GstStructure* reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription* offer = nullptr;
    if (reply) {
        gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer, nullptr);
    }
    gst_promise_unref(promise);
    if (!offer) {
        std::fprintf(stderr, "[webrtc] create-offer failed\n");
        return;
    }
    g_signal_emit_by_name(st->webrtc, "set-local-description", offer, nullptr);
    gchar* text = gst_sdp_message_as_text(offer->sdp);
    if (text) {
        noteSdpFeatures(st, text);
        st->sig.sendLine("OFFER " + b64encode(text));
        g_free(text);
    }
    st->offer_sent.store(true);
    gst_webrtc_session_description_free(offer);
}

void onAnswerCreated(GstPromise* promise, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    const GstStructure* reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription* answer = nullptr;
    if (reply) {
        gst_structure_get(reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &answer, nullptr);
    }
    gst_promise_unref(promise);
    if (!answer) {
        std::fprintf(stderr, "[webrtc] create-answer failed\n");
        return;
    }
    g_signal_emit_by_name(st->webrtc, "set-local-description", answer, nullptr);
    gchar* text = gst_sdp_message_as_text(answer->sdp);
    if (text) {
        noteSdpFeatures(st, text);
        st->sig.sendLine("ANSWER " + b64encode(text));
        g_free(text);
    }
    st->answer_sent.store(true);
    gst_webrtc_session_description_free(answer);
}

void createOffer(PeerState* st) {
    GstPromise* promise = gst_promise_new_with_change_func(onOfferCreated, st, nullptr);
    g_signal_emit_by_name(st->webrtc, "create-offer", nullptr, promise);
}

void createAnswer(PeerState* st) {
    GstPromise* promise = gst_promise_new_with_change_func(onAnswerCreated, st, nullptr);
    g_signal_emit_by_name(st->webrtc, "create-answer", nullptr, promise);
}

void handleSignalLine(PeerState* st, const std::string& line) {
    if (line == "QUIT" || line == "PEER_CONNECTED") {
        handleSpecialLine(st, line);
        return;
    }
    if (line.rfind("OFFER ", 0) == 0) {
        if (st->cfg.role != Role::Receiver) return;
        const std::string sdp = b64decode(line.substr(6));
        applyRemoteSdp(st, sdp, GST_WEBRTC_SDP_TYPE_OFFER);
        configureAllTransceivers(st);
        if (!st->answer_started.exchange(true)) {
            createAnswer(st);
        }
        return;
    }
    if (line.rfind("ANSWER ", 0) == 0) {
        if (st->cfg.role != Role::Sender) return;
        const std::string sdp = b64decode(line.substr(7));
        applyRemoteSdp(st, sdp, GST_WEBRTC_SDP_TYPE_ANSWER);
        return;
    }
    if (line.rfind("CAND ", 0) == 0) {
        std::istringstream iss(line.substr(5));
        guint mline = 0;
        if (!(iss >> mline)) return;
        std::string candidate;
        std::getline(iss, candidate);
        if (!candidate.empty() && candidate[0] == ' ') candidate.erase(0, 1);
        if (candidate.empty()) return;
        if (st->remote_desc_set.load()) {
            g_signal_emit_by_name(st->webrtc, "add-ice-candidate", mline, candidate.c_str());
        } else {
            std::lock_guard<std::mutex> lock(st->pending_mu);
            st->pending_candidates.emplace_back(mline, candidate);
        }
        return;
    }
}

void onIceCandidate(GstElement*, guint mline_index, gchar* candidate, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    if (!candidate) return;
    st->sig.sendLine("CAND " + std::to_string(mline_index) + " " + std::string(candidate));
}

void onDcOpen(GstWebRTCDataChannel*, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    st->dc_open.store(true);
    st->dc_ever_opened.store(true);
    std::fprintf(stderr, "[webrtc] datachannel open\n");
    if (st->cfg.role == Role::Sender && st->cfg.datachannel && st->ping_id == 0) {
        st->ping_id = g_timeout_add(200, [](gpointer data) -> gboolean {
            auto* s = static_cast<PeerState*>(data);
            if (s->stop.load() || !s->dc_open.load() || !s->dc) return G_SOURCE_REMOVE;
            const int seq = ++s->ping_seq;
            const uint64_t ts = nowNs();
            gst_webrtc_data_channel_send_string(
                s->dc, ("PING " + std::to_string(seq) + " " + std::to_string(ts)).c_str());
            s->pings_sent.fetch_add(1);
            return G_SOURCE_CONTINUE;
        }, st);
    }
}

void onDcClose(GstWebRTCDataChannel*, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    st->dc_open.store(false);
    std::fprintf(stderr, "[webrtc] datachannel closed\n");
}

void onDcMessage(GstWebRTCDataChannel* dc, gchar* message, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    if (!message) return;
    const std::string msg(message);
    st->control_messages.fetch_add(1);
    if (msg.rfind("PING ", 0) == 0) {
        std::istringstream iss(msg.substr(5));
        int seq = 0;
        uint64_t orig_ns = 0;
        if (iss >> seq >> orig_ns) {
            st->pings_received.fetch_add(1);
            if (dc) {
                gst_webrtc_data_channel_send_string(
                    dc, ("PONG " + std::to_string(seq) + " " + std::to_string(orig_ns)).c_str());
            }
        }
        return;
    }
    if (msg.rfind("PONG ", 0) == 0) {
        std::istringstream iss(msg.substr(5));
        int seq = 0;
        uint64_t orig_ns = 0;
        if (iss >> seq >> orig_ns) {
            const double rtt_ms = static_cast<double>(nowNs() - orig_ns) / 1e6;
            {
                std::lock_guard<std::mutex> lock(st->rtt_mu);
                st->control_rtt_ms.push_back(rtt_ms);
            }
            st->pongs_received.fetch_add(1);
        }
    }
}

void attachDataChannel(PeerState* st, GstWebRTCDataChannel* dc) {
    if (!dc) return;
    if (st->dc) {
        g_object_unref(st->dc);
    }
    st->dc = dc;
    g_object_ref(dc);
    g_signal_connect(dc, "on-open", G_CALLBACK(onDcOpen), st);
    g_signal_connect(dc, "on-close", G_CALLBACK(onDcClose), st);
    g_signal_connect(dc, "on-message-string", G_CALLBACK(onDcMessage), st);
}

void onDataChannel(GstElement*, GstWebRTCDataChannel* dc, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    attachDataChannel(st, dc);
}

void onConnectionState(GObject* object, GParamSpec*, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstWebRTCPeerConnectionState state = GST_WEBRTC_PEER_CONNECTION_STATE_NEW;
    g_object_get(object, "connection-state", &state, nullptr);
    if (state == GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED && !st->connected.exchange(true)) {
        std::fprintf(stderr, "[webrtc] connected\n");
        if (!st->cfg.connected_marker.empty()) {
            FILE* f = std::fopen(st->cfg.connected_marker.c_str(), "w");
            if (f) {
                std::fputs("connected\n", f);
                std::fclose(f);
            }
        }
        if (st->cfg.role == Role::Receiver) {
            for (int ms : st->cfg.request_keyframes_ms) {
                g_timeout_add(static_cast<guint>(ms), onManualKeyframeRequest, st);
            }
        }
    }
}

void onPadAdded(GstElement*, GstPad* new_pad, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    GstElement* entry = st->rtp_entry ? st->rtp_entry : st->depay;
    if (!entry) return;
    GstPad* sink_pad = gst_element_get_static_pad(entry, "sink");
    if (!sink_pad) return;
    if (!gst_pad_is_linked(sink_pad)) {
        GstPadLinkReturn ret = gst_pad_link(new_pad, sink_pad);
        if (ret != GST_PAD_LINK_OK) {
            std::fprintf(stderr, "[webrtc] pad link failed: %d\n", static_cast<int>(ret));
        }
    }
    gst_object_unref(sink_pad);
}

gboolean onBusMessage(GstBus*, GstMessage* msg, gpointer user_data) {
    auto* st = static_cast<PeerState*>(user_data);
    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
            GError* err = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(msg, &err, &debug);
            std::fprintf(stderr, "[webrtc] bus error: %s%s%s\n", err ? err->message : "?",
                         debug ? " | " : "", debug ? debug : "");
            if (err) g_error_free(err);
            g_free(debug);
            st->stop.store(true);
            if (st->loop) g_main_loop_quit(st->loop);
            break;
        }
        case GST_MESSAGE_EOS:
            std::fprintf(stderr, "[webrtc] pipeline EOS\n");
            break;
        default:
            break;
    }
    return G_SOURCE_CONTINUE;
}

gboolean onTimer(gpointer data) {
    auto* st = static_cast<PeerState*>(data);
    attachRtcpProbes(st);
    const double elapsed = std::chrono::duration<double>(Clock::now() - st->start_time).count();
    const double limit = st->cfg.duration_s + (st->cfg.role == Role::Sender ? 2.0 : 0.0);
    if (elapsed >= limit) {
        st->stop.store(true);
        st->timer_id = 0;
        if (st->loop) g_main_loop_quit(st->loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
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
        // Encode low 32 bits of monotonic ms plus a fixed 16-bit magic in
        // 48 16x16 blocks (3 rows x 16 cols); magic detects corrupted frames.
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
            std::fprintf(stderr, "[webrtc] appsrc push failed: %d\n", static_cast<int>(fr));
            break;
        }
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
        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(st->appsink), 100 * GST_MSECOND);
        if (!sample) {
            if (gst_app_sink_is_eos(GST_APP_SINK(st->appsink))) break;
            continue;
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
                    // Quality check: background rows below the 48px pattern
                    // should stay near 128. Packet loss/corruption raises MAE.
                    uint64_t err_sum = 0;
                    uint64_t count = 0;
                    for (int yy = 48; yy < info.height; ++yy) {
                        const uint8_t* row = y + yy * stride;
                        for (int xx = 0; xx < info.width; ++xx) {
                            err_sum += static_cast<uint64_t>(std::abs(static_cast<int>(row[xx]) - 128));
                            ++count;
                        }
                    }
                    const double bg_mae = count ? static_cast<double>(err_sum) / static_cast<double>(count) : 0.0;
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
                }
                gst_video_frame_unmap(&frame);
            }
        }
        st->frames_decoded.fetch_add(1);
        gst_sample_unref(sample);
    }
}

int connectOrListen(PeerState* st) {
    if (st->cfg.role == Role::Sender) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(st->cfg.signal_port));
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::fprintf(stderr, "[webrtc] bind signal port %d failed: %s\n", st->cfg.signal_port,
                         std::strerror(errno));
            ::close(fd);
            return -1;
        }
        if (::listen(fd, 1) != 0) {
            ::close(fd);
            return -1;
        }
        std::fprintf(stderr, "[webrtc] signaling listening on %d\n", st->cfg.signal_port);
        while (!st->stop.load()) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                int cfd = ::accept(fd, nullptr, nullptr);
                ::close(fd);
                return cfd;
            }
        }
        ::close(fd);
        return -1;
    }

    const auto deadline = Clock::now() + std::chrono::seconds(20);
    while (!st->stop.load() && Clock::now() < deadline) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(st->cfg.signal_port));
        if (::inet_pton(AF_INET, st->cfg.signal_host.c_str(), &addr.sin_addr) != 1) {
            ::close(fd);
            std::fprintf(stderr, "[webrtc] invalid signal host\n");
            return -1;
        }
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            std::fprintf(stderr, "[webrtc] connected to signaling %s:%d\n",
                         st->cfg.signal_host.c_str(), st->cfg.signal_port);
            return fd;
        }
        ::close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return -1;
}

void signalThread(PeerState* st) {
    const int fd = connectOrListen(st);
    if (fd < 0) {
        std::fprintf(stderr, "[webrtc] signaling connect/listen failed\n");
        scheduleLine(st, "QUIT");
        return;
    }
    st->sig.fd = fd;
    if (st->cfg.role == Role::Sender) {
        scheduleLine(st, "PEER_CONNECTED");
    }
    std::string line;
    while (!st->stop.load()) {
        if (!readLine(fd, line)) break;
        scheduleLine(st, line);
    }
    std::fprintf(stderr, "[webrtc] signaling closed\n");
}

void handleSpecialLine(PeerState* st, const std::string& line) {
    if (line == "QUIT") {
        st->stop.store(true);
        if (st->loop) g_main_loop_quit(st->loop);
        return;
    }
    if (line == "PEER_CONNECTED") {
        if (st->cfg.role != Role::Sender || st->offer_sent.load()) return;
        configureAllTransceivers(st);
        if (st->cfg.datachannel && !st->dc) {
            GstWebRTCDataChannel* dc = nullptr;
            g_signal_emit_by_name(st->webrtc, "create-data-channel", "control", nullptr, &dc);
            if (dc) attachDataChannel(st, dc);
        }
        createOffer(st);
        return;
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

std::string rttJson(PeerState* st) {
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
       << "\"control_rtt_ms_p95\":" << percentile(values, 0.95) << ","
       << "\"control_rtt_ms_max\":" << percentile(values, 1.0);
    return os.str();
}

std::string rtcpJson(PeerState* st) {
    std::ostringstream os;
    os << "\"encoded_frames\":" << st->encoded_frames.load() << ","
       << "\"idr_frames\":" << st->idr_frames.load() << ","
       << "\"force_key_events\":" << st->force_key_events.load() << ","
       << "\"manual_keyframe_requests\":" << st->manual_keyframe_requests.load() << ","
       << "\"rtcp_probe_pads\":" << st->rtcp_probe_pads.load() << ","
       << "\"rtcp_parse_errors\":" << st->rtcp_parse_errors.load() << ","
       << "\"rtcp_tx_packets\":" << st->rtcp_tx_packets.load() << ","
       << "\"rtcp_tx_pli\":" << st->rtcp_tx_pli.load() << ","
       << "\"rtcp_tx_fir\":" << st->rtcp_tx_fir.load() << ","
       << "\"rtcp_tx_nack\":" << st->rtcp_tx_nack.load() << ","
       << "\"rtcp_tx_pli_streaming\":" << st->rtcp_tx_pli_streaming.load() << ","
       << "\"rtcp_tx_fir_streaming\":" << st->rtcp_tx_fir_streaming.load() << ","
       << "\"rtcp_rx_packets\":" << st->rtcp_rx_packets.load() << ","
       << "\"rtcp_rx_pli\":" << st->rtcp_rx_pli.load() << ","
       << "\"rtcp_rx_fir\":" << st->rtcp_rx_fir.load() << ","
       << "\"rtcp_rx_nack\":" << st->rtcp_rx_nack.load() << ","
       << "\"rtcp_rx_pli_streaming\":" << st->rtcp_rx_pli_streaming.load() << ","
       << "\"rtcp_rx_fir_streaming\":" << st->rtcp_rx_fir_streaming.load();
    return os.str();
}

void printUsage(const char* argv0) {
    std::fprintf(stderr,
        "Usage: %s --role sender|receiver [--signal-host H] [--signal-port P]\n"
        "  [--codec h265|h264] [--width W] [--height H] [--fps N] [--bitrate-kbps N]\n"
        "  [--key-int-max N] [--duration-s N] [--latency-ms N] [--rtp-drop-pct N] [--rtp-delay-ms N]\n"
        "  [--nack|--no-nack] [--fec|--no-fec] [--fec-percentage N]\n"
        "  [--connected-marker PATH] [--no-datachannel]\n"
        "  [--request-keyframes-ms M1,M2,...] (receiver Gate B/GDR test hook)\n", argv0);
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
        } else if (arg == "--signal-host") {
            const char* v = next();
            if (!v) return false;
            cfg.signal_host = v;
        } else if (arg == "--signal-port") {
            const char* v = next();
            if (!v) return false;
            cfg.signal_port = std::atoi(v);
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
        } else if (arg == "--rtp-drop-pct") {
            const char* v = next();
            if (!v) return false;
            cfg.rtp_drop_pct = std::atoi(v);
        } else if (arg == "--rtp-delay-ms") {
            const char* v = next();
            if (!v) return false;
            cfg.rtp_delay_ms = std::atoi(v);
        } else if (arg == "--nack") {
            cfg.enable_nack = true;
        } else if (arg == "--no-nack") {
            cfg.enable_nack = false;
        } else if (arg == "--fec") {
            cfg.enable_fec = true;
        } else if (arg == "--no-fec") {
            cfg.enable_fec = false;
        } else if (arg == "--fec-percentage") {
            const char* v = next();
            if (!v) return false;
            cfg.fec_percentage = std::atoi(v);
        } else if (arg == "--connected-marker") {
            const char* v = next();
            if (!v) return false;
            cfg.connected_marker = v;
        } else if (arg == "--no-datachannel") {
            cfg.datachannel = false;
        } else if (arg == "--request-keyframes-ms") {
            const char* v = next();
            if (!v) return false;
            std::istringstream iss(v);
            std::string item;
            while (std::getline(iss, item, ',')) {
                if (!item.empty()) cfg.request_keyframes_ms.push_back(std::atoi(item.c_str()));
            }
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
    const bool h265 = st->cfg.codec != "h264";
    const std::string enc = h265 ? "x265enc" : "x264enc";
    const std::string parse = h265 ? "h265parse" : "h264parse";
    const std::string pay = h265 ? "rtph265pay" : "rtph264pay";
    const std::string enc_name = h265 ? "H265" : "H264";
    std::ostringstream desc;
    desc << "appsrc name=vsrc is-live=true format=time ! "
         << enc << " name=enc tune=zerolatency speed-preset=ultrafast key-int-max="
         << st->cfg.key_int_max << " bitrate=" << st->cfg.bitrate_kbps << " ! " << parse
         << " config-interval=-1 ! " << pay
         << " config-interval=-1 ! application/x-rtp,media=video,encoding-name=" << enc_name
         << ",payload=96,clock-rate=90000 ! webrtcbin name=webrtc bundle-policy=max-bundle latency="
         << st->cfg.latency_ms;
    GError* err = nullptr;
    st->pipeline = gst_parse_launch(desc.str().c_str(), &err);
    if (!st->pipeline) {
        std::fprintf(stderr, "[webrtc] parse sender pipeline failed: %s\n",
                     err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }
    if (err) {
        std::fprintf(stderr, "[webrtc] sender pipeline warning: %s\n", err->message);
        g_error_free(err);
    }
    st->webrtc = gst_bin_get_by_name(GST_BIN(st->pipeline), "webrtc");
    st->appsrc = gst_bin_get_by_name(GST_BIN(st->pipeline), "vsrc");
    st->encoder = gst_bin_get_by_name(GST_BIN(st->pipeline), "enc");
    attachEncoderProbes(st);
    if (st->appsrc) {
        GstCaps* raw = gst_caps_new_simple(
            "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, st->cfg.width,
            "height", G_TYPE_INT, st->cfg.height, "framerate", GST_TYPE_FRACTION, st->cfg.fps, 1,
            nullptr);
        g_object_set(st->appsrc, "caps", raw, "is-live", TRUE, "format", GST_FORMAT_TIME,
                     "do-timestamp", FALSE, nullptr);
        gst_caps_unref(raw);
    }
}

void setupReceiverPipeline(PeerState* st) {
    st->pipeline = gst_pipeline_new("webrtc-receiver");
    st->webrtc = gst_element_factory_make("webrtcbin", "webrtc");
    if (!st->pipeline || !st->webrtc) {
        std::fprintf(stderr, "[webrtc] failed to create receiver pipeline/webrtcbin\n");
        return;
    }
    g_object_set(st->webrtc, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, "latency",
                 static_cast<guint>(st->cfg.latency_ms), nullptr);
    gst_bin_add(GST_BIN(st->pipeline), st->webrtc);

    const bool h265 = st->cfg.codec != "h264";
    st->depay = gst_element_factory_make(h265 ? "rtph265depay" : "rtph264depay", nullptr);
    GstElement* parse = gst_element_factory_make(h265 ? "h265parse" : "h264parse", nullptr);
    GstElement* dec = gst_element_factory_make(h265 ? "avdec_h265" : "avdec_h264", nullptr);
    GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
    GstElement* capsf = gst_element_factory_make("capsfilter", nullptr);
    GstElement* rtpimp = gst_element_factory_make("identity", "rtpimp");
    GstElement* rtpdelay = gst_element_factory_make("queue", "rtpdelay");
    st->appsink = gst_element_factory_make("appsink", "vsink");
    if (!st->depay || !parse || !dec || !conv || !capsf || !rtpimp || !rtpdelay ||
        !st->appsink) {
        std::fprintf(stderr, "[webrtc] failed to create receiver elements\n");
        return;
    }
    st->rtp_entry = rtpimp;
    g_object_set(rtpimp, "drop-probability",
                 static_cast<gdouble>(st->cfg.rtp_drop_pct) / 100.0, "silent", TRUE, nullptr);
    g_object_set(rtpdelay, "min-threshold-time",
                 static_cast<guint64>(st->cfg.rtp_delay_ms) * 1'000'000ULL,
                 "max-size-buffers", 0u, "max-size-bytes", 0u, "max-size-time", 0ULL, nullptr);
    GstCaps* i420 = gst_caps_from_string("video/x-raw,format=I420");
    g_object_set(capsf, "caps", i420, nullptr);
    gst_caps_unref(i420);
    g_object_set(st->appsink, "emit-signals", FALSE, "sync", FALSE, "max-buffers", 8, "drop", TRUE,
                 nullptr);
    gst_bin_add_many(GST_BIN(st->pipeline), rtpimp, rtpdelay, st->depay, parse, dec, conv, capsf,
                     st->appsink, nullptr);
    if (!gst_element_link_many(rtpimp, rtpdelay, st->depay, parse, dec, conv, capsf, st->appsink,
                               nullptr)) {
        std::fprintf(stderr, "[webrtc] failed to link receiver chain\n");
    }
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg{};
    if (!parseArgs(argc, argv, cfg)) {
        printUsage(argv[0]);
        return 1;
    }
    gst_init(&argc, &argv);

    PeerState st;
    st.cfg = cfg;
    if (cfg.role == Role::Sender) {
        setupSenderPipeline(&st);
    } else {
        setupReceiverPipeline(&st);
    }
    if (!st.pipeline || !st.webrtc) {
        std::fprintf(stderr, "[webrtc] pipeline setup failed\n");
        return 1;
    }

    g_signal_connect(st.webrtc, "on-ice-candidate", G_CALLBACK(onIceCandidate), &st);
    g_signal_connect(st.webrtc, "notify::connection-state", G_CALLBACK(onConnectionState), &st);
    g_signal_connect(st.webrtc, "on-new-transceiver", G_CALLBACK(onNewTransceiver), &st);
    if (cfg.role == Role::Receiver) {
        // Pre-create the recvonly video transceiver so do-nack/fec are applied
        // before the answer SDP is generated.
        GstWebRTCRTPTransceiver* tr = nullptr;
        g_signal_emit_by_name(st.webrtc, "add-transceiver",
                              GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY, nullptr, &tr);
        if (tr) {
            configureTransceiver(&st, tr);
            gst_object_unref(tr);
        }
    }
    if (cfg.role == Role::Receiver) {
        g_signal_connect(st.webrtc, "pad-added", G_CALLBACK(onPadAdded), &st);
        g_signal_connect(st.webrtc, "on-data-channel", G_CALLBACK(onDataChannel), &st);
    }

    GstBus* bus = gst_element_get_bus(st.pipeline);
    gst_bus_add_watch(bus, onBusMessage, &st);
    gst_object_unref(bus);

    st.loop = g_main_loop_new(nullptr, FALSE);
    st.start_time = Clock::now();

    if (gst_element_set_state(st.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        std::fprintf(stderr, "[webrtc] pipeline failed to enter PLAYING\n");
        return 1;
    }

    st.timer_id = g_timeout_add(100, onTimer, &st);
    st.signal_thread = std::thread(signalThread, &st);

    // Start the receiver sink thread immediately; it blocks on appsink until frames arrive.
    if (cfg.role == Role::Receiver) {
        st.sink_thread = std::thread(sinkThread, &st);
        st.sink_started.store(true);
    }

    // Wait for connection, then start the sender source thread.
    st.source_thread = std::thread([&st]() {
        while (!st.stop.load() && !st.connected.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (st.stop.load() || st.cfg.role != Role::Sender) return;
        if (st.source_started.exchange(true)) return;
        sourceThread(&st);
    });

    g_main_loop_run(st.loop);

    st.stop.store(true);
    st.sig.shutdown();
    if (st.signal_thread.joinable()) st.signal_thread.join();
    st.sig.close();
    if (st.timer_id != 0 && g_main_context_find_source_by_id(nullptr, st.timer_id)) {
        g_source_remove(st.timer_id);
    }
    if (st.ping_id != 0 && g_main_context_find_source_by_id(nullptr, st.ping_id)) {
        g_source_remove(st.ping_id);
    }
    if (st.source_thread.joinable()) st.source_thread.join();
    if (st.sink_thread.joinable()) st.sink_thread.join();

    gst_element_set_state(st.pipeline, GST_STATE_NULL);
    if (st.dc) g_object_unref(st.dc);
    if (st.rtpbin) gst_object_unref(st.rtpbin);
    if (st.encoder) gst_object_unref(st.encoder);
    gst_object_unref(st.pipeline);
    g_main_loop_unref(st.loop);

    const double elapsed = std::chrono::duration<double>(Clock::now() - st.start_time).count();
    if (cfg.role == Role::Sender) {
        std::printf(
            "{\"role\":\"sender\",\"connected\":%s,\"datachannel_open\":%s,"
            "\"sdp_nack\":%s,\"sdp_rtx\":%s,\"sdp_fec\":%s,"
            "\"frames_pushed\":%llu,\"pings_sent\":%llu,\"pongs_received\":%llu,"
            "\"control_messages_received\":%llu,%s,%s,\"elapsed_s\":%.2f}\n",
            st.connected.load() ? "true" : "false",
            st.dc_ever_opened.load() ? "true" : "false",
            st.sdp_nack.load() ? "true" : "false", st.sdp_rtx.load() ? "true" : "false",
            st.sdp_fec.load() ? "true" : "false",
            static_cast<unsigned long long>(st.frames_pushed.load()),
            static_cast<unsigned long long>(st.pings_sent.load()),
            static_cast<unsigned long long>(st.pongs_received.load()),
            static_cast<unsigned long long>(st.control_messages.load()),
            rttJson(&st).c_str(), rtcpJson(&st).c_str(), elapsed);
    } else {
        const uint64_t decoded = st.frames_decoded.load();
        const uint64_t valid = st.valid_frames.load();
        const uint64_t clean = st.clean_frames.load();
        const double valid_ratio =
            decoded > 0 ? static_cast<double>(valid) / static_cast<double>(decoded) : 0.0;
        const double clean_ratio =
            valid > 0 ? static_cast<double>(clean) / static_cast<double>(valid) : 0.0;
        const double bg_mae_avg =
            valid > 0 ? static_cast<double>(st.bg_error_sum_milli.load()) / 1000.0 /
                            static_cast<double>(valid)
                      : 0.0;
        std::printf(
            "{\"role\":\"receiver\",\"connected\":%s,\"datachannel_open\":%s,"
            "\"sdp_nack\":%s,\"sdp_rtx\":%s,\"sdp_fec\":%s,"
            "\"frames_decoded\":%llu,\"valid_frames\":%llu,\"valid_frame_ratio\":%.3f,"
            "\"clean_frames\":%llu,\"clean_frame_ratio\":%.3f,\"bg_mae_avg\":%.3f,"
            "\"pings_received\":%llu,\"control_messages\":%llu,"
            "%s,%s,\"elapsed_s\":%.2f}\n",
            st.connected.load() ? "true" : "false",
            st.dc_ever_opened.load() ? "true" : "false",
            st.sdp_nack.load() ? "true" : "false", st.sdp_rtx.load() ? "true" : "false",
            st.sdp_fec.load() ? "true" : "false",
            static_cast<unsigned long long>(decoded),
            static_cast<unsigned long long>(valid), valid_ratio,
            static_cast<unsigned long long>(clean), clean_ratio, bg_mae_avg,
            static_cast<unsigned long long>(st.pings_received.load()),
            static_cast<unsigned long long>(st.control_messages.load()),
            latencyJson(&st).c_str(), rtcpJson(&st).c_str(), elapsed);
    }
    std::fflush(stdout);
    return 0;
}
