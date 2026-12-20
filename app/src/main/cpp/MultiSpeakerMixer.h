#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "JitterBuffer.h"
#include "Protocol.h"

struct OpusDecoder;

namespace motolink {

/**
 * Zero-allocation multi-speaker Opus decoder and saturating PCM mixer.
 * Pre-allocates kMaxActiveSpeakers (4) decoder + jitter buffer slots so simultaneous
 * riders in Group Mode mix cleanly without heap allocations on the audio path.
 */
class MultiSpeakerMixer {
public:
    MultiSpeakerMixer() = default;
    ~MultiSpeakerMixer();

    MultiSpeakerMixer(const MultiSpeakerMixer&) = delete;
    MultiSpeakerMixer& operator=(const MultiSpeakerMixer&) = delete;

    bool init(int sampleRate = kSampleRate, int channels = kChannels);
    void release() noexcept;
    void reset() noexcept;

    /** Thread-safe push of an Opus packet from originNodeId into its speaker slot. */
    void pushPacket(uint16_t originNodeId,
                    uint16_t seq,
                    const uint8_t* opusData,
                    size_t opusLen) noexcept;

    /**
     * Decodes and mixes one 60 ms frame (kFrameSamples) across all active speakers.
     * Returns true if at least one speaker produced audio or PLC, false if all silent.
     */
    bool renderFrame(int16_t outPcm[kFrameSamples]) noexcept;

    size_t activeSpeakerCount() const noexcept;

private:
    struct SpeakerSlot {
        bool active{false};
        uint16_t nodeId{0};
        int idleTicks{0};
        JitterBuffer jitter{};
        OpusDecoder* decoder{nullptr};
    };

    static constexpr int kIdleReleaseTicks = 50;  // ~3.0 s @ 60 ms per tick

    SpeakerSlot* acquireSlotLocked(uint16_t originNodeId) noexcept;

    mutable std::mutex mutex_;
    std::array<SpeakerSlot, kMaxActiveSpeakers> slots_{};
    int sampleRate_{kSampleRate};
    int channels_{kChannels};
    bool initialized_{false};
};

}  // namespace motolink
