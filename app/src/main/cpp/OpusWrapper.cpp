#include "OpusWrapper.h"

#include <opus.h>

namespace motolink {

OpusWrapper::~OpusWrapper() {
    release();
}

bool OpusWrapper::init(int sampleRate, int channels, int bitrate) {
    release();

    sampleRate_ = sampleRate;
    channels_ = channels;

    int err = OPUS_OK;
    encoder_ = opus_encoder_create(sampleRate, channels, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || encoder_ == nullptr) {
        release();
        return false;
    }

    opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(encoder_, OPUS_SET_DTX(1));
    opus_encoder_ctl(encoder_, OPUS_SET_INBAND_FEC(0));
    opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(encoder_, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(3));
    opus_encoder_ctl(encoder_, OPUS_SET_VBR(1));

    decoder_ = opus_decoder_create(sampleRate, channels, &err);
    if (err != OPUS_OK || decoder_ == nullptr) {
        release();
        return false;
    }

    return true;
}

bool OpusWrapper::initMusic(int sampleRate, int channels, int bitrate) {
    release();

    sampleRate_ = sampleRate;
    channels_ = channels;

    int err = OPUS_OK;
    encoder_ = opus_encoder_create(sampleRate, channels, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || encoder_ == nullptr) {
        release();
        return false;
    }

    opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(encoder_, OPUS_SET_DTX(1));
    opus_encoder_ctl(encoder_, OPUS_SET_INBAND_FEC(0));
    opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    opus_encoder_ctl(encoder_, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(4));
    opus_encoder_ctl(encoder_, OPUS_SET_VBR(1));

    decoder_ = opus_decoder_create(sampleRate, channels, &err);
    if (err != OPUS_OK || decoder_ == nullptr) {
        release();
        return false;
    }

    return true;
}

void OpusWrapper::release() noexcept {
    if (encoder_ != nullptr) {
        opus_encoder_destroy(encoder_);
        encoder_ = nullptr;
    }
    if (decoder_ != nullptr) {
        opus_decoder_destroy(decoder_);
        decoder_ = nullptr;
    }
}

int OpusWrapper::encode(const int16_t* pcm, int frameSamples, uint8_t* out, int maxBytes) {
    if (encoder_ == nullptr || pcm == nullptr || out == nullptr) {
        return OPUS_BAD_ARG;
    }
    return opus_encode(encoder_, pcm, frameSamples, out, maxBytes);
}

int OpusWrapper::decode(const uint8_t* data, int len, int16_t* outPcm, int frameSamples) {
    if (decoder_ == nullptr || outPcm == nullptr) {
        return OPUS_BAD_ARG;
    }
    return opus_decode(decoder_, data, len, outPcm, frameSamples, 0);
}

int OpusWrapper::decodePlc(int16_t* outPcm, int frameSamples) {
    if (decoder_ == nullptr || outPcm == nullptr) {
        return OPUS_BAD_ARG;
    }
    return opus_decode(decoder_, nullptr, 0, outPcm, frameSamples, 0);
}

void OpusWrapper::resetEncoder() noexcept {
    if (encoder_ != nullptr) {
        opus_encoder_ctl(encoder_, OPUS_RESET_STATE);
    }
}

void OpusWrapper::resetDecoder() noexcept {
    if (decoder_ != nullptr) {
        opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
    }
}

}  // namespace motolink
