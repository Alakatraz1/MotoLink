#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "CryptoSession.h"
#include "JitterBuffer.h"
#include "LockFreeRingBuffer.h"
#include "OpusWrapper.h"
#include "Protocol.h"
#include "UdpTransport.h"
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

void testCryptoKeyExchangeAndAead() {
    uint8_t secA[motolink::kCryptoKeyBytes]{};
    uint8_t pubA[motolink::kCryptoKeyBytes]{};
    uint8_t secB[motolink::kCryptoKeyBytes]{};
    uint8_t pubB[motolink::kCryptoKeyBytes]{};

    CHECK(motolink::CryptoSession::generateKeyPair(secA, pubA));
    CHECK(motolink::CryptoSession::generateKeyPair(secB, pubB));

    motolink::CryptoSession peerA;
    motolink::CryptoSession peerB;
    CHECK(peerA.init(secA, pubA, pubB));
    CHECK(peerB.init(secB, pubB, pubA));

    // Audio A -> B
    const uint8_t sampleAudio[] = {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::array<uint8_t, motolink::kMaxPacketBytes> wire{};
    const size_t encLen = peerA.encryptAudio(42, 9600, sampleAudio, sizeof(sampleAudio),
                                             wire.data(), wire.size());
    CHECK(encLen == motolink::kEncAudioHeaderBytes + sizeof(sampleAudio) + motolink::kCryptoMacBytes);
    CHECK(wire[0] == motolink::kPacketAudioEncrypted);
    // Ciphertext must not contain raw plaintext bytes at payload offset
    CHECK(std::memcmp(wire.data() + motolink::kEncAudioHeaderBytes, sampleAudio, sizeof(sampleAudio)) != 0);

    uint8_t type = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    std::array<uint8_t, motolink::kMaxOpusBytes> plain{};
    size_t plainLen = 0;
    CHECK(peerB.decryptPacket(wire.data(), encLen, &type, &seq, &ts, plain.data(), plain.size(), &plainLen));
    CHECK(type == motolink::kPacketAudio);
    CHECK(seq == 42);
    CHECK(ts == 9600);
    CHECK(plainLen == sizeof(sampleAudio));
    CHECK(std::memcmp(plain.data(), sampleAudio, sizeof(sampleAudio)) == 0);

    // Keepalive B -> A
    const size_t kaLen = peerB.encryptKeepalive(77, wire.data(), wire.size());
    CHECK(kaLen == motolink::kEncKeepaliveBytes);
    CHECK(wire[0] == motolink::kPacketKeepaliveEncrypted);
    CHECK(peerA.decryptPacket(wire.data(), kaLen, &type, &seq, &ts, plain.data(), plain.size(), &plainLen));
    CHECK(type == motolink::kPacketKeepalive);
    CHECK(seq == 77);
    CHECK(plainLen == 0);

    // Reject identical keypair init
    motolink::CryptoSession bad;
    CHECK(!bad.init(secA, pubA, pubA));

    std::printf("[PASS] X25519 key exchange & XChaCha20-Poly1305 audio/keepalive roundtrip\n");
}

void testCryptoTamperAndReplayRejection() {
    uint8_t secA[motolink::kCryptoKeyBytes]{};
    uint8_t pubA[motolink::kCryptoKeyBytes]{};
    uint8_t secB[motolink::kCryptoKeyBytes]{};
    uint8_t pubB[motolink::kCryptoKeyBytes]{};
    uint8_t secC[motolink::kCryptoKeyBytes]{};
    uint8_t pubC[motolink::kCryptoKeyBytes]{};

    CHECK(motolink::CryptoSession::generateKeyPair(secA, pubA));
    CHECK(motolink::CryptoSession::generateKeyPair(secB, pubB));
    CHECK(motolink::CryptoSession::generateKeyPair(secC, pubC));

    motolink::CryptoSession peerA;
    motolink::CryptoSession peerB;
    motolink::CryptoSession attacker;
    CHECK(peerA.init(secA, pubA, pubB));
    CHECK(peerB.init(secB, pubB, pubA));
    CHECK(attacker.init(secC, pubC, pubB));

    const uint8_t payload[] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::array<uint8_t, motolink::kMaxPacketBytes> p1{};
    std::array<uint8_t, motolink::kMaxPacketBytes> p2{};
    std::array<uint8_t, motolink::kMaxPacketBytes> p3{};
    const size_t l1 = peerA.encryptAudio(1, 960, payload, sizeof(payload), p1.data(), p1.size());
    const size_t l2 = peerA.encryptAudio(2, 1920, payload, sizeof(payload), p2.data(), p2.size());
    const size_t l3 = attacker.encryptAudio(3, 2880, payload, sizeof(payload), p3.data(), p3.size());
    CHECK(l1 > 0 && l2 > 0 && l3 > 0);

    uint8_t type = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    std::array<uint8_t, motolink::kMaxOpusBytes> out{};
    size_t outLen = 0;

    // 1. Flipped ciphertext bit must fail
    auto tamperedCipher = p1;
    tamperedCipher[motolink::kEncAudioHeaderBytes] ^= 0x01;
    CHECK(!peerB.decryptPacket(tamperedCipher.data(), l1, &type, &seq, &ts, out.data(), out.size(), &outLen));

    // 2. Flipped AAD header byte must fail
    auto tamperedHdr = p1;
    tamperedHdr[2] ^= 0x80;
    CHECK(!peerB.decryptPacket(tamperedHdr.data(), l1, &type, &seq, &ts, out.data(), out.size(), &outLen));

    // 3. Wrong key (attacker) must fail
    CHECK(!peerB.decryptPacket(p3.data(), l3, &type, &seq, &ts, out.data(), out.size(), &outLen));

    // 4. Out-of-order delivery within 64-packet window: p2 arrives before p1 -> both succeed
    CHECK(peerB.decryptPacket(p2.data(), l2, &type, &seq, &ts, out.data(), out.size(), &outLen));
    CHECK(seq == 2);
    CHECK(peerB.decryptPacket(p1.data(), l1, &type, &seq, &ts, out.data(), out.size(), &outLen));
    CHECK(seq == 1);

    // 5. Replayed p1 and p2 must both be rejected
    CHECK(!peerB.decryptPacket(p1.data(), l1, &type, &seq, &ts, out.data(), out.size(), &outLen));
    CHECK(!peerB.decryptPacket(p2.data(), l2, &type, &seq, &ts, out.data(), out.size(), &outLen));

    std::printf("[PASS] Crypto tamper, AAD, wrong-key & sliding replay-window rejection\n");
}

void testUdpTransportEncryptedAndEventFdWakeup() {
    constexpr uint16_t kTestPort = 47891;

    uint8_t secA[motolink::kCryptoKeyBytes]{};
    uint8_t pubA[motolink::kCryptoKeyBytes]{};
    uint8_t secB[motolink::kCryptoKeyBytes]{};
    uint8_t pubB[motolink::kCryptoKeyBytes]{};
    CHECK(motolink::CryptoSession::generateKeyPair(secA, pubA));
    CHECK(motolink::CryptoSession::generateKeyPair(secB, pubB));

    motolink::UdpTransport transport;
    CHECK(transport.open("127.0.0.1", kTestPort));
    CHECK(transport.enableEncryption(secA, pubA, pubB));
    CHECK(transport.isEncrypted());

    // Simulate peer B sending a plaintext packet -> must be rejected by encrypted transport
    const int rawFd = ::socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(rawFd >= 0);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(kTestPort);
    CHECK(inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr) == 1);

    uint8_t plainKa[motolink::kKeepaliveBytes]{};
    motolink::encodeKeepalivePacket(plainKa, 9);
    CHECK(::sendto(rawFd, plainKa, sizeof(plainKa), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
          static_cast<ssize_t>(sizeof(plainKa)));

    uint8_t type = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    std::array<uint8_t, motolink::kMaxOpusBytes> out{};
    size_t outLen = 0;
    CHECK(!transport.pollReceive(100, &type, &seq, &ts, out.data(), out.size(), &outLen));

    // Simulate peer B sending a valid encrypted audio packet over loopback UDP
    motolink::CryptoSession peerB;
    CHECK(peerB.init(secB, pubB, pubA));
    const uint8_t opusMock[] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    std::array<uint8_t, motolink::kMaxPacketBytes> encWire{};
    const size_t encLen = peerB.encryptAudio(123, 4800, opusMock, sizeof(opusMock),
                                             encWire.data(), encWire.size());
    CHECK(encLen > 0);
    CHECK(::sendto(rawFd, encWire.data(), encLen, 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
          static_cast<ssize_t>(encLen));

    CHECK(transport.pollReceive(200, &type, &seq, &ts, out.data(), out.size(), &outLen));
    CHECK(type == motolink::kPacketAudio);
    CHECK(seq == 123);
    CHECK(ts == 4800);
    CHECK(outLen == sizeof(opusMock));
    CHECK(std::memcmp(out.data(), opusMock, sizeof(opusMock)) == 0);
    ::close(rawFd);

    // Verify signalStop() wakes pollReceive(-1) immediately (< 50 ms)
    bool pollReturned = false;
    std::thread rx([&]() {
        pollReturned = !transport.pollReceive(-1, &type, &seq, &ts, out.data(), out.size(), &outLen);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const auto t0 = std::chrono::steady_clock::now();
    transport.signalStop();
    rx.join();
    const auto wakeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    CHECK(pollReturned);
    CHECK(wakeMs < 50);

    transport.close();
    std::printf("[PASS] UdpTransport encrypted loopback, plaintext drop & eventfd wake (%lld ms)\n",
                static_cast<long long>(wakeMs));
}

}  // namespace

int main() {
    testProtocolEncoding();
    testOpusRoundtrip();
    testVadSilenceAndWindSuppression();
    testJitterBuffer();
    testRingBufferWraparound();
    testCryptoKeyExchangeAndAead();
    testCryptoTamperAndReplayRejection();
    testUdpTransportEncryptedAndEventFdWakeup();
    std::printf("ALL MOTOLINK NATIVE TESTS PASSED\n");
    return 0;
}
