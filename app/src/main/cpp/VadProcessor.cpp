#include "VadProcessor.h"

#include <algorithm>
#include <cmath>

namespace motolink {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kButterworthQ = 0.7071067811865476;  // 1 / sqrt(2)
constexpr double kWindCutoffHz = 250.0;
constexpr float kInvInt16 = 1.0f / 32768.0f;

// Adaptive noise floor bounds and smoothing rates (per 60 ms frame)
constexpr float kInitialNoiseFloor = 0.005f;
constexpr float kMinNoiseFloor = 0.001f;
constexpr float kMaxNoiseFloor = 0.08f;
constexpr float kNoiseFallAlpha = 0.25f;  // Faster adaptation down to quiet
constexpr float kNoiseRiseAlpha = 0.03f;  // Slow climb up in steady engine/wind noise

// ZCR band typical of voiced/unvoiced speech at 16 kHz after 250 Hz HPF
constexpr float kMinSpeechZcr = 0.015f;
constexpr float kMaxSpeechZcr = 0.48f;
constexpr float kMaxWindHissZcr = 0.58f;
constexpr float kSnrRatio = 2.6f;
constexpr float kHissSnrMultiplier = 1.8f;
}  // namespace

VadProcessor::VadProcessor(int sampleRate, float initialThreshold) {
    initHighPassFilter(sampleRate, kWindCutoffHz);
    setThreshold(initialThreshold);
    reset();
}

void VadProcessor::initHighPassFilter(int sampleRate, double cutoffHz) noexcept {
    const double omega = 2.0 * kPi * cutoffHz / static_cast<double>(sampleRate);
    const double sinOmega = std::sin(omega);
    const double cosOmega = std::cos(omega);
    const double alpha = sinOmega / (2.0 * kButterworthQ);

    const double a0 = 1.0 + alpha;
    b0_ = ((1.0 + cosOmega) * 0.5) / a0;
    b1_ = (-(1.0 + cosOmega)) / a0;
    b2_ = ((1.0 + cosOmega) * 0.5) / a0;
    a1_ = (-2.0 * cosOmega) / a0;
    a2_ = (1.0 - alpha) / a0;
}

void VadProcessor::setThreshold(float threshold) noexcept {
    const float clamped = std::clamp(threshold, 0.004f, 0.25f);
    minEnergyThreshold_.store(clamped, std::memory_order_relaxed);
}

float VadProcessor::getThreshold() const noexcept {
    return minEnergyThreshold_.load(std::memory_order_relaxed);
}

void VadProcessor::reset() noexcept {
    z1_ = 0.0;
    z2_ = 0.0;
    noiseFloor_ = kInitialNoiseFloor;
    hangoverRemaining_ = 0;
    lastRms_ = 0.0f;
    lastZcr_ = 0.0f;
}

bool VadProcessor::processFrame(int16_t* pcmSamples, size_t count) noexcept {
    if (pcmSamples == nullptr || count == 0) {
        return false;
    }

    double sumSq = 0.0;
    size_t zeroCrossings = 0;
    double prevFiltered = 0.0;

    for (size_t i = 0; i < count; ++i) {
        const double x = static_cast<double>(pcmSamples[i]);
        // Direct Form II Transposed biquad
        const double y = b0_ * x + z1_;
        z1_ = b1_ * x - a1_ * y + z2_;
        z2_ = b2_ * x - a2_ * y;

        const double clamped = std::clamp(y, -32768.0, 32767.0);
        pcmSamples[i] = static_cast<int16_t>(std::lrint(clamped));

        const float norm = static_cast<float>(clamped) * kInvInt16;
        sumSq += static_cast<double>(norm) * static_cast<double>(norm);

        if (i > 0 && ((prevFiltered >= 0.0 && clamped < 0.0) ||
                      (prevFiltered < 0.0 && clamped >= 0.0))) {
            ++zeroCrossings;
        }
        prevFiltered = clamped;
    }

    const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(count)));
    const float zcr = (count > 1)
                          ? static_cast<float>(zeroCrossings) / static_cast<float>(count - 1)
                          : 0.0f;
    lastRms_ = rms;
    lastZcr_ = zcr;

    const float baseThreshold = minEnergyThreshold_.load(std::memory_order_relaxed);
    const float dynamicThreshold = std::max(baseThreshold, noiseFloor_ * kSnrRatio);

    bool frameHasSpeech = false;
    if (rms >= dynamicThreshold) {
        if (zcr >= kMinSpeechZcr && zcr <= kMaxSpeechZcr) {
            frameHasSpeech = true;
        } else if (zcr <= kMaxWindHissZcr && rms >= dynamicThreshold * kHissSnrMultiplier) {
            // Very strong consonant/loud shout even at elevated ZCR
            frameHasSpeech = true;
        } else if (zcr < kMinSpeechZcr && rms >= dynamicThreshold * 1.4f) {
            // Low-pitched voice fundamental above the 250 Hz cutoff
            frameHasSpeech = true;
        }
    }

    if (frameHasSpeech) {
        hangoverRemaining_ = kHangoverFrames;
        return true;
    }

    // Update adaptive noise floor only when current frame is not active speech
    if (rms < noiseFloor_) {
        noiseFloor_ += kNoiseFallAlpha * (rms - noiseFloor_);
    } else if (rms < dynamicThreshold * 1.15f) {
        noiseFloor_ += kNoiseRiseAlpha * (rms - noiseFloor_);
    }
    noiseFloor_ = std::clamp(noiseFloor_, kMinNoiseFloor, kMaxNoiseFloor);

    if (hangoverRemaining_ > 0) {
        --hangoverRemaining_;
        return true;
    }

    return false;
}

}  // namespace motolink
