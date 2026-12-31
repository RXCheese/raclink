#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "lvp/result.hpp"

namespace lvp {

// Shared frame/message buffer. Release returns bytes to the owning pool.
class BufferRef {
public:
    BufferRef() = default;
    BufferRef(std::shared_ptr<uint8_t[]> data, size_t size) : data_(std::move(data)), size_(size) {}

    explicit operator bool() const noexcept { return static_cast<bool>(data_); }
    uint8_t* data() const noexcept { return data_.get(); }
    size_t size() const noexcept { return size_; }

private:
    std::shared_ptr<uint8_t[]> data_;
    size_t size_ = 0;
};

class BufferPool {
public:
    struct Stats {
        uint64_t allocations = 0;
        uint64_t failed = 0;
        uint64_t in_use = 0;
        uint64_t peak_bytes = 0;
    };

    explicit BufferPool(size_t limit_bytes = 0);

    void setLimitBytes(size_t limit_bytes);
    Result<BufferRef> allocate(size_t size);
    Stats stats() const;
    size_t usedBytes() const;

private:
    struct State {
        std::atomic<size_t> used{0};
        std::atomic<size_t> limit{0};
        std::atomic<uint64_t> allocations{0};
        std::atomic<uint64_t> failed{0};
        std::atomic<size_t> peak{0};
    };
    std::shared_ptr<State> state_;
};

}  // namespace lvp
