#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app_common.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/stream_receiver.hpp"
#ifdef LVP_WITH_GSTREAMER
#include "lvp/gst_media.hpp"
#endif

using namespace lvp;
using namespace lvp_app;

namespace {

// Semicolon-separated KV spec so values (e.g. GStreamer pipelines) can contain commas/spaces.
std::map<std::string, std::string> parseSemicolonKv(const std::string& spec) {
    std::map<std::string, std::string> kv;
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t semi = spec.find(';', start);
        const std::string item = spec.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
        const size_t eq = item.find('=');
        if (eq != std::string::npos) kv[item.substr(0, eq)] = item.substr(eq + 1);
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    return kv;
}

std::string skvGet(const std::map<std::string, std::string>& kv, const std::string& key,
                   const std::string& def = "") {
    auto it = kv.find(key);
    return it == kv.end() ? def : it->second;
}

std::string capsForCodec(CodecType codec) {
    switch (codec) {
        case CodecType::VP8:
            return "video/x-vp8";
        case CodecType::VP9:
            return "video/x-vp9";
        case CodecType::H264:
            return "video/x-h264,stream-format=byte-stream,alignment=au";
        case CodecType::H265:
            return "video/x-h265,stream-format=byte-stream,alignment=au";
        default:
            return "";
    }
}

std::string audioCapsFor(const std::string& codec, int rate, int channels, const std::string& override_caps) {
    if (!override_caps.empty()) return override_caps;
    const std::string lc = codec;
    if (lc == "aac" || lc == "AAC") {
        int freq_idx = 3;  // 48000
        switch (rate) {
            case 96000: freq_idx = 0; break;
            case 88200: freq_idx = 1; break;
            case 64000: freq_idx = 2; break;
            case 48000: freq_idx = 3; break;
            case 44100: freq_idx = 4; break;
            case 32000: freq_idx = 5; break;
            case 24000: freq_idx = 6; break;
            case 22050: freq_idx = 7; break;
            case 16000: freq_idx = 8; break;
            case 12000: freq_idx = 9; break;
            case 11025: freq_idx = 10; break;
            case 8000: freq_idx = 11; break;
            default: freq_idx = 3; break;
        }
        // AAC-LC AudioSpecificConfig: 5b object(2) + 4b freq + 4b channels + 3b GASpecific.
        const unsigned asc = (2u << 11) | (static_cast<unsigned>(freq_idx) << 7) |
                             (static_cast<unsigned>(channels & 0xF) << 3);
        char hex[16];
        std::snprintf(hex, sizeof(hex), "%04x", asc & 0xFFFFu);
        return "audio/mpeg,mpegversion=4,stream-format=raw,framed=true,codec_data=(buffer)" + std::string(hex) +
               ",rate=" + std::to_string(rate) + ",channels=" + std::to_string(channels);
    }
    if (lc == "opus" || lc == "OPUS") {
        return "audio/x-opus,rate=" + std::to_string(rate) + ",channels=" + std::to_string(channels) +
               ",channel-mapping-family=0";
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    installSignalHandlers();
    const Args args = parseArgs(argc, argv);
    const std::string listen_host = getString(args, "listen-host", "0.0.0.0");
    const uint16_t media_port = static_cast<uint16_t>(getInt(args, "media-port", 9101));
    const uint16_t control_port = static_cast<uint16_t>(getInt(args, "control-port", 9201));
    const std::string session_name = getString(args, "session-name", "r1");
    const std::string test_key = getString(args, "test-key", "lvp-lab-test-key");
    const int latency_ms = static_cast<int>(getInt(args, "latency-ms", 40));
    const int payload_size = static_cast<int>(getInt(args, "payload-size", 1316));
    const int assembly_window_ms = static_cast<int>(getInt(args, "assembly-window-ms", 60));
    const int audio_sample_rate = static_cast<int>(getInt(args, "audio-sample-rate", 48000));
    const int audio_channels = static_cast<int>(getInt(args, "audio-channels", 1));
    const std::string gst_audio_codec = getString(args, "gst-audio-codec", "");
    const std::string gst_audio_caps_override = getString(args, "gst-audio-caps", "");
    const double duration_s = getDouble(args, "duration-s", 0.0);
    const int stats_interval_ms = static_cast<int>(getInt(args, "stats-interval-ms", 1000));
    const bool latency_probe = getInt(args, "latency-probe", 0) != 0;
    const std::string passphrase = getString(args, "passphrase", "");
    const std::string bind_device = getString(args, "bind-device", "");
    const std::string output_dir = getString(args, "output-dir", "");
    const std::string sink = getString(args, "sink", "none");
    const uint16_t stream_id = static_cast<uint16_t>(getInt(args, "stream-id", 1));
    const std::string fallback_relay_control_host = getString(args, "relay-control-host", "");
    const uint16_t fallback_relay_control_port = static_cast<uint16_t>(getInt(args, "relay-control-port", 9100));
    const bool stdin_control = getInt(args, "stdin-control", 0) != 0;
    const auto egress_specs = getAll(args, "egress");
    const CodecType receiver_codec = codecTypeFromString(getString(args, "codec", "h264"));

    if (media_port == 0 || control_port == 0) {
        std::fprintf(stderr, "media-port and control-port are required\n");
        return 2;
    }

    ControlEndpoint control;
    auto co = control.open(control_port);
    if (!co) {
        std::fprintf(stderr, "control open failed: %s\n", co.error().message.c_str());
        return 1;
    }
    auto sid_res = control.addSession(session_name, ControlSide::B, test_key);
    if (!sid_res) {
        std::fprintf(stderr, "control session failed: %s\n", sid_res.error().message.c_str());
        return 1;
    }
    const SessionId session_id = sid_res.value();
    bool has_relay_peer = false;
    ControlPeer relay_peer{fallback_relay_control_host, fallback_relay_control_port};
    if (!fallback_relay_control_host.empty()) has_relay_peer = true;

#ifdef LVP_WITH_GSTREAMER
    enum class EgressKind { GstSink, MpegTsSrt };
    struct EgressSink {
        std::string name;
        EgressKind kind = EgressKind::GstSink;
        std::unique_ptr<GstFrameSink> sink;
        std::unique_ptr<GstMpegTsMuxer> muxer;
        std::unique_ptr<SrtListenerSender> srt_sender;
        bool audio_enabled = false;
        uint64_t pushes = 0;
        uint64_t failures = 0;
        uint64_t audio_pushes = 0;
        uint64_t audio_failures = 0;
        uint64_t bytes_sent = 0;
    };
    std::vector<std::unique_ptr<EgressSink>> egress_sinks;
    std::unique_ptr<GstFrameSink> gst_sink;
    bool gst_sink_audio_enabled = false;
    if (sink == "gst") {
        GstSinkConfig gcfg{};
        gcfg.caps = getString(args, "gst-caps", "");
        gcfg.pipeline = getString(args, "gst-pipeline", "fakesink sync=false");
        if (!gst_audio_codec.empty() || !gst_audio_caps_override.empty()) {
            gcfg.audio_caps = audioCapsFor(gst_audio_codec, audio_sample_rate, audio_channels, gst_audio_caps_override);
            if (gcfg.audio_caps.empty()) {
                std::fprintf(stderr, "gst sink: unsupported gst-audio-codec '%s'\n", gst_audio_codec.c_str());
                return 2;
            }
            gst_sink_audio_enabled = true;
        }
        gst_sink = std::make_unique<GstFrameSink>();
        auto gr = gst_sink->start(gcfg);
        if (!gr) {
            std::fprintf(stderr, "gst sink start failed: %s\n", gr.error().message.c_str());
            return 1;
        }
    }
    for (size_t i = 0; i < egress_specs.size(); ++i) {
        const auto kv = parseSemicolonKv(egress_specs[i]);
        auto eg = std::make_unique<EgressSink>();
        eg->name = skvGet(kv, "name", "egress" + std::to_string(i + 1));
        GstSinkConfig gcfg{};
        const std::string protocol = skvGet(kv, "protocol", "gst");
        const CodecType ec = codecTypeFromString(skvGet(kv, "codec", codecTypeName(receiver_codec)));
        const std::string host = skvGet(kv, "host", "127.0.0.1");
        const std::string port = skvGet(kv, "port", "0");
        if (protocol == "mpegts_srt") {
            // Use GStreamer only for muxing and our locked libsrt listener for
            // wire transport; never load GStreamer srtsink in-process (libsrt ABI conflict).
            eg->kind = EgressKind::MpegTsSrt;
            GstTsMuxerConfig mcfg{};
            mcfg.caps = capsForCodec(ec);
            mcfg.mux_pipeline = "mpegtsmux name=lvptsmux alignment=7";
            const std::string audio_codec = skvGet(kv, "audio_codec", "");
            const std::string audio_caps_override = skvGet(kv, "audio_caps", "");
            if (!audio_codec.empty() || !audio_caps_override.empty()) {
                mcfg.audio_caps = audioCapsFor(audio_codec, audio_sample_rate, audio_channels, audio_caps_override);
                if (mcfg.audio_caps.empty()) {
                    std::fprintf(stderr, "egress '%s': unsupported audio_codec '%s'\n", eg->name.c_str(),
                                 audio_codec.c_str());
                    return 2;
                }
                eg->audio_enabled = true;
                std::fprintf(stderr, "[receiver %s] egress '%s' audio track enabled: %s\n", session_name.c_str(),
                             eg->name.c_str(), mcfg.audio_caps.c_str());
            }
            eg->muxer = std::make_unique<GstMpegTsMuxer>();
            auto mr = eg->muxer->start(mcfg);
            if (!mr) {
                std::fprintf(stderr, "egress '%s' muxer start failed: %s\n", eg->name.c_str(),
                             mr.error().message.c_str());
                return 1;
            }
            SrtListenerSenderConfig lcfg{};
            lcfg.local_host = host;
            lcfg.local_port = static_cast<uint16_t>(std::atoi(port.c_str()));
            lcfg.latency_ms = std::atoi(skvGet(kv, "latency_ms", "60").c_str());
            lcfg.payload_size = 1316;
            lcfg.bind_device = skvGet(kv, "bind_device", "");
            eg->srt_sender = std::make_unique<SrtListenerSender>();
            auto orr = eg->srt_sender->open(lcfg);
            if (!orr) {
                std::fprintf(stderr, "egress '%s' srt listener open failed: %s\n", eg->name.c_str(),
                             orr.error().message.c_str());
                return 1;
            }
            std::fprintf(stderr, "[receiver %s] egress '%s' started (MPEG-TS over SRT listener %s:%u)\n",
                         session_name.c_str(), eg->name.c_str(), host.c_str(), lcfg.local_port);
            egress_sinks.push_back(std::move(eg));
            continue;
        }
        if (protocol == "udp") {
            gcfg.caps = skvGet(kv, "caps", capsForCodec(ec));
            gcfg.pipeline = skvGet(kv, "pipeline", "udpsink host=" + host + " port=" + port + " sync=false");
        } else if (protocol == "mpegts_udp") {
            gcfg.caps = capsForCodec(ec);
            // alignment=7 emits 7 TS packets (1 KLV/7-packet chunk) promptly for live UDP.
            gcfg.pipeline =
                "mpegtsmux name=lvpmux alignment=7 ! udpsink host=" + host + " port=" + port + " sync=false";
        } else {
            gcfg.caps = skvGet(kv, "caps", "");
            gcfg.pipeline = skvGet(kv, "pipeline", "");
        }
        if (gcfg.caps.empty() || gcfg.pipeline.empty()) {
            std::fprintf(stderr, "egress '%s' requires caps/pipeline or protocol host/port\n", eg->name.c_str());
            return 2;
        }
        const std::string egress_audio_codec = skvGet(kv, "audio_codec", "");
        const std::string egress_audio_caps_override = skvGet(kv, "audio_caps", "");
        if (!egress_audio_codec.empty() || !egress_audio_caps_override.empty()) {
            gcfg.audio_caps =
                audioCapsFor(egress_audio_codec, audio_sample_rate, audio_channels, egress_audio_caps_override);
            if (gcfg.audio_caps.empty()) {
                std::fprintf(stderr, "egress '%s': unsupported audio_codec '%s'\n", eg->name.c_str(),
                             egress_audio_codec.c_str());
                return 2;
            }
            eg->audio_enabled = true;
            std::fprintf(stderr, "[receiver %s] egress '%s' audio track enabled: %s\n", session_name.c_str(),
                         eg->name.c_str(), gcfg.audio_caps.c_str());
        }
        eg->sink = std::make_unique<GstFrameSink>();
        auto gr = eg->sink->start(gcfg);
        if (!gr) {
            std::fprintf(stderr, "egress '%s' start failed: %s\n", eg->name.c_str(), gr.error().message.c_str());
            return 1;
        }
        std::fprintf(stderr, "[receiver %s] egress '%s' started\n", session_name.c_str(), eg->name.c_str());
        egress_sinks.push_back(std::move(eg));
    }
#else
    if (sink == "gst") {
        std::fprintf(stderr, "gst sink not compiled in (LVP_WITH_GSTREAMER=OFF)\n");
        return 2;
    }
    if (!egress_specs.empty()) {
        std::fprintf(stderr, "egress not compiled in (LVP_WITH_GSTREAMER=OFF)\n");
        return 2;
    }
#endif

    StreamReceiverConfig rcfg{};
    rcfg.local_host = listen_host;
    rcfg.local_port = media_port;
    rcfg.latency_ms = latency_ms;
    rcfg.payload_size = payload_size;
    rcfg.passphrase = passphrase;
    rcfg.bind_device = bind_device;
    rcfg.assembly_window_ns = static_cast<TimestampNs>(assembly_window_ms) * 1'000'000LL;

    StreamReceiver receiver;
    auto openReceiver = [&]() -> Result<void> {
        receiver.close();
        auto orr = receiver.open(rcfg);
        if (!orr) return orr;
        return {};
    };
    auto first_open = openReceiver();
    if (!first_open) {
        std::fprintf(stderr, "receiver open failed: %s\n", first_open.error().message.c_str());
        return 1;
    }
    bool accepted = false;
    const TimestampNs start_ns = nowNs();
    TimestampNs last_keepalive_ns = 0;
    TimestampNs last_report_ns = 0;
    TimestampNs last_idr_ns = 0;
    TimestampNs last_stats_ns = 0;
    uint64_t frames_completed = 0;
    uint64_t video_frames_completed = 0;
    uint64_t audio_frames_completed = 0;
    uint64_t incomplete_events = 0;
    uint64_t idr_requests_sent = 0;
    uint64_t idr_requests_skipped_no_peer = 0;
    uint64_t control_rx_messages = 0;
    uint64_t sink_failures = 0;
    uint64_t output_files_written = 0;
    uint64_t output_write_failures = 0;
    uint64_t reconnects = 0;
    uint64_t last_frame_id = 0;
    bool gst_push_failed_logged = false;
    uint64_t acc_messages = 0;
    uint64_t acc_parse_errors = 0;
    uint64_t acc_duplicates = 0;
    uint64_t acc_bytes_received = 0;
    uint64_t acc_incomplete_frames = 0;
    SrtStats last_srt_stats{};
    std::vector<double> latency_samples;

    auto totalStats = [&](uint64_t* messages, uint64_t* parse_errors, uint64_t* duplicates,
                          uint64_t* bytes_received, uint64_t* incomplete_frames) {
        const auto cur = receiver.stats();
        *messages = acc_messages + cur.messages;
        *parse_errors = acc_parse_errors + cur.parse_errors;
        *duplicates = acc_duplicates + cur.duplicates;
        *bytes_received = acc_bytes_received + cur.bytes_received;
        *incomplete_frames = acc_incomplete_frames + cur.frames_incomplete;
    };

    auto requestIdr = [&](uint8_t reason, bool force) {
        const TimestampNs now = nowNs();
        if (!force && now - last_idr_ns < 200'000'000LL) return;
        if (!has_relay_peer) {
            ++idr_requests_skipped_no_peer;
            return;
        }
        IdrRequest req{};
        req.stream_id = stream_id;
        req.reason = reason;
        req.last_frame_id = last_frame_id;
        if (control.sendIdrRequest(session_id, relay_peer, req)) {
            ++idr_requests_sent;
            last_idr_ns = now;
        }
    };

    auto drainControl = [&]() {
        while (true) {
            auto cr = control.receive(0);
            if (!cr) break;
            ++control_rx_messages;
            if (cr.value().type == ControlMessageType::Keepalive) {
                relay_peer.host = cr.value().peer_host;
                relay_peer.port = cr.value().peer_port;
                has_relay_peer = true;
            }
        }
    };

    // Optional local operator stdin control:
    //   bitrate <bps>  -> manual fixed bitrate for this receiver's stream
    //   auto           -> re-enable per-link adaptive bitrate
    bool stdin_open = stdin_control;
    std::string stdin_buffer;
    auto sendBitrateCommand = [&](uint8_t mode, uint32_t bps) {
        BitrateCommand cmd{};
        cmd.stream_id = stream_id;
        cmd.mode = mode;
        cmd.bitrate_bps = bps;
        if (!has_relay_peer) {
            std::fprintf(stderr, "[receiver %s] bitrate command dropped: sender control peer unknown\n",
                         session_name.c_str());
            return;
        }
        auto sr = control.send(session_id, relay_peer.host, relay_peer.port, ControlMessageType::BitrateCommand,
                               encodeBitrateCommand(cmd));
        std::fprintf(stderr, "[receiver %s] bitrate command mode=%u bps=%u %s\n", session_name.c_str(), mode,
                     bps, sr ? "sent" : sr.error().message.c_str());
    };
    auto processStdinCommands = [&]() {
        if (!stdin_open) return;
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 0);
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[256];
            const ssize_t n = ::read(STDIN_FILENO, tmp, sizeof(tmp));
            if (n > 0) {
                stdin_buffer.append(tmp, static_cast<size_t>(n));
            } else {
                stdin_open = false;
            }
        }
        size_t pos = 0;
        while ((pos = stdin_buffer.find('\n')) != std::string::npos) {
            std::string line = stdin_buffer.substr(0, pos);
            stdin_buffer.erase(0, pos + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            size_t start = 0;
            while (start < line.size() && line[start] == ' ') ++start;
            line = line.substr(start);
            if (line.empty()) continue;
            if (line.rfind("bitrate", 0) == 0) {
                const std::string arg = line.size() > 7 ? line.substr(7) : "";
                const unsigned long bps = std::strtoul(arg.c_str(), nullptr, 10);
                if (bps >= 100'000 && bps <= 100'000'000UL) {
                    sendBitrateCommand(0, static_cast<uint32_t>(bps));
                } else {
                    std::fprintf(stderr, "[receiver %s] invalid bitrate command: %s\n", session_name.c_str(),
                                 line.c_str());
                }
            } else if (line == "auto") {
                sendBitrateCommand(1, 0);
            }
        }
    };

    while (!stopRequested()) {
        const TimestampNs loop_now = nowNs();
        if (duration_s > 0 && loop_now - start_ns >= static_cast<TimestampNs>(duration_s * 1e9)) {
            break;
        }
        drainControl();
        processStdinCommands();
#ifdef LVP_WITH_GSTREAMER
        for (auto& eg : egress_sinks) {
            if (eg->kind == EgressKind::MpegTsSrt && eg->srt_sender && !eg->srt_sender->connected()) {
                if (eg->srt_sender->accept(0)) {
                    std::fprintf(stderr, "[receiver %s] egress '%s' accepted SRT egress client\n",
                                 session_name.c_str(), eg->name.c_str());
                }
            }
        }
#endif
        if (loop_now - last_keepalive_ns >= 200'000'000LL && has_relay_peer) {
            control.sendKeepalive(session_id, relay_peer, nowMs());
            last_keepalive_ns = loop_now;
        }
        if (loop_now - last_report_ns >= 200'000'000LL && has_relay_peer) {
            FrameReport report{};
            report.frames_completed = frames_completed;
            const auto cur_st = receiver.stats();
            report.frames_incomplete = acc_incomplete_frames + cur_st.frames_incomplete;
            report.idr_requests = idr_requests_sent;
            report.last_frame_id = last_frame_id;
            report.recv_messages = acc_messages + cur_st.messages;
            control.sendFrameReport(session_id, relay_peer, report);
            last_report_ns = loop_now;
        }

        if (!accepted) {
            auto ar = receiver.accept(200);
            if (!ar) {
                if (ar.error().code == ErrorCode::Timeout) continue;
                std::fprintf(stderr, "accept error: %s\n", ar.error().message.c_str());
                sleepMs(100);
                openReceiver();
                continue;
            }
            accepted = true;
            std::fprintf(stderr, "[receiver %s] accepted SRT connection on media port %u\n",
                         session_name.c_str(), media_port);
            continue;
        }

        auto ev = receiver.receive(50);
        if (!ev) {
            const ErrorCode code = ev.error().code;
            if (code == ErrorCode::InvalidArgument) {
                continue;
            }
            if (code == ErrorCode::Closed || code == ErrorCode::SrtError || code == ErrorCode::InvalidState) {
                accepted = false;
                ++reconnects;
                const auto cur = receiver.stats();
                acc_messages += cur.messages;
                acc_parse_errors += cur.parse_errors;
                acc_duplicates += cur.duplicates;
                acc_bytes_received += cur.bytes_received;
                acc_incomplete_frames += cur.frames_incomplete;
                const SrtStats cur_srt = receiver.srtStats();
                if (cur_srt.pkt_recv > 0 || cur_srt.pkt_sent > 0 || cur_srt.pkt_rcv_loss > 0) {
                    last_srt_stats = cur_srt;
                }
                std::fprintf(stderr, "[receiver %s] connection lost (%s), re-listening\n",
                             session_name.c_str(), ev.error().message.c_str());
                auto reopen = openReceiver();
                if (!reopen) {
                    std::fprintf(stderr, "[receiver %s] reopen failed: %s\n", session_name.c_str(),
                                 reopen.error().message.c_str());
                    sleepMs(100);
                }
                continue;
            }
            continue;
        }

        const auto& event = ev.value();
        if (event.kind == ReceiverEvent::Kind::Complete) {
            const bool is_audio = event.frame.kind == MediaKind::Audio;
            ++frames_completed;
            if (is_audio) {
                ++audio_frames_completed;
            } else {
                ++video_frames_completed;
                last_frame_id = event.frame.frame_id.value();
                if (latency_probe && event.payload.size() >= 16) {
                    const size_t off = event.payload.size() - 16;
                    if (std::memcmp(event.payload.data() + off, "LVPLAT01", 8) == 0) {
                        TimestampNs sent_ns = 0;
                        std::memcpy(&sent_ns, event.payload.data() + off + 8, sizeof(sent_ns));
                        const TimestampNs complete_ns =
                            event.frame.complete_ns > 0 ? event.frame.complete_ns : nowNs();
                        const double latency_ms =
                            static_cast<double>(complete_ns - sent_ns) / 1'000'000.0;
                        if (latency_ms >= 0.0 && latency_ms < 60000.0) {
                            latency_samples.push_back(latency_ms);
                        }
                    }
                }
            }
            if (event.evicted_or_expired > 0) {
                ++incomplete_events;
                if (!is_audio) requestIdr(1, false);
            }
#ifdef LVP_WITH_GSTREAMER
            auto pumpTsEgress = [&](EgressSink* eg, bool audio) {
                int chunks = 0;
                while (++chunks <= 256) {
                    auto tr = eg->muxer->pull(0);
                    if (!tr) {
                        if (tr.error().code != ErrorCode::Timeout && tr.error().code != ErrorCode::Closed) {
                            if (audio) {
                                ++eg->audio_failures;
                            } else {
                                ++eg->failures;
                            }
                        }
                        break;
                    }
                    if (eg->srt_sender && eg->srt_sender->connected()) {
                        auto sr = eg->srt_sender->sendMessage(tr.value(), -1);
                        if (sr) {
                            eg->bytes_sent += tr.value().size();
                        } else if (audio) {
                            ++eg->audio_failures;
                        } else {
                            ++eg->failures;
                        }
                    }
                }
            };
#endif
            if (is_audio) {
#ifdef LVP_WITH_GSTREAMER
                if (gst_sink && gst_sink_audio_enabled) {
                    (void)gst_sink->pushAudio(event.payload.data(), event.payload.size(), event.frame.complete_ns);
                }
                for (auto& eg : egress_sinks) {
                    if (!eg->audio_enabled) continue;
                    if (eg->kind == EgressKind::MpegTsSrt) {
                        auto pr = eg->muxer->pushAudio(event.payload.data(), event.payload.size(),
                                                       event.frame.complete_ns);
                        if (pr) {
                            ++eg->audio_pushes;
                            pumpTsEgress(eg.get(), true);
                        } else {
                            ++eg->audio_failures;
                        }
                    } else {
                        auto pr = eg->sink->pushAudio(event.payload.data(), event.payload.size(),
                                                      event.frame.complete_ns);
                        if (pr) {
                            ++eg->audio_pushes;
                        } else {
                            ++eg->audio_failures;
                        }
                    }
                }
#endif
            } else {
#ifdef LVP_WITH_GSTREAMER
                if (gst_sink) {
                    auto pr = gst_sink->push(event.payload.data(), event.payload.size(), event.frame.keyframe,
                                             event.frame.complete_ns);
                    if (!pr) {
                        ++sink_failures;
                        if (!gst_push_failed_logged) {
                            std::fprintf(stderr, "[receiver %s] gst sink push failed: %s\n",
                                         session_name.c_str(), pr.error().message.c_str());
                            gst_push_failed_logged = true;
                        }
                    }
                }
                for (auto& eg : egress_sinks) {
                    if (eg->kind == EgressKind::GstSink) {
                        auto pr = eg->sink->push(event.payload.data(), event.payload.size(), event.frame.keyframe,
                                                 event.frame.complete_ns);
                        if (pr) {
                            ++eg->pushes;
                        } else {
                            ++eg->failures;
                        }
                    } else {
                        auto pr = eg->muxer->push(event.payload.data(), event.payload.size(), event.frame.keyframe,
                                                  event.frame.complete_ns);
                        if (pr) {
                            ++eg->pushes;
                            pumpTsEgress(eg.get(), false);
                        } else {
                            ++eg->failures;
                        }
                    }
                }
#endif
                if (!output_dir.empty()) {
                    const std::string path = output_dir + "/frame_" +
                                             std::to_string(event.frame.frame_id.value()) +
                                             (event.frame.keyframe ? "_key.bin" : ".bin");
                    std::ofstream ofs(path, std::ios::binary);
                    if (ofs) {
                        ofs.write(reinterpret_cast<const char*>(event.payload.data()),
                                  static_cast<std::streamsize>(event.payload.size()));
                        if (ofs.good()) {
                            ++output_files_written;
                        } else {
                            ++output_write_failures;
                        }
                    } else {
                        ++output_write_failures;
                    }
                }
            }
        } else if (event.kind == ReceiverEvent::Kind::Incomplete) {
            ++incomplete_events;
            requestIdr(1, false);
        }

        if (stats_interval_ms > 0) {
            const TimestampNs now = nowNs();
            if (now - last_stats_ns >= static_cast<TimestampNs>(stats_interval_ms) * 1'000'000LL) {
                last_stats_ns = now;
                uint64_t t_messages = 0, t_parse = 0, t_dup = 0, t_bytes = 0, t_incomplete = 0;
                totalStats(&t_messages, &t_parse, &t_dup, &t_bytes, &t_incomplete);
                const SrtStats srt = receiver.srtStats();
                if (accepted) last_srt_stats = srt;
                std::printf(
                    "{\"role\":\"receiver\",\"session\":\"%s\",\"elapsed_s\":%.3f,\"frames_completed\":%llu,"
                    "\"video_frames_completed\":%llu,\"audio_frames_completed\":%llu,"
                    "\"incomplete_frames\":%llu,\"parse_errors\":%llu,\"duplicates\":%llu,"
                    "\"idr_requests_sent\":%llu,\"idr_skipped_no_peer\":%llu,\"last_frame_id\":%llu,"
                    "\"sink_failures\":%llu,\"output_files\":%llu,\"reconnects\":%llu,\"srt\":{%s}}\n",
                    session_name.c_str(), static_cast<double>(now - start_ns) / 1e9,
                    static_cast<unsigned long long>(frames_completed),
                    static_cast<unsigned long long>(video_frames_completed),
                    static_cast<unsigned long long>(audio_frames_completed),
                    static_cast<unsigned long long>(t_incomplete),
                    static_cast<unsigned long long>(t_parse),
                    static_cast<unsigned long long>(t_dup),
                    static_cast<unsigned long long>(idr_requests_sent),
                    static_cast<unsigned long long>(idr_requests_skipped_no_peer),
                    static_cast<unsigned long long>(last_frame_id),
                    static_cast<unsigned long long>(sink_failures),
                    static_cast<unsigned long long>(output_files_written),
                    static_cast<unsigned long long>(reconnects), srtStatsJson(srt).c_str());
                std::fflush(stdout);
            }
        }
    }

    uint64_t t_messages = 0, t_parse = 0, t_dup = 0, t_bytes = 0, t_incomplete = 0;
    totalStats(&t_messages, &t_parse, &t_dup, &t_bytes, &t_incomplete);
    if (accepted) {
        const SrtStats cur_srt = receiver.srtStats();
        if (cur_srt.pkt_recv > 0 || cur_srt.pkt_sent > 0 || cur_srt.pkt_rcv_loss > 0) {
            last_srt_stats = cur_srt;
        }
    }
    const SrtStats srt = last_srt_stats;
    const TimestampNs end = nowNs();
    uint64_t egress_pushes = 0;
    uint64_t egress_failures = 0;
    struct EgressSummary {
        std::string name;
        uint64_t pushes;
        uint64_t failures;
        uint64_t audio_pushes;
        uint64_t audio_failures;
        uint64_t bytes_sent;
    };
    std::vector<EgressSummary> egress_report;
#ifdef LVP_WITH_GSTREAMER
    for (const auto& eg : egress_sinks) {
        egress_pushes += eg->pushes;
        egress_failures += eg->failures;
        egress_report.push_back({eg->name, eg->pushes, eg->failures, eg->audio_pushes, eg->audio_failures,
                                 eg->bytes_sent});
    }
#endif
    std::printf(
        "{\"role\":\"receiver\",\"event\":\"summary\",\"session\":\"%s\",\"elapsed_s\":%.3f,"
        "\"frames_completed\":%llu,\"video_frames_completed\":%llu,\"audio_frames_completed\":%llu,"
        "\"incomplete_frames\":%llu,\"parse_errors\":%llu,\"duplicates\":%llu,"
        "\"messages\":%llu,\"bytes_received\":%llu,\"idr_requests_sent\":%llu,"
        "\"idr_requests_skipped_no_peer\":%llu,\"sink_failures\":%llu,\"output_files\":%llu,"
        "\"egress_configs\":%zu,\"egress_pushes\":%llu,\"egress_failures\":%llu,\"egress\":[",
        session_name.c_str(), static_cast<double>(end - start_ns) / 1e9,
        static_cast<unsigned long long>(frames_completed),
        static_cast<unsigned long long>(video_frames_completed),
        static_cast<unsigned long long>(audio_frames_completed),
        static_cast<unsigned long long>(t_incomplete),
        static_cast<unsigned long long>(t_parse),
        static_cast<unsigned long long>(t_dup),
        static_cast<unsigned long long>(t_messages),
        static_cast<unsigned long long>(t_bytes),
        static_cast<unsigned long long>(idr_requests_sent),
        static_cast<unsigned long long>(idr_requests_skipped_no_peer),
        static_cast<unsigned long long>(sink_failures),
        static_cast<unsigned long long>(output_files_written), egress_report.size(),
        static_cast<unsigned long long>(egress_pushes), static_cast<unsigned long long>(egress_failures));
    for (size_t i = 0; i < egress_report.size(); ++i) {
        std::printf(
            "%s{\"name\":\"%s\",\"pushes\":%llu,\"failures\":%llu,\"audio_pushes\":%llu,"
            "\"audio_failures\":%llu,\"bytes_sent\":%llu}",
            i == 0 ? "" : ",", egress_report[i].name.c_str(),
            static_cast<unsigned long long>(egress_report[i].pushes),
            static_cast<unsigned long long>(egress_report[i].failures),
            static_cast<unsigned long long>(egress_report[i].audio_pushes),
            static_cast<unsigned long long>(egress_report[i].audio_failures),
            static_cast<unsigned long long>(egress_report[i].bytes_sent));
    }
    double lat_avg = 0.0, lat_p50 = 0.0, lat_p95 = 0.0, lat_p99 = 0.0, lat_max = 0.0;
    if (!latency_samples.empty()) {
        std::sort(latency_samples.begin(), latency_samples.end());
        const size_t n = latency_samples.size();
        double sum = 0.0;
        for (double v : latency_samples) sum += v;
        lat_avg = sum / static_cast<double>(n);
        auto pct = [&](double p) {
            const size_t idx = std::min(n - 1, static_cast<size_t>(std::ceil(p * n)) - 1);
            return latency_samples[idx];
        };
        lat_p50 = pct(0.50);
        lat_p95 = pct(0.95);
        lat_p99 = pct(0.99);
        lat_max = latency_samples.back();
    }
    std::printf("],\"control_rx\":%llu,\"reconnects\":%llu,"
                "\"latency_samples\":%zu,\"latency_ms_avg\":%.2f,\"latency_ms_p50\":%.2f,"
                "\"latency_ms_p95\":%.2f,\"latency_ms_p99\":%.2f,\"latency_ms_max\":%.2f,"
                "\"srt\":{%s}}\n",
                static_cast<unsigned long long>(control_rx_messages),
                static_cast<unsigned long long>(reconnects), latency_samples.size(), lat_avg,
                lat_p50, lat_p95, lat_p99, lat_max, srtStatsJson(srt).c_str());
    std::fflush(stdout);
    receiver.close();
    control.close();
    return 0;
}
