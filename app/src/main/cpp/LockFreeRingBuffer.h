#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>

namespace motolink {

/**
 * Lock-free Single-Producer Single-Consumer (SPSC) ring buffer.
 * Zero heap allocations, zero locks — safe for real-time Oboe audio callbacks.
 */
template <typename T, size_t Capacity>
class LockFreeRingBuffer {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");

public:
    LockFreeRingBuffer() = default;

    LockFreeRingBuffer(const LockFreeRingBuffer&) = delete;
    LockFreeRingBuffer& operator=(const LockFreeRingBuffer&) = delete;

    size_t availableRead() const noexcept {
        const size_t w = writeIndex_.load(std::memory_order_acquire);
        const size_t r = readIndex_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t availableWrite() const noexcept {
        const size_t w = writeIndex_.load(std::memory_order_relaxed);
        const size_t r = readIndex_.load(std::memory_order_acquire);
        return Capacity - (w - r);
    }

    size_t write(const T* data, size_t count) noexcept {
        const size_t w = writeIndex_.load(std::memory_order_relaxed);
        const size_t r = readIndex_.load(std::memory_order_acquire);
        const size_t freeSpace = Capacity - (w - r);
        const size_t toWrite = std::min(count, freeSpace);
        if (toWrite == 0) {
            return 0;
        }

        const size_t offset = w & kMask;
        const size_t firstPart = std::min(toWrite, Capacity - offset);
        std::memcpy(buffer_.data() + offset, data, firstPart * sizeof(T));

        const size_t secondPart = toWrite - firstPart;
        if (secondPart > 0) {
            std::memcpy(buffer_.data(), data + firstPart, secondPart * sizeof(T));
        }

        writeIndex_.store(w + toWrite, std::memory_order_release);
        return toWrite;
    }

    size_t read(T* out, size_t count) noexcept {
        const size_t r = readIndex_.load(std::memory_order_relaxed);
        const size_t w = writeIndex_.load(std::memory_order_acquire);
        const size_t available = w - r;
        const size_t toRead = std::min(count, available);
        if (toRead == 0) {
            return 0;
        }

        const size_t offset = r & kMask;
        const size_t firstPart = std::min(toRead, Capacity - offset);
        std::memcpy(out, buffer_.data() + offset, firstPart * sizeof(T));

        const size_t secondPart = toRead - firstPart;
        if (secondPart > 0) {
            std::memcpy(out + firstPart, buffer_.data(), secondPart * sizeof(T));
        }

        readIndex_.store(r + toRead, std::memory_order_release);
        return toRead;
    }

    size_t skip(size_t count) noexcept {
        const size_t r = readIndex_.load(std::memory_order_relaxed);
        const size_t w = writeIndex_.load(std::memory_order_acquire);
        const size_t toSkip = std::min(count, w - r);
        readIndex_.store(r + toSkip, std::memory_order_release);
        return toSkip;
    }

    void clear() noexcept {
        readIndex_.store(0, std::memory_order_relaxed);
        writeIndex_.store(0, std::memory_order_relaxed);
    }

private:
    static constexpr size_t kMask = Capacity - 1;
    std::array<T, Capacity> buffer_{};
    alignas(64) std::atomic<size_t> writeIndex_{0};
    alignas(64) std::atomic<size_t> readIndex_{0};
};

}  // namespace motolink
