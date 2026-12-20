#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "JitterBuffer.h"
#include "LockFreeRingBuffer.h"
#include "OpusWrapper.h"
#include "Protocol.h"
#include "VadProcessor.h"

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

namespace {

constexpr double kPi = 3.14159265358979323846;

double computeRms(const int16_t* samples, size_t count) {
    double sumSq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]) / 32768.0;
        sumSq += v * v;
    }
    return std::sqrt(sumSq / static_cast<double>(count));
}

void fillSine(int16_t* dst, size_t count, double freqHz, double amplitude, size_t startSample) {
    for (size_t i = 0; i < count; ++i) {
        const double t = static_cast<double>(startSample + i) / static_cast<double>(motolink::kSampleRate);
        dst[i] = static_cast<int16_t>(std::lrint(amplitude * 32767.0 * std::sin(2.0 * kPi * freqHz * t)));
    }
}

void testProtocolEncoding() {
    uint8_t audioHdr[motolink::kAudioHeaderBytes]{};
    const size_t hLen = motolink::encodeAudioHeader(audioHdr, 0x1234, 0x89ABCDEFU);
    CHECK(hLen == 7);
    CHECK(audioHdr[0] == motolink::kPacketAudio);
    CHECK(motolink::readU16BE(audioHdr + 1) == 0x1234);
    CHECK(motolink::readU32BE(audioHdr + 3) == 0x89ABCDEFU);

    uint8_t ka[motolink::kKeepaliveBytes]{};
    const size_t kLen = motolink::encodeKeepalivePacket(ka, 0xBEEF);
    CHECK(kLen == 4);
    CHECK(ka[0] == motolink::kPacketKeepalive);
    CHECK(motolink::readU16BE(ka + 1) == 0xBEEF);
    CHECK(ka[3] == 0x00);
    std::printf("[PASS] Protocol header & 4-byte keepalive encoding\n");
}

void testOpusRoundtrip() {
    motolink::OpusWrapper opus;
    CHECK(opus.init(motolink::kSampleRate, motolink::kChannels, motolink::kOpusBitrate));

    std::array<int16_t, motolink::kFrameSamples> pcmIn{};
    std::array<int16_t, motolink::kFrameSamples> pcmOut{};
    std::array<uint8_t, motolink::kMaxOpusBytes> encoded{};

    // Warm up encoder with 5 frames of 60 ms 1 kHz speech-band tone
    int lastEncodedBytes = 0;
    int lastDecodedSamples = 0;
    for (int f = 0; f < 5; ++f) {
        fillSine(pcmIn.data(), pcmIn.size(), 1000.0, 0.5, static_cast<size_t>(f) * motolink::kFrameSamples);
        lastEncodedBytes = opus.encode(pcmIn.data(), static_cast<int>(pcmIn.size()),
                                       encoded.data(), static_cast<int>(encoded.size()));
        if (lastEncodedBytes <= 0) {
            std::fprintf(stderr, "opus.encode frame %d returned %d\n", f, lastEncodedBytes);
        }
        CHECK(lastEncodedBytes > 2 && lastEncodedBytes < 220);
        lastDecodedSamples = opus.decode(encoded.data(), lastEncodedBytes,
                                         pcmOut.data(), static_cast<int>(pcmOut.size()));
        if (lastDecodedSamples <= 0) {
            std::fprintf(stderr, "opus.decode frame %d returned %d\n", f, lastDecodedSamples);
        }
        CHECK(lastDecodedSamples == static_cast<int>(motolink::kFrameSamples));
    }

    const double outRms = computeRms(pcmOut.data(), pcmOut.size());
    CHECK(outRms > 0.2);

    // PLC frame must produce valid 960 samples without error
    const int plcSamples = opus.decodePlc(pcmOut.data(), static_cast<int>(pcmOut.size()));
    CHECK(plcSamples == static_cast<int>(motolink::kFrameSamples));

    std::printf("[PASS] Opus 60 ms 16 kbps VOIP roundtrip (%d bytes/frame, decoded RMS=%.3f)\n",
                lastEncodedBytes, outRms);
}

void testVadSilenceAndWindSuppression() {
    motolink::VadProcessor vad(motolink::kSampleRate, 0.03f);
    std::array<int16_t, motolink::kFrameSamples> frame{};

    // 1. Silence must produce zero voice triggers
    int silenceTriggers = 0;
    for (int i = 0; i < 20; ++i) {
        frame.fill(0);
        if (vad.processFrame(frame.data(), frame.size())) ++silenceTriggers;
    }
    CHECK(silenceTriggers == 0);

    // 2. Low-frequency helmet wind rumble (80 Hz) must be strongly attenuated by 250 Hz HPF
    vad.reset();
    double windInRms = 0.0;
    double windOutRms = 0.0;
    int windTriggers = 0;
    for (int i = 0; i < 10; ++i) {
        fillSine(frame.data(), frame.size(), 80.0, 0.15, static_cast<size_t>(i) * frame.size());
        windInRms = computeRms(frame.data(), frame.size());
        if (vad.processFrame(frame.data(), frame.size())) ++windTriggers;
        windOutRms = computeRms(frame.data(), frame.size());
    }
    CHECK(windOutRms < windInRms * 0.25);  // > 12 dB attenuation at 80 Hz
    CHECK(windTriggers == 0);

    // 3. Speech-band burst (1 kHz) must trigger speech + 7-frame hangover (~420 ms) -> silence
    fillSine(frame.data(), frame.size(), 1000.0, 0.4, 0);
    CHECK(vad.processFrame(frame.data(), frame.size()) == true);

    int hangoverActive = 0;
    for (int i = 0; i < motolink::VadProcessor::kHangoverFrames; ++i) {
        frame.fill(0);
        if (vad.processFrame(frame.data(), frame.size())) ++hangoverActive;
    }
    CHECK(hangoverActive == motolink::VadProcessor::kHangoverFrames);

    frame.fill(0);
    CHECK(vad.processFrame(frame.data(), frame.size()) == false);

    // 4. Raising threshold suppresses moderate signal accepted at lower threshold
    vad.reset();
    vad.setThreshold(0.015f);
    fillSine(frame.data(), frame.size(), 800.0, 0.06, 0);
    CHECK(vad.processFrame(frame.data(), frame.size()) == true);

    vad.reset();
    vad.setThreshold(0.10f);
    fillSine(frame.data(), frame.size(), 800.0, 0.06, 0);
    CHECK(vad.processFrame(frame.data(), frame.size()) == false);

    std::printf("[PASS] VAD silence suppression, 250 Hz HPF (%.3f -> %.3f at 80 Hz), 420 ms hangover & live threshold\n",
                windInRms, windOutRms);
}

void testJitterBuffer() {
    motolink::JitterBuffer jb;
    std::array<uint8_t, motolink::kMaxOpusBytes> out{};
    size_t outLen = 0;

    // Empty buffer emits Silence
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Silence);

    // Push packets out-of-order: seq 11 then seq 10 (target depth = 2)
    uint8_t p10[3] = {10, 10, 10};
    uint8_t p11[3] = {11, 11, 11};
    uint8_t p13[3] = {13, 13, 13};

    jb.push(11, p11, sizeof(p11));
    // Prebuffering with only 1 packet stays Silent
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Silence);

    jb.push(10, p10, sizeof(p10));
    // Now depth == 2: pops 10, then 11
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Packet);
    CHECK(outLen == 3 && out[0] == 10);

    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Packet);
    CHECK(outLen == 3 && out[0] == 11);

    // Gap at seq 12 -> emits PLC, then delivers seq 13
    jb.push(13, p13, sizeof(p13));
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Plc);
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Packet);
    CHECK(outLen == 3 && out[0] == 13);

    // After talkspurt ends, emits PLC up to kMaxPlcFrames then Silence
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Plc);
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Plc);
    CHECK(jb.pop(out.data(), out.size(), &outLen) == motolink::JitterBuffer::PopResult::Silence);

    std::printf("[PASS] JitterBuffer reordering, PLC & DTX silence recovery\n");
}

void testRingBufferWraparound() {
    motolink::LockFreeRingBuffer<int16_t, 16> rb;
    std::array<int16_t, 10> in1{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    std::array<int16_t, 10> out1{};
    CHECK(rb.write(in1.data(), in1.size()) == 10);
    CHECK(rb.read(out1.data(), 6) == 6);
    CHECK(out1[0] == 1 && out1[5] == 6);

    // Write wraps past index 16
    std::array<int16_t, 10> in2{11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    CHECK(rb.write(in2.data(), in2.size()) == 10);

    std::array<int16_t, 14> out2{};
    CHECK(rb.read(out2.data(), out2.size()) == 14);
    for (int i = 0; i < 14; ++i) {
        CHECK(out2[static_cast<size_t>(i)] == 7 + i);
    }
    CHECK(rb.availableRead() == 0);
    std::printf("[PASS] LockFreeRingBuffer wrap-around integrity\n");
}

}  // namespace

int main() {
    testProtocolEncoding();
    testOpusRoundtrip();
    testVadSilenceAndWindSuppression();
    testJitterBuffer();
    testRingBufferWraparound();
    std::printf("ALL MOTOLINK NATIVE TESTS PASSED\n");
    return 0;
}
