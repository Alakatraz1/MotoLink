#pragma once

#include <cstdint>

struct OpusEncoder;
struct OpusDecoder;

namespace motolink {

/**
 * RAII wrapper around libopus configured for ultra-low-battery motorcycle VOIP:
 * - 16 kHz Mono, 60 ms frames (960 samples)
 * - 16 kbps, OPUS_APPLICATION_VOIP
 * - OPUS_SET_DTX(1), OPUS_SET_INBAND_FEC(0)
 */
class OpusWrapper {
public:
    OpusWrapper() = default;
    ~OpusWrapper();

    OpusWrapper(const OpusWrapper&) = delete;
    OpusWrapper& operator=(const OpusWrapper&) = delete;

    bool init(int sampleRate = 16000, int channels = 1, int bitrate = 16000);
    bool initMusic(int sampleRate = 16000, int channels = 1, int bitrate = 24000);
    void release() noexcept;

    bool isInitialized() const noexcept { return encoder_ != nullptr && decoder_ != nullptr; }

    /**
     * Encodes one 60 ms PCM frame (frameSamples samples).
     * Returns number of bytes written to out (>= 0), or negative on error.
     * Note: with DTX enabled, silent/suppressed frames may return <= 2 bytes.
     */
    int encode(const int16_t* pcm, int frameSamples, uint8_t* out, int maxBytes);

    /**
     * Decodes one Opus packet into outPcm (capacity >= frameSamples).
     * Returns number of decoded samples per channel, or negative on error.
     */
    int decode(const uint8_t* data, int len, int16_t* outPcm, int frameSamples);

    /** Generates one 60 ms Packet Loss Concealment frame. */
    int decodePlc(int16_t* outPcm, int frameSamples);

    void resetEncoder() noexcept;
    void resetDecoder() noexcept;

private:
    OpusEncoder* encoder_{nullptr};
    OpusDecoder* decoder_{nullptr};
    int sampleRate_{16000};
    int channels_{1};
};

}  // namespace motolink
