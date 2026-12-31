#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app_common.hpp"
#include "lvp/bounded_queue.hpp"
#include "lvp/buffer_pool.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/frame.hpp"
#include "lvp/stream_receiver.hpp"
#include "lvp/stream_sender.hpp"

using namespace lvp;
using namespace lvp_app;

namespace {

struct FanoutFrame {
    BufferRef payload;
    FrameId frame_id{};
    FrameType type = FrameType::P;
    bool keyframe = false;
    bool reference = true;
    TimestampNs relay_arrival_ns = 0;
};

struct RelayLink {
    std::string name;
    std::string session_name;
    SessionId session_id{};
    ControlPeer control_peer;  // observed/configured receiver control endpoint
    StreamSenderConfig sender_config{};
    StreamSender sender;
    std::unique_ptr<BoundedQueue<FanoutFrame>> queue;
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> request_idr{false};
    std::atomic<uint64_t> frames_enqueued{0};
    std::atomic<uint64_t> queue_drops{0};
    std::atomic<uint64_t> frames_sent{0};
    std::atomic<uint64_t> send_drops{0};
    std::atomic<uint64_t> reconnects{0};
    std::atomic<uint64_t> idr_requests_from_receiver{0};
    std::atomic<uint64_t> last_report_completed{0};
    std::atomic<uint64_t> last_report_incomplete{0};
    std::atomic<uint64_t> last_report_idr{0};
    std::atomic<uint64_t> last_report_frame_id{0};
};

std::map<std::string, std::string> parseKv(const std::string& spec) {
    std::map<std::string, std::string> kv;
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t comma = spec.find(',', start);
        const std::string item = spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t eq = item.find('=');
        if (eq != std::string::npos) {
            kv[item.substr(0, eq)] = item.substr(eq + 1);
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return kv;
}

std::string kvGet(const std::map<std::string, std::string>& kv, const std::string& key,
                  const std::string& def = "") {
    auto it = kv.find(key);
    return it == kv.end() ? def : it->second;
}

int kvInt(const std::map<std::string, std::string>& kv, const std::string& key, int def) {
    auto it = kv.find(key);
    return it == kv.end() ? def : std::atoi(it->second.c_str());
}

uint32_t kvU32(const std::map<std::string, std::string>& kv, const std::string& key, uint32_t def) {
    auto it = kv.find(key);
    return it == kv.end() ? def : static_cast<uint32_t>(std::strtoul(it->second.c_str(), nullptr, 10));
}

void downstreamWorker(RelayLink* link, int budget_ms) {
    while (!link->stop.load(std::memory_order_acquire)) {
        if (!link->sender.connected()) {
            auto orr = link->sender.open(link->sender_config);
            link->connected.store(orr.hasValue(), std::memory_order_release);
            if (!orr) {
                sleepMs(300);
                continue;
            }
            std::fprintf(stderr, "[relay] downstream '%s' connected\n", link->name.c_str());
            ++link->reconnects;
        }

        bool did_work = false;
        while (auto item = link->queue->tryPop()) {
            did_work = true;
            const FanoutFrame& ff = *item;
            EncodedFrame frame{};
            frame.stream_id = StreamId(1);
            frame.frame_id = ff.frame_id;
            frame.capture_ns = ff.relay_arrival_ns;
            frame.encode_done_ns = ff.relay_arrival_ns;
            frame.frame_deadline_ns = ff.relay_arrival_ns + static_cast<TimestampNs>(budget_ms) * 1'000'000LL;
            frame.type = ff.type;
            frame.is_reference = ff.reference;
            frame.disposable = false;
            frame.payload = ff.payload;
            const bool ok = link->sender.sendFrame(frame, nowNs(), frame.frame_deadline_ns, &link->stop);
            if (ok) {
                ++link->frames_sent;
            } else {
                ++link->send_drops;
                link->request_idr.store(true, std::memory_order_release);
                if (!link->sender.connected()) {
                    link->connected.store(false, std::memory_order_release);
                }
            }
            if (link->sender.needsIdr()) {
                link->request_idr.store(true, std::memory_order_release);
            }
        }

        if (!did_work) {
            if (link->sender.needsIdr()) {
                link->request_idr.store(true, std::memory_order_release);
            }
            sleepMs(2);
        }
    }
    link->sender.close();
}

}  // namespace

int main(int argc, char** argv) {
    installSignalHandlers();
    const Args args = parseArgs(argc, argv);
    const uint16_t upstream_media_port = static_cast<uint16_t>(getInt(args, "upstream-media-port", 9000));
    const uint16_t upstream_control_port = static_cast<uint16_t>(getInt(args, "upstream-control-port", 9100));
    const std::string upstream_session = getString(args, "upstream-session", "uav-1");
    const std::string test_key = getString(args, "test-key", "lvp-lab-test-key");
    const int upstream_latency_ms = static_cast<int>(getInt(args, "upstream-latency-ms", 40));
    const int upstream_payload_size = static_cast<int>(getInt(args, "upstream-payload-size", 1316));
    const std::string upstream_passphrase = getString(args, "upstream-passphrase", "");
    const int assembly_window_ms = static_cast<int>(getInt(args, "assembly-window-ms", 60));
    const int budget_ms = static_cast<int>(getInt(args, "budget-ms", 120));
    const double duration_s = getDouble(args, "duration-s", 0.0);
    const int stats_interval_ms = static_cast<int>(getInt(args, "stats-interval-ms", 1000));

    const auto specs = getAll(args, "downstream");
    if (specs.empty()) {
        std::fprintf(stderr, "at least one --downstream is required\n");
        return 2;
    }

    ControlEndpoint control;
    auto co = control.open(upstream_control_port);
    if (!co) {
        std::fprintf(stderr, "control open failed: %s\n", co.error().message.c_str());
        return 1;
    }
    auto up_sid = control.addSession(upstream_session, ControlSide::B, test_key);
    if (!up_sid) {
        std::fprintf(stderr, "upstream control session failed\n");
        return 1;
    }
    const SessionId upstream_sid = up_sid.value();

    BufferPool pool(64 * 1024 * 1024);
    std::vector<std::unique_ptr<RelayLink>> links;
    for (const auto& spec : specs) {
        const auto kv = parseKv(spec);
        auto link = std::make_unique<RelayLink>();
        link->name = kvGet(kv, "name", "r");
        link->session_name = kvGet(kv, "session", link->name);
        const std::string host = kvGet(kv, "host", "127.0.0.1");
        const uint16_t media_port = static_cast<uint16_t>(kvInt(kv, "media_port", 0));
        const uint16_t control_port = static_cast<uint16_t>(kvInt(kv, "control_port", 0));
        if (media_port == 0 || control_port == 0) {
            std::fprintf(stderr, "downstream '%s' requires media_port and control_port\n", link->name.c_str());
            return 2;
        }
        auto lsid = control.addSession(link->session_name, ControlSide::A, test_key);
        if (!lsid) {
            std::fprintf(stderr, "downstream control session failed\n");
            return 1;
        }
        link->session_id = lsid.value();
        link->control_peer = ControlPeer{host, control_port};

        StreamSenderConfig sc{};
        sc.remote_host = host;
        sc.remote_port = media_port;
        sc.latency_ms = kvInt(kv, "latency_ms", 40);
        sc.maxbw_bps = kvU32(kv, "maxbw_bps", 6'000'000);
        sc.payload_size = kvInt(kv, "payload_size", 1316);
        sc.passphrase = kvGet(kv, "passphrase", "");
        sc.connect_timeout_ms = 500;
        sc.streamid = "lvp-relay-" + link->name;
        link->sender_config = sc;
        link->queue = std::make_unique<BoundedQueue<FanoutFrame>>(
            4, 8 * 1024 * 1024, BoundedQueue<FanoutFrame>::OverflowPolicy::DropOldest,
            [](const FanoutFrame& f) { return f.payload.size(); });
        links.push_back(std::move(link));
    }

    for (auto& link : links) {
        link->worker = std::thread(downstreamWorker, link.get(), budget_ms);
    }

    StreamReceiverConfig rcfg{};
    rcfg.local_host = getString(args, "listen-host", "0.0.0.0");
    rcfg.local_port = upstream_media_port;
    rcfg.latency_ms = upstream_latency_ms;
    rcfg.payload_size = upstream_payload_size;
    rcfg.passphrase = upstream_passphrase;
    rcfg.assembly_window_ns = static_cast<TimestampNs>(assembly_window_ms) * 1'000'000LL;

    StreamReceiver upstream;
    auto reopenUpstream = [&]() -> Result<void> {
        upstream.close();
        return upstream.open(rcfg);
    };
    if (!reopenUpstream()) {
        std::fprintf(stderr, "relay upstream open failed\n");
        return 1;
    }

    const TimestampNs start_ns = nowNs();
    TimestampNs last_keepalive_ns = 0;
    TimestampNs last_report_ns = 0;
    TimestampNs last_stats_ns = 0;
    TimestampNs last_upstream_idr_ns = 0;
    bool accepted = false;
    bool has_sender_peer = false;
    ControlPeer sender_peer{};
    uint64_t frames_fanned_out = 0;
    uint64_t fanout_alloc_failures = 0;
    uint64_t upstream_incomplete_events = 0;
    uint64_t upstream_idr_sent = 0;
    uint64_t control_rx_messages = 0;
    uint64_t downstream_keepalives = 0;
    uint64_t upstream_reports = 0;
    uint64_t last_completed_frame_id = 0;
    bool upstream_needs_idr = false;
    uint64_t acc_frames_completed = 0;
    uint64_t acc_frames_incomplete = 0;
    uint64_t acc_messages = 0;
    uint64_t acc_parse_errors = 0;
    SrtStats last_srt_stats{};

    auto totalUpstream = [&](uint64_t* completed, uint64_t* incomplete, uint64_t* messages,
                             uint64_t* parse_errors) {
        const auto cur = upstream.stats();
        *completed = acc_frames_completed + cur.frames_completed;
        *incomplete = acc_frames_incomplete + cur.frames_incomplete;
        *messages = acc_messages + cur.messages;
        *parse_errors = acc_parse_errors + cur.parse_errors;
    };

    auto drainControl = [&]() {
        while (auto cr = control.receive(0)) {
            ++control_rx_messages;
            const auto& msg = cr.value();
            if (msg.session_id == upstream_sid) {
                sender_peer.host = msg.peer_host;
                sender_peer.port = msg.peer_port;
                has_sender_peer = true;
                continue;
            }
            for (auto& link : links) {
                if (link->session_id == msg.session_id) {
                    link->control_peer.host = msg.peer_host;
                    link->control_peer.port = msg.peer_port;
                    if (msg.type == ControlMessageType::IdrRequest) {
                        auto req = decodeIdrRequest(msg.payload);
                        if (req) {
                            ++link->idr_requests_from_receiver;
                            link->request_idr.store(true, std::memory_order_release);
                        }
                    } else if (msg.type == ControlMessageType::FrameReport) {
                        auto rep = decodeFrameReport(msg.payload);
                        if (rep) {
                            link->last_report_completed.store(rep.value().frames_completed);
                            link->last_report_incomplete.store(rep.value().frames_incomplete);
                            link->last_report_idr.store(rep.value().idr_requests);
                            link->last_report_frame_id.store(rep.value().last_frame_id);
                        }
                    }
                    break;
                }
            }
        }
    };

    while (!stopRequested()) {
        const TimestampNs now = nowNs();
        if (duration_s > 0 && now - start_ns >= static_cast<TimestampNs>(duration_s * 1e9)) break;

        drainControl();

        if (now - last_keepalive_ns >= 200'000'000LL) {
            for (auto& link : links) {
                if (control.sendKeepalive(link->session_id, link->control_peer, nowMs())) {
                    ++downstream_keepalives;
                }
            }
            last_keepalive_ns = now;
        }

        if (has_sender_peer && now - last_report_ns >= 200'000'000LL) {
            FrameReport report{};
            uint64_t completed = 0, incomplete = 0, messages = 0, parse_errors = 0;
            totalUpstream(&completed, &incomplete, &messages, &parse_errors);
            report.frames_completed = completed;
            report.frames_incomplete = incomplete;
            report.idr_requests = upstream_idr_sent;
            report.last_frame_id = last_completed_frame_id;
            report.recv_messages = messages;
            control.sendFrameReport(upstream_sid, sender_peer, report);
            ++upstream_reports;
            last_report_ns = now;
        }

        // Aggregate downstream IDR requests and forward upstream, rate-limited.
        if (now - last_upstream_idr_ns >= 200'000'000LL) {
            bool need_idr = upstream_needs_idr;
            upstream_needs_idr = false;
            for (auto& link : links) {
                if (link->request_idr.exchange(false, std::memory_order_acq_rel)) {
                    need_idr = true;
                }
            }
            if (need_idr && has_sender_peer) {
                IdrRequest req{};
                req.stream_id = 1;
                req.reason = 4;
                req.last_frame_id = last_completed_frame_id;
                if (control.sendIdrRequest(upstream_sid, sender_peer, req)) {
                    ++upstream_idr_sent;
                    last_upstream_idr_ns = now;
                }
            }
        }

        if (!accepted) {
            auto ar = upstream.accept(100);
            if (ar) {
                accepted = true;
                std::fprintf(stderr, "[relay] upstream sender connected on media port %u\n",
                             upstream_media_port);
            } else if (ar.error().code != ErrorCode::Timeout) {
                sleepMs(50);
                reopenUpstream();
            }
            if (!accepted) {
                if (stats_interval_ms > 0 && now - last_stats_ns >= stats_interval_ms * 1'000'000LL) {
                    last_stats_ns = now;
                }
                continue;
            }
        }

        auto ev = upstream.receive(20);
        if (!ev) {
            const ErrorCode code = ev.error().code;
            if (code == ErrorCode::InvalidArgument) continue;
            if (code == ErrorCode::Closed || code == ErrorCode::SrtError || code == ErrorCode::InvalidState) {
                accepted = false;
                const auto cur = upstream.stats();
                acc_frames_completed += cur.frames_completed;
                acc_frames_incomplete += cur.frames_incomplete;
                acc_messages += cur.messages;
                acc_parse_errors += cur.parse_errors;
                std::fprintf(stderr, "[relay] upstream connection lost (%s), re-listening\n",
                             ev.error().message.c_str());
                if (!reopenUpstream()) sleepMs(100);
                continue;
            }
            continue;
        }
        const auto& event = ev.value();
        if (event.kind == ReceiverEvent::Kind::Complete) {
            last_completed_frame_id = event.frame.frame_id.value();
            if (event.evicted_or_expired > 0) {
                ++upstream_incomplete_events;
                upstream_needs_idr = true;
            }
            auto payload = pool.allocate(event.payload.size());
            if (!payload) {
                ++fanout_alloc_failures;
                continue;
            }
            std::memcpy(payload.value().data(), event.payload.data(), event.payload.size());
            FanoutFrame ff{};
            ff.payload = payload.value();
            ff.frame_id = event.frame.frame_id;
            ff.type = event.frame.frame_type;
            ff.keyframe = event.frame.keyframe;
            ff.reference = !event.frame.disposable;
            ff.relay_arrival_ns = nowNs();
            ++frames_fanned_out;
            for (auto& link : links) {
                const auto before = link->queue->stats();
                link->queue->tryPush(FanoutFrame{ff});
                const auto after = link->queue->stats();
                const uint64_t dropped = after.dropped_oldest - before.dropped_oldest;
                if (dropped > 0) {
                    link->queue_drops.fetch_add(dropped);
                    link->request_idr.store(true, std::memory_order_release);
                }
                link->frames_enqueued.fetch_add(1);
            }
        } else if (event.kind == ReceiverEvent::Kind::Incomplete) {
            ++upstream_incomplete_events;
            upstream_needs_idr = true;
        }

        if (stats_interval_ms > 0) {
            const TimestampNs now2 = nowNs();
            if (now2 - last_stats_ns >= static_cast<TimestampNs>(stats_interval_ms) * 1'000'000LL) {
                last_stats_ns = now2;
                uint64_t t_completed = 0, t_incomplete = 0, t_messages = 0, t_parse = 0;
                totalUpstream(&t_completed, &t_incomplete, &t_messages, &t_parse);
                SrtStats usrt = upstream.connected() ? upstream.srtStats() : last_srt_stats;
                if (accepted) last_srt_stats = usrt;
                std::printf(
                    "{\"role\":\"relay\",\"elapsed_s\":%.3f,\"upstream\":{\"frames_completed\":%llu,"
                    "\"frames_incomplete\":%llu,\"parse_errors\":%llu,\"messages\":%llu,"
                    "\"idr_forwarded\":%llu,\"srt\":{%s}},\"downstreams\":[",
                    static_cast<double>(now2 - start_ns) / 1e9,
                    static_cast<unsigned long long>(t_completed),
                    static_cast<unsigned long long>(t_incomplete),
                    static_cast<unsigned long long>(t_parse),
                    static_cast<unsigned long long>(t_messages),
                    static_cast<unsigned long long>(upstream_idr_sent), srtStatsJson(usrt).c_str());
                for (size_t i = 0; i < links.size(); ++i) {
                    const auto& link = *links[i];
                    std::printf(
                        "%s{\"name\":\"%s\",\"connected\":%s,\"enqueued\":%llu,\"queue_drops\":%llu,"
                        "\"sent\":%llu,\"send_drops\":%llu,\"reconnects\":%llu,\"receiver_completed\":%llu,"
                        "\"receiver_incomplete\":%llu,\"receiver_idr\":%llu}",
                        i == 0 ? "" : ",", link.name.c_str(),
                        link.connected.load() ? "true" : "false",
                        static_cast<unsigned long long>(link.frames_enqueued.load()),
                        static_cast<unsigned long long>(link.queue_drops.load()),
                        static_cast<unsigned long long>(link.frames_sent.load()),
                        static_cast<unsigned long long>(link.send_drops.load()),
                        static_cast<unsigned long long>(link.reconnects.load()),
                        static_cast<unsigned long long>(link.last_report_completed.load()),
                        static_cast<unsigned long long>(link.last_report_incomplete.load()),
                        static_cast<unsigned long long>(link.last_report_idr.load()));
                }
                std::printf("],\"frames_fanned_out\":%llu,\"control_rx\":%llu,\"upstream_reports\":%llu,"
                            "\"downstream_keepalives\":%llu}\n",
                            static_cast<unsigned long long>(frames_fanned_out),
                            static_cast<unsigned long long>(control_rx_messages),
                            static_cast<unsigned long long>(upstream_reports),
                            static_cast<unsigned long long>(downstream_keepalives));
                std::fflush(stdout);
            }
        }
    }

    g_stop.store(true, std::memory_order_release);
    for (auto& link : links) {
        link->stop.store(true, std::memory_order_release);
    }
    for (auto& link : links) {
        if (link->worker.joinable()) link->worker.join();
    }

    uint64_t t_completed = 0, t_incomplete = 0, t_messages = 0, t_parse = 0;
    totalUpstream(&t_completed, &t_incomplete, &t_messages, &t_parse);
    std::printf(
        "{\"role\":\"relay\",\"event\":\"summary\",\"elapsed_s\":%.3f,\"upstream\":{\"frames_completed\":%llu,"
        "\"frames_incomplete\":%llu,\"idr_forwarded\":%llu},\"frames_fanned_out\":%llu,"
        "\"alloc_failures\":%llu,\"downstreams\":[",
        static_cast<double>(nowNs() - start_ns) / 1e9,
        static_cast<unsigned long long>(t_completed),
        static_cast<unsigned long long>(t_incomplete),
        static_cast<unsigned long long>(upstream_idr_sent),
        static_cast<unsigned long long>(frames_fanned_out),
        static_cast<unsigned long long>(fanout_alloc_failures));
    for (size_t i = 0; i < links.size(); ++i) {
        const auto& link = *links[i];
        std::printf("%s{\"name\":\"%s\",\"enqueued\":%llu,\"sent\":%llu,\"queue_drops\":%llu,"
                    "\"send_drops\":%llu,\"reconnects\":%llu,\"idr_requests_from_receiver\":%llu}",
                    i == 0 ? "" : ",", link.name.c_str(),
                    static_cast<unsigned long long>(link.frames_enqueued.load()),
                    static_cast<unsigned long long>(link.frames_sent.load()),
                    static_cast<unsigned long long>(link.queue_drops.load()),
                    static_cast<unsigned long long>(link.send_drops.load()),
                    static_cast<unsigned long long>(link.reconnects.load()),
                    static_cast<unsigned long long>(link.idr_requests_from_receiver.load()));
    }
    std::printf("]}\n");
    std::fflush(stdout);
    upstream.close();
    control.close();
    return 0;
}
