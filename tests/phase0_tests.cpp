#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "lvp/bounded_queue.hpp"
#include "lvp/buffer_pool.hpp"
#include "lvp/clock.hpp"
#include "lvp/deadline.hpp"
#include "lvp/frame_assembler.hpp"
#include "lvp/frame_header.hpp"
#include "lvp/srt_transport.hpp"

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

void testDeadlineModel() {
    DeadlineConfig cfg{};
    cfg.stream_budget_ns = 100'000'000;
    cfg.srt_latency_ns = 40'000'000;
    cfg.receiver_reserve_ns = 10'000'000;
    cfg.safety_margin_ns = 5'000'000;
    cfg.drop_guard_ns = 5'000'000;
    const TimestampNs capture = 1'000'000'000;
    const TimestampNs send_by = capture + 45'000'000;
    auto early = evaluateDeadline(capture, capture + 39'000'000, cfg);
    CHECK_EQ(early.send_by_ns, send_by);
    CHECK_EQ(early.frame_deadline_ns, capture + 100'000'000);
    CHECK(!early.should_drop);
    auto edge = evaluateDeadline(capture, capture + 40'000'000, cfg);
    CHECK(edge.should_drop);
    auto late = evaluateDeadline(capture, capture + 46'000'000, cfg);
    CHECK(late.should_drop);
}

void testFrameHeaderGolden() {
    LvpFrameHeader h{};
    h.version = 1;
    h.flags = static_cast<uint8_t>(kFlagKeyframe | kFlagReference);
    h.stream_id = 0x0102;
    h.frame_type = FrameType::Idr;
    h.fragment_index = 1;
    h.fragment_count = 4;
    h.frame_id = 0x0102030405060708ULL;
    h.reserved = 0;

    auto enc = encodeFrameHeader(h);
    CHECK(enc.hasValue());
    const FrameHeaderBytes expected = {0x15, 0x01, 0x02, 0x01, 0x00, 0x01, 0x00, 0x04,
                                      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    CHECK(enc.value() == expected);

    auto dec = decodeFrameHeader(enc.value());
    CHECK(dec.hasValue());
    CHECK_EQ(dec.value().stream_id, h.stream_id);
    CHECK_EQ(dec.value().fragment_index, h.fragment_index);
    CHECK_EQ(dec.value().fragment_count, h.fragment_count);
    CHECK_EQ(dec.value().frame_id, h.frame_id);
    CHECK_EQ(dec.value().frame_type, h.frame_type);
    CHECK(dec.value().keyframe());
    CHECK(dec.value().reference());
    CHECK(!dec.value().disposable());

    // Bounds and syntax rejection.
    FrameHeaderBytes bad = enc.value();
    bad[0] = 0x25;  // version 2
    CHECK(!decodeFrameHeader(bad).hasValue());
    // Audio extension flag (bit 3) is valid in v1 and preserves old header bytes.
    LvpFrameHeader audio_h = h;
    audio_h.flags = static_cast<uint8_t>(kFlagKeyframe | kFlagReference | kFlagAudio);
    auto audio_enc = encodeFrameHeader(audio_h);
    CHECK(audio_enc.hasValue());
    CHECK_EQ(static_cast<uint8_t>(audio_enc.value()[0]), static_cast<uint8_t>(0x1D));
    auto audio_dec = decodeFrameHeader(audio_enc.value());
    CHECK(audio_dec.hasValue());
    CHECK(audio_dec.value().audio());
    CHECK(audio_dec.value().keyframe());
    bad = enc.value();
    bad[16] = 1;  // reserved nonzero
    CHECK(!decodeFrameHeader(bad).hasValue());
    bad = enc.value();
    writeBe16(bad, 4, 4);  // index == count
    CHECK(!decodeFrameHeader(bad).hasValue());
    bad = enc.value();
    writeBe16(bad, 6, 0);  // count 0
    CHECK(!decodeFrameHeader(bad).hasValue());
    bad = enc.value();
    bad[3] = 9;  // unknown frame type
    CHECK(!decodeFrameHeader(bad).hasValue());
    std::span<const uint8_t> truncated(expected.data(), kFrameHeaderSize - 1);
    CHECK(!decodeFrameHeader(truncated).hasValue());

    LvpFrameHeader reserved_bad = h;
    reserved_bad.reserved = 7;
    CHECK(!encodeFrameHeader(reserved_bad).hasValue());
    LvpFrameHeader count_bad = h;
    count_bad.fragment_count = static_cast<uint16_t>(kMaxFragmentsPerFrame + 1);
    CHECK(!encodeFrameHeader(count_bad).hasValue());
}

void testBoundedQueue() {
    BoundedQueue<std::string> q(3, 10, BoundedQueue<std::string>::OverflowPolicy::DropOldest,
                                [](const std::string& s) { return s.size(); });
    CHECK(q.tryPush("aaaa"));
    CHECK(q.tryPush("bbbb"));
    CHECK_EQ(q.size(), 2u);
    CHECK_EQ(q.bytes(), 8u);
    CHECK(q.tryPush("cccc"));  // byte limit forces dropping aaaa
    CHECK_EQ(q.size(), 2u);
    CHECK_EQ(q.bytes(), 8u);
    auto popped = q.tryPop();
    CHECK(popped.has_value());
    CHECK_EQ(*popped, "bbbb");
    CHECK(q.tryPush("dddd"));
    CHECK_EQ(q.size(), 2u);
    CHECK_EQ(q.bytes(), 8u);
    auto s = q.stats();
    CHECK_EQ(s.dropped_oldest, 1u);
}

void testBoundedQueueLimits() {
    BoundedQueue<std::string> q(2, 8, BoundedQueue<std::string>::OverflowPolicy::DropOldest,
                                [](const std::string& s) { return s.size(); });
    CHECK(q.tryPush("aaaa"));   // 4
    CHECK(q.tryPush("bbbb"));   // 8
    CHECK(q.tryPush("cccc"));   // drops aaaa
    auto s = q.stats();
    CHECK_EQ(s.dropped_oldest, 1u);
    CHECK_EQ(q.bytes(), 8u);
    CHECK(q.tryPush(std::string(9, 'x')) == false);  // > max bytes
    s = q.stats();
    CHECK_EQ(s.dropped_newest, 1u);

    BoundedQueue<std::string> q2(2, 0, BoundedQueue<std::string>::OverflowPolicy::DropNewest);
    CHECK(q2.tryPush("a"));
    CHECK(q2.tryPush("b"));
    CHECK(!q2.tryPush("c"));
    auto v1 = q2.tryPop();
    auto v2 = q2.tryPop();
    CHECK(v1.has_value() && v2.has_value());
    CHECK_EQ(*v1, "a");
    CHECK_EQ(*v2, "b");
}

void testBufferPool() {
    BufferPool pool(100);
    {
        auto a = pool.allocate(60);
        CHECK(a.hasValue());
        CHECK_EQ(a.value().size(), 60u);
        CHECK_EQ(pool.usedBytes(), 60u);
        auto b = pool.allocate(50);
        CHECK(!b.hasValue());
        CHECK(b.error().code == ErrorCode::BufferFull);
    }
    CHECK_EQ(pool.usedBytes(), 0u);
    auto c = pool.allocate(100);
    CHECK(c.hasValue());
    auto c2 = pool.allocate(1);
    CHECK(!c2.hasValue());
    auto st = pool.stats();
    CHECK_EQ(st.peak_bytes, 100u);
    CHECK(st.failed >= 2);
}

void testFrameAssembler() {
    SteadyClock clock;
    FrameAssembler assembler(clock, 4, 1024, 60'000'000);
    const std::vector<uint8_t> dummy(100, 0xAB);
    LvpFrameHeader h{};
    h.stream_id = 1;

    h.frame_id = 10;
    h.fragment_count = 2;
    h.fragment_index = 1;
    h.frame_type = FrameType::Idr;
    h.flags = kFlagKeyframe | kFlagReference;
    AssembledFrame completed{};
    auto r = assembler.insert(h, dummy, 1'000'000, &completed, nullptr);
    CHECK(r == FrameAssembler::InsertResult::Incomplete);
    CHECK_EQ(assembler.inFlightFrames(), 1u);

    // Duplicate fragment is defensive-only.
    auto dup = assembler.insert(h, dummy, 1'001'000, &completed, nullptr);
    CHECK(dup == FrameAssembler::InsertResult::Duplicate);

    h.fragment_index = 0;
    r = assembler.insert(h, dummy, 1'002'000, &completed, nullptr);
    CHECK(r == FrameAssembler::InsertResult::Completed);
    CHECK_EQ(completed.frame_id.value(), 10u);
    CHECK_EQ(completed.fragment_count, 2u);
    CHECK(completed.keyframe);
    CHECK_EQ(assembler.inFlightFrames(), 0u);
    CHECK_EQ(assembler.inFlightBytes(), 0u);

    // Older incomplete frame is evicted when a newer frame completes.
    LvpFrameHeader f11{};
    f11.stream_id = 1;
    f11.frame_id = 11;
    f11.fragment_count = 2;
    f11.fragment_index = 0;
    f11.frame_type = FrameType::P;
    f11.flags = kFlagReference;
    CHECK(assembler.insert(f11, dummy, 2'000'000, &completed, nullptr) ==
          FrameAssembler::InsertResult::Incomplete);

    LvpFrameHeader f12{};
    f12.stream_id = 1;
    f12.frame_id = 12;
    f12.fragment_count = 1;
    f12.fragment_index = 0;
    f12.frame_type = FrameType::P;
    f12.flags = kFlagReference;
    size_t evicted = 0;
    CHECK(assembler.insert(f12, dummy, 2'100'000, &completed, nullptr, &evicted) ==
          FrameAssembler::InsertResult::Completed);
    CHECK_EQ(evicted, 1u);
    CHECK_EQ(assembler.inFlightFrames(), 0u);

    // Stale frame after a newer completed frame is rejected.
    CHECK(assembler.insert(f11, dummy, 2'200'000, &completed, nullptr) ==
          FrameAssembler::InsertResult::Stale);

    // Window expiry for an uncompleted newer frame.
    LvpFrameHeader f13 = f12;
    f13.frame_id = 13;
    f13.fragment_count = 2;
    f13.fragment_index = 0;
    CHECK(assembler.insert(f13, dummy, 3'000'000, &completed, nullptr) ==
          FrameAssembler::InsertResult::Incomplete);
    CHECK_EQ(assembler.expire(3'000'000 + 59'000'000), 0u);
    CHECK_EQ(assembler.expire(3'000'000 + 61'000'000), 1u);
    CHECK_EQ(assembler.inFlightFrames(), 0u);
}

void testSrtLoopback(bool encrypted) {
    const uint16_t port = pickFreeUdpPort();
    CHECK(port != 0);
    const std::string passphrase = encrypted ? "0123456789abcdef" : "";

    SrtReceiver receiver;
    SrtReceiverConfig rcfg{};
    rcfg.local_host = "127.0.0.1";
    rcfg.local_port = port;
    rcfg.latency_ms = 20;
    rcfg.payload_size = 1316;
    rcfg.passphrase = passphrase;
    auto ro = receiver.open(rcfg);
    CHECK(ro.hasValue());
    if (!ro) {
        std::fprintf(stderr, "receiver open failed: %s\n", ro.error().message.c_str());
        return;
    }

    bool accepted = false;
    std::string accept_error;
    std::thread acceptor([&]() {
        auto res = receiver.waitForConnection(3000);
        accepted = res.hasValue();
        if (!res) accept_error = res.error().message;
    });

    SrtSender sender;
    SrtSenderConfig scfg{};
    scfg.remote_host = "127.0.0.1";
    scfg.remote_port = port;
    scfg.latency_ms = 20;
    scfg.maxbw_bps = 4000000;
    scfg.payload_size = 1316;
    scfg.passphrase = passphrase;
    scfg.streamid = "phase0-test";
    auto so = sender.open(scfg);
    acceptor.join();
    CHECK(so.hasValue());
    if (!so) {
        std::fprintf(stderr, "sender open failed: %s\n", so.error().message.c_str());
        receiver.close();
        return;
    }
    CHECK(accepted);
    if (!accepted) {
        std::fprintf(stderr, "accept failed: %s\n", accept_error.c_str());
        sender.close();
        receiver.close();
        return;
    }
    CHECK(sender.connected());
    CHECK(receiver.connected());

    const int kMessages = 20;
    for (int i = 0; i < kMessages; ++i) {
        LvpFrameHeader h{};
        h.stream_id = 1;
        h.frame_type = FrameType::Idr;
        h.flags = kFlagKeyframe | kFlagReference;
        h.fragment_index = 0;
        h.fragment_count = 1;
        h.frame_id = static_cast<uint64_t>(i + 1);
        auto enc = encodeFrameHeader(h);
        CHECK(enc.hasValue());
        std::vector<uint8_t> wire(kFrameHeaderSize + 32);
        std::memcpy(wire.data(), enc.value().data(), kFrameHeaderSize);
        for (size_t j = 0; j < 32; ++j) {
            wire[kFrameHeaderSize + j] = static_cast<uint8_t>(i + j);
        }
        auto sent = sender.sendMessage(wire);
        if (!sent && sent.error().code == ErrorCode::WouldBlock) {
            auto w = sender.waitWritable(50);
            CHECK(w.hasValue());
            sent = sender.sendMessage(wire);
        }
        CHECK(sent.hasValue());
    }

    for (int i = 0; i < kMessages; ++i) {
        std::vector<uint8_t> msg;
        auto recv = receiver.recvMessage(msg, 2000);
        CHECK(recv.hasValue());
        if (!recv) {
            std::fprintf(stderr, "recv %d failed: %s\n", i, recv.error().message.c_str());
            break;
        }
        CHECK(msg.size() == kFrameHeaderSize + 32);
        auto dec = decodeFrameHeader(msg);
        CHECK(dec.hasValue());
        if (dec) {
            CHECK_EQ(dec.value().frame_id, static_cast<uint64_t>(i + 1));
        }
        CHECK_EQ(msg[kFrameHeaderSize], static_cast<uint8_t>(i));
    }

    // No more messages: bounded timeout must return Timeout, not hang.
    std::vector<uint8_t> msg;
    auto timeout = receiver.recvMessage(msg, 30);
    CHECK(!timeout.hasValue());
    CHECK(timeout.error().code == ErrorCode::Timeout);

    const auto tx_stats = sender.stats();
    const auto rx_stats = receiver.stats();
    CHECK(tx_stats.pkt_sent > 0);
    CHECK(rx_stats.pkt_recv > 0);
    CHECK_EQ(tx_stats.ms_rcv_tsbpd_delay, 20);

    sender.close();
    receiver.close();
}

}  // namespace

int main() {
    testDeadlineModel();
    testFrameHeaderGolden();
    testBoundedQueue();
    testBoundedQueueLimits();
    testBufferPool();
    testFrameAssembler();
    testSrtLoopback(false);
    testSrtLoopback(true);

    std::printf("phase0_tests: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
