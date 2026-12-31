#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "lvp/budget_controller.hpp"
#include "lvp/buffer_pool.hpp"
#include "lvp/control_channel.hpp"
#include "lvp/encoder_command_queue.hpp"
#include "lvp/frame.hpp"
#include "lvp/frame_assembler.hpp"
#include "lvp/stream_receiver.hpp"
#include "lvp/stream_sender.hpp"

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

uint16_t pickFreeUdpPort() {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

void testAssemblerPayload() {
    SteadyClock clock;
    FrameAssembler assembler(clock, 8, 4096, 60'000'000);
    LvpFrameHeader h{};
    h.stream_id = 1;
    h.frame_id = 42;
    h.fragment_count = 3;
    h.frame_type = FrameType::Idr;
    h.flags = kFlagKeyframe | kFlagReference;
    std::vector<uint8_t> f0 = {1, 2, 3};
    std::vector<uint8_t> f1 = {4, 5, 6, 7};
    std::vector<uint8_t> f2 = {8, 9};
    AssembledFrame completed{};
    std::vector<uint8_t> assembled;
    h.fragment_index = 2;
    CHECK(assembler.insert(h, f2, 100, &completed, &assembled) == FrameAssembler::InsertResult::Incomplete);
    h.fragment_index = 0;
    CHECK(assembler.insert(h, f0, 101, &completed, &assembled) == FrameAssembler::InsertResult::Incomplete);
    h.fragment_index = 1;
    CHECK(assembler.insert(h, f1, 102, &completed, &assembled) == FrameAssembler::InsertResult::Completed);
    const std::vector<uint8_t> expected = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    CHECK(assembled == expected);
}

void testBudgetController() {
    BudgetConfig cfg{};
    cfg.min_bitrate_bps = 1'500'000;
    cfg.max_bitrate_bps = 6'000'000;
    cfg.initial_bitrate_bps = 4'000'000;
    BudgetController budget(cfg, 0);
    SrtStats s0{};
    s0.pkt_sent = 1000;
    auto u0 = budget.update(0, s0);
    CHECK(!u0.changed);
    CHECK_EQ(budget.currentBitrate(), 4'000'000u);

    SrtStats s1{};
    s1.pkt_sent = 1100;
    s1.pkt_snd_loss = 20;  // 20% loss delta
    auto u1 = budget.update(600'000'000, s1);
    CHECK(u1.changed);
    CHECK_EQ(u1.reason, "degrade");
    CHECK_EQ(budget.currentBitrate(), 3'200'000u);

    // Within min interval: another degrade must be suppressed.
    SrtStats s1b = s1;
    s1b.pkt_sent = 1150;
    s1b.pkt_snd_loss = 30;
    auto u2 = budget.update(700'000'000, s1b);
    CHECK(!u2.changed);

    // Stable hold elapsed: slow increase by 10%.
    SrtStats s2{};
    s2.pkt_sent = 2150;
    s2.pkt_snd_loss = 30;
    s2.ms_snd_buf = 0;
    auto u3 = budget.update(2'900'000'000, s2);
    CHECK(u3.changed);
    CHECK_EQ(u3.reason, "increase");
    CHECK_EQ(budget.currentBitrate(), 3'520'000u);

    // Clamp at min.
    BudgetConfig low{};
    low.min_bitrate_bps = 1'500'000;
    low.max_bitrate_bps = 2'000'000;
    low.initial_bitrate_bps = 1'600'000;
    low.min_change_interval_ns = 0;
    BudgetController b2(low, 0);
    SrtStats a{};
    a.pkt_sent = 100;
    b2.update(0, a);
    SrtStats b{};
    b.pkt_sent = 200;
    b.pkt_snd_loss = 100;
    auto lb = b2.update(1, b);
    CHECK(lb.changed);
    CHECK_EQ(b2.currentBitrate(), 1'500'000u);
}

void testControlChannel() {
    const uint16_t port_a = pickFreeUdpPort();
    const uint16_t port_b = pickFreeUdpPort();
    const uint16_t port_c = pickFreeUdpPort();
    CHECK(port_a && port_b && port_c);

    ControlEndpoint a;
    ControlEndpoint b;
    ControlEndpoint c;
    CHECK(a.open(port_a).hasValue());
    CHECK(b.open(port_b).hasValue());
    CHECK(c.open(port_c).hasValue());
    auto sa = a.addSession("uav-1", ControlSide::A, "test-key-1");
    auto sb = b.addSession("uav-1", ControlSide::B, "test-key-1");
    auto sc = c.addSession("uav-1", ControlSide::B, "wrong-key-2");
    CHECK(sa.hasValue() && sb.hasValue() && sc.hasValue());
    CHECK(sa.value() == sb.value());

    FrameReport report{};
    report.frames_completed = 123;
    report.frames_incomplete = 4;
    report.idr_requests = 2;
    report.last_frame_id = 999;
    report.recv_messages = 1500;
    CHECK(a.sendFrameReport(sa.value(), ControlPeer{"127.0.0.1", port_b}, report).hasValue());

    auto rb = b.receive(500);
    CHECK(rb.hasValue());
    if (rb) {
        CHECK(rb.value().type == ControlMessageType::FrameReport);
        CHECK_EQ(rb.value().peer_port, port_a);
        auto decoded = decodeFrameReport(rb.value().payload);
        CHECK(decoded.hasValue());
        if (decoded) {
            CHECK_EQ(decoded.value().frames_completed, 123u);
            CHECK_EQ(decoded.value().frames_incomplete, 4u);
            CHECK_EQ(decoded.value().last_frame_id, 999u);
        }
        // Reply to observed source address.
        IdrRequest req{};
        req.stream_id = 1;
        req.reason = 1;
        req.last_frame_id = 998;
        CHECK(b.sendIdrRequest(sb.value(), ControlPeer{rb.value().peer_host, rb.value().peer_port}, req)
                  .hasValue());
    }
    auto ra = a.receive(500);
    CHECK(ra.hasValue());
    if (ra) {
        CHECK(ra.value().type == ControlMessageType::IdrRequest);
        auto decoded = decodeIdrRequest(ra.value().payload);
        CHECK(decoded.hasValue());
        if (decoded) {
            CHECK_EQ(decoded.value().last_frame_id, 998u);
            CHECK_EQ(decoded.value().reason, 1u);
        }
    }
    CHECK(b.sendKeepalive(sb.value(), ControlPeer{"127.0.0.1", port_a}, 12345).hasValue());
    auto ka = a.receive(500);
    CHECK(ka.hasValue());
    if (ka) CHECK(ka.value().type == ControlMessageType::Keepalive);

    // Wrong key for the same session id must fail authentication.
    CHECK(a.sendKeepalive(sa.value(), ControlPeer{"127.0.0.1", port_c}, 1).hasValue());
    auto rc = c.receive(500);
    CHECK(!rc.hasValue());

    // A second endpoint sharing the same session-id/key must reject replays (same counter values).
    ControlEndpoint b2;
    const uint16_t port_b2 = pickFreeUdpPort();
    CHECK(b2.open(port_b2).hasValue());
    auto sb2 = b2.addSession("uav-1", ControlSide::B, "test-key-1");
    CHECK(sb2.hasValue());
    CHECK(a.sendKeepalive(sa.value(), ControlPeer{"127.0.0.1", port_b2}, 1).hasValue());
    auto first = b2.receive(500);
    CHECK(first.hasValue());
    // Replaying the exact same datagram is not possible via ControlEndpoint (counter increments),
    // so simulate an unauthorized short datagram and confirm it is rejected.
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port_b2);
    inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
    const char junk[64] = {1};
    CHECK(::sendto(fd, junk, sizeof(junk), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) > 0);
    ::close(fd);
    auto bad = b2.receive(500);
    CHECK(!bad.hasValue());
}

void testStreamSenderReceiver() {
    const uint16_t port = pickFreeUdpPort();
    CHECK(port != 0);
    StreamReceiver receiver;
    StreamReceiverConfig rcfg{};
    rcfg.local_host = "127.0.0.1";
    rcfg.local_port = port;
    rcfg.latency_ms = 20;
    rcfg.payload_size = 1316;
    rcfg.assembly_window_ns = 100'000'000;
    auto ro = receiver.open(rcfg);
    CHECK(ro.hasValue());
    if (!ro) return;

    bool accepted = false;
    std::thread acceptor([&]() {
        auto ar = receiver.accept(3000);
        accepted = ar.hasValue();
    });

    StreamSender sender;
    StreamSenderConfig sc{};
    sc.remote_host = "127.0.0.1";
    sc.remote_port = port;
    sc.latency_ms = 20;
    sc.payload_size = 1316;
    sc.maxbw_bps = 4'000'000;
    sc.connect_timeout_ms = 2000;
    auto so = sender.open(sc);
    acceptor.join();
    CHECK(so.hasValue());
    CHECK(accepted);
    if (!so || !accepted) return;

    BufferPool pool(8 * 1024 * 1024);
    const int kFrames = 5;
    for (int i = 1; i <= kFrames; ++i) {
        const size_t size = 3000 + static_cast<size_t>(i) * 37;  // spans 3 fragments
        auto buf = pool.allocate(size);
        CHECK(buf.hasValue());
        if (!buf) continue;
        for (size_t j = 0; j < size; ++j) {
            buf.value().data()[j] = static_cast<uint8_t>((i * 17 + j * 3) & 0xFF);
        }
        EncodedFrame f{};
        f.stream_id = StreamId(1);
        f.frame_id = FrameId(i);
        const TimestampNs cap = SteadyClock().nowNs();
        f.capture_ns = cap;
        f.encode_done_ns = cap;
        f.frame_deadline_ns = cap + 500'000'000;
        f.type = (i == 1) ? FrameType::Idr : FrameType::P;
        f.is_reference = true;
        f.payload = buf.value();
        CHECK(sender.sendFrame(f, cap, f.frame_deadline_ns));
    }

    // Expired frame must be rejected before touching SRT.
    {
        auto buf = pool.allocate(100);
        CHECK(buf.hasValue());
        EncodedFrame f{};
        f.stream_id = StreamId(1);
        f.frame_id = FrameId(100);
        const TimestampNs now = SteadyClock().nowNs();
        f.frame_deadline_ns = now + (20 + 10 + 5 + 5) * 1'000'000LL;  // send_by <= now
        f.type = FrameType::P;
        f.payload = buf.value();
        CHECK(!sender.sendFrame(f, now, f.frame_deadline_ns));
        CHECK_EQ(sender.stats().pre_deadline_drops, 1u);
    }

    int received = 0;
    const TimestampNs deadline = SteadyClock().nowNs() + 3'000'000'000LL;
    while (received < kFrames && SteadyClock().nowNs() < deadline) {
        auto ev = receiver.receive(500);
        if (!ev) {
            if (ev.error().code == ErrorCode::InvalidArgument) continue;
            break;
        }
        if (ev.value().kind == ReceiverEvent::Kind::Complete) {
            ++received;
            const auto& frame = ev.value().frame;
            CHECK_EQ(frame.frame_id.value(), static_cast<uint64_t>(received));
            const size_t expected_size = 3000 + static_cast<size_t>(received) * 37;
            CHECK_EQ(ev.value().payload.size(), expected_size);
            bool pattern_ok = true;
            for (size_t j = 0; j < ev.value().payload.size(); ++j) {
                if (ev.value().payload[j] != static_cast<uint8_t>((received * 17 + j * 3) & 0xFF)) {
                    pattern_ok = false;
                    break;
                }
            }
            CHECK(pattern_ok);
        }
    }
    CHECK_EQ(received, kFrames);
    CHECK(sender.stats().frames_sent >= static_cast<uint64_t>(kFrames));
    CHECK(receiver.stats().frames_completed >= static_cast<uint64_t>(kFrames));
    CHECK(receiver.srtStats().pkt_recv > 0);
    sender.close();
    receiver.close();
}

void testEncoderCommandQueue() {
    std::mutex order_mu;
    std::vector<uint64_t> executed;
    std::atomic<int> active{0};
    std::atomic<int> max_active{0};
    EncoderCommandQueue q;
    CHECK(q.start([&](const EncoderCommand& cmd) -> Result<void> {
        const int now_active = active.fetch_add(1) + 1;
        int prev = max_active.load();
        while (now_active > prev && !max_active.compare_exchange_weak(prev, now_active)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (cmd.type == EncoderCommandType::SetBitrate && cmd.bitrate_bps == 1) {
            active.fetch_sub(1);
            return makeError(ErrorCode::InvalidArgument, "test reject");
        }
        {
            std::lock_guard<std::mutex> lock(order_mu);
            executed.push_back(cmd.seq);
        }
        active.fetch_sub(1);
        return {};
    }).hasValue());

    std::vector<std::thread> submitters;
    std::atomic<int> ok_count{0};
    for (int t = 0; t < 4; ++t) {
        submitters.emplace_back([&, t]() {
            for (int i = 0; i < 5; ++i) {
                EncoderCommand cmd{};
                cmd.type = EncoderCommandType::SetBitrate;
                cmd.bitrate_bps = static_cast<uint32_t>(1000 + t * 10 + i);
                auto r = q.submitSync(cmd, 1000);
                if (r && r.value().ok && r.value().seq > 0 && r.value().apply_latency_ns > 0) {
                    ++ok_count;
                }
            }
        });
    }
    for (auto& t : submitters) t.join();
    CHECK_EQ(ok_count.load(), 20);
    CHECK_EQ(max_active.load(), 1);
    CHECK_EQ(executed.size(), 20u);
    bool ordered = true;
    for (size_t i = 1; i < executed.size(); ++i) {
        if (executed[i] <= executed[i - 1]) ordered = false;
    }
    CHECK(ordered);
    auto st = q.stats();
    CHECK_EQ(st.submitted, 20u);
    CHECK_EQ(st.applied, 20u);
    CHECK_EQ(st.failed, 0u);
    CHECK(st.max_apply_latency_ns > 0);

    // Handler failure propagates through the apply receipt.
    EncoderCommand bad{};
    bad.type = EncoderCommandType::SetBitrate;
    bad.bitrate_bps = 1;
    auto bad_r = q.submitSync(bad, 1000);
    CHECK(bad_r.hasValue());
    CHECK(!bad_r.value().ok);
    CHECK(bad_r.value().error == ErrorCode::InvalidArgument);
    CHECK_EQ(q.stats().failed, 1u);
    q.stop();

    // Queue full: handler blocks, queue capacity 1, third submit is rejected.
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool release = false;
    EncoderCommandQueue bounded;
    CHECK(bounded.start([&](const EncoderCommand&) -> Result<void> {
        std::unique_lock<std::mutex> lock(gate_mu);
        gate_cv.wait(lock, [&]() { return release; });
        return {};
    }, EncoderCommandQueueConfig{1, 8}).hasValue());
    EncoderCommand c1{};
    c1.type = EncoderCommandType::SetBitrate;
    c1.bitrate_bps = 100;
    EncoderCommand c2 = c1;
    c2.bitrate_bps = 200;
    EncoderCommand c3 = c1;
    c3.bitrate_bps = 300;
    auto s1 = bounded.submitAsync(c1);
    CHECK(s1.hasValue());
    // Wait until worker picked up s1 and is blocked in handler.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto s2 = bounded.submitAsync(c2);
    CHECK(s2.hasValue());
    auto s3 = bounded.submitAsync(c3);
    CHECK(!s3.hasValue());
    CHECK(s3.error().code == ErrorCode::BufferFull);
    CHECK_EQ(bounded.stats().rejected, 1u);
    {
        std::lock_guard<std::mutex> lock(gate_mu);
        release = true;
    }
    gate_cv.notify_all();
    auto r1 = bounded.waitReceipt(s1.value(), 1000);
    CHECK(r1.hasValue() && r1.value().ok);
    auto r2 = bounded.waitReceipt(s2.value(), 1000);
    CHECK(r2.hasValue() && r2.value().ok);
    bounded.stop();
}

}  // namespace

int main() {
    testAssemblerPayload();
    testBudgetController();
    testControlChannel();
    testStreamSenderReceiver();
    testEncoderCommandQueue();
    std::printf("phase1_tests: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
