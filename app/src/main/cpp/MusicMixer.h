#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "JitterBuffer.h"
#include "Protocol.h"

struct OpusDecoder;

namespace motolink {

/**
 * Zero-allocation music decoder & smooth auto-ducking mixer for MotoLink v2.1.
 * - Normal gain: 0.85x when no rider is speaking.
 * - Ducked gain: 0.20x (-12.5 dB) when local OR remote voice is active.
 * - Attack ~20 ms, hangover 600 ms (10 frames), smooth release ~225 ms.
 * - When disabled on a listener's device, packets are dropped before decoding so
 *   CPU stays near zero while relay forwarding in MeshRouter remains active.
 */
class MusicMixer {
public:
    static constexpr float kNormalGain = 0.85f;
    static constexpr float kDuckedGain = 0.20f;
    static constexpr int kDuckHoldFrames = 10;          // 600 ms @ 60 ms/frame
    static constexpr float kAttackStep = 0.0020f;       // ~20 ms attack @ 16 kHz
    static constexpr float kReleaseStep = 0.00018f;     // ~225 ms release @ 16 kHz
    static constexpr float kAudibleRmsThreshold = 0.0018f;

    MusicMixer() = default;
    ~MusicMixer();

    MusicMixer(const MusicMixer&) = delete;
    MusicMixer& operator=(const MusicMixer&) = delete;

    bool init(int sampleRate = kSampleRate, int channels = kChannels);
    void release() noexcept;
    void reset() noexcept;

    void setEnabled(bool enabled) noexcept;
    bool isEnabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

    /** Thread-safe push of an encrypted-verified music Opus packet (no-op if disabled). */
    void pushPacket(uint16_t seq, const uint8_t* opusData, size_t opusLen) noexcept;

    /**
     * Decodes music (when enabled and buffered), applies smooth voice-ducking envelope,
     * and mixes into voiceAndOutPcm with saturating int16 clamping.
     * Returns true if either voiceActive OR music produced audible output.
     */
    bool renderAndMix(int16_t voiceAndOutPcm[kFrameSamples], bool voiceActive) noexcept;

    float currentGain() const noexcept { return currentGain_; }

    /** Returns true when normalized RMS of a music PCM frame exceeds kAudibleRmsThreshold. */
    static bool isFrameAudible(const int16_t* pcm, size_t samples) noexcept;

private:
    mutable std::mutex mutex_;
    JitterBuffer jitter_{};
    OpusDecoder* decoder_{nullptr};
    std::atomic<bool> enabled_{true};
    bool initialized_{false};
    int sampleRate_{kSampleRate};
    int channels_{kChannels};
    int duckHoldRemaining_{0};
    float currentGain_{kNormalGain};
};

}  // namespace motolink
