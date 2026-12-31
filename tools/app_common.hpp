#pragma once

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "lvp/srt_transport.hpp"
#include "lvp/types.hpp"

namespace lvp_app {

inline std::atomic<bool> g_stop{false};

inline void signalHandler(int) { g_stop.store(true, std::memory_order_release); }

inline void installSignalHandlers() {
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);
}

inline bool stopRequested() { return g_stop.load(std::memory_order_acquire); }

using Args = std::map<std::string, std::vector<std::string>>;

inline Args parseArgs(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        std::string key = argv[i];
        if (key.rfind("--", 0) != 0) {
            continue;
        }
        key = key.substr(2);
        const auto eq = key.find('=');
        if (eq != std::string::npos) {
            args[key.substr(0, eq)].push_back(key.substr(eq + 1));
            continue;
        }
        if (i + 1 < argc) {
            const std::string next = argv[i + 1];
            if (next.rfind("--", 0) != 0) {
                args[key].push_back(next);
                ++i;
                continue;
            }
        }
        args[key].push_back("1");
    }
    return args;
}

inline std::string getString(const Args& a, const std::string& key, const std::string& def) {
    auto it = a.find(key);
    if (it == a.end() || it->second.empty()) return def;
    return it->second.back();
}

inline int64_t getInt(const Args& a, const std::string& key, int64_t def) {
    auto it = a.find(key);
    if (it == a.end() || it->second.empty()) return def;
    return std::strtoll(it->second.back().c_str(), nullptr, 10);
}

inline uint32_t getU32(const Args& a, const std::string& key, uint32_t def) {
    auto it = a.find(key);
    if (it == a.end() || it->second.empty()) return def;
    return static_cast<uint32_t>(std::strtoul(it->second.back().c_str(), nullptr, 10));
}

inline double getDouble(const Args& a, const std::string& key, double def) {
    auto it = a.find(key);
    if (it == a.end() || it->second.empty()) return def;
    return std::strtod(it->second.back().c_str(), nullptr);
}

inline std::vector<std::string> getAll(const Args& a, const std::string& key) {
    auto it = a.find(key);
    if (it == a.end()) return {};
    return it->second;
}

inline lvp::TimestampNs nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline uint64_t nowMs() { return static_cast<uint64_t>(nowNs() / 1'000'000LL); }

inline void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

inline std::string srtStatsJson(const lvp::SrtStats& s) {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "\"rtt_ms\":%.3f,\"send_rate_mbps\":%.3f,\"recv_rate_mbps\":%.3f,\"pkt_sent\":%lld,"
                  "\"pkt_recv\":%lld,\"pkt_retrans\":%lld,\"pkt_rcv_retrans\":%lld,\"pkt_snd_drop\":%lld,"
                  "\"pkt_rcv_drop\":%lld,\"pkt_rcv_belated\":%lld,\"byte_snd_buf\":%d,\"byte_rcv_buf\":%d,"
                  "\"ms_snd_buf\":%d,\"ms_rcv_buf\":%d,\"ms_tsbpd_delay\":%d,\"byte_mss\":%d",
                  s.rtt_ms, s.send_rate_mbps, s.recv_rate_mbps, static_cast<long long>(s.pkt_sent),
                  static_cast<long long>(s.pkt_recv), static_cast<long long>(s.pkt_retrans),
                  static_cast<long long>(s.pkt_rcv_retrans), static_cast<long long>(s.pkt_snd_drop),
                  static_cast<long long>(s.pkt_rcv_drop), static_cast<long long>(s.pkt_rcv_belated),
                  s.byte_snd_buf, s.byte_rcv_buf, s.ms_snd_buf, s.ms_rcv_buf, s.ms_rcv_tsbpd_delay, s.byte_mss);
    return buf;
}

}  // namespace lvp_app
