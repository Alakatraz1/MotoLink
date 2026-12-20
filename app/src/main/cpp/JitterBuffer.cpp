#include "JitterBuffer.h"

#include <algorithm>
#include <cstring>

namespace motolink {

void JitterBuffer::reset() noexcept {
    for (auto& slot : slots_) {
        slot.occupied = false;
        slot.len = 0;
        slot.seq = 0;
    }
    queuedCount_ = 0;
    initialized_ = false;
    playing_ = false;
    nextExpectedSeq_ = 0;
    targetDepth_ = kBaseDepth;
    consecutivePlc_ = 0;
    cleanFramesSinceBump_ = 0;
}

size_t JitterBuffer::findSlot(uint16_t seq) const noexcept {
    for (size_t i = 0; i < kCapacity; ++i) {
        if (slots_[i].occupied && slots_[i].seq == seq) {
            return i;
        }
    }
    return kCapacity;
}

size_t JitterBuffer::findEarliestSlot() const noexcept {
    size_t best = kCapacity;
    for (size_t i = 0; i < kCapacity; ++i) {
        if (!slots_[i].occupied) {
            continue;
        }
        if (best == kCapacity || seqDiff(slots_[i].seq, slots_[best].seq) < 0) {
            best = i;
        }
    }
    return best;
}

void JitterBuffer::dropTooOld(uint16_t referenceSeq) noexcept {
    for (auto& slot : slots_) {
        if (slot.occupied && seqDiff(slot.seq, referenceSeq) < 0) {
            slot.occupied = false;
            slot.len = 0;
            if (queuedCount_ > 0) {
                --queuedCount_;
            }
        }
    }
}

void JitterBuffer::push(uint16_t seq, const uint8_t* payload, size_t len) noexcept {
    if (payload == nullptr || len == 0 || len > kMaxOpusBytes) {
        return;
    }

    if (!initialized_) {
        initialized_ = true;
        playing_ = false;
        nextExpectedSeq_ = seq;
    } else if (!playing_) {
        // Resync on a new talkspurt after DTX silence if sequence jumped far
        const int16_t delta = seqDiff(seq, nextExpectedSeq_);
        if (queuedCount_ == 0 || delta < -static_cast<int16_t>(kCapacity) ||
            delta > static_cast<int16_t>(kCapacity)) {
            if (queuedCount_ == 0) {
                nextExpectedSeq_ = seq;
            }
        }
    } else {
        // Discard packets older than what we have already played
        const int16_t delta = seqDiff(seq, nextExpectedSeq_);
        if (delta < 0) {
            // Late packet arriving after PLC — bump target depth briefly to absorb jitter
            if (targetDepth_ < kMaxAdaptiveDepth) {
                ++targetDepth_;
                cleanFramesSinceBump_ = 0;
            }
            // If sequence jumped hugely (e.g. peer restarted engine), resync cleanly
            if (delta < -16) {
                for (auto& slot : slots_) {
                    slot.occupied = false;
                    slot.len = 0;
                }
                queuedCount_ = 0;
                nextExpectedSeq_ = seq;
                playing_ = false;
            } else {
                return;
            }
        }
        // If we are far ahead due to long pause/reset, resync cleanly
        if (delta > 16) {
            for (auto& slot : slots_) {
                slot.occupied = false;
                slot.len = 0;
            }
            queuedCount_ = 0;
            nextExpectedSeq_ = seq;
            playing_ = false;
        }
    }

    // Deduplicate
    if (findSlot(seq) != kCapacity) {
        return;
    }

    // Find a free slot; if full, evict the earliest frame to cap latency
    size_t idx = kCapacity;
    for (size_t i = 0; i < kCapacity; ++i) {
        if (!slots_[i].occupied) {
            idx = i;
            break;
        }
    }

    if (idx == kCapacity) {
        idx = findEarliestSlot();
        if (idx == kCapacity) {
            return;
        }
        if (playing_ && seqDiff(slots_[idx].seq, nextExpectedSeq_) >= 0) {
            nextExpectedSeq_ = static_cast<uint16_t>(slots_[idx].seq + 1);
        }
        slots_[idx].occupied = false;
        if (queuedCount_ > 0) {
            --queuedCount_;
        }
    }

    slots_[idx].occupied = true;
    slots_[idx].seq = seq;
    slots_[idx].len = len;
    std::memcpy(slots_[idx].data.data(), payload, len);
    ++queuedCount_;

    // Prevent runaway backlog on clock drift / Wi-Fi burst
    while (queuedCount_ > kMaxAdaptiveDepth + 2) {
        const size_t earliest = findEarliestSlot();
        if (earliest == kCapacity) {
            break;
        }
        const uint16_t evictedSeq = slots_[earliest].seq;
        slots_[earliest].occupied = false;
        --queuedCount_;
        if (seqDiff(evictedSeq, nextExpectedSeq_) >= 0) {
            nextExpectedSeq_ = static_cast<uint16_t>(evictedSeq + 1);
        }
    }
}

JitterBuffer::PopResult JitterBuffer::pop(uint8_t* outPayload, size_t maxLen, size_t* outLen) noexcept {
    if (outLen != nullptr) {
        *outLen = 0;
    }
    if (!initialized_ || queuedCount_ == 0) {
        if (!playing_) {
            return PopResult::Silence;
        }
        // Emit PLC briefly for dropped tail/mid-talkspurt packets, then go silent
        if (consecutivePlc_ < kMaxPlcFrames) {
            ++consecutivePlc_;
            nextExpectedSeq_ = static_cast<uint16_t>(nextExpectedSeq_ + 1);
            return PopResult::Plc;
        }
        playing_ = false;
        consecutivePlc_ = 0;
        return PopResult::Silence;
    }

    if (!playing_) {
        if (queuedCount_ < targetDepth_) {
            return PopResult::Silence;
        }
        // Start talkspurt playback from the earliest buffered packet
        const size_t earliest = findEarliestSlot();
        if (earliest == kCapacity) {
            return PopResult::Silence;
        }
        nextExpectedSeq_ = slots_[earliest].seq;
        playing_ = true;
        consecutivePlc_ = 0;
    }

    dropTooOld(nextExpectedSeq_);

    const size_t idx = findSlot(nextExpectedSeq_);
    if (idx != kCapacity) {
        Slot& slot = slots_[idx];
        const size_t copyLen = std::min(slot.len, maxLen);
        if (outPayload != nullptr && copyLen > 0) {
            std::memcpy(outPayload, slot.data.data(), copyLen);
        }
        if (outLen != nullptr) {
            *outLen = copyLen;
        }
        slot.occupied = false;
        slot.len = 0;
        if (queuedCount_ > 0) {
            --queuedCount_;
        }
        nextExpectedSeq_ = static_cast<uint16_t>(nextExpectedSeq_ + 1);
        consecutivePlc_ = 0;

        // Gradually relax adaptive depth back down to kBaseDepth (2 packets)
        if (targetDepth_ > kBaseDepth) {
            ++cleanFramesSinceBump_;
            if (cleanFramesSinceBump_ >= 100) {  // ~6 seconds of clean delivery
                --targetDepth_;
                cleanFramesSinceBump_ = 0;
            }
        }
        return PopResult::Packet;
    }

    // Expected packet is missing
    if (consecutivePlc_ < kMaxPlcFrames) {
        ++consecutivePlc_;
        nextExpectedSeq_ = static_cast<uint16_t>(nextExpectedSeq_ + 1);
        return PopResult::Plc;
    }

    // Re-sync to next earliest buffered packet if present
    const size_t earliest = findEarliestSlot();
    if (earliest != kCapacity) {
        nextExpectedSeq_ = slots_[earliest].seq;
        Slot& slot = slots_[earliest];
        const size_t copyLen = std::min(slot.len, maxLen);
        if (outPayload != nullptr && copyLen > 0) {
            std::memcpy(outPayload, slot.data.data(), copyLen);
        }
        if (outLen != nullptr) {
            *outLen = copyLen;
        }
        slot.occupied = false;
        slot.len = 0;
        if (queuedCount_ > 0) {
            --queuedCount_;
        }
        nextExpectedSeq_ = static_cast<uint16_t>(nextExpectedSeq_ + 1);
        consecutivePlc_ = 0;
        return PopResult::Packet;
    }

    playing_ = false;
    consecutivePlc_ = 0;
    return PopResult::Silence;
}

}  // namespace motolink
