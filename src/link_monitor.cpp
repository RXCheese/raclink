#include "lvp/link_monitor.hpp"

#include <chrono>
#include <utility>

namespace lvp {

namespace {

TimestampNs steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

SimulatedLinkMonitor::SimulatedLinkMonitor(SimulatedLinkConfig config) : config_(std::move(config)) {
    if (config_.link_id == 0) config_.link_id = 1;
    current_ = config_.initial;
    current_.link_id = config_.link_id;
    if (current_.timestamp_ns == 0) current_.timestamp_ns = steadyNowNs();
}

SimulatedLinkMonitor::~SimulatedLinkMonitor() { stop(); }

void SimulatedLinkMonitor::start() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (running_) return;
        running_ = true;
        stop_requested_ = false;
    }
    if (!config_.auto_thread || config_.tick_ms == 0) return;
    thread_ = std::thread([this]() {
        const auto tick = std::chrono::milliseconds(config_.tick_ms);
        while (true) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stop_requested_) break;
            }
            std::this_thread::sleep_for(tick);
            advance(config_.tick_ms);
        }
    });
}

void SimulatedLinkMonitor::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_requested_ = true;
        running_ = false;
    }
    if (thread_.joinable()) thread_.join();
}

LinkMetrics SimulatedLinkMonitor::latest(uint32_t link_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (link_id != 0 && link_id != current_.link_id) {
        LinkMetrics missing{};
        missing.link_id = link_id;
        return missing;
    }
    return current_;
}

void SimulatedLinkMonitor::setCallback(Callback cb) {
    std::lock_guard<std::mutex> lock(mu_);
    callback_ = std::move(cb);
}

void SimulatedLinkMonitor::advance(uint64_t elapsed_ms) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        elapsed_ms_ = elapsed_ms;
        while (next_step_ < config_.scenario.size() &&
               config_.scenario[next_step_].after_ms <= elapsed_ms_) {
            const LinkMetrics& step = config_.scenario[next_step_].metrics;
            current_ = step;
            if (current_.link_id == 0) current_.link_id = config_.link_id;
            if (current_.timestamp_ns == 0) current_.timestamp_ns = steadyNowNs();
            ++next_step_;
        }
    }
    emitCurrent();
}

void SimulatedLinkMonitor::setMetrics(const LinkMetrics& metrics) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        current_ = metrics;
        if (current_.link_id == 0) current_.link_id = config_.link_id;
        if (current_.timestamp_ns == 0) current_.timestamp_ns = steadyNowNs();
    }
    emitCurrent();
}

void SimulatedLinkMonitor::emitCurrent() {
    Callback cb;
    LinkMetrics snapshot;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cb = callback_;
        snapshot = current_;
    }
    if (cb) cb(snapshot);
}

}  // namespace lvp
