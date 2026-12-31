#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "app_common.hpp"
#include "lvp/budget_controller.hpp"
#include "lvp/buffer_pool.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/frame.hpp"
#include "lvp/stream_sender.hpp"
#ifdef LVP_WITH_GSTREAMER
#include "lvp/gst_media.hpp"
#endif

using namespace lvp;
using namespace lvp_app;

namespace {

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

double kvDouble(const std::map<std::string, std::string>& kv, const std::string& key, double def) {
    auto it = kv.find(key);
    return it == kv.end() ? def : std::strtod(it->second.c_str(), nullptr);
}

BufferRef makeSyntheticPayload(BufferPool& pool, uint64_t lane_seed, uint64_t frame_id, size_t size) {
    auto r = pool.allocate(size);
    if (!r) return {};
    uint8_t* p = r.value().data();
    const uint64_t seed = lane_seed * 1000003ULL + frame_id * 131ULL;
    for (size_t i = 0; i < size; ++i) {
        p[i] = static_cast<uint8_t>((seed + i * 7u + (i >> 8)) & 0xFF);
    }
    return r.value();
}

#ifdef LVP_WITH_GSTREAMER
// Abstracts a single-lane GStreamer source and a lane inside a shared
// decode-once/tee/multi-encoder pipeline (ADR-0016 decode-encode mode).
struct GstLaneHandle {
    std::shared_ptr<GstMultiEncodedSource> multi;
    std::unique_ptr<GstEncodedSource> single;
    int index = 0;

    Result<GstPulledFrame> pull(int timeout_ms) {
        if (multi) return multi->pull(index, timeout_ms);
        return single->pull(timeout_ms);
    }
    Result<void> setBitrate(uint32_t bps) {
        if (multi) return multi->setBitrate(index, bps);
        return single->setBitrate(bps);
    }
    Result<void> requestKeyframe() {
        if (multi) return multi->requestKeyframe(index);
        return single->requestKeyframe();
    }
};
#endif

struct Lane {
    std::string name;
    std::string session_name;
    SessionId session_id{};
    ControlPeer control_peer;
    ControlEndpoint control;
    StreamSenderConfig sender_config{};
    StreamSender sender;

    std::string source = "synthetic";  // synthetic | gst
    std::atomic<bool> adaptive{true};
    uint32_t initial_bitrate_bps = 4'000'000;
    uint32_t min_bitrate_bps = 1'500'000;
    uint32_t max_bitrate_bps = 6'000'000;
    int fps = 30;
    int gop_frames = 30;
    int budget_ms = 120;
    uint16_t stream_id = 1;
    uint64_t seed = 1;
    bool latency_probe = false;
#ifdef LVP_WITH_GSTREAMER
    std::unique_ptr<GstLaneHandle> gst_source;
    std::unique_ptr<GstEncodedSource> audio_source;
#endif
    bool audio_enabled = false;
    uint16_t audio_stream_id = 2;
    CodecType audio_codec = CodecType::OPUS;
    uint32_t audio_sample_rate = 48000;
    uint8_t audio_channels = 1;
    std::string gst_encoder_element = "lvpenc";
    std::string gst_bitrate_property;
    double gst_bitrate_scale = 1.0;
    bool gst_can_control_bitrate = true;

    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> pause_produce{false};
    std::atomic<bool> connected{false};
    std::atomic<uint32_t> current_bitrate_bps{4'000'000};

    std::atomic<uint64_t> frames_started{0};
    std::atomic<uint64_t> frames_sent{0};
    std::atomic<uint64_t> audio_started{0};
    std::atomic<uint64_t> audio_sent{0};
    std::atomic<uint64_t> audio_send_drops{0};
    std::atomic<uint64_t> queue_drops{0};
    std::atomic<uint64_t> send_drops{0};
    std::atomic<uint64_t> reconnects{0};
    std::atomic<uint64_t> idr_requests_received{0};
    std::atomic<uint64_t> forced_keyframes{0};
    std::atomic<uint64_t> report_complete{0};
    std::atomic<uint64_t> report_incomplete{0};
    std::atomic<uint64_t> report_last_frame_id{0};

    std::mutex stats_mutex;
    SrtStats latest_srt{};
    StreamSenderStats latest_sender_stats{};
    uint64_t worker_control_rx = 0;
    uint64_t budget_changes = 0;
    uint64_t bitrate_apply_failures = 0;
    uint64_t idr_request_failures = 0;
    bool bitrate_unsupported_logged = false;
    bool idr_unsupported_logged = false;
};

void laneWorker(Lane* lane) {
    BufferPool pool(32 * 1024 * 1024);
    std::unique_ptr<BudgetController> budget;
    uint32_t target_bps = lane->initial_bitrate_bps;
    lane->current_bitrate_bps.store(target_bps);
    uint64_t frame_id = 0;
    uint64_t audio_frame_id = 0;
    bool audio_pull_error_logged = false;
    bool pending_idr = false;
    bool fixed_bitrate_applied = false;
    TimestampNs last_keepalive_ns = 0;
    TimestampNs last_poll_ns = 0;
    TimestampNs last_forced_key_ns = 0;
    TimestampNs last_idr_attempt_ns = 0;
    TimestampNs next_due_ns = nowNs();
    uint64_t local_control_rx = 0;
    uint64_t local_budget_changes = 0;
    uint64_t local_bitrate_failures = 0;
    uint64_t local_idr_failures = 0;
    const TimestampNs frame_period_ns = 1'000'000'000LL / std::max(1, lane->fps);

    auto applyBitrate = [&](uint32_t bps) -> void {
#ifdef LVP_WITH_GSTREAMER
        if (lane->source != "gst" || !lane->gst_source || !lane->gst_can_control_bitrate) return;
        auto br = lane->gst_source->setBitrate(bps);
        if (!br) {
            ++local_bitrate_failures;
            if (!lane->bitrate_unsupported_logged) {
                std::fprintf(stderr, "[sender %s] gst bitrate apply failed: %s\n", lane->name.c_str(),
                             br.error().message.c_str());
                lane->bitrate_unsupported_logged = true;
            }
        }
#else
        (void)bps;
#endif
    };

    while (!lane->stop.load(std::memory_order_acquire)) {
        // Control/telemetry channel for this lane only.
        while (auto cr = lane->control.receive(0)) {
            ++local_control_rx;
            const auto& msg = cr.value();
            if (msg.type == ControlMessageType::FrameReport) {
                auto rep = decodeFrameReport(msg.payload);
                if (rep) {
                    lane->report_complete.store(rep.value().frames_completed);
                    lane->report_incomplete.store(rep.value().frames_incomplete);
                    lane->report_last_frame_id.store(rep.value().last_frame_id);
                }
            } else if (msg.type == ControlMessageType::IdrRequest) {
                auto req = decodeIdrRequest(msg.payload);
                if (req) {
                    ++lane->idr_requests_received;
                    pending_idr = true;
                }
            } else if (msg.type == ControlMessageType::BitrateCommand) {
                auto cmd = decodeBitrateCommand(msg.payload);
                if (cmd) {
                    if (cmd.value().mode == 0) {
                        lane->adaptive.store(false);
                        const uint32_t bps = std::clamp(cmd.value().bitrate_bps, lane->min_bitrate_bps,
                                                        lane->max_bitrate_bps);
                        target_bps = bps;
                        lane->current_bitrate_bps.store(bps);
                        budget.reset();
                        applyBitrate(bps);
                        std::fprintf(stderr, "[sender %s] manual bitrate -> %u bps\n", lane->name.c_str(), bps);
                    } else {
                        lane->adaptive.store(true);
                        budget.reset();
                        std::fprintf(stderr, "[sender %s] adaptive bitrate enabled\n", lane->name.c_str());
                    }
                }
            }
        }

        TimestampNs now = nowNs();
        if (now - last_keepalive_ns >= 200'000'000LL) {
            lane->control.sendKeepalive(lane->session_id, lane->control_peer, nowMs());
            last_keepalive_ns = now;
        }

        if (!lane->sender.connected()) {
            lane->connected.store(false, std::memory_order_release);
            auto orr = lane->sender.open(lane->sender_config);
            if (!orr) {
                sleepMs(200);
                continue;
            }
            lane->connected.store(true, std::memory_order_release);
            ++lane->reconnects;
            pending_idr = true;  // new connection needs a keyframe
            last_poll_ns = 0;
            next_due_ns = nowNs();
            budget.reset();
            std::fprintf(stderr, "[sender] lane '%s' connected\n", lane->name.c_str());
            if (lane->source == "gst" && lane->gst_can_control_bitrate && !fixed_bitrate_applied) {
                applyBitrate(target_bps);
                fixed_bitrate_applied = true;
            }
        }

        now = nowNs();
        if (last_poll_ns == 0 || now - last_poll_ns >= 100'000'000LL) {
            const SrtStats st = lane->sender.srtStats();
            const StreamSenderStats sst = lane->sender.stats();
            if (lane->adaptive.load()) {
                if (!budget) {
                    BudgetConfig bcfg{};
                    bcfg.min_bitrate_bps = lane->min_bitrate_bps;
                    bcfg.max_bitrate_bps = lane->max_bitrate_bps;
                    bcfg.initial_bitrate_bps =
                        std::clamp(lane->initial_bitrate_bps, lane->min_bitrate_bps, lane->max_bitrate_bps);
                    budget = std::make_unique<BudgetController>(bcfg, now);
                }
                auto upd = budget->update(now, st);
                if (upd.changed) {
                    target_bps = upd.bitrate_bps;
                    lane->current_bitrate_bps.store(target_bps);
                    ++local_budget_changes;
                    applyBitrate(target_bps);
                }
            }
            {
                std::lock_guard<std::mutex> lock(lane->stats_mutex);
                lane->latest_srt = st;
                lane->latest_sender_stats = sst;
                lane->worker_control_rx = local_control_rx;
                lane->budget_changes = local_budget_changes;
                lane->bitrate_apply_failures = local_bitrate_failures;
                lane->idr_request_failures = local_idr_failures;
            }
            last_poll_ns = now;
        }

        if (lane->pause_produce.load(std::memory_order_acquire)) {
            sleepMs(5);
            continue;
        }

#ifdef LVP_WITH_GSTREAMER
        // Drain optional audio access units from the same lane/connection.
        while (lane->audio_source) {
            auto ap = lane->audio_source->pull(0);
            if (!ap) {
                if (ap.error().code != ErrorCode::Timeout && !audio_pull_error_logged) {
                    std::fprintf(stderr, "[sender %s] audio pull error: %s\n", lane->name.c_str(),
                                 ap.error().message.c_str());
                    audio_pull_error_logged = true;
                }
                break;
            }
            if (ap.value().eos) {
                lane->audio_source.reset();
                break;
            }
            const auto& af = ap.value();
            auto apayload = pool.allocate(af.payload.size());
            if (!apayload) break;
            if (!af.payload.empty()) {
                std::memcpy(apayload.value().data(), af.payload.data(), af.payload.size());
            }
            ++lane->audio_started;
            ++audio_frame_id;
            EncodedFrame aframe{};
            aframe.stream_id = StreamId(lane->audio_stream_id);
            aframe.frame_id = FrameId(audio_frame_id);
            aframe.capture_ns = nowNs();
            aframe.encode_done_ns = aframe.capture_ns;
            aframe.frame_deadline_ns = aframe.capture_ns + static_cast<TimestampNs>(lane->budget_ms) * 1'000'000LL;
            aframe.type = af.keyframe ? FrameType::Idr : FrameType::P;
            aframe.is_reference = false;
            aframe.disposable = true;
            aframe.kind = MediaKind::Audio;
            aframe.codec = lane->audio_codec;
            aframe.pts_ns = af.pts_ns;
            aframe.sample_rate = lane->audio_sample_rate;
            aframe.channels = lane->audio_channels;
            aframe.payload = apayload.value();
            if (lane->sender.sendFrame(aframe, aframe.capture_ns, aframe.frame_deadline_ns, &lane->stop)) {
                ++lane->audio_sent;
            } else {
                ++lane->audio_send_drops;
            }
        }
#endif

        if (lane->source == "gst") {
#ifdef LVP_WITH_GSTREAMER
            if (!lane->gst_source) {
                sleepMs(20);
                continue;
            }
            if (pending_idr && nowNs() - last_idr_attempt_ns >= 100'000'000LL) {
                last_idr_attempt_ns = nowNs();
                auto ir = lane->gst_source->requestKeyframe();
                if (ir) {
                    // counted when keyframe arrives? just record attempt failures separately
                } else {
                    ++local_idr_failures;
                    if (!lane->idr_unsupported_logged) {
                        std::fprintf(stderr, "[sender %s] gst keyframe request failed: %s\n", lane->name.c_str(),
                                     ir.error().message.c_str());
                        lane->idr_unsupported_logged = true;
                    }
                }
            }
            auto pulled = lane->gst_source->pull(20);
            if (!pulled) {
                if (pulled.error().code == ErrorCode::Timeout) continue;
                std::fprintf(stderr, "[sender %s] gst pull error: %s\n", lane->name.c_str(),
                             pulled.error().message.c_str());
                break;
            }
            if (pulled.value().eos) break;
            const auto& pf = pulled.value();
            const bool key = pf.keyframe;
            if (key && pending_idr) {
                pending_idr = false;
                ++lane->forced_keyframes;
            }
            const size_t size = pf.payload.size();
            auto payload = pool.allocate(size);
            if (!payload) {
                continue;
            }
            std::memcpy(payload.value().data(), pf.payload.data(), size);
            ++lane->frames_started;
            ++frame_id;
            EncodedFrame frame{};
            frame.stream_id = StreamId(lane->stream_id);
            frame.frame_id = FrameId(frame_id);
            frame.capture_ns = nowNs();
            frame.encode_done_ns = frame.capture_ns;
            frame.frame_deadline_ns = frame.capture_ns + static_cast<TimestampNs>(lane->budget_ms) * 1'000'000LL;
            frame.type = key ? FrameType::Idr : FrameType::P;
            frame.is_reference = true;
            frame.disposable = false;
            frame.payload = payload.value();
            const bool ok = lane->sender.sendFrame(frame, frame.capture_ns, frame.frame_deadline_ns, &lane->stop);
            if (ok) {
                ++lane->frames_sent;
            } else {
                ++lane->send_drops;
                pending_idr = true;
                if (!lane->sender.connected()) {
                    lane->connected.store(false, std::memory_order_release);
                }
            }
            if (lane->sender.needsIdr()) pending_idr = true;
#else
            break;
#endif
        } else {
            now = nowNs();
            if (now < next_due_ns) {
                int64_t wait_ms = (next_due_ns - now) / 1'000'000LL;
                sleepMs(wait_ms > 5 ? 5 : (wait_ms < 1 ? 1 : static_cast<int>(wait_ms)));
                continue;
            }
            if (next_due_ns < now - frame_period_ns) {
                next_due_ns = now;
            }
            next_due_ns += frame_period_ns;

            const bool gop_key = (frame_id % static_cast<uint64_t>(std::max(1, lane->gop_frames))) == 0;
            const bool forced_key =
                pending_idr && (last_forced_key_ns == 0 || now - last_forced_key_ns >= 200'000'000LL);
            const bool key = gop_key || forced_key;
            const size_t size = static_cast<size_t>(
                std::max<int64_t>(1, static_cast<int64_t>(target_bps) / 8 / std::max(1, lane->fps)));
            const size_t payload_size = size + (lane->latency_probe ? 16 : 0);
            auto payload = makeSyntheticPayload(pool, lane->seed, frame_id, payload_size);
            if (!payload) {
                continue;
            }
            if (lane->latency_probe) {
                uint8_t* p = payload.data();
                std::memcpy(p + size, "LVPLAT01", 8);
                std::memcpy(p + size + 8, &now, sizeof(now));
            }
            ++lane->frames_started;
            ++frame_id;
            EncodedFrame frame{};
            frame.stream_id = StreamId(lane->stream_id);
            frame.frame_id = FrameId(frame_id);
            frame.capture_ns = now;
            frame.encode_done_ns = now;
            frame.frame_deadline_ns = now + static_cast<TimestampNs>(lane->budget_ms) * 1'000'000LL;
            frame.type = key ? FrameType::Idr : FrameType::P;
            frame.is_reference = true;
            frame.disposable = false;
            frame.payload = payload;
            const bool ok = lane->sender.sendFrame(frame, now, frame.frame_deadline_ns, &lane->stop);
            if (ok) {
                ++lane->frames_sent;
                if (key && forced_key) {
                    pending_idr = false;
                    last_forced_key_ns = now;
                    ++lane->forced_keyframes;
                }
            } else {
                ++lane->send_drops;
                pending_idr = true;
                if (!lane->sender.connected()) {
                    lane->connected.store(false, std::memory_order_release);
                }
            }
            if (lane->sender.needsIdr()) pending_idr = true;
        }
    }

    {
        std::lock_guard<std::mutex> lock(lane->stats_mutex);
        lane->worker_control_rx = local_control_rx;
        lane->budget_changes = local_budget_changes;
        lane->bitrate_apply_failures = local_bitrate_failures;
        lane->idr_request_failures = local_idr_failures;
    }
    lane->sender.close();
}

struct AggregateSnapshot {
    uint64_t frames_started_sum = 0;
    uint64_t frames_sent_min = 0;
    uint64_t send_drops_sum = 0;
    uint64_t queue_drops_sum = 0;
    uint64_t reconnects_sum = 0;
    uint64_t idr_requests_sum = 0;
    uint64_t forced_keyframes_sum = 0;
    uint64_t pre_deadline_drops = 0;
    uint64_t dependency_drops = 0;
    uint64_t partial_drops = 0;
    uint64_t send_errors = 0;
    uint64_t would_block_retries = 0;
    uint64_t control_rx = 0;
    uint64_t budget_changes = 0;
    uint64_t bitrate_apply_failures = 0;
    uint64_t idr_request_failures = 0;
    uint32_t target_bitrate_sum = 0;
    struct LaneJson {
        std::string name;
        bool connected = false;
        bool adaptive = true;
        uint32_t target_bitrate_bps = 0;
        uint64_t frames_started = 0;
        uint64_t sent = 0;
        uint64_t audio_started = 0;
        uint64_t audio_sent = 0;
        uint64_t audio_send_drops = 0;
        uint64_t queue_drops = 0;
        uint64_t send_drops = 0;
        uint64_t reconnects = 0;
        uint64_t idr_requests = 0;
        uint64_t forced_keyframes = 0;
        uint64_t budget_changes = 0;
        uint64_t report_complete = 0;
        uint64_t report_incomplete = 0;
        uint64_t report_last_frame_id = 0;
        SrtStats srt{};
    };
    std::vector<LaneJson> lanes;
};

AggregateSnapshot snapshot(const std::vector<std::unique_ptr<Lane>>& lanes) {
    AggregateSnapshot agg{};
    bool first = true;
    uint64_t min_sent = 0;
    for (const auto& l : lanes) {
        const uint64_t started = l->frames_started.load();
        const uint64_t sent = l->frames_sent.load();
        if (first || sent < min_sent) min_sent = sent;
        first = false;
        agg.frames_started_sum += started;
        agg.send_drops_sum += l->send_drops.load();
        agg.queue_drops_sum += l->queue_drops.load();
        agg.reconnects_sum += l->reconnects.load();
        agg.idr_requests_sum += l->idr_requests_received.load();
        agg.forced_keyframes_sum += l->forced_keyframes.load();
        agg.target_bitrate_sum += l->current_bitrate_bps.load();
        std::lock_guard<std::mutex> lock(l->stats_mutex);
        agg.pre_deadline_drops += l->latest_sender_stats.pre_deadline_drops;
        agg.dependency_drops += l->latest_sender_stats.dependency_drops;
        agg.partial_drops += l->latest_sender_stats.partial_send_drops;
        agg.send_errors += l->latest_sender_stats.send_errors;
        agg.would_block_retries += l->latest_sender_stats.would_block_retries;
        agg.control_rx += l->worker_control_rx;
        agg.budget_changes += l->budget_changes;
        agg.bitrate_apply_failures += l->bitrate_apply_failures;
        agg.idr_request_failures += l->idr_request_failures;
        AggregateSnapshot::LaneJson lj{};
        lj.name = l->name;
        lj.connected = l->connected.load();
        lj.adaptive = l->adaptive.load();
        lj.target_bitrate_bps = l->current_bitrate_bps.load();
        lj.frames_started = started;
        lj.sent = sent;
        lj.audio_started = l->audio_started.load();
        lj.audio_sent = l->audio_sent.load();
        lj.audio_send_drops = l->audio_send_drops.load();
        lj.queue_drops = l->queue_drops.load();
        lj.send_drops = l->send_drops.load();
        lj.reconnects = l->reconnects.load();
        lj.idr_requests = l->idr_requests_received.load();
        lj.forced_keyframes = l->forced_keyframes.load();
        lj.budget_changes = l->budget_changes;
        lj.report_complete = l->report_complete.load();
        lj.report_incomplete = l->report_incomplete.load();
        lj.report_last_frame_id = l->report_last_frame_id.load();
        lj.srt = l->latest_srt;
        agg.lanes.push_back(std::move(lj));
    }
    agg.frames_sent_min = min_sent;
    return agg;
}

void printLanes(const AggregateSnapshot& agg) {
    std::printf("\"destinations\":[");
    for (size_t i = 0; i < agg.lanes.size(); ++i) {
        const auto& lj = agg.lanes[i];
        std::printf(
            "%s{\"name\":\"%s\",\"connected\":%s,\"adaptive\":%s,\"target_bitrate_bps\":%u,"
            "\"frames_started\":%llu,\"enqueued\":%llu,\"sent\":%llu,"
            "\"audio_started\":%llu,\"audio_sent\":%llu,\"audio_send_drops\":%llu,\"queue_drops\":%llu,"
            "\"send_drops\":%llu,\"reconnects\":%llu,\"idr_requests\":%llu,\"forced_keyframes\":%llu,"
            "\"budget_changes\":%llu,\"report_complete\":%llu,\"report_incomplete\":%llu,"
            "\"report_last_frame_id\":%llu,\"srt\":{%s}}",
            i == 0 ? "" : ",", lj.name.c_str(), lj.connected ? "true" : "false",
            lj.adaptive ? "true" : "false", lj.target_bitrate_bps,
            static_cast<unsigned long long>(lj.frames_started),
            static_cast<unsigned long long>(lj.frames_started),
            static_cast<unsigned long long>(lj.sent),
            static_cast<unsigned long long>(lj.audio_started),
            static_cast<unsigned long long>(lj.audio_sent),
            static_cast<unsigned long long>(lj.audio_send_drops),
            static_cast<unsigned long long>(lj.queue_drops),
            static_cast<unsigned long long>(lj.send_drops), static_cast<unsigned long long>(lj.reconnects),
            static_cast<unsigned long long>(lj.idr_requests),
            static_cast<unsigned long long>(lj.forced_keyframes),
            static_cast<unsigned long long>(lj.budget_changes),
            static_cast<unsigned long long>(lj.report_complete),
            static_cast<unsigned long long>(lj.report_incomplete),
            static_cast<unsigned long long>(lj.report_last_frame_id), srtStatsJson(lj.srt).c_str());
    }
    std::printf("]");
}

std::string readPipelineFile(const std::string& path) {
    std::ifstream in(path);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text;
}

}  // namespace

int main(int argc, char** argv) {
    installSignalHandlers();
    const Args args = parseArgs(argc, argv);
    const std::string test_key = getString(args, "test-key", "lvp-lab-test-key");
    const int top_fps = static_cast<int>(getInt(args, "fps", 30));
    const uint32_t top_initial_bps = getU32(args, "bitrate-bps", 4'000'000);
    const uint32_t top_min_bps = getU32(args, "min-bitrate-bps", 1'500'000);
    const uint32_t top_max_bps = getU32(args, "max-bitrate-bps", 6'000'000);
    const int top_gop = static_cast<int>(getInt(args, "gop-frames", 30));
    const int top_budget_ms = static_cast<int>(getInt(args, "budget-ms", 120));
    const int top_latency_ms = static_cast<int>(getInt(args, "latency-ms", 40));
    const uint32_t top_maxbw_bps = getU32(args, "maxbw-bps", 6'000'000);
    const int top_payload_size = static_cast<int>(getInt(args, "payload-size", 1316));
    const double duration_s = getDouble(args, "duration-s", 0.0);
    const int stats_interval_ms = static_cast<int>(getInt(args, "stats-interval-ms", 1000));
    const bool top_latency_probe = getInt(args, "latency-probe", 0) != 0;
    const std::string top_passphrase = getString(args, "passphrase", "");
    const std::string top_source = getString(args, "source", "synthetic");
    std::string ingest_mode = getString(args, "ingest-mode", "");
    if (ingest_mode.empty()) ingest_mode = (top_source == "gst") ? "capture" : "synthetic";
    if (ingest_mode != "synthetic" && ingest_mode != "capture" && ingest_mode != "passthrough" &&
        ingest_mode != "decode-encode") {
        std::fprintf(stderr, "invalid --ingest-mode: %s\n", ingest_mode.c_str());
        return 2;
    }
    if ((ingest_mode == "passthrough" || ingest_mode == "decode-encode") && top_source != "gst") {
        std::fprintf(stderr, "--ingest-mode %s requires --source gst\n", ingest_mode.c_str());
        return 2;
    }
    const bool transcode_active = (ingest_mode == "decode-encode");
    const std::string top_gst_pipeline = getString(args, "gst-pipeline", "");
    std::string top_audio_pipeline = getString(args, "audio-pipeline", "");
    {
        const std::string af = getString(args, "audio-pipeline-file", "");
        if (!af.empty()) top_audio_pipeline = readPipelineFile(af);
    }
    const CodecType top_audio_codec =
        codecTypeFromString(getString(args, "audio-codec", "opus"));
    const int top_audio_stream_id = static_cast<int>(getInt(args, "audio-stream-id", 2));
    const int top_audio_sample_rate = static_cast<int>(getInt(args, "audio-sample-rate", 48000));
    const int top_audio_channels = static_cast<int>(getInt(args, "audio-channels", 1));
    const std::string top_gst_encoder_element = getString(args, "gst-encoder-element", "lvpenc");
    const std::string top_gst_bitrate_property = getString(args, "gst-bitrate-property", "");
    const double top_gst_bitrate_scale = getDouble(args, "gst-bitrate-scale", 1.0);
    if (top_fps <= 0 || top_min_bps == 0 || top_max_bps < top_min_bps) {
        std::fprintf(stderr, "invalid fps/bitrate config\n");
        return 2;
    }

    struct LaneSpec {
        std::string name;
        std::string host;
        uint16_t media_port = 0;
        uint16_t control_port = 0;
        std::string session_name;
        int latency_ms = 40;
        uint32_t maxbw_bps = 6'000'000;
        int payload_size = 1316;
        std::string passphrase;
        std::string bind_device;
        uint16_t local_control_port = 0;
        uint16_t stream_id = 1;
        std::string source = "synthetic";
        bool adaptive = true;
        uint32_t initial_bitrate_bps = 4'000'000;
        uint32_t min_bitrate_bps = 1'500'000;
        uint32_t max_bitrate_bps = 6'000'000;
        int fps = 30;
        int gop_frames = 30;
        int budget_ms = 120;
        bool latency_probe = false;
        std::string gst_pipeline;
        std::string gst_encoder_spec;
        std::string gst_encoder_element;
        std::string gst_bitrate_property;
        double gst_bitrate_scale = 1.0;
        std::string audio_pipeline;
        CodecType audio_codec = CodecType::OPUS;
        uint16_t audio_stream_id = 2;
        uint32_t audio_sample_rate = 48000;
        uint8_t audio_channels = 1;
        uint64_t seed = 1;
    };
    std::vector<LaneSpec> specs;
    const auto dest_specs = getAll(args, "destination");
    if (!dest_specs.empty()) {
        for (size_t i = 0; i < dest_specs.size(); ++i) {
            const auto kv = parseKv(dest_specs[i]);
            LaneSpec ls{};
            ls.name = kvGet(kv, "name", "dest" + std::to_string(i + 1));
            ls.host = kvGet(kv, "host", "127.0.0.1");
            ls.media_port = static_cast<uint16_t>(kvInt(kv, "media_port", 0));
            ls.control_port = static_cast<uint16_t>(kvInt(kv, "control_port", 0));
            ls.session_name = kvGet(kv, "session", ls.name);
            ls.latency_ms = kvInt(kv, "latency_ms", top_latency_ms);
            ls.maxbw_bps = kvU32(kv, "maxbw_bps", top_maxbw_bps);
            ls.payload_size = kvInt(kv, "payload_size", top_payload_size);
            ls.passphrase = kvGet(kv, "passphrase", top_passphrase);
            ls.bind_device = kvGet(kv, "bind_device", "");
            ls.local_control_port = static_cast<uint16_t>(kvInt(kv, "local_control_port", 0));
            ls.stream_id = static_cast<uint16_t>(kvInt(kv, "stream_id", static_cast<int>(i + 1)));
            ls.source = kvGet(kv, "source", top_source);
            ls.adaptive = kvInt(kv, "adaptive", 1) != 0;
            ls.initial_bitrate_bps = kvU32(kv, "bitrate_bps", top_initial_bps);
            ls.min_bitrate_bps = kvU32(kv, "min_bitrate_bps", top_min_bps);
            ls.max_bitrate_bps = kvU32(kv, "max_bitrate_bps", top_max_bps);
            if (ls.max_bitrate_bps < ls.min_bitrate_bps) {
                std::fprintf(stderr, "lane '%s' has max < min bitrate\n", ls.name.c_str());
                return 2;
            }
            ls.fps = kvInt(kv, "fps", top_fps);
            ls.gop_frames = kvInt(kv, "gop_frames", top_gop);
            ls.budget_ms = kvInt(kv, "budget_ms", top_budget_ms);
            ls.latency_probe = kvInt(kv, "latency_probe", top_latency_probe ? 1 : 0) != 0;
            if (ls.source == "gst") {
                const std::string pf = kvGet(kv, "gst_pipeline_file", "");
                ls.gst_pipeline = pf.empty() ? top_gst_pipeline : readPipelineFile(pf);
                ls.gst_encoder_spec = kvGet(kv, "gst_encoder", "");
                ls.gst_encoder_element = kvGet(kv, "gst_encoder_element", top_gst_encoder_element);
                ls.gst_bitrate_property = kvGet(kv, "gst_bitrate_property", top_gst_bitrate_property);
                ls.gst_bitrate_scale = kvDouble(kv, "gst_bitrate_scale", top_gst_bitrate_scale);
            }
            const std::string audio_pf = kvGet(kv, "audio_pipeline_file", "");
            ls.audio_pipeline = audio_pf.empty() ? top_audio_pipeline : readPipelineFile(audio_pf);
            ls.audio_codec = codecTypeFromString(kvGet(kv, "audio_codec", codecTypeName(top_audio_codec)));
            ls.audio_stream_id = static_cast<uint16_t>(kvInt(kv, "audio_stream_id", top_audio_stream_id));
            ls.audio_sample_rate = static_cast<uint32_t>(kvInt(kv, "audio_sample_rate", top_audio_sample_rate));
            ls.audio_channels = static_cast<uint8_t>(kvInt(kv, "audio_channels", top_audio_channels));
            ls.seed = static_cast<uint64_t>(i + 1);
            if (ls.media_port == 0 || ls.control_port == 0) {
                std::fprintf(stderr, "destination '%s' requires media_port and control_port\n", ls.name.c_str());
                return 2;
            }
            specs.push_back(std::move(ls));
        }
    } else {
        LaneSpec ls{};
        ls.name = "relay";
        ls.host = getString(args, "relay-host", "127.0.0.1");
        ls.media_port = static_cast<uint16_t>(getInt(args, "relay-media-port", 9000));
        ls.control_port = static_cast<uint16_t>(getInt(args, "relay-control-port", 9100));
        ls.session_name = getString(args, "session-name", "uav-1");
        ls.latency_ms = top_latency_ms;
        ls.maxbw_bps = top_maxbw_bps;
        ls.payload_size = top_payload_size;
        ls.passphrase = top_passphrase;
        ls.local_control_port = static_cast<uint16_t>(getInt(args, "local-control-port", 0));
        ls.bind_device = getString(args, "bind-device", "");
        ls.stream_id = static_cast<uint16_t>(getInt(args, "stream-id", 1));
        ls.source = top_source;
        ls.adaptive = true;
        ls.initial_bitrate_bps = top_initial_bps;
        ls.min_bitrate_bps = top_min_bps;
        ls.max_bitrate_bps = top_max_bps;
        ls.fps = top_fps;
        ls.gop_frames = top_gop;
        ls.budget_ms = top_budget_ms;
        ls.latency_probe = top_latency_probe;
        ls.gst_pipeline = top_gst_pipeline;
        ls.gst_encoder_spec = getString(args, "gst-encoder", "");
        ls.gst_encoder_element = top_gst_encoder_element;
        ls.gst_bitrate_property = top_gst_bitrate_property;
        ls.gst_bitrate_scale = top_gst_bitrate_scale;
        ls.audio_pipeline = top_audio_pipeline;
        ls.audio_codec = top_audio_codec;
        ls.audio_stream_id = static_cast<uint16_t>(top_audio_stream_id);
        ls.audio_sample_rate = static_cast<uint32_t>(top_audio_sample_rate);
        ls.audio_channels = static_cast<uint8_t>(top_audio_channels);
        ls.seed = 1;
        specs.push_back(std::move(ls));
    }

#ifdef LVP_WITH_GSTREAMER
    std::shared_ptr<GstMultiEncodedSource> multi_source;
    if (ingest_mode == "decode-encode") {
        std::string decode_prefix = getString(args, "ingest-pipeline", "");
        const std::string ip_file = getString(args, "ingest-pipeline-file", "");
        if (!ip_file.empty()) decode_prefix = readPipelineFile(ip_file);
        if (decode_prefix.empty()) {
            std::fprintf(stderr, "decode-encode requires --ingest-pipeline or --ingest-pipeline-file\n");
            return 2;
        }
        std::vector<GstEncodeLaneSpec> encode_lanes;
        GstMultiLaneConfig mcfg{};
        for (size_t i = 0; i < specs.size(); ++i) {
            if (specs[i].gst_encoder_spec.empty()) {
                std::fprintf(stderr, "lane '%s' requires gst_encoder for decode-encode\n", specs[i].name.c_str());
                return 2;
            }
            encode_lanes.push_back(GstEncodeLaneSpec{specs[i].gst_encoder_spec});
            mcfg.encoder_elements.push_back("lvp" + std::to_string(i) + "enc");
            mcfg.bitrate_properties.push_back(specs[i].gst_bitrate_property);
            mcfg.bitrate_scales.push_back(specs[i].gst_bitrate_scale);
        }
        mcfg.pipeline = buildDecodeEncodePipeline(decode_prefix, encode_lanes, 4);
        // Decode-encode pipelines may load libgstlibav (libsrt-gnutls 1.4);
        // isolate them in lvp_gst_bridge so LVP's locked libsrt stays clean.
        mcfg.isolated_process = true;
        multi_source = std::make_shared<GstMultiEncodedSource>();
        auto mr = multi_source->start(mcfg);
        if (!mr) {
            std::fprintf(stderr, "decode-encode pipeline start failed: %s\n", mr.error().message.c_str());
            return 1;
        }
    }
#else
    if (ingest_mode == "decode-encode") {
        std::fprintf(stderr, "decode-encode requires GStreamer (LVP_WITH_GSTREAMER=OFF)\n");
        return 2;
    }
#endif

    std::vector<std::unique_ptr<Lane>> lanes;
    for (size_t i = 0; i < specs.size(); ++i) {
        const LaneSpec& ls = specs[i];
        auto lane = std::make_unique<Lane>();
        lane->name = ls.name;
        lane->session_name = ls.session_name;
        lane->control_peer = ControlPeer{ls.host, ls.control_port};
        lane->source = ls.source;
        lane->gst_can_control_bitrate = (ingest_mode != "passthrough");
        lane->adaptive.store(ls.adaptive);
        lane->initial_bitrate_bps = ls.initial_bitrate_bps;
        lane->min_bitrate_bps = ls.min_bitrate_bps;
        lane->max_bitrate_bps = ls.max_bitrate_bps;
        lane->fps = ls.fps;
        lane->gop_frames = ls.gop_frames;
        lane->budget_ms = ls.budget_ms;
        lane->stream_id = ls.stream_id;
        lane->audio_enabled = !ls.audio_pipeline.empty();
        lane->audio_stream_id = ls.audio_stream_id;
        lane->audio_codec = ls.audio_codec;
        lane->audio_sample_rate = ls.audio_sample_rate;
        lane->audio_channels = ls.audio_channels;
        lane->seed = ls.seed;
        lane->latency_probe = ls.latency_probe;

        auto co = lane->control.open(ls.local_control_port, ls.bind_device);
        if (!co) {
            std::fprintf(stderr, "destination '%s' control open failed: %s\n", ls.name.c_str(),
                         co.error().message.c_str());
            return 1;
        }
        auto sid = lane->control.addSession(ls.session_name, ControlSide::A, test_key);
        if (!sid) {
            std::fprintf(stderr, "destination '%s' control session failed\n", ls.name.c_str());
            return 1;
        }
        lane->session_id = sid.value();

        StreamSenderConfig sc{};
        sc.remote_host = ls.host;
        sc.remote_port = ls.media_port;
        sc.latency_ms = ls.latency_ms;
        sc.maxbw_bps = ls.maxbw_bps;
        sc.payload_size = ls.payload_size;
        sc.passphrase = ls.passphrase;
        sc.bind_device = ls.bind_device;
        sc.connect_timeout_ms = 500;
        sc.streamid = "lvp-sender-" + ls.name;
        lane->sender_config = sc;

        if (ls.source == "gst") {
#ifdef LVP_WITH_GSTREAMER
            if (ingest_mode == "decode-encode") {
                auto handle = std::make_unique<GstLaneHandle>();
                handle->multi = multi_source;
                handle->index = static_cast<int>(i);
                lane->gst_source = std::move(handle);
            } else {
                if (ls.gst_pipeline.empty()) {
                    std::fprintf(stderr,
                                 "lane '%s': gst source requires gst-pipeline or gst_pipeline_file\n",
                                 ls.name.c_str());
                    return 2;
                }
                GstSourceConfig gsc{};
                gsc.pipeline = ls.gst_pipeline;
                gsc.encoder_element = ls.gst_encoder_element;
                gsc.bitrate_property = ls.gst_bitrate_property;
                gsc.bitrate_scale = ls.gst_bitrate_scale;
                auto handle = std::make_unique<GstLaneHandle>();
                handle->single = std::make_unique<GstEncodedSource>();
                auto gr = handle->single->start(gsc);
                if (!gr) {
                    std::fprintf(stderr, "lane '%s' gst source start failed: %s\n", ls.name.c_str(),
                                 gr.error().message.c_str());
                    return 1;
                }
                lane->gst_source = std::move(handle);
            }
#else
            std::fprintf(stderr, "gst source not compiled in (LVP_WITH_GSTREAMER=OFF)\n");
            return 2;
#endif
        }
        if (lane->audio_enabled) {
#ifdef LVP_WITH_GSTREAMER
            GstSourceConfig asc{};
            asc.pipeline = ls.audio_pipeline;
            asc.encoder_element = "";
            asc.bitrate_property = "";
            lane->audio_source = std::make_unique<GstEncodedSource>();
            auto ar = lane->audio_source->start(asc);
            if (!ar) {
                std::fprintf(stderr, "lane '%s' audio source start failed: %s\n", ls.name.c_str(),
                             ar.error().message.c_str());
                return 1;
            }
            std::fprintf(stderr, "[sender %s] audio ingest enabled (codec=%s stream_id=%u)\n", ls.name.c_str(),
                         codecTypeName(lane->audio_codec), lane->audio_stream_id);
#else
            std::fprintf(stderr, "audio ingest requires GStreamer (LVP_WITH_GSTREAMER=OFF)\n");
            return 2;
#endif
        }
        lanes.push_back(std::move(lane));
    }

    for (auto& l : lanes) {
        l->worker = std::thread(laneWorker, l.get());
    }
    auto shutdown = [&]() {
        for (auto& l : lanes) l->stop.store(true, std::memory_order_release);
        for (auto& l : lanes) {
            if (l->worker.joinable()) l->worker.join();
        }
    };

    const TimestampNs connect_start = nowNs();
    bool any_connected = false;
    while (!stopRequested()) {
        for (const auto& l : lanes) {
            if (l->connected.load()) {
                any_connected = true;
                break;
            }
        }
        if (any_connected) break;
        if (nowNs() - connect_start > 15'000'000'000LL) break;
        sleepMs(20);
    }
    if (stopRequested()) {
        shutdown();
        return 0;
    }
    if (!any_connected) {
        std::fprintf(stderr, "no destination connected within timeout\n");
        shutdown();
        return 1;
    }

    const TimestampNs start_ns = nowNs();
    TimestampNs last_stats_ns = 0;
    const std::string mode = dest_specs.empty() ? "plan-b" : "plan-a-dual-encode";
    while (!stopRequested()) {
        const TimestampNs now = nowNs();
        if (duration_s > 0 && now - start_ns >= static_cast<TimestampNs>(duration_s * 1e9)) break;
        if (stats_interval_ms > 0 && now - last_stats_ns >= static_cast<TimestampNs>(stats_interval_ms) * 1'000'000LL) {
            last_stats_ns = now;
            const auto agg = snapshot(lanes);
            std::printf(
                "{\"role\":\"sender\",\"mode\":\"%s\",\"ingest_mode\":\"%s\",\"transcode_active\":%s,"
                "\"elapsed_s\":%.3f,\"target_bitrate_bps\":%u,"
                "\"budget_changes\":%llu,\"frames_started\":%llu,\"frames_sent\":%llu,"
                "\"pre_deadline_drops\":%llu,\"dependency_drops\":%llu,\"partial_drops\":%llu,"
                "\"send_errors\":%llu,\"queue_drops\":%llu,\"idr_requests_received\":%llu,"
                "\"forced_keyframes\":%llu,\"control_rx\":%llu,",
                mode.c_str(), ingest_mode.c_str(), transcode_active ? "true" : "false",
                static_cast<double>(now - start_ns) / 1e9, agg.target_bitrate_sum,
                static_cast<unsigned long long>(agg.budget_changes),
                static_cast<unsigned long long>(agg.frames_started_sum),
                static_cast<unsigned long long>(agg.frames_sent_min),
                static_cast<unsigned long long>(agg.pre_deadline_drops),
                static_cast<unsigned long long>(agg.dependency_drops),
                static_cast<unsigned long long>(agg.partial_drops),
                static_cast<unsigned long long>(agg.send_errors),
                static_cast<unsigned long long>(agg.queue_drops_sum),
                static_cast<unsigned long long>(agg.idr_requests_sum),
                static_cast<unsigned long long>(agg.forced_keyframes_sum),
                static_cast<unsigned long long>(agg.control_rx));
            printLanes(agg);
            std::printf("}\n");
            std::fflush(stdout);
        }
        sleepMs(20);
    }

    // Pause generation, keep connections open briefly to drain in-flight frames.
    for (auto& l : lanes) l->pause_produce.store(true, std::memory_order_release);
    if (!stopRequested()) sleepMs(300);
    const auto final_agg = snapshot(lanes);
    std::printf(
        "{\"role\":\"sender\",\"event\":\"summary\",\"mode\":\"%s\",\"ingest_mode\":\"%s\","
        "\"transcode_active\":%s,\"elapsed_s\":%.3f,"
        "\"target_bitrate_bps\":%u,\"budget_changes\":%llu,\"frames_started\":%llu,"
        "\"frames_sent\":%llu,\"pre_deadline_drops\":%llu,\"dependency_drops\":%llu,"
        "\"partial_drops\":%llu,\"send_errors\":%llu,\"queue_drops\":%llu,\"would_block_retries\":%llu,"
        "\"idr_requests_received\":%llu,\"forced_keyframes\":%llu,\"idr_request_failures\":%llu,"
        "\"bitrate_apply_failures\":%llu,\"control_rx\":%llu,",
        mode.c_str(), ingest_mode.c_str(), transcode_active ? "true" : "false",
        static_cast<double>(nowNs() - start_ns) / 1e9, final_agg.target_bitrate_sum,
        static_cast<unsigned long long>(final_agg.budget_changes),
        static_cast<unsigned long long>(final_agg.frames_started_sum),
        static_cast<unsigned long long>(final_agg.frames_sent_min),
        static_cast<unsigned long long>(final_agg.pre_deadline_drops),
        static_cast<unsigned long long>(final_agg.dependency_drops),
        static_cast<unsigned long long>(final_agg.partial_drops),
        static_cast<unsigned long long>(final_agg.send_errors),
        static_cast<unsigned long long>(final_agg.queue_drops_sum),
        static_cast<unsigned long long>(final_agg.would_block_retries),
        static_cast<unsigned long long>(final_agg.idr_requests_sum),
        static_cast<unsigned long long>(final_agg.forced_keyframes_sum),
        static_cast<unsigned long long>(final_agg.idr_request_failures),
        static_cast<unsigned long long>(final_agg.bitrate_apply_failures),
        static_cast<unsigned long long>(final_agg.control_rx));
    printLanes(final_agg);
    std::printf("}\n");
    std::fflush(stdout);
    shutdown();
    return 0;
}
