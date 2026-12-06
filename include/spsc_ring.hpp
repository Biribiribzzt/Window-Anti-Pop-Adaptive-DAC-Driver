#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace echoa {

/// Lock-free single-producer single-consumer ring buffer for interleaved audio samples.
template <typename T>
class SpscRing {
public:
    explicit SpscRing(size_t min_capacity = 4096) {
        size_t cap = 2;
        const size_t target = (min_capacity < 2) ? 2 : min_capacity;
        while (cap < target && cap <= (std::numeric_limits<size_t>::max() >> 1)) {
            cap <<= 1;
        }
        capacity_ = cap;
        capacity_mask_ = cap - 1;
        buffer_.resize(capacity_);
    }

    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    /// Producer-only: pushes up to available_write() elements from src.
    /// Increments overrun_count() if count > available_write().
    size_t push(const T* src, size_t count) {
        if (count == 0) {
            return 0;
        }
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        const size_t avail = capacity_ - (head - tail);

        if (count > avail) {
            overrun_count_.fetch_add(1, std::memory_order_relaxed);
        }

        const size_t to_write = (count < avail) ? count : avail;
        if (to_write == 0 || src == nullptr) {
            return 0;
        }

        const size_t idx = head & capacity_mask_;
        const size_t first = std::min(to_write, capacity_ - idx);
        std::copy_n(src, first, buffer_.data() + idx);
        if (to_write > first) {
            std::copy_n(src + first, to_write - first, buffer_.data());
        }

        head_.store(head + to_write, std::memory_order_release);
        return to_write;
    }

    /// Consumer-only: pops up to available_read() elements into dst.
    /// Increments underrun_count() if count > available_read().
    size_t pop(T* dst, size_t count) {
        if (count == 0) {
            return 0;
        }
        const size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t head = head_.load(std::memory_order_acquire);
        const size_t avail = head - tail;

        if (count > avail) {
            underrun_count_.fetch_add(1, std::memory_order_relaxed);
        }

        const size_t to_read = (count < avail) ? count : avail;
        if (to_read == 0) {
            return 0;
        }

        if (dst != nullptr) {
            const size_t idx = tail & capacity_mask_;
            const size_t first = std::min(to_read, capacity_ - idx);
            std::copy_n(buffer_.data() + idx, first, dst);
            if (to_read > first) {
                std::copy_n(buffer_.data(), to_read - first, dst + first);
            }
        }

        tail_.store(tail + to_read, std::memory_order_release);
        return to_read;
    }

    size_t available_read() const {
        const size_t head = head_.load(std::memory_order_acquire);
        const size_t tail = tail_.load(std::memory_order_acquire);
        return head - tail;
    }

    size_t available_write() const {
        return capacity_ - available_read();
    }

    size_t capacity() const {
        return capacity_;
    }

    uint64_t overrun_count() const {
        return overrun_count_.load(std::memory_order_relaxed);
    }

    uint64_t underrun_count() const {
        return underrun_count_.load(std::memory_order_relaxed);
    }

    /// Not concurrent-safe with active push/pop; call only when producer and consumer are stopped.
    void reset() {
        head_.store(0, std::memory_order_release);
        tail_.store(0, std::memory_order_release);
        overrun_count_.store(0, std::memory_order_relaxed);
        underrun_count_.store(0, std::memory_order_relaxed);
    }

private:
    size_t capacity_{0};
    size_t capacity_mask_{0};
    std::vector<T> buffer_;
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    alignas(64) std::atomic<uint64_t> overrun_count_{0};
    alignas(64) std::atomic<uint64_t> underrun_count_{0};
};

}  // namespace echoa
