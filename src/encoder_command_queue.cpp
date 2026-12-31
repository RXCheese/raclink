#include "lvp/encoder_command_queue.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace lvp {

namespace {

TimestampNs cmdNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

struct EncoderCommandQueue::Impl {
    mutable std::mutex mu;
    std::condition_variable cv_work;
    std::condition_variable cv_done;
    std::deque<EncoderCommand> queue;
    std::map<uint64_t, EncoderCommandReceipt> receipts;
    Handler handler;
    EncoderCommandQueueConfig cfg{};
    std::thread worker;
    bool running = false;
    bool stopping = false;
    uint64_t next_seq = 1;
    EncoderCommandQueueStats stats{};

    void workerLoop() {
        while (true) {
            EncoderCommand cmd{};
            {
                std::unique_lock<std::mutex> lock(mu);
                cv_work.wait(lock, [&]() { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    if (stopping) break;
                    continue;
                }
                cmd = queue.front();
                queue.pop_front();
            }
            Result<void> res = handler ? handler(cmd)
                                       : Result<void>(makeError(ErrorCode::InvalidState, "no encoder handler"));
            const TimestampNs t1 = cmdNowNs();
            EncoderCommandReceipt receipt{};
            receipt.seq = cmd.seq;
            receipt.ok = res.hasValue();
            receipt.applied_ns = t1;
            receipt.apply_latency_ns = t1 > cmd.submitted_ns ? static_cast<uint64_t>(t1 - cmd.submitted_ns) : 0;
            if (!res) {
                receipt.error = res.error().code;
                receipt.message = res.error().message;
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                if (receipt.ok) {
                    ++stats.applied;
                } else {
                    ++stats.failed;
                }
                stats.total_apply_latency_ns += receipt.apply_latency_ns;
                stats.max_apply_latency_ns = std::max(stats.max_apply_latency_ns, receipt.apply_latency_ns);
                receipts[cmd.seq] = std::move(receipt);
                while (receipts.size() > cfg.max_receipts) {
                    receipts.erase(receipts.begin());
                }
            }
            cv_done.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            running = false;
        }
        cv_done.notify_all();
    }
};

EncoderCommandQueue::EncoderCommandQueue() : impl_(std::make_unique<Impl>()) {}
EncoderCommandQueue::~EncoderCommandQueue() { stop(); }

Result<void> EncoderCommandQueue::start(Handler handler, EncoderCommandQueueConfig config) {
    if (!handler) {
        return makeError(ErrorCode::InvalidArgument, "encoder command handler required");
    }
    if (config.max_pending == 0 || config.max_receipts == 0) {
        return makeError(ErrorCode::InvalidArgument, "encoder command queue bounds must be non-zero");
    }
    if (impl_->running) {
        return makeError(ErrorCode::InvalidState, "encoder command queue already started");
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        impl_->handler = std::move(handler);
        impl_->cfg = config;
        impl_->queue.clear();
        impl_->receipts.clear();
        impl_->stats = EncoderCommandQueueStats{};
        impl_->next_seq = 1;
        impl_->stopping = false;
        impl_->running = true;
    }
    impl_->worker = std::thread(&Impl::workerLoop, impl_.get());
    return {};
}

void EncoderCommandQueue::stop() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (!impl_->running && !impl_->worker.joinable()) return;
        impl_->stopping = true;
    }
    impl_->cv_work.notify_all();
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->running = false;
    impl_->stopping = false;
    impl_->queue.clear();
}

Result<uint64_t> EncoderCommandQueue::submitAsync(EncoderCommand cmd) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->running) {
        return makeError(ErrorCode::Closed, "encoder command queue not running");
    }
    if (impl_->queue.size() >= impl_->cfg.max_pending) {
        ++impl_->stats.rejected;
        return makeError(ErrorCode::BufferFull, "encoder command queue full");
    }
    cmd.seq = impl_->next_seq++;
    cmd.submitted_ns = cmdNowNs();
    impl_->queue.push_back(cmd);
    ++impl_->stats.submitted;
    impl_->stats.max_pending_seen = std::max<uint64_t>(impl_->stats.max_pending_seen, impl_->queue.size());
    impl_->cv_work.notify_one();
    return cmd.seq;
}

Result<EncoderCommandReceipt> EncoderCommandQueue::waitReceipt(uint64_t seq, int timeout_ms) {
    std::unique_lock<std::mutex> lock(impl_->mu);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(0, timeout_ms));
    const bool ready = impl_->cv_done.wait_until(lock, deadline, [&]() {
        return impl_->receipts.find(seq) != impl_->receipts.end() || !impl_->running;
    });
    auto it = impl_->receipts.find(seq);
    if (it != impl_->receipts.end()) {
        EncoderCommandReceipt out = it->second;
        impl_->receipts.erase(it);
        return out;
    }
    if (!impl_->running) {
        return makeError(ErrorCode::Closed, "encoder command queue stopped before receipt");
    }
    (void)ready;
    ++impl_->stats.timeouts;
    return makeError(ErrorCode::Timeout, "encoder command apply receipt timeout");
}

Result<EncoderCommandReceipt> EncoderCommandQueue::submitSync(EncoderCommand cmd, int timeout_ms) {
    auto seq = submitAsync(cmd);
    if (!seq) return seq.error();
    return waitReceipt(seq.value(), timeout_ms);
}

EncoderCommandQueueStats EncoderCommandQueue::stats() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->stats;
}

bool EncoderCommandQueue::running() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->running;
}

}  // namespace lvp
