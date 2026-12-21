#include "MusicMixer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <opus.h>

namespace motolink {

MusicMixer::~MusicMixer() {
    release();
}

bool MusicMixer::init(int sampleRate, int channels) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_ != nullptr) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
    sampleRate_ = sampleRate;
    channels_ = channels;
    jitter_.reset();
    duckHoldRemaining_ = 0;
    currentGain_ = kNormalGain;

    int err = OPUS_OK;
    decoder_ = opus_decoder_create(sampleRate_, channels_, &err);
    if (err != OPUS_OK || decoder_ == nullptr) {
        decoder_ = nullptr;
        initialized_ = false;
        return false;
    }
    initialized_ = true;
    return true;
}

void MusicMixer::release() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_ != nullptr) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
    jitter_.reset();
    duckHoldRemaining_ = 0;
    currentGain_ = kNormalGain;
    initialized_ = false;
}

void MusicMixer::reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    jitter_.reset();
    if (decoder_ != nullptr) {
        opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
    }
    duckHoldRemaining_ = 0;
    currentGain_ = kNormalGain;
}

void MusicMixer::setEnabled(bool enabled) noexcept {
    const bool prev = enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (!enabled && prev) {
        std::lock_guard<std::mutex> lock(mutex_);
        jitter_.reset();
        if (decoder_ != nullptr) {
            opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
        }
        duckHoldRemaining_ = 0;
        currentGain_ = kNormalGain;
    }
}

void MusicMixer::pushPacket(uint16_t seq, const uint8_t* opusData, size_t opusLen) noexcept {
    if (!enabled_.load(std::memory_order_acquire) || opusData == nullptr || opusLen == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || decoder_ == nullptr) {
        return;
    }
    jitter_.push(seq, opusData, opusLen);
}

bool MusicMixer::renderAndMix(int16_t voiceAndOutPcm[kFrameSamples], bool voiceActive) noexcept {
    if (voiceAndOutPcm == nullptr) {
        return false;
    }

    if (voiceActive) {
        duckHoldRemaining_ = kDuckHoldFrames;
    } else if (duckHoldRemaining_ > 0) {
        --duckHoldRemaining_;
    }
    const float targetGain = (voiceActive || duckHoldRemaining_ > 0) ? kDuckedGain : kNormalGain;

    if (!enabled_.load(std::memory_order_acquire)) {
        // Pure voice-only mode: keep gain reset and skip music decoding entirely.
        currentGain_ = kNormalGain;
        return voiceActive;
    }

    std::array<int16_t, kFrameSamples> musicPcm{};
    bool musicProduced = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (initialized_ && decoder_ != nullptr) {
            std::array<uint8_t, kMaxOpusBytes> packet{};
            size_t packetLen = 0;
            const auto res = jitter_.pop(packet.data(), packet.size(), &packetLen);
            if (res == JitterBuffer::PopResult::Packet && packetLen > 0) {
                const int decoded = opus_decode(decoder_,
                                                packet.data(),
                                                static_cast<int>(packetLen),
                                                musicPcm.data(),
                                                static_cast<int>(kFrameSamples),
                                                0);
                musicProduced = (decoded > 0);
            } else if (res == JitterBuffer::PopResult::Plc) {
                const int decoded = opus_decode(decoder_,
                                                nullptr,
                                                0,
                                                musicPcm.data(),
                                                static_cast<int>(kFrameSamples),
                                                0);
                musicProduced = (decoded > 0);
            }
        }
    }

    if (!musicProduced) {
        // Gently track envelope even when music is paused so unpause won't blast mid-sentence.
        if (currentGain_ > targetGain) {
            currentGain_ = std::max(targetGain, currentGain_ - kAttackStep * static_cast<float>(kFrameSamples));
        } else if (currentGain_ < targetGain) {
            currentGain_ = std::min(targetGain, currentGain_ + kReleaseStep * static_cast<float>(kFrameSamples));
        }
        return voiceActive;
    }

    for (size_t i = 0; i < kFrameSamples; ++i) {
        if (currentGain_ > targetGain) {
            currentGain_ = std::max(targetGain, currentGain_ - kAttackStep);
        } else if (currentGain_ < targetGain) {
            currentGain_ = std::min(targetGain, currentGain_ + kReleaseStep);
        }
        const int32_t voiceSample = voiceActive ? static_cast<int32_t>(voiceAndOutPcm[i]) : 0;
        const int32_t musicSample =
            static_cast<int32_t>(static_cast<float>(musicPcm[i]) * currentGain_);
        const int32_t sum = std::clamp(voiceSample + musicSample, -32768, 32767);
        voiceAndOutPcm[i] = static_cast<int16_t>(sum);
    }
    return true;
}

bool MusicMixer::isFrameAudible(const int16_t* pcm, size_t samples) noexcept {
    if (pcm == nullptr || samples == 0) {
        return false;
    }
    double sumSq = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        const double norm = static_cast<double>(pcm[i]) / 32768.0;
        sumSq += norm * norm;
    }
    const double rms = std::sqrt(sumSq / static_cast<double>(samples));
    return rms >= static_cast<double>(kAudibleRmsThreshold);
}

}  // namespace motolink
