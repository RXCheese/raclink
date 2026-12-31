#include "lvp/sdk_sender.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "lvp/bounded_queue.hpp"
#include "lvp/buffer_pool.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/encoder_command_queue.hpp"
#include "lvp/frame.hpp"

namespace lvp {

namespace {

TimestampNs sdNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint64_t sdNowMs() { return static_cast<uint64_t>(sdNowNs() / 1'000'000LL); }

struct QueuedFrame {
    BufferRef payload;
    FrameId frame_id{};
    StreamId stream_id{};
    MediaKind kind = MediaKind::Video;
    FrameType type = FrameType::P;
    bool is_reference = true;
    bool disposable = false;
    TimestampNs capture_ns = 0;
    TimestampNs encode_done_ns = 0;
    TimestampNs deadline_ns = 0;
    TimestampNs pts_ns = 0;
    TimestampNs dts_ns = 0;
    CodecType codec = CodecType::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 0;
    uint32_t sample_rate = 0;
    uint8_t channels = 0;
};

struct LaneState {
    SdkLaneConfig cfg;
    SessionId session_id{};
    ControlPeer control_peer;
    ControlEndpoint control;
    StreamSender sender;
    std::unique_ptr<BoundedQueue<QueuedFrame>> queue;
    std::unique_ptr<EncoderCommandQueue> cmd_queue;
    BufferPool pool{16 * 1024 * 1024};
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> adaptive{true};
    std::atomic<uint32_t> target_bitrate_bps{4'000'000};
    std::atomic<uint64_t> next_frame_id{0};
    std::atomic<uint64_t> frames_pushed{0};
    std::atomic<uint64_t> frames_sent{0};
    std::atomic<uint64_t> queue_drops{0};
    std::atomic<uint64_t> send_drops{0};
    std::atomic<uint64_t> reconnects{0};
    std::atomic<uint64_t> idr_requests_received{0};
    std::atomic<uint64_t> encoder_idr_requests{0};
    std::atomic<uint64_t> encoder_control_failures{0};
    std::atomic<uint64_t> encoder_commands_applied{0};
    std::atomic<uint64_t> encoder_command_max_latency_ns{0};
    std::atomic<uint64_t> bitrate_changes{0};
    std::atomic<uint64_t> report_complete{0};
    std::atomic<uint64_t> report_incomplete{0};
    std::atomic<uint64_t> report_last_frame_id{0};
    std::atomic<bool> command_pending{false};
    std::atomic<bool> command_adaptive{true};
    std::atomic<uint32_t> command_bitrate{0};
    std::atomic<bool> request_idr{false};

    std::mutex stats_mutex;
    SrtStats latest_srt{};
    StreamSenderStats latest_sender_stats{};
};

Result<void> submitEncoderCommand(LaneState* lane, EncoderCommandType type, uint32_t bps) {
    if (!lane->cfg.encoder_control || !lane->cmd_queue) {
        return makeError(ErrorCode::InvalidState, "encoder control not configured");
    }
    EncoderCommand cmd{};
    cmd.lane = 0;
    cmd.type = type;
    cmd.bitrate_bps = bps;
    auto rr = lane->cmd_queue->submitSync(cmd, 500);
    if (!rr) {
        ++lane->encoder_control_failures;
        return rr.error();
    }
    if (!rr.value().ok) {
        ++lane->encoder_control_failures;
        return makeError(rr.value().error, rr.value().message);
    }
    ++lane->encoder_commands_applied;
    uint64_t prev = lane->encoder_command_max_latency_ns.load();
    while (rr.value().apply_latency_ns > prev &&
           !lane->encoder_command_max_latency_ns.compare_exchange_weak(prev, rr.value().apply_latency_ns)) {
    }
    return {};
}

void maybeCommandIdr(LaneState* lane, TimestampNs* last_idr_cmd_ns, bool force) {
    if (!lane->cfg.encoder_control) return;
    const TimestampNs now = sdNowNs();
    if (!force && *last_idr_cmd_ns != 0 && now - *last_idr_cmd_ns < 200'000'000LL) return;
    *last_idr_cmd_ns = now;
    auto r = submitEncoderCommand(lane, EncoderCommandType::RequestKeyframe, 0);
    if (r) {
        ++lane->encoder_idr_requests;
    }
}

void maybeSetBitrate(LaneState* lane, uint32_t bps) {
    lane->target_bitrate_bps.store(bps);
    if (!lane->cfg.encoder_control) return;
    (void)submitEncoderCommand(lane, EncoderCommandType::SetBitrate, bps);
}

void senderLaneWorker(LaneState* lane) {
    std::unique_ptr<BudgetController> budget;
    uint32_t target_bps = std::clamp(lane->cfg.initial_bitrate_bps, lane->cfg.min_bitrate_bps,
                                     lane->cfg.max_bitrate_bps);
    lane->target_bitrate_bps.store(target_bps);
    TimestampNs last_keepalive_ns = 0;
    TimestampNs last_poll_ns = 0;
    TimestampNs last_idr_cmd_ns = 0;
    while (!lane->stop.load(std::memory_order_acquire)) {
        // Control/telemetry channel.
        while (auto cr = lane->control.receive(0)) {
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
                    maybeCommandIdr(lane, &last_idr_cmd_ns, false);
                }
            } else if (msg.type == ControlMessageType::BitrateCommand) {
                auto cmd = decodeBitrateCommand(msg.payload);
                if (cmd) {
                    if (cmd.value().mode == 0) {
                        lane->adaptive.store(false);
                        const uint32_t bps = std::clamp(cmd.value().bitrate_bps, lane->cfg.min_bitrate_bps,
                                                        lane->cfg.max_bitrate_bps);
                        target_bps = bps;
                        budget.reset();
                        maybeSetBitrate(lane, bps);
                        ++lane->bitrate_changes;
                    } else {
                        lane->adaptive.store(true);
                        budget.reset();
                        ++lane->bitrate_changes;
                    }
                }
            }
        }

        if (lane->command_pending.exchange(false)) {
            lane->adaptive.store(lane->command_adaptive.load());
            const uint32_t bps = std::clamp(lane->command_bitrate.load(), lane->cfg.min_bitrate_bps,
                                            lane->cfg.max_bitrate_bps);
            target_bps = bps;
            budget.reset();
            maybeSetBitrate(lane, bps);
            ++lane->bitrate_changes;
        }
        if (lane->request_idr.exchange(false)) {
            maybeCommandIdr(lane, &last_idr_cmd_ns, true);
        }

        const TimestampNs now = sdNowNs();
        if (now - last_keepalive_ns >= 200'000'000LL) {
            lane->control.sendKeepalive(lane->session_id, lane->control_peer, sdNowMs());
            last_keepalive_ns = now;
        }

        if (!lane->sender.connected()) {
            lane->connected.store(false, std::memory_order_release);
            auto orr = lane->sender.open(lane->cfg.srt);
            if (!orr) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            lane->connected.store(true, std::memory_order_release);
            ++lane->reconnects;
            budget.reset();
            last_poll_ns = 0;
            maybeCommandIdr(lane, &last_idr_cmd_ns, true);
        }

        if (last_poll_ns == 0 || now - last_poll_ns >= 100'000'000LL) {
            const SrtStats st = lane->sender.srtStats();
            const StreamSenderStats sst = lane->sender.stats();
            if (lane->adaptive.load()) {
                if (!budget) {
                    BudgetConfig bcfg{};
                    bcfg.min_bitrate_bps = lane->cfg.min_bitrate_bps;
                    bcfg.max_bitrate_bps = lane->cfg.max_bitrate_bps;
                    bcfg.initial_bitrate_bps = std::clamp(target_bps, lane->cfg.min_bitrate_bps,
                                                          lane->cfg.max_bitrate_bps);
                    budget = std::make_unique<BudgetController>(bcfg, now);
                }
                auto upd = budget->update(now, st);
                if (upd.changed) {
                    target_bps = upd.bitrate_bps;
                    maybeSetBitrate(lane, target_bps);
                    ++lane->bitrate_changes;
                }
            }
            {
                std::lock_guard<std::mutex> lock(lane->stats_mutex);
                lane->latest_srt = st;
                lane->latest_sender_stats = sst;
            }
            last_poll_ns = now;
        }

        bool did_work = false;
        while (auto item = lane->queue->tryPop()) {
            did_work = true;
            const QueuedFrame& qf = *item;
            EncodedFrame frame{};
            frame.stream_id = qf.stream_id.valid() ? qf.stream_id : StreamId(lane->cfg.stream_id);
            frame.frame_id = qf.frame_id;
            frame.capture_ns = qf.capture_ns;
            frame.encode_done_ns = qf.encode_done_ns;
            frame.frame_deadline_ns = qf.deadline_ns;
            frame.type = qf.type;
            frame.is_reference = qf.is_reference;
            frame.disposable = qf.disposable;
            frame.kind = qf.kind;
            frame.codec = qf.codec;
            frame.pts_ns = qf.pts_ns;
            frame.dts_ns = qf.dts_ns;
            frame.width = qf.width;
            frame.height = qf.height;
            frame.fps_num = qf.fps_num;
            frame.fps_den = qf.fps_den;
            frame.sample_rate = qf.sample_rate;
            frame.channels = qf.channels;
            frame.payload = qf.payload;
            const bool ok = lane->sender.sendFrame(frame, sdNowNs(), qf.deadline_ns, &lane->stop);
            if (ok) {
                ++lane->frames_sent;
            } else {
                ++lane->send_drops;
                if (!lane->sender.connected()) {
                    lane->connected.store(false, std::memory_order_release);
                }
            }
            if (lane->sender.needsIdr()) {
                maybeCommandIdr(lane, &last_idr_cmd_ns, false);
            }
        }
        if (!did_work) {
            if (lane->sender.needsIdr()) {
                maybeCommandIdr(lane, &last_idr_cmd_ns, false);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    lane->sender.close();
}

}  // namespace

struct LvpSender::Impl {
    std::vector<std::unique_ptr<LaneState>> lanes;
    bool started = false;

    LaneState* find(const std::string& name) {
        for (auto& lane : lanes) {
            if (lane->cfg.name == name) return lane.get();
        }
        return nullptr;
    }
    const LaneState* find(const std::string& name) const {
        for (const auto& lane : lanes) {
            if (lane->cfg.name == name) return lane.get();
        }
        return nullptr;
    }
    void stopAll() {
        for (auto& lane : lanes) {
            lane->stop.store(true, std::memory_order_release);
        }
        for (auto& lane : lanes) {
            if (lane->worker.joinable()) lane->worker.join();
        }
        for (auto& lane : lanes) {
            if (lane->cmd_queue) lane->cmd_queue->stop();
            lane->control.close();
        }
        lanes.clear();
        started = false;
    }
};

LvpSender::LvpSender() : impl_(std::make_unique<Impl>()) {}
LvpSender::~LvpSender() { stop(); }

Result<void> LvpSender::start(const LvpSenderConfig& config) {
    if (impl_->started) {
        return makeError(ErrorCode::InvalidState, "LvpSender already started");
    }
    if (config.lanes.empty()) {
        return makeError(ErrorCode::InvalidArgument, "LvpSender requires at least one lane");
    }
    impl_->lanes.clear();
    for (const auto& lc : config.lanes) {
        if (lc.name.empty()) {
            impl_->stopAll();
            return makeError(ErrorCode::InvalidArgument, "lane name required");
        }
        if (lc.srt.remote_port == 0 || lc.control_port == 0) {
            impl_->stopAll();
            return makeError(ErrorCode::InvalidArgument, "lane media/control ports required");
        }
        if (lc.min_bitrate_bps == 0 || lc.max_bitrate_bps < lc.min_bitrate_bps) {
            impl_->stopAll();
            return makeError(ErrorCode::InvalidArgument, "invalid lane bitrate bounds");
        }
        if (impl_->find(lc.name) != nullptr) {
            impl_->stopAll();
            return makeError(ErrorCode::InvalidArgument, "duplicate lane name");
        }
        auto lane = std::make_unique<LaneState>();
        lane->cfg = lc;
        lane->cfg.session_name = lc.session_name.empty() ? lc.name : lc.session_name;
        const std::string bind_dev = lc.bind_device.empty() ? lc.srt.bind_device : lc.bind_device;
        lane->cfg.srt.bind_device = bind_dev;
        lane->cfg.bind_device = bind_dev;
        lane->control_peer = ControlPeer{lc.srt.remote_host, lc.control_port};
        auto co = lane->control.open(lc.local_control_port, bind_dev);
        if (!co) {
            impl_->stopAll();
            return makeError(co.error().code, "lane control open failed: " + co.error().message);
        }
        auto sid = lane->control.addSession(lane->cfg.session_name, ControlSide::A, config.test_key);
        if (!sid) {
            impl_->stopAll();
            return makeError(sid.error().code, "lane control session failed: " + sid.error().message);
        }
        lane->session_id = sid.value();
        lane->adaptive.store(lc.adaptive);
        lane->target_bitrate_bps.store(lc.initial_bitrate_bps);
        lane->queue = std::make_unique<BoundedQueue<QueuedFrame>>(
            4, 8 * 1024 * 1024, BoundedQueue<QueuedFrame>::OverflowPolicy::DropOldest,
            [](const QueuedFrame& f) { return f.payload.size(); });
        if (lc.encoder_control != nullptr) {
            lane->cmd_queue = std::make_unique<EncoderCommandQueue>();
            LaneState* raw = lane.get();
            auto qr = lane->cmd_queue->start([raw](const EncoderCommand& cmd) -> Result<void> {
                const StreamId sid(raw->cfg.stream_id);
                if (cmd.type == EncoderCommandType::SetBitrate) {
                    return raw->cfg.encoder_control->setBitrate(sid, cmd.bitrate_bps);
                }
                return raw->cfg.encoder_control->requestKeyframe(sid);
            });
            if (!qr) {
                impl_->stopAll();
                return qr.error();
            }
        }
        impl_->lanes.push_back(std::move(lane));
    }
    for (auto& lane : impl_->lanes) {
        lane->worker = std::thread(senderLaneWorker, lane.get());
    }
    impl_->started = true;
    return {};
}

void LvpSender::stop() {
    if (impl_) impl_->stopAll();
}

Result<void> LvpSender::pushEncodedFrame(const std::string& lane_name, const MediaFrame& frame) {
    if (!impl_->started) return makeError(ErrorCode::InvalidState, "LvpSender not started");
    LaneState* lane = impl_->find(lane_name);
    if (!lane) return makeError(ErrorCode::InvalidArgument, "unknown lane: " + lane_name);
    if (frame.payload.empty()) return makeError(ErrorCode::InvalidArgument, "empty frame payload");
    auto buf = lane->pool.allocate(frame.payload.size());
    if (!buf) return makeError(ErrorCode::OutOfMemory, "lane buffer pool exhausted");
    std::memcpy(buf.value().data(), frame.payload.data(), frame.payload.size());
    const TimestampNs now = sdNowNs();
    const TimestampNs arrival = frame.arrival_ns > 0 ? frame.arrival_ns : now;
    const uint64_t fid = lane->next_frame_id.fetch_add(1, std::memory_order_relaxed) + 1;
    QueuedFrame qf{};
    qf.payload = buf.value();
    qf.frame_id = FrameId(fid);
    qf.stream_id = frame.stream_id.valid() ? frame.stream_id : StreamId(lane->cfg.stream_id);
    qf.kind = frame.kind;
    qf.type = frame.keyframe ? FrameType::Idr : FrameType::P;
    qf.is_reference = frame.is_reference;
    qf.disposable = frame.disposable;
    qf.capture_ns = arrival;
    qf.encode_done_ns = now;
    qf.deadline_ns = now + static_cast<TimestampNs>(lane->cfg.budget_ms) * 1'000'000LL;
    qf.pts_ns = frame.pts_ns;
    qf.dts_ns = frame.dts_ns;
    qf.codec = frame.codec;
    qf.width = frame.width;
    qf.height = frame.height;
    qf.fps_num = frame.fps_num;
    qf.fps_den = frame.fps_den;
    qf.sample_rate = frame.sample_rate;
    qf.channels = frame.channels;
    const auto before = lane->queue->stats();
    lane->queue->tryPush(std::move(qf));
    const auto after = lane->queue->stats();
    if (after.dropped_oldest > before.dropped_oldest) {
        lane->queue_drops.fetch_add(after.dropped_oldest - before.dropped_oldest);
    }
    ++lane->frames_pushed;
    return {};
}

Result<void> LvpSender::setBitrate(const std::string& lane_name, uint32_t bitrate_bps, bool adaptive) {
    if (!impl_->started) return makeError(ErrorCode::InvalidState, "LvpSender not started");
    LaneState* lane = impl_->find(lane_name);
    if (!lane) return makeError(ErrorCode::InvalidArgument, "unknown lane: " + lane_name);
    if (bitrate_bps < lane->cfg.min_bitrate_bps || bitrate_bps > lane->cfg.max_bitrate_bps) {
        return makeError(ErrorCode::InvalidArgument, "bitrate outside lane min/max bounds");
    }
    lane->command_adaptive.store(adaptive);
    lane->command_bitrate.store(bitrate_bps);
    lane->command_pending.store(true, std::memory_order_release);
    return {};
}

Result<void> LvpSender::requestKeyframe(const std::string& lane_name) {
    if (!impl_->started) return makeError(ErrorCode::InvalidState, "LvpSender not started");
    LaneState* lane = impl_->find(lane_name);
    if (!lane) return makeError(ErrorCode::InvalidArgument, "unknown lane: " + lane_name);
    lane->request_idr.store(true, std::memory_order_release);
    return {};
}

bool LvpSender::connected(const std::string& lane_name) const {
    const LaneState* lane = impl_->find(lane_name);
    return lane != nullptr && lane->connected.load();
}

bool LvpSender::waitForConnection(int timeout_ms) const {
    if (impl_->lanes.empty()) return false;
    const TimestampNs deadline = sdNowNs() + static_cast<TimestampNs>(std::max(0, timeout_ms)) * 1'000'000LL;
    while (true) {
        for (const auto& lane : impl_->lanes) {
            if (lane->connected.load()) return true;
        }
        if (sdNowNs() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

LvpSenderStats LvpSender::stats() const {
    LvpSenderStats out{};
    for (const auto& lane : impl_->lanes) {
        LvpSenderLaneStats ls{};
        ls.name = lane->cfg.name;
        ls.connected = lane->connected.load();
        ls.adaptive = lane->adaptive.load();
        ls.target_bitrate_bps = lane->target_bitrate_bps.load();
        ls.frames_pushed = lane->frames_pushed.load();
        ls.frames_sent = lane->frames_sent.load();
        ls.queue_drops = lane->queue_drops.load();
        ls.send_drops = lane->send_drops.load();
        ls.reconnects = lane->reconnects.load();
        ls.idr_requests_received = lane->idr_requests_received.load();
        ls.encoder_idr_requests = lane->encoder_idr_requests.load();
        ls.encoder_control_failures = lane->encoder_control_failures.load();
        ls.encoder_commands_applied = lane->encoder_commands_applied.load();
        ls.encoder_command_max_latency_ns = lane->encoder_command_max_latency_ns.load();
        ls.bitrate_changes = lane->bitrate_changes.load();
        ls.report_complete = lane->report_complete.load();
        ls.report_incomplete = lane->report_incomplete.load();
        ls.report_last_frame_id = lane->report_last_frame_id.load();
        {
            std::lock_guard<std::mutex> lock(lane->stats_mutex);
            ls.pre_deadline_drops = lane->latest_sender_stats.pre_deadline_drops;
            ls.dependency_drops = lane->latest_sender_stats.dependency_drops;
            ls.send_errors = lane->latest_sender_stats.send_errors;
            ls.srt = lane->latest_srt;
        }
        out.lanes.push_back(std::move(ls));
    }
    return out;
}

}  // namespace lvp
