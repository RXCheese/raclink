#include "lvp/sdk_receiver.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

#include "lvp/control_channel.hpp"

namespace lvp {

namespace {

TimestampNs srNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint64_t srNowMs() { return static_cast<uint64_t>(srNowNs() / 1'000'000LL); }

}  // namespace

struct LvpReceiver::Impl {
    LvpReceiverConfig cfg;
    ControlEndpoint control;
    SessionId session_id{};
    StreamReceiver receiver;
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> accepted{false};
    std::atomic<uint64_t> frames_completed{0};
    std::atomic<uint64_t> video_frames_completed{0};
    std::atomic<uint64_t> audio_frames_completed{0};
    std::atomic<uint64_t> incomplete_frames{0};
    std::atomic<uint64_t> parse_errors{0};
    std::atomic<uint64_t> messages{0};
    std::atomic<uint64_t> bytes_received{0};
    std::atomic<uint64_t> idr_requests_sent{0};
    std::atomic<uint64_t> idr_skipped_no_peer{0};
    std::atomic<uint64_t> reconnects{0};
    std::atomic<uint64_t> control_rx{0};
    std::atomic<uint64_t> sink_failures{0};
    std::atomic<uint64_t> last_frame_id{0};
    std::atomic<bool> idr_pending{false};
    std::atomic<uint8_t> idr_reason{1};
    std::atomic<bool> bitrate_pending{false};
    std::atomic<uint8_t> bitrate_mode{1};
    std::atomic<uint32_t> bitrate_bps{0};
    TimestampNs last_idr_ns = 0;
    TimestampNs last_keepalive_ns = 0;
    TimestampNs last_report_ns = 0;
    TimestampNs last_stats_poll_ns = 0;
    ControlPeer peer;
    bool has_peer = false;
    IFrameSink* sink = nullptr;
    IFrameSink* audio_sink = nullptr;

    std::mutex sink_mutex;
    std::mutex stats_mutex;
    SrtStats latest_srt{};

    IFrameSink* currentSink(bool audio) {
        std::lock_guard<std::mutex> lock(sink_mutex);
        if (audio) return audio_sink != nullptr ? audio_sink : sink;
        return sink;
    }

    void accumulateAndReopen() {
        const auto cur = receiver.stats();
        parse_errors.fetch_add(cur.parse_errors);
        messages.fetch_add(cur.messages);
        bytes_received.fetch_add(cur.bytes_received);
        accepted.store(false);
        connected.store(false);
        ++reconnects;
        receiver.close();
        StreamReceiverConfig rcfg{};
        rcfg.local_host = cfg.listen_host;
        rcfg.local_port = cfg.media_port;
        rcfg.latency_ms = cfg.latency_ms;
        rcfg.payload_size = cfg.payload_size;
        rcfg.passphrase = cfg.passphrase;
        rcfg.bind_device = cfg.bind_device;
        rcfg.assembly_window_ns = static_cast<TimestampNs>(cfg.assembly_window_ms) * 1'000'000LL;
        receiver.open(rcfg);
    }

    void sendIdr(uint8_t reason, bool force) {
        const TimestampNs now = srNowNs();
        if (!force && last_idr_ns != 0 && now - last_idr_ns < 200'000'000LL) return;
        if (!has_peer) {
            ++idr_skipped_no_peer;
            return;
        }
        IdrRequest req{};
        req.stream_id = cfg.stream_id;
        req.reason = reason;
        req.last_frame_id = last_frame_id.load();
        if (control.sendIdrRequest(session_id, peer, req)) {
            ++idr_requests_sent;
            last_idr_ns = now;
        }
    }

    void loop() {
        while (!stop.load(std::memory_order_acquire)) {
            const TimestampNs now = srNowNs();
            while (auto cr = control.receive(0)) {
                ++control_rx;
                if (cr.value().type == ControlMessageType::Keepalive) {
                    peer.host = cr.value().peer_host;
                    peer.port = cr.value().peer_port;
                    has_peer = true;
                }
            }
            if (bitrate_pending.exchange(false)) {
                if (has_peer) {
                    BitrateCommand cmd{};
                    cmd.stream_id = cfg.stream_id;
                    cmd.mode = bitrate_mode.load();
                    cmd.bitrate_bps = bitrate_bps.load();
                    control.send(session_id, peer.host, peer.port, ControlMessageType::BitrateCommand,
                                 encodeBitrateCommand(cmd));
                }
            }
            if (idr_pending.exchange(false)) sendIdr(idr_reason.load(), true);
            if (now - last_keepalive_ns >= 200'000'000LL && has_peer) {
                control.sendKeepalive(session_id, peer, srNowMs());
                last_keepalive_ns = now;
            }
            if (now - last_report_ns >= 200'000'000LL && has_peer) {
                FrameReport report{};
                report.frames_completed = frames_completed.load();
                report.frames_incomplete = incomplete_frames.load();
                report.idr_requests = idr_requests_sent.load();
                report.last_frame_id = last_frame_id.load();
                const auto cur = receiver.stats();
                report.recv_messages = messages.load() + cur.messages;
                control.sendFrameReport(session_id, peer, report);
                last_report_ns = now;
            }
            if (last_stats_poll_ns == 0 || now - last_stats_poll_ns >= 100'000'000LL) {
                SrtStats st{};
                if (accepted.load()) st = receiver.srtStats();
                {
                    std::lock_guard<std::mutex> lock(stats_mutex);
                    latest_srt = st;
                }
                last_stats_poll_ns = now;
            }

            if (!accepted.load()) {
                auto ar = receiver.accept(100);
                if (!ar) {
                    if (ar.error().code != ErrorCode::Timeout) {
                        accumulateAndReopen();
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    continue;
                }
                accepted.store(true);
                connected.store(true);
                std::fprintf(stderr, "[sdk-receiver %s] accepted SRT connection\n", cfg.session_name.c_str());
                continue;
            }

            auto ev = receiver.receive(50);
            if (!ev) {
                const ErrorCode code = ev.error().code;
                if (code == ErrorCode::Timeout || code == ErrorCode::InvalidArgument) continue;
                if (code == ErrorCode::Closed || code == ErrorCode::SrtError || code == ErrorCode::InvalidState) {
                    accumulateAndReopen();
                }
                continue;
            }
            auto& event = ev.value();
            if (event.kind == ReceiverEvent::Kind::Complete) {
                ++frames_completed;
                const bool audio = event.frame.kind == MediaKind::Audio;
                if (audio) {
                    ++audio_frames_completed;
                } else {
                    ++video_frames_completed;
                }
                if (!audio) last_frame_id.store(event.frame.frame_id.value());
                if (event.evicted_or_expired > 0) {
                    ++incomplete_frames;
                    if (!audio) sendIdr(1, false);
                }
                CompleteFrame cf{};
                cf.stream_id = event.frame.stream_id.valid() ? event.frame.stream_id : StreamId(cfg.stream_id);
                cf.frame_id = event.frame.frame_id;
                cf.kind = event.frame.kind;
                cf.codec = audio ? cfg.audio_codec : cfg.codec;
                cf.keyframe = event.frame.keyframe;
                cf.complete_ns = event.frame.complete_ns;
                if (audio) {
                    cf.sample_rate = cfg.audio_sample_rate;
                    cf.channels = cfg.audio_channels;
                } else {
                    cf.width = cfg.width;
                    cf.height = cfg.height;
                    cf.fps_num = cfg.fps_num;
                    cf.fps_den = cfg.fps_den;
                }
                cf.payload = std::move(event.payload);
                if (auto* s = currentSink(audio)) {
                    auto pr = s->onCompleteFrame(cf);
                    if (!pr) ++sink_failures;
                }
            } else if (event.kind == ReceiverEvent::Kind::Incomplete) {
                ++incomplete_frames;
                sendIdr(1, false);
            }
        }
        const auto cur = receiver.stats();
        parse_errors.fetch_add(cur.parse_errors);
        messages.fetch_add(cur.messages);
        bytes_received.fetch_add(cur.bytes_received);
        receiver.close();
        accepted.store(false);
        connected.store(false);
        control.close();
    }
};

LvpReceiver::LvpReceiver() : impl_(std::make_unique<Impl>()) {}
LvpReceiver::~LvpReceiver() { stop(); }

Result<void> LvpReceiver::start(const LvpReceiverConfig& config, IFrameSink* sink) {
    if (impl_->worker.joinable()) {
        return makeError(ErrorCode::InvalidState, "LvpReceiver already started");
    }
    if (config.media_port == 0 || config.control_port == 0 || config.session_name.empty()) {
        return makeError(ErrorCode::InvalidArgument, "receiver media/control ports and session required");
    }
    impl_->cfg = config;
    {
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = sink;
    }
    auto co = impl_->control.open(config.control_port, config.bind_device);
    if (!co) {
        return makeError(co.error().code, "receiver control open failed: " + co.error().message);
    }
    auto sid = impl_->control.addSession(config.session_name, ControlSide::B, config.test_key);
    if (!sid) {
        impl_->control.close();
        return makeError(sid.error().code, "receiver control session failed: " + sid.error().message);
    }
    impl_->session_id = sid.value();
    StreamReceiverConfig rcfg{};
    rcfg.local_host = config.listen_host;
    rcfg.local_port = config.media_port;
    rcfg.latency_ms = config.latency_ms;
    rcfg.payload_size = config.payload_size;
    rcfg.passphrase = config.passphrase;
    rcfg.bind_device = config.bind_device;
    rcfg.assembly_window_ns = static_cast<TimestampNs>(config.assembly_window_ms) * 1'000'000LL;
    auto orr = impl_->receiver.open(rcfg);
    if (!orr) {
        impl_->control.close();
        return makeError(orr.error().code, "receiver open failed: " + orr.error().message);
    }
    impl_->stop.store(false, std::memory_order_release);
    impl_->worker = std::thread(&Impl::loop, impl_.get());
    return {};
}

void LvpReceiver::stop() {
    if (!impl_) return;
    impl_->stop.store(true, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->connected.store(false);
}

void LvpReceiver::setFrameSink(IFrameSink* sink) {
    std::lock_guard<std::mutex> lock(impl_->sink_mutex);
    impl_->sink = sink;
}

void LvpReceiver::setAudioSink(IFrameSink* sink) {
    std::lock_guard<std::mutex> lock(impl_->sink_mutex);
    impl_->audio_sink = sink;
}

Result<void> LvpReceiver::setRemoteBitrate(uint8_t mode, uint32_t bitrate_bps) {
    if (mode > 1) return makeError(ErrorCode::InvalidArgument, "invalid bitrate mode");
    impl_->bitrate_mode.store(mode);
    impl_->bitrate_bps.store(bitrate_bps);
    impl_->bitrate_pending.store(true, std::memory_order_release);
    return {};
}

Result<void> LvpReceiver::requestKeyframe(uint8_t reason) {
    impl_->idr_reason.store(reason);
    impl_->idr_pending.store(true, std::memory_order_release);
    return {};
}

bool LvpReceiver::connected() const { return impl_->connected.load(); }

LvpReceiverStats LvpReceiver::stats() const {
    LvpReceiverStats out{};
    out.connected = impl_->connected.load();
    out.frames_completed = impl_->frames_completed.load();
    out.video_frames_completed = impl_->video_frames_completed.load();
    out.audio_frames_completed = impl_->audio_frames_completed.load();
    out.incomplete_frames = impl_->incomplete_frames.load();
    out.parse_errors = impl_->parse_errors.load();
    out.messages = impl_->messages.load();
    out.bytes_received = impl_->bytes_received.load();
    out.idr_requests_sent = impl_->idr_requests_sent.load();
    out.idr_requests_skipped_no_peer = impl_->idr_skipped_no_peer.load();
    out.reconnects = impl_->reconnects.load();
    out.control_rx = impl_->control_rx.load();
    out.sink_failures = impl_->sink_failures.load();
    out.last_frame_id = impl_->last_frame_id.load();
    {
        std::lock_guard<std::mutex> lock(impl_->stats_mutex);
        out.srt = impl_->latest_srt;
    }
    return out;
}

}  // namespace lvp
