#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "lvp/media_adapter.hpp"
#include "lvp/sdk_receiver.hpp"
#include "lvp/sdk_sender.hpp"
#include "lvp/stream_sender.hpp"

using namespace lvp;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <typename Pred>
bool waitUntil(Pred pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        sleepMs(10);
    }
    return pred();
}

struct RecordingEncoderControl : IEncoderControl {
    std::mutex mu;
    std::map<uint16_t, uint32_t> bitrate;
    std::map<uint16_t, int> keyframes;
    std::map<uint16_t, std::set<std::thread::id>> threads;
    std::map<uint16_t, int> active;
    std::map<uint16_t, int> max_active;
    int failures = 0;

    void enter(uint16_t sid) {
        {
            std::lock_guard<std::mutex> lock(mu);
            const int cur = ++active[sid];
            if (cur > max_active[sid]) max_active[sid] = cur;
            threads[sid].insert(std::this_thread::get_id());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    void leave(uint16_t sid) {
        std::lock_guard<std::mutex> lock(mu);
        --active[sid];
    }
    Result<void> setBitrate(StreamId stream_id, uint32_t bitrate_bps) override {
        enter(stream_id.value());
        {
            std::lock_guard<std::mutex> lock(mu);
            bitrate[stream_id.value()] = bitrate_bps;
        }
        leave(stream_id.value());
        return {};
    }
    Result<void> requestKeyframe(StreamId stream_id) override {
        enter(stream_id.value());
        {
            std::lock_guard<std::mutex> lock(mu);
            ++keyframes[stream_id.value()];
        }
        leave(stream_id.value());
        return {};
    }
    int maxActive(uint16_t sid) {
        std::lock_guard<std::mutex> lock(mu);
        return max_active[sid];
    }
    size_t threadCount(uint16_t sid) {
        std::lock_guard<std::mutex> lock(mu);
        return threads[sid].size();
    }
    uint32_t getBitrate(uint16_t sid) {
        std::lock_guard<std::mutex> lock(mu);
        auto it = bitrate.find(sid);
        return it == bitrate.end() ? 0 : it->second;
    }
    int getKeyframes(uint16_t sid) {
        std::lock_guard<std::mutex> lock(mu);
        auto it = keyframes.find(sid);
        return it == keyframes.end() ? 0 : it->second;
    }
};

struct CollectingSink : IFrameSink {
    std::mutex mu;
    std::vector<CompleteFrame> frames;
    Result<void> onCompleteFrame(const CompleteFrame& frame) override {
        std::lock_guard<std::mutex> lock(mu);
        if (frames.size() < 1000) frames.push_back(frame);
        return {};
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(mu);
        return frames.size();
    }
    std::vector<CompleteFrame> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return frames;
    }
};

MediaFrame makeFrame(uint64_t seq, size_t size, bool key, uint8_t seed) {
    MediaFrame f{};
    f.codec = CodecType::H264;
    f.keyframe = key;
    f.pts_ns = static_cast<TimestampNs>(seq) * 33'333'333LL;
    f.width = 640;
    f.height = 360;
    f.fps_num = 30;
    f.fps_den = 1;
    f.payload.resize(size);
    for (size_t i = 0; i < size; ++i) {
        f.payload[i] = static_cast<uint8_t>((seq * 17u + seed + i) & 0xFF);
    }
    return f;
}

}  // namespace

int main() {
    RecordingEncoderControl enc;
    CollectingSink sinkA, sinkB;

    LvpReceiverConfig rcfgA{};
    rcfgA.listen_host = "127.0.0.1";
    rcfgA.media_port = 31101;
    rcfgA.control_port = 31201;
    rcfgA.session_name = "sdkA";
    rcfgA.latency_ms = 40;
    rcfgA.assembly_window_ms = 100;
    rcfgA.stream_id = 1;
    rcfgA.codec = CodecType::H264;
    rcfgA.width = 640;
    rcfgA.height = 360;
    rcfgA.fps_num = 30;
    rcfgA.fps_den = 1;

    LvpReceiverConfig rcfgB = rcfgA;
    rcfgB.media_port = 31102;
    rcfgB.control_port = 31202;
    rcfgB.session_name = "sdkB";
    rcfgB.stream_id = 2;

    LvpReceiver recvA, recvB;
    CHECK(recvA.start(rcfgA, &sinkA).hasValue());
    CHECK(recvB.start(rcfgB, &sinkB).hasValue());

    SdkLaneConfig laneA{};
    laneA.name = "A";
    laneA.session_name = "sdkA";
    laneA.srt.remote_host = "127.0.0.1";
    laneA.srt.remote_port = 31101;
    laneA.srt.latency_ms = 40;
    laneA.srt.maxbw_bps = 6'000'000;
    laneA.srt.payload_size = 1316;
    laneA.srt.connect_timeout_ms = 500;
    laneA.control_port = 31201;
    laneA.stream_id = 1;
    laneA.budget_ms = 150;
    laneA.encoder_control = &enc;

    SdkLaneConfig laneB = laneA;
    laneB.name = "B";
    laneB.session_name = "sdkB";
    laneB.srt.remote_port = 31102;
    laneB.control_port = 31202;
    laneB.stream_id = 2;

    LvpSenderConfig scfg{};
    scfg.lanes = {laneA, laneB};
    LvpSender sender;
    CHECK(sender.start(scfg).hasValue());
    CHECK(waitUntil([&]() { return sender.connected("A") && sender.connected("B"); }, 3000));
    CHECK(waitUntil([&]() { return recvA.connected() && recvB.connected(); }, 3000));

    // Exercise the serialized encoder command queue with manual bitrate/keyframe commands.
    CHECK(sender.setBitrate("A", 2'500'000, false).hasValue());
    CHECK(sender.requestKeyframe("A").hasValue());
    CHECK(waitUntil([&]() { return enc.getBitrate(1) == 2'500'000 && enc.getKeyframes(1) >= 1; }, 2000));

    // Push 20 frames per lane; first frame of each lane is a keyframe.
    for (uint64_t seq = 0; seq < 20; ++seq) {
        const bool key = (seq % 10 == 0);
        auto fa = makeFrame(seq, 900, key, 0x11);
        auto fb = makeFrame(seq, 1400, key, 0x77);
        CHECK(sender.pushEncodedFrame("A", fa).hasValue());
        CHECK(sender.pushEncodedFrame("B", fb).hasValue());
        sleepMs(20);
    }

    CHECK(waitUntil([&]() { return sinkA.count() >= 15 && sinkB.count() >= 15; }, 3000));
    auto framesA = sinkA.snapshot();
    auto framesB = sinkB.snapshot();
    CHECK(framesA.size() >= 15);
    CHECK(framesB.size() >= 15);
    // Lane isolation: payload sizes and stream ids must not cross lanes.
    bool a_ok = framesA[0].keyframe;
    for (size_t i = 0; i < std::min<size_t>(15, framesA.size()); ++i) {
        if (framesA[i].stream_id.value() != 1 || framesA[i].payload.size() != 900 ||
            framesA[i].codec != CodecType::H264) {
            a_ok = false;
        }
    }
    bool b_ok = true;
    for (size_t i = 0; i < std::min<size_t>(15, framesB.size()); ++i) {
        if (framesB[i].stream_id.value() != 2 || framesB[i].payload.size() != 1400) {
            b_ok = false;
        }
    }
    CHECK(a_ok);
    CHECK(b_ok);

    // Receiver A -> sender lane A manual 2 Mbps; lane B must remain adaptive.
    CHECK(recvA.setRemoteBitrate(0, 2'000'000).hasValue());
    CHECK(waitUntil([&]() {
        const auto st = sender.stats();
        for (const auto& l : st.lanes) {
            if (l.name == "A") return !l.adaptive && l.target_bitrate_bps == 2'000'000;
        }
        return false;
    }, 2000));
    CHECK(enc.getBitrate(1) == 2'000'000);
    {
        const auto st = sender.stats();
        bool found_b_adaptive = false;
        for (const auto& l : st.lanes) {
            if (l.name == "B") found_b_adaptive = l.adaptive;
        }
        CHECK(found_b_adaptive);
    }

    // Sender SDK API manual override on lane B.
    CHECK(sender.setBitrate("B", 1'500'000, false).hasValue());
    CHECK(waitUntil([&]() { return enc.getBitrate(2) == 1'500'000; }, 2000));
    // Adaptive can be re-enabled on lane A via receiver command.
    CHECK(recvA.setRemoteBitrate(1, 0).hasValue());
    CHECK(waitUntil([&]() {
        const auto st = sender.stats();
        for (const auto& l : st.lanes) {
            if (l.name == "A") return l.adaptive;
        }
        return false;
    }, 2000));

    // Per-lane IDR requests.
    CHECK(recvA.requestKeyframe(1).hasValue());
    CHECK(waitUntil([&]() { return enc.getKeyframes(1) >= 1; }, 2000));
    CHECK(recvB.requestKeyframe(1).hasValue());
    CHECK(waitUntil([&]() { return enc.getKeyframes(2) >= 1; }, 2000));
    CHECK(enc.maxActive(1) == 1);
    CHECK(enc.threadCount(1) == 1u);

    // Frame reports flow back from receivers.
    CHECK(waitUntil([&]() {
        const auto st = sender.stats();
        for (const auto& l : st.lanes) {
            if (l.name == "A" && l.report_complete > 0) return true;
            if (l.name == "B" && l.report_complete > 0) return true;
        }
        return false;
    }, 2000));

    const auto final_sender = sender.stats();
    for (const auto& l : final_sender.lanes) {
        CHECK(l.frames_pushed == 20);
        CHECK(l.frames_sent > 0);
        if (l.name == "A") {
            CHECK(l.encoder_commands_applied >= 2);
            CHECK(l.encoder_command_max_latency_ns > 0);
        }
        CHECK(l.encoder_control_failures == 0);
    }
    const auto rstatsA = recvA.stats();
    const auto rstatsB = recvB.stats();
    CHECK(rstatsA.frames_completed >= 15);
    CHECK(rstatsB.frames_completed >= 15);
    CHECK(rstatsA.parse_errors == 0);
    CHECK(rstatsB.parse_errors == 0);

    std::printf("SDK sender lanes: pushed=%llu sent=%llu report_complete=%llu; recvA=%llu recvB=%llu\n",
                static_cast<unsigned long long>(final_sender.lanes[0].frames_pushed),
                static_cast<unsigned long long>(final_sender.lanes[0].frames_sent),
                static_cast<unsigned long long>(final_sender.lanes[0].report_complete),
                static_cast<unsigned long long>(rstatsA.frames_completed),
                static_cast<unsigned long long>(rstatsB.frames_completed));

    sender.stop();
    recvA.stop();
    recvB.stop();

    // Audio over the same SRT connection/stream multiplexer: video stream_id=1
    // and audio stream_id=2 with LVP header audio flag, codec OPUS.
    {
        CollectingSink videoSink, audioSink;
        LvpReceiverConfig avcfg{};
        avcfg.listen_host = "127.0.0.1";
        avcfg.media_port = 32101;
        avcfg.control_port = 32201;
        avcfg.session_name = "sdkAV";
        avcfg.latency_ms = 40;
        avcfg.assembly_window_ms = 100;
        avcfg.stream_id = 1;
        avcfg.codec = CodecType::H264;
        avcfg.audio_codec = CodecType::OPUS;
        avcfg.audio_sample_rate = 48000;
        avcfg.audio_channels = 1;
        LvpReceiver recvAV;
        CHECK(recvAV.start(avcfg, &videoSink).hasValue());
        recvAV.setAudioSink(&audioSink);

        SdkLaneConfig lane{};
        lane.name = "AV";
        lane.session_name = "sdkAV";
        lane.srt.remote_host = "127.0.0.1";
        lane.srt.remote_port = 32101;
        lane.srt.latency_ms = 40;
        lane.srt.maxbw_bps = 6'000'000;
        lane.srt.payload_size = 1316;
        lane.srt.connect_timeout_ms = 500;
        lane.control_port = 32201;
        lane.stream_id = 1;
        lane.budget_ms = 150;
        lane.adaptive = false;
        LvpSenderConfig avscfg{};
        avscfg.lanes = {lane};
        LvpSender avsender;
        CHECK(avsender.start(avscfg).hasValue());
        CHECK(waitUntil([&]() { return avsender.connected("AV") && recvAV.connected(); }, 3000));

        for (uint64_t seq = 0; seq < 15; ++seq) {
            const bool key = (seq % 10 == 0);
            auto vf = makeFrame(seq, 700, key, 0x33);
            CHECK(avsender.pushEncodedFrame("AV", vf).hasValue());
            if (seq < 10) {
                MediaFrame af{};
                af.stream_id = StreamId(2);
                af.kind = MediaKind::Audio;
                af.codec = CodecType::OPUS;
                af.keyframe = true;
                af.is_reference = false;
                af.disposable = true;
                af.pts_ns = static_cast<TimestampNs>(seq) * 20'000'000LL;
                af.sample_rate = 48000;
                af.channels = 1;
                af.payload.assign(180, static_cast<uint8_t>(seq + 0xA0));
                CHECK(avsender.pushEncodedFrame("AV", af).hasValue());
            }
            sleepMs(20);
        }
        CHECK(waitUntil([&]() { return videoSink.count() >= 15 && audioSink.count() >= 10; }, 3000));
        const auto vframes = videoSink.snapshot();
        const auto aframes = audioSink.snapshot();
        CHECK(vframes.size() == 15);
        CHECK(aframes.size() == 10);
        bool av_ok = true;
        for (const auto& f : vframes) {
            if (f.kind != MediaKind::Video || f.stream_id.value() != 1 || f.codec != CodecType::H264) av_ok = false;
        }
        for (const auto& f : aframes) {
            if (f.kind != MediaKind::Audio || f.stream_id.value() != 2 || f.codec != CodecType::OPUS ||
                f.sample_rate != 48000 || f.channels != 1 || f.payload.size() != 180) {
                av_ok = false;
            }
        }
        CHECK(av_ok);
        const auto avstats = recvAV.stats();
        CHECK(avstats.video_frames_completed == 15);
        CHECK(avstats.audio_frames_completed == 10);
        CHECK(avstats.incomplete_frames == 0);
        std::printf("SDK A/V: video=%llu audio=%llu\n",
                    static_cast<unsigned long long>(avstats.video_frames_completed),
                    static_cast<unsigned long long>(avstats.audio_frames_completed));
        avsender.stop();
        recvAV.stop();
    }

    if (g_failures == 0) {
        std::printf("PASS: SDK sender/receiver adapter tests (video + audio)\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d checks\n", g_failures);
    return 1;
}
