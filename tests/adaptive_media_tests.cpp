#include "lvp/adaptive_media.hpp"
#include "lvp/security_identity.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace lvp;

namespace {

int failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++failures;
    }
}

LinkMetrics goodLink() {
    LinkMetrics m{};
    m.available = true;
    m.state = LinkState::Up;
    m.snr_db = 28.0;
    m.rssi_dbm = -50.0;
    m.loss_rate = 0.0;
    m.rtt_ms = 10.0;
    m.queue_delay_ms = 0.0;
    m.bandwidth_estimate_bps = 2'000'000;
    return m;
}

}  // namespace

int main() {
    // Feedback roundtrip.
    TransportFeedback fb{};
    fb.sequence = 42;
    fb.timestamp_ns = 123456789;
    fb.packet_loss_rate = 0.075;
    fb.rtt_ms = 33.5;
    fb.jitter_ms = 4.25;
    fb.queue_delay_ms = 12.0;
    fb.recv_bitrate_bps = 720'000;
    fb.bandwidth_estimate_bps = 1'500'000;
    fb.packets_received = 500;
    fb.packets_lost = 17;
    fb.snr_db = 19.5;
    fb.rssi_dbm = -62.0;
    fb.radio_available = true;
    fb.link_available = true;
    const auto wire = encodeTransportFeedback(fb);
    auto decoded = decodeTransportFeedback(wire);
    check(decoded.hasValue(), "feedback decode should succeed");
    if (decoded.hasValue()) {
        const auto& d = decoded.value();
        check(d.sequence == 42, "feedback seq");
        check(d.timestamp_ns == 123456789, "feedback ts");
        check(std::fabs(d.packet_loss_rate - 0.075) < 1e-6, "feedback loss");
        check(std::fabs(d.rtt_ms - 33.5) < 1e-6, "feedback rtt");
        check(std::fabs(d.jitter_ms - 4.25) < 1e-6, "feedback jitter");
        check(d.recv_bitrate_bps == 720'000, "feedback recv bitrate");
        check(d.bandwidth_estimate_bps == 1'500'000, "feedback bw estimate");
        check(d.packets_received == 500 && d.packets_lost == 17, "feedback counts");
        check(d.radio_available && d.link_available, "feedback flags");
    }
    check(!decodeTransportFeedback(std::vector<uint8_t>(10, 0)).hasValue(),
          "bad feedback size should fail");

    // RTCP RR codec.
    RtcpReceiverReport rr{};
    rr.sender_ssrc = 0x11223344;
    rr.source_ssrc = 0x55667788;
    rr.fraction_lost = 7;
    rr.cumulative_lost = 1234;
    rr.extended_highest_seq = 999;
    rr.jitter = 55;
    rr.lsr = 0x01020304;
    rr.dlsr = 0x00001111;
    const auto rr_wire = encodeRtcpReceiverReport(rr);
    check(rr_wire.size() == 32, "RR encode size");
    check(rr_wire[0] == 0x81 && rr_wire[1] == 201, "RR header");
    auto rr_dec = decodeRtcpReceiverReport(rr_wire);
    check(rr_dec.hasValue(), "RR decode");
    if (rr_dec.hasValue()) {
        check(rr_dec.value().sender_ssrc == rr.sender_ssrc, "RR sender ssrc");
        check(rr_dec.value().source_ssrc == rr.source_ssrc, "RR source ssrc");
        check(rr_dec.value().fraction_lost == 7, "RR fraction lost");
        check(rr_dec.value().cumulative_lost == 1234, "RR cumulative lost");
        check(rr_dec.value().jitter == 55, "RR jitter");
        check(rr_dec.value().lsr == rr.lsr && rr_dec.value().dlsr == rr.dlsr, "RR lsr/dlsr");
    }

    // MediaController adaptive budget.
    MediaControllerConfig mc{};
    mc.initial_bitrate_bps = 1'000'000;
    mc.min_bitrate_bps = 300'000;
    mc.max_bitrate_bps = 4'000'000;
    mc.initial_width = 320;
    mc.initial_height = 180;
    mc.initial_fps = 30;
    mc.initial_gdr_period_frames = 30;
    mc.gdr_min_period_frames = 10;
    mc.gdr_max_period_frames = 30;
    mc.min_change_interval_ns = 500'000'000;
    MediaController controller(mc, 0);
    TransportFeedback clean{};
    clean.link_available = true;
    const auto b0 = controller.current();
    check(b0.refresh_mode == RefreshMode::Gdr, "controller default GDR mode");

    auto b1 = controller.update(1'000'000'000LL, clean, goodLink());
    check(b1.reason == "increase", "controller clean should increase");
    check(b1.bitrate_bps > b0.bitrate_bps, "controller clean bitrate up");
    check(b1.width >= b0.width && b1.height >= b0.height, "controller clean resolution up");

    TransportFeedback loss{};
    loss.packet_loss_rate = 0.20;
    loss.link_available = true;
    auto b2 = controller.update(2'000'000'000LL, loss, goodLink());
    check(b2.reason == "severe_degrade", "controller loss severe degrade");
    check(b2.bitrate_bps < b1.bitrate_bps, "controller loss bitrate down");
    check(b2.fps < b1.fps, "controller loss fps down");
    check(b2.width < b1.width && b2.height < b1.height, "controller loss resolution down");
    check(b2.gdr_period_frames < b1.gdr_period_frames, "controller loss GDR period down");
    check(b2.fec_percentage > b1.fec_percentage, "controller loss FEC up");
    check(b2.request_idr, "controller severe loss requests IDR fallback");

    auto b2b = controller.update(2'100'000'000LL, loss, goodLink());
    check(b2b.bitrate_bps == b2.bitrate_bps && b2b.fps == b2.fps,
          "controller rate-limits repeated degradation");

    TransportFeedback recovered{};
    recovered.link_available = true;
    auto b3 = controller.update(3'000'000'000LL, recovered, goodLink());
    check(b3.reason == "increase", "controller recovery increases");
    check(b3.bitrate_bps > b2.bitrate_bps, "controller recovery bitrate up");
    check(b3.gdr_period_frames > b2.gdr_period_frames, "controller recovery GDR period up");
    check(!b3.request_idr, "controller recovery no IDR request");

    // Radio metrics drive degradation even with clean transport feedback.
    MediaController radio_ctrl(mc, 0);
    LinkMetrics bad = goodLink();
    bad.snr_db = 7.0;
    bad.rssi_dbm = -90.0;
    auto br = radio_ctrl.update(1'000'000'000LL, clean, bad);
    check(br.reason == "severe_degrade", "radio low SNR triggers severe degrade");
    check(br.bitrate_bps < mc.initial_bitrate_bps, "radio degrade bitrate");

    // Bandwidth cap enforcement.
    MediaControllerConfig cap_cfg = mc;
    cap_cfg.initial_bitrate_bps = 3'000'000;
    cap_cfg.max_bitrate_bps = 4'000'000;
    MediaController cap_ctrl(cap_cfg, 0);
    TransportFeedback cap_fb{};
    cap_fb.link_available = true;
    cap_fb.bandwidth_estimate_bps = 1'000'000;
    auto bcap = cap_ctrl.update(1'000'000'000LL, cap_fb, goodLink());
    check(bcap.bandwidth_estimate_bps == 1'000'000, "controller stores bandwidth estimate");
    check(bcap.bitrate_bps <= 800'000, "controller applies bandwidth utilization cap");

    // Adaptive jitter buffer.
    JitterBufferConfig jc{};
    jc.initial_ms = 100;
    jc.min_ms = 40;
    jc.max_ms = 400;
    jc.min_change_interval_ns = 500'000'000;
    AdaptiveJitterBuffer jb(jc, 0);
    check(jb.currentMs() == 100, "jitter initial");
    TransportFeedback jitter_fb{};
    jitter_fb.packet_loss_rate = 0.2;
    jitter_fb.rtt_ms = 100.0;
    jitter_fb.jitter_ms = 30.0;
    jitter_fb.queue_delay_ms = 20.0;
    int j1 = jb.update(jitter_fb, 1'000'000'000LL);
    check(j1 > 100 && j1 <= 400, "jitter expands under loss/rtt");
    check(jb.updates() == 1, "jitter update count");
    TransportFeedback jitter_good{};
    int j2 = jb.update(jitter_good, 2'000'000'000LL);
    check(j2 < j1, "jitter shrinks on recovery");

    // Bounded frame queue.
    BoundedFrameQueue q(2, 200);
    BoundedFrameQueue::Frame f{1, 100, false};
    check(q.push(f), "queue push 1");
    f.id = 2;
    check(q.push(f), "queue push 2");
    f.id = 3;
    check(q.push(f), "queue push 3 drops oldest");
    check(q.dropped() == 1 && q.frames() == 2 && q.bytes() == 200, "queue bounds");
    BoundedFrameQueue::Frame out{};
    check(q.pop(&out) && out.id == 2, "queue FIFO after drop");
    check(q.pop(&out) && out.id == 3, "queue second pop");

    // Token bucket pacer.
    TokenBucketPacer pacer(8000, 1000, 0);  // 1000 bytes/s
    check(pacer.consume(1000, 0), "pacer initial burst");
    check(!pacer.consume(100, 0), "pacer rejects beyond burst");
    check(pacer.waitTimeNs(100, 0) >= 99'000'000ULL &&
              pacer.waitTimeNs(100, 0) <= 101'000'000ULL,
          "pacer wait time");
    check(pacer.consume(100, 100'000'000LL), "pacer refills after wait");
    pacer.setBitrate(80'000);  // 10x faster
    check(pacer.waitTimeNs(100, 100'000'000LL) == 0 ||
              pacer.waitTimeNs(100, 100'000'000LL) < 20'000'000ULL,
          "pacer bitrate update");

    // Priority QoS scheduler: control never starves behind video.
    PriorityQosScheduler sched(100);
    check(sched.enqueue(TrafficClass::Video, std::vector<uint8_t>(60, 1)), "qos video");
    check(sched.enqueue(TrafficClass::Control, std::vector<uint8_t>(60, 2)),
          "qos control evicts video");
    check(sched.dropped(TrafficClass::Video) == 1, "qos video dropped");
    check(sched.enqueue(TrafficClass::Telemetry, std::vector<uint8_t>(30, 3)),
          "qos telemetry fits");
    PriorityQosScheduler::Packet pkt{};
    check(sched.dequeue(&pkt) && pkt.tc == TrafficClass::Control,
          "qos control dequeued first");
    check(sched.dequeue(&pkt) && pkt.tc == TrafficClass::Telemetry,
          "qos telemetry dequeued second");

    PriorityQosScheduler order_sched(1000);
    check(order_sched.enqueue(TrafficClass::Video, std::vector<uint8_t>(10, 1)), "order video");
    check(order_sched.enqueue(TrafficClass::Telemetry, std::vector<uint8_t>(10, 2)),
          "order telemetry");
    check(order_sched.enqueue(TrafficClass::Control, std::vector<uint8_t>(10, 3)),
          "order control");
    PriorityQosScheduler::Packet order[3]{};
    check(order_sched.dequeue(&order[0]) && order[0].tc == TrafficClass::Control, "order 1");
    check(order_sched.dequeue(&order[1]) && order[1].tc == TrafficClass::Telemetry, "order 2");
    check(order_sched.dequeue(&order[2]) && order[2].tc == TrafficClass::Video, "order 3");

    // DSCP policy mapping.
    DscpQosMapper mapper(46, 34, 34);
    check(mapper.policy(TrafficClass::Control).dscp == 46, "dscp control");
    check(mapper.policy(TrafficClass::Telemetry).dscp == 34, "dscp telemetry");
    check(mapper.policy(TrafficClass::Video).dscp == 34, "dscp video");

    // Security identity fingerprint normalization / verification.
    check(normalizeFingerprint("ab:cd:ef") == "ABCDEF", "fingerprint normalize");
    check(fingerprintMatches("ab:cd:ef", "AB:CD:EF"), "fingerprint match normalized");
    check(!fingerprintMatches("AB:CD:EF", "AB:CD:00"), "fingerprint mismatch");
    check(!fingerprintMatches("", "AB:CD:EF"), "empty expected fingerprint must not verify");
    check(!certificateIdentityFromPem("not a pem").hasValue(), "invalid PEM rejected");

    if (failures == 0) {
        std::printf("adaptive_media_tests: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "adaptive_media_tests: %d failures\n", failures);
    return 1;
}
