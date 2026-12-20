#include "MultiSpeakerMixer.h"

#include <algorithm>
#include <array>
#include <opus.h>

namespace motolink {

MultiSpeakerMixer::~MultiSpeakerMixer() {
    release();
}

bool MultiSpeakerMixer::init(int sampleRate, int channels) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        if (slot.decoder != nullptr) {
            opus_decoder_destroy(slot.decoder);
            slot.decoder = nullptr;
        }
        slot.active = false;
        slot.nodeId = 0;
        slot.idleTicks = 0;
        slot.jitter.reset();
    }

    sampleRate_ = sampleRate;
    channels_ = channels;

    for (auto& slot : slots_) {
        int err = OPUS_OK;
        slot.decoder = opus_decoder_create(sampleRate_, channels_, &err);
        if (err != OPUS_OK || slot.decoder == nullptr) {
            for (auto& created : slots_) {
                if (created.decoder != nullptr) {
                    opus_decoder_destroy(created.decoder);
                    created.decoder = nullptr;
                }
            }
            initialized_ = false;
            return false;
        }
    }

    initialized_ = true;
    return true;
}

void MultiSpeakerMixer::release() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        if (slot.decoder != nullptr) {
            opus_decoder_destroy(slot.decoder);
            slot.decoder = nullptr;
        }
        slot.active = false;
        slot.nodeId = 0;
        slot.idleTicks = 0;
        slot.jitter.reset();
    }
    initialized_ = false;
}

void MultiSpeakerMixer::reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        slot.active = false;
        slot.nodeId = 0;
        slot.idleTicks = 0;
        slot.jitter.reset();
        if (slot.decoder != nullptr) {
            opus_decoder_ctl(slot.decoder, OPUS_RESET_STATE);
        }
    }
}

MultiSpeakerMixer::SpeakerSlot* MultiSpeakerMixer::acquireSlotLocked(
    uint16_t originNodeId) noexcept {
    SpeakerSlot* freeSlot = nullptr;
    SpeakerSlot* stalestSlot = &slots_[0];

    for (auto& slot : slots_) {
        if (slot.active && slot.nodeId == originNodeId) {
            return &slot;
        }
        if (!slot.active && freeSlot == nullptr) {
            freeSlot = &slot;
        }
        if (slot.idleTicks > stalestSlot->idleTicks) {
            stalestSlot = &slot;
        }
    }

    SpeakerSlot* chosen = (freeSlot != nullptr) ? freeSlot : stalestSlot;
    chosen->active = true;
    chosen->nodeId = originNodeId;
    chosen->idleTicks = 0;
    chosen->jitter.reset();
    if (chosen->decoder != nullptr) {
        opus_decoder_ctl(chosen->decoder, OPUS_RESET_STATE);
    }
    return chosen;
}

void MultiSpeakerMixer::pushPacket(uint16_t originNodeId,
                                   uint16_t seq,
                                   const uint8_t* opusData,
                                   size_t opusLen) noexcept {
    if (originNodeId == 0 || opusData == nullptr || opusLen == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return;
    }
    SpeakerSlot* slot = acquireSlotLocked(originNodeId);
    if (slot == nullptr) {
        return;
    }
    slot->idleTicks = 0;
    slot->jitter.push(seq, opusData, opusLen);
}

bool MultiSpeakerMixer::renderFrame(int16_t outPcm[kFrameSamples]) noexcept {
    if (outPcm == nullptr) {
        return false;
    }

    std::array<int32_t, kFrameSamples> accum{};
    std::array<int16_t, kFrameSamples> tempPcm{};
    std::array<uint8_t, kMaxOpusBytes> packet{};
    bool anyAudio = false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return false;
    }

    for (auto& slot : slots_) {
        if (!slot.active || slot.decoder == nullptr) {
            continue;
        }

        size_t rxLen = 0;
        const JitterBuffer::PopResult popRes =
            slot.jitter.pop(packet.data(), packet.size(), &rxLen);

        int decoded = 0;
        if (popRes == JitterBuffer::PopResult::Packet && rxLen > 0) {
            decoded = opus_decode(slot.decoder, packet.data(), static_cast<opus_int32>(rxLen),
                                  tempPcm.data(), static_cast<int>(kFrameSamples), 0);
            slot.idleTicks = 0;
        } else if (popRes == JitterBuffer::PopResult::Plc) {
            decoded = opus_decode(slot.decoder, nullptr, 0, tempPcm.data(),
                                  static_cast<int>(kFrameSamples), 0);
            slot.idleTicks = 0;
        } else {
            ++slot.idleTicks;
            if (slot.idleTicks > kIdleReleaseTicks && slot.jitter.queuedCount() == 0) {
                slot.active = false;
                slot.nodeId = 0;
                slot.idleTicks = 0;
                slot.jitter.reset();
                opus_decoder_ctl(slot.decoder, OPUS_RESET_STATE);
            }
            continue;
        }

        if (decoded > 0) {
            anyAudio = true;
            const size_t count = std::min(static_cast<size_t>(decoded), kFrameSamples);
            for (size_t i = 0; i < count; ++i) {
                accum[i] += static_cast<int32_t>(tempPcm[i]);
            }
        }
    }

    if (!anyAudio) {
        return false;
    }

    for (size_t i = 0; i < kFrameSamples; ++i) {
        const int32_t clamped = std::clamp(accum[i], -32768, 32767);
        outPcm[i] = static_cast<int16_t>(clamped);
    }
    return true;
}

size_t MultiSpeakerMixer::activeSpeakerCount() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto& slot : slots_) {
        if (slot.active) {
            ++count;
        }
    }
    return count;
}

}  // namespace motolink
