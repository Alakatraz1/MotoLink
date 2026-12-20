#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace motolink {

/**
 * Lightweight native Voice Activity Detector tuned for motorcycle helmets:
 * - 2nd-order Butterworth High-Pass Filter at 250 Hz to strip wind rumble & engine vibration.
 * - Adaptive ambient noise floor tracker (fast decay down, slow climb up during non-speech).
 * - Energy + Zero-Crossing Rate (ZCR) voice-band check to reject pure hiss/wind.
 * - 7-frame (420 ms @ 60 ms/frame) hangover timer so sentence endings are never clipped.
 */
class VadProcessor {
public:
    explicit VadProcessor(int sampleRate = 16000, float initialThreshold = 0.028f);

    /** Thread-safe live update of minimum RMS energy threshold (normalized 0.0..1.0). */
    void setThreshold(float threshold) noexcept;
    float getThreshold() const noexcept;

    /** Resets filter state, adaptive noise floor, and hangover counter. */
    void reset() noexcept;

    /**
     * Filters pcmSamples IN-PLACE with the 250 Hz wind-cut HPF and returns true
     * when speech (or hangover tail) is detected, false during silence.
     */
    bool processFrame(int16_t* pcmSamples, size_t count) noexcept;

    /** Diagnostics for unit testing / tuning. */
    float lastRms() const noexcept { return lastRms_; }
    float lastZcr() const noexcept { return lastZcr_; }
    float noiseFloor() const noexcept { return noiseFloor_; }

    static constexpr int kHangoverFrames = 7;  // 7 * 60 ms = 420 ms (>= 400 ms)

private:
    void initHighPassFilter(int sampleRate, double cutoffHz) noexcept;

    // Biquad HPF coefficients & Direct Form II Transposed state
    double b0_{1.0};
    double b1_{0.0};
    double b2_{0.0};
    double a1_{0.0};
    double a2_{0.0};
    double z1_{0.0};
    double z2_{0.0};

    std::atomic<float> minEnergyThreshold_{0.028f};
    float noiseFloor_{0.005f};
    int hangoverRemaining_{0};
    float lastRms_{0.0f};
    float lastZcr_{0.0f};
};

}  // namespace motolink
