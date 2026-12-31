// Test-only LD_PRELOAD impairment for outbound sends of the WebRTC sender.
// It starts impairing only after a marker file exists (peer --connected-marker),
// so ICE/DTLS/SDP handshake completes cleanly before weak-network conditions.
// Intercepts send/sendto/sendmsg regardless of socket type because sandboxed
// environments may proxy UDP sockets through non-UDP descriptors.
// Environment:
//   LVP_IMPAIR_TRIGGER=/path/to/marker
//   LVP_IMPAIR_LOSS_PCT=0..100
//   LVP_IMPAIR_DELAY_MS=0..
//   LVP_IMPAIR_JITTER_MS=0..
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>

namespace {

struct Config {
    int loss_pct = 0;
    int delay_ms = 0;
    int jitter_ms = 0;
    int drop_every_n = 0;
    std::string trigger;
};

Config g_cfg;
std::once_flag g_once;
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_drops{0};

void initConfig() {
    std::call_once(g_once, []() {
        auto envInt = [](const char* name, int fallback) {
            const char* v = std::getenv(name);
            return (v && *v) ? std::atoi(v) : fallback;
        };
        g_cfg.loss_pct = envInt("LVP_IMPAIR_LOSS_PCT", 0);
        g_cfg.delay_ms = envInt("LVP_IMPAIR_DELAY_MS", 0);
        g_cfg.jitter_ms = envInt("LVP_IMPAIR_JITTER_MS", 0);
        g_cfg.drop_every_n = envInt("LVP_IMPAIR_DROP_EVERY_N", 0);
        const char* t = std::getenv("LVP_IMPAIR_TRIGGER");
        g_cfg.trigger = t ? t : "";
        if (g_cfg.trigger.empty()) g_active.store(true);
    });
}

std::mt19937& rng() {
    static thread_local std::mt19937 gen(static_cast<uint32_t>(
        std::chrono::steady_clock::now().time_since_epoch().count() ^
        static_cast<uint64_t>(::getpid())));
    return gen;
}

bool activeNow() {
    initConfig();
    if (g_active.load(std::memory_order_relaxed)) return true;
    if (!g_cfg.trigger.empty() && ::access(g_cfg.trigger.c_str(), F_OK) == 0) {
        g_active.store(true, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool impair(size_t bytes) {
    if (!activeNow()) return false;
    const uint64_t call_index = g_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_cfg.drop_every_n > 0) {
        if (call_index % static_cast<uint64_t>(g_cfg.drop_every_n) == 0) {
            g_drops.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    } else if (g_cfg.loss_pct > 0) {
        std::uniform_int_distribution<int> dist(0, 9999);
        if (dist(rng()) < g_cfg.loss_pct * 100) {
            g_drops.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    int delay = g_cfg.delay_ms;
    if (g_cfg.jitter_ms > 0) {
        std::uniform_int_distribution<int> jd(0, g_cfg.jitter_ms);
        delay += jd(rng());
    }
    if (delay > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    (void)bytes;
    return false;
}

size_t msgBytes(const struct msghdr* msg) {
    if (!msg) return 0;
    size_t total = 0;
    for (size_t i = 0; i < static_cast<size_t>(msg->msg_iovlen); ++i) {
        total += msg->msg_iov[i].iov_len;
    }
    return total;
}

struct Hook {
    ~Hook() {
        if (std::getenv("LVP_IMPAIR_DEBUG")) {
            std::fprintf(stderr, "[impair] calls=%llu drops=%llu\n",
                         static_cast<unsigned long long>(g_calls.load()),
                         static_cast<unsigned long long>(g_drops.load()));
        }
    }
} g_hook;

}  // namespace

extern "C" ssize_t send(int fd, const void* buf, size_t len, int flags) {
    using Fn = ssize_t (*)(int, const void*, size_t, int);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "send"));
    if (impair(len)) return static_cast<ssize_t>(len);
    return real(fd, buf, len, flags);
}

extern "C" ssize_t sendto(int fd, const void* buf, size_t len, int flags,
                          const struct sockaddr* addr, socklen_t addrlen) {
    using Fn = ssize_t (*)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "sendto"));
    if (impair(len)) return static_cast<ssize_t>(len);
    return real(fd, buf, len, flags, addr, addrlen);
}

extern "C" ssize_t sendmsg(int fd, const struct msghdr* msg, int flags) {
    using Fn = ssize_t (*)(int, const struct msghdr*, int);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "sendmsg"));
    const size_t bytes = msgBytes(msg);
    if (impair(bytes)) return static_cast<ssize_t>(bytes);
    return real(fd, msg, flags);
}

extern "C" int sendmmsg(int fd, struct mmsghdr* msgvec, unsigned int vlen, int flags) {
    using Fn = int (*)(int, struct mmsghdr*, unsigned int, int);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "sendmmsg"));
    int done = 0;
    for (unsigned int i = 0; i < vlen; ++i) {
        const size_t bytes = msgBytes(&msgvec[i].msg_hdr);
        if (impair(bytes)) {
            msgvec[i].msg_len = static_cast<unsigned int>(bytes);
            ++done;
            continue;
        }
        const int r = real(fd, &msgvec[i], 1, flags);
        if (r <= 0) {
            if (done == 0) return r;
            break;
        }
        ++done;
    }
    return done;
}
