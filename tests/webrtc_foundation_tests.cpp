#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lvp/link_aware_controller.hpp"
#include "lvp/link_monitor.hpp"
#include "lvp/media_transport.hpp"
#include "lvp/qos.hpp"
#include "lvp/radio_control.hpp"

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        ++g_checks;                                                                              \
        if (!(cond)) {                                                                           \
            ++g_failures;                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
        }                                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                                           \
    do {                                                                                         \
        ++g_checks;                                                                              \
        const auto va = (a);                                                                     \
        const auto vb = (b);                                                                     \
        if (!(va == vb)) {                                                                       \
            ++g_failures;                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b);          \
        }                                                                                        \
    } while (0)

using namespace lvp;

LinkMetrics goodMetrics(uint32_t link_id = 1) {
    LinkMetrics m{};
    m.link_id = link_id;
    m.available = true;
    m.state = LinkState::Up;
    m.snr_db = 25.0;
    m.loss_rate = 0.0;
    m.per = 0.0;
    m.rtt_ms = 10.0;
    m.queue_delay_ms = 5.0;
    m.bandwidth_estimate_bps = 8'000'000;
    return m;
}

void testNullLinkMonitor() {
    NullLinkMonitor monitor;
    monitor.start();
    const LinkMetrics m = monitor.latest(3);
    CHECK(!m.available);
    CHECK_EQ(m.link_id, 3u);
    monitor.stop();
}

void testSimulatedLinkMonitor() {
    SimulatedLinkConfig cfg{};
    cfg.link_id = 7;
    cfg.auto_thread = false;
    cfg.initial = goodMetrics(7);
    cfg.initial.snr_db = 24.0;

    LinkMetrics degraded = goodMetrics(7);
    degraded.state = LinkState::Degraded;
    degraded.snr_db = 8.0;
    degraded.loss_rate = 0.12;

    LinkMetrics down{};
    down.link_id = 7;
    down.available = false;
    down.state = LinkState::Down;

    cfg.scenario.push_back(LinkScenarioStep{100, degraded});
    cfg.scenario.push_back(LinkScenarioStep{200, down});

    SimulatedLinkMonitor monitor(cfg);
    int callbacks = 0;
    LinkMetrics last{};
    monitor.setCallback([&](const LinkMetrics& m) {
        ++callbacks;
        last = m;
    });

    monitor.advance(0);
    CHECK_EQ(callbacks, 1);
    CHECK(monitor.latest(7).available);
    CHECK_EQ(monitor.latest(7).state, LinkState::Up);
    CHECK(!monitor.latest(8).available);

    monitor.advance(100);
    CHECK_EQ(callbacks, 2);
    CHECK_EQ(last.state, LinkState::Degraded);
    CHECK_EQ(last.snr_db, 8.0);
    CHECK_EQ(monitor.latest(7).loss_rate, 0.12);

    monitor.advance(200);
    CHECK_EQ(callbacks, 3);
    CHECK(!last.available);
    CHECK_EQ(last.state, LinkState::Down);

    LinkMetrics manual = goodMetrics(7);
    manual.snr_db = 30.0;
    monitor.setMetrics(manual);
    CHECK_EQ(callbacks, 4);
    CHECK_EQ(monitor.latest(7).snr_db, 30.0);
}

void testLinkAwareController() {
    LinkAwareConfig cfg{};
    cfg.min_bitrate_bps = 500'000;
    cfg.max_bitrate_bps = 8'000'000;
    cfg.initial_bitrate_bps = 4'000'000;
    cfg.min_change_interval_ns = 500'000'000;
    cfg.stable_hold_ns = 2'000'000'000;

    LinkAwareController controller(cfg, 0);
    CHECK_EQ(controller.currentBitrate(), 4'000'000u);

    // First good sample starts the stable-good hold window; no immediate increase.
    auto u0 = controller.update(0, goodMetrics());
    CHECK(!u0.changed);
    CHECK_EQ(u0.reason, "good_hold");

    // After stable hold, increase by 10%.
    auto u1 = controller.update(2'000'000'000, goodMetrics());
    CHECK(u1.changed);
    CHECK_EQ(u1.reason, "increase");
    CHECK_EQ(controller.currentBitrate(), 4'400'000u);

    // Degrade inside min change interval is suppressed.
    LinkMetrics lossy = goodMetrics();
    lossy.loss_rate = 0.10;
    auto u2 = controller.update(2'200'000'000, lossy);
    CHECK(!u2.changed);
    CHECK_EQ(u2.reason, "degrade_suppressed");

    // After min change interval, loss degrades by 20%.
    auto u3 = controller.update(2'600'000'000, lossy);
    CHECK(u3.changed);
    CHECK_EQ(u3.reason, "degrade");
    CHECK_EQ(controller.currentBitrate(), 3'520'000u);

    // Low SNR also degrades once min interval has elapsed.
    LinkMetrics weak = goodMetrics();
    weak.snr_db = 8.0;
    auto u4 = controller.update(3'200'000'000, weak);
    CHECK(u4.changed);
    CHECK_EQ(u4.reason, "degrade");
    CHECK_EQ(controller.currentBitrate(), 2'816'000u);

    // Bandwidth cap takes precedence over slow increase.
    LinkMetrics capped = goodMetrics();
    capped.bandwidth_estimate_bps = 1'000'000;  // 0.8 * 1M = 800k cap
    auto u5 = controller.update(4'000'000'000, capped);
    CHECK(u5.changed);
    CHECK_EQ(u5.reason, "bandwidth_cap");
    CHECK_EQ(controller.currentBitrate(), 800'000u);

    // Unavailable link holds the target and resets the good window.
    auto u6 = controller.update(5'000'000'000, LinkMetrics{});
    CHECK(!u6.changed);
    CHECK_EQ(u6.reason, "link_unavailable");
    CHECK_EQ(controller.currentBitrate(), 800'000u);

    // Recovery to good starts a fresh hold; no increase before stable_hold.
    auto u7 = controller.update(5'100'000'000, goodMetrics());
    CHECK(!u7.changed);
    CHECK_EQ(u7.reason, "good_hold");
    auto u8 = controller.update(5'500'000'000, goodMetrics());
    CHECK(!u8.changed);
    CHECK_EQ(u8.reason, "increase_suppressed");
    auto u9 = controller.update(7'100'000'000, goodMetrics());
    CHECK(u9.changed);
    CHECK_EQ(u9.reason, "increase");
    CHECK_EQ(controller.currentBitrate(), 880'000u);
    CHECK(controller.changeCount() >= 5);
}

void testQosAndRadio() {
    NoopQosMapper qos;
    CHECK(qos.apply(TrafficClass::Control, -1).hasValue());
    CHECK_EQ(qos.policy(TrafficClass::Control).dscp, -1);
    CHECK_EQ(std::string(trafficClassName(TrafficClass::Telemetry)), std::string("telemetry"));

    NullRadioControl radio;
    auto caps = radio.capabilities();
    CHECK(caps.hasValue());
    CHECK(!caps.value().supported);
    LinkConfig cfg{};
    cfg.link_id = 2;
    auto r = radio.applyLinkConfig(cfg);
    CHECK(!r.hasValue());
    CHECK(r.error().code == ErrorCode::NotSupported);
}

class MockTransport final : public MediaTransport {
public:
    TransportKind kind() const override { return TransportKind::Mock; }
    Result<void> open(const TransportConfig& config) override {
        config_ = config;
        open_ = true;
        return {};
    }
    void close() override { open_ = false; }
    bool connected() const override { return open_; }
    Result<void> sendFrame(const MediaFrame& frame) override {
        ++stats_.frames_sent;
        stats_.bytes_sent += frame.payload.size();
        return {};
    }
    Result<void> sendData(TrafficClass tc, std::span<const uint8_t> payload) override {
        ++stats_.data_messages_sent;
        stats_.bytes_sent += payload.size();
        if (tc == TrafficClass::Control) ++control_messages_;
        return {};
    }
    void setFrameCallback(FrameCallback cb) override { frame_cb_ = std::move(cb); }
    void setDataCallback(DataCallback cb) override { data_cb_ = std::move(cb); }
    Result<void> poll(int) override { return {}; }
    TransportStats stats() const override { return stats_; }

    uint64_t controlMessages() const { return control_messages_; }

private:
    TransportConfig config_{};
    bool open_ = false;
    TransportStats stats_{};
    FrameCallback frame_cb_;
    DataCallback data_cb_;
    uint64_t control_messages_ = 0;
};

void testMediaTransportBoundary() {
    MockTransport transport;
    TransportConfig cfg{};
    cfg.kind = TransportKind::WebRtc;
    cfg.preferred_codec = CodecType::H265;
    cfg.enable_nack = true;
    CHECK(transport.open(cfg).hasValue());
    CHECK(transport.connected());
    CHECK_EQ(std::string(transportKindName(transport.kind())), std::string("mock"));
    CHECK_EQ(std::string(transportKindName(TransportKind::WebRtc)), std::string("webrtc"));

    MediaFrame frame{};
    frame.codec = CodecType::H265;
    frame.keyframe = true;
    frame.payload = {1, 2, 3, 4};
    CHECK(transport.sendFrame(frame).hasValue());
    const uint8_t control[] = {0x10, 0x20};
    CHECK(transport.sendData(TrafficClass::Control, control).hasValue());
    CHECK_EQ(transport.stats().frames_sent, 1u);
    CHECK_EQ(transport.stats().bytes_sent, 6u);
    CHECK_EQ(transport.controlMessages(), 1u);
    transport.close();
    CHECK(!transport.connected());
}

}  // namespace

int main() {
    testNullLinkMonitor();
    testSimulatedLinkMonitor();
    testLinkAwareController();
    testQosAndRadio();
    testMediaTransportBoundary();
    std::printf("webrtc_foundation_tests: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
