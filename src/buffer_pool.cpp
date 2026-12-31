#include "lvp/buffer_pool.hpp"

#include <new>

namespace lvp {

BufferPool::BufferPool(size_t limit_bytes) : state_(std::make_shared<State>()) {
    state_->limit.store(limit_bytes, std::memory_order_relaxed);
}

void BufferPool::setLimitBytes(size_t limit_bytes) {
    state_->limit.store(limit_bytes, std::memory_order_relaxed);
}

Result<BufferRef> BufferPool::allocate(size_t size) {
    auto state = state_;
    const size_t limit = state->limit.load(std::memory_order_relaxed);
    const size_t new_used = state->used.fetch_add(size, std::memory_order_acq_rel) + size;
    if (limit > 0 && new_used > limit) {
        state->used.fetch_sub(size, std::memory_order_acq_rel);
        state->failed.fetch_add(1, std::memory_order_relaxed);
        return makeError(ErrorCode::BufferFull, "buffer pool limit exceeded");
    }
    state->allocations.fetch_add(1, std::memory_order_relaxed);

    size_t peak = state->peak.load(std::memory_order_relaxed);
    while (new_used > peak &&
           !state->peak.compare_exchange_weak(peak, new_used, std::memory_order_relaxed)) {
    }

    std::unique_ptr<uint8_t[]> raw(new (std::nothrow) uint8_t[size ? size : 1]);
    if (!raw) {
        state->used.fetch_sub(size, std::memory_order_acq_rel);
        state->failed.fetch_add(1, std::memory_order_relaxed);
        return makeError(ErrorCode::OutOfMemory, "buffer allocation failed");
    }

    std::shared_ptr<uint8_t[]> data(raw.get(), [state, size](uint8_t* ptr) {
        delete[] ptr;
        state->used.fetch_sub(size, std::memory_order_acq_rel);
    });
    raw.release();
    return BufferRef(std::move(data), size);
}

BufferPool::Stats BufferPool::stats() const {
    Stats s{};
    s.allocations = state_->allocations.load(std::memory_order_relaxed);
    s.failed = state_->failed.load(std::memory_order_relaxed);
    s.in_use = static_cast<uint64_t>(state_->used.load(std::memory_order_relaxed));
    s.peak_bytes = state_->peak.load(std::memory_order_relaxed);
    return s;
}

size_t BufferPool::usedBytes() const {
    return state_->used.load(std::memory_order_relaxed);
}

}  // namespace lvp
