#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "Protocol.h"

namespace motolink {

/**
 * Lightweight, zero-allocation adaptive jitter buffer designed for 60 ms DTX VOIP packets.
 * - Pre-allocated 8-slot array (no runtime heap allocations).
 * - Targets a 2-packet cushion (120 ms) by default, expanding briefly to 3 packets on bursts.
 * - Handles uint16_t sequence wraparound safely.
 * - Talkspurt-aware: cleanly resyncs when speech resumes after DTX silence.
 */
class JitterBuffer {
public:
    enum class PopResult {
        Packet,   // Valid Opus frame copied to outPayload
        Plc,      // Missing packet mid-talkspurt: invoke Opus PLC
        Silence   // Idle / DTX pause / prebuffering: emit silence without decoding
    };

    JitterBuffer() = default;

    void reset() noexcept;

    /** Inserts an incoming Opus packet into the jitter buffer. */
    void push(uint16_t seq, const uint8_t* payload, size_t len) noexcept;

    /**
     * Pops the next scheduled frame.
     * On PopResult::Packet, outPayload and outLen are populated.
     */
    PopResult pop(uint8_t* outPayload, size_t maxLen, size_t* outLen) noexcept;

    size_t queuedCount() const noexcept { return queuedCount_; }
    size_t targetDepth() const noexcept { return targetDepth_; }

    static constexpr size_t kCapacity = 8;
    static constexpr size_t kBaseDepth = 2;
    static constexpr size_t kMaxAdaptiveDepth = 3;
    static constexpr int kMaxPlcFrames = 2;

private:
    struct Slot {
        bool occupied{false};
        uint16_t seq{0};
        size_t len{0};
        std::array<uint8_t, kMaxOpusBytes> data{};
    };

    static int16_t seqDiff(uint16_t a, uint16_t b) noexcept {
        return static_cast<int16_t>(a - b);
    }

    size_t findSlot(uint16_t seq) const noexcept;
    size_t findEarliestSlot() const noexcept;
    void dropTooOld(uint16_t referenceSeq) noexcept;

    std::array<Slot, kCapacity> slots_{};
    size_t queuedCount_{0};
    bool initialized_{false};
    bool playing_{false};
    uint16_t nextExpectedSeq_{0};
    size_t targetDepth_{kBaseDepth};
    int consecutivePlc_{0};
    int cleanFramesSinceBump_{0};
};

}  // namespace motolink
