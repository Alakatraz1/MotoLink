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
#include "GroupCrypto.h"
#include "JitterBuffer.h"
#include "LockFreeRingBuffer.h"
#include "MeshRouter.h"
#include "MultiSpeakerMixer.h"
#include "MusicMixer.h"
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

void testGroupCryptoMultiSenderAndMutableRelayHeader() {
    uint8_t masterKey[motolink::kCryptoKeyBytes]{};
    CHECK(motolink::GroupCrypto::randomBytes(masterKey, sizeof(masterKey)));

    motolink::GroupCrypto n1, n2, n3, n4;
    CHECK(n1.init(masterKey, 1));
    CHECK(n2.init(masterKey, 2));
    CHECK(n3.init(masterKey, 3));
    CHECK(n4.init(masterKey, 4));

    const uint8_t sample[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    std::array<uint8_t, motolink::kMaxMeshPacketBytes> wire{};
    const size_t len = n1.encryptMeshAudio(7, 9600, 5, sample, sizeof(sample),
                                           wire.data(), wire.size());
    CHECK(len == motolink::kMeshAudioHeaderBytes + sizeof(sample) + motolink::kCryptoMacBytes);

    // Simulate relay modifying mutable TTL (5->3) and hopCount (0->2) WITHOUT re-encrypting
    wire[motolink::kMeshAudioTtlOffset] = 3;
    wire[motolink::kMeshAudioHopOffset] = 2;

    uint8_t type = 0, hop = 0;
    uint16_t origin = 0, seq = 0;
    uint32_t ts = 0;
    size_t outLen = 0;
    std::array<uint8_t, motolink::kMaxOpusBytes> out{};
    CHECK(n4.decryptMeshPacket(wire.data(), len, &type, &origin, &seq, &ts, &hop,
                               out.data(), out.size(), &outLen));
    CHECK(type == motolink::kPacketMeshAudio);
    CHECK(origin == 1 && seq == 7 && ts == 9600 && hop == 2);
    CHECK(outLen == sizeof(sample) && std::memcmp(out.data(), sample, sizeof(sample)) == 0);

    // Replay must fail on n4
    CHECK(!n4.decryptMeshPacket(wire.data(), len, &type, &origin, &seq, &ts, &hop,
                                out.data(), out.size(), &outLen));

    // Self-origin packet must fail on n1
    CHECK(!n1.decryptMeshPacket(wire.data(), len, &type, &origin, &seq, &ts, &hop,
                                out.data(), out.size(), &outLen));

    // Mutating immutable header byte (originId) must fail MAC verification
    auto tampered = wire;
    tampered[2] ^= 0x01;
    CHECK(!n2.decryptMeshPacket(tampered.data(), len, &type, &origin, &seq, &ts, &hop,
                                out.data(), out.size(), &outLen));

    // Control packet from n3 -> n1
    const uint8_t ctrl[] = {0x02, 0x00, 0x03, 0x07, 0x01, 'H', 'i'};
    const size_t cLen = n3.encryptMeshControl(99, 5, ctrl, sizeof(ctrl), wire.data(), wire.size());
    CHECK(cLen > 0);
    wire[motolink::kMeshShortTtlOffset] = 4;
    wire[motolink::kMeshShortHopOffset] = 1;
    CHECK(n1.decryptMeshPacket(wire.data(), cLen, &type, &origin, &seq, &ts, &hop,
                               out.data(), out.size(), &outLen));
    CHECK(type == motolink::kPacketMeshControl && origin == 3 && hop == 1);
    CHECK(outLen == sizeof(ctrl) && std::memcmp(out.data(), ctrl, sizeof(ctrl)) == 0);

    std::printf("[PASS] GroupCrypto multi-sender AEAD, mutable TTL/hop & replay rejection\n");
}

void testGroupCryptoSealOpenBoxAndBlake2b() {
    uint8_t secH[motolink::kCryptoKeyBytes]{}, pubH[motolink::kCryptoKeyBytes]{};
    uint8_t secJ[motolink::kCryptoKeyBytes]{}, pubJ[motolink::kCryptoKeyBytes]{};
    uint8_t secE[motolink::kCryptoKeyBytes]{}, pubE[motolink::kCryptoKeyBytes]{};
    uint8_t nonce[motolink::kCryptoNonceBytes]{};
    CHECK(motolink::CryptoSession::generateKeyPair(secH, pubH));
    CHECK(motolink::CryptoSession::generateKeyPair(secJ, pubJ));
    CHECK(motolink::CryptoSession::generateKeyPair(secE, pubE));
    CHECK(motolink::GroupCrypto::randomBytes(nonce, sizeof(nonce)));

    const uint8_t grant[] = "GroupGrant-SecretKey-32B-Payload";
    std::array<uint8_t, sizeof(grant) + motolink::kCryptoMacBytes> sealed{};
    CHECK(motolink::GroupCrypto::sealBox(secH, pubJ, nonce, grant, sizeof(grant), sealed.data()));

    std::array<uint8_t, sizeof(grant)> opened{};
    CHECK(motolink::GroupCrypto::openBox(secJ, pubH, nonce, sealed.data(), sealed.size(),
                                         opened.data()));
    CHECK(std::memcmp(opened.data(), grant, sizeof(grant)) == 0);

    // Wrong secret key must fail
    CHECK(!motolink::GroupCrypto::openBox(secE, pubH, nonce, sealed.data(), sealed.size(),
                                          opened.data()));

    // BLAKE2b keyed determinism
    const uint8_t k[] = "MLNK-PIN-4829";
    const uint8_t m[] = "proof-message";
    uint8_t h1[32]{}, h2[32]{}, h3[32]{};
    motolink::GroupCrypto::blake2bKeyed(k, sizeof(k), m, sizeof(m), h1);
    motolink::GroupCrypto::blake2bKeyed(k, sizeof(k), m, sizeof(m), h2);
    const uint8_t kBad[] = "MLNK-PIN-9999";
    motolink::GroupCrypto::blake2bKeyed(kBad, sizeof(kBad), m, sizeof(m), h3);
    CHECK(std::memcmp(h1, h2, 32) == 0);
    CHECK(std::memcmp(h1, h3, 32) != 0);

    std::printf("[PASS] GroupCrypto sealBox/openBox X25519 grant & BLAKE2b PIN proof\n");
}

void testFourNodeMultiHopChainAndLoopDedup() {
    uint8_t masterKey[motolink::kCryptoKeyBytes]{};
    CHECK(motolink::GroupCrypto::randomBytes(masterKey, sizeof(masterKey)));

    // Simulate 4-bike chain: R1 <-> R2 <-> R3 <-> R4 (plus cyclic R1<->R3 test)
    struct NodeSim {
        motolink::MeshRouter router;
        std::vector<motolink::MeshRouter::DecodedPacket> received;
        int forwards{0};
    };
    std::array<NodeSim, 4> nodes;
    for (int i = 0; i < 4; ++i) {
        CHECK(nodes[static_cast<size_t>(i)].router.init(
            masterKey, static_cast<uint16_t>(i + 1), true, motolink::kDefaultGroupTtl));
    }

    struct QueuedFrame {
        int dstIdx;
        int32_t ingressLinkId;
        std::vector<uint8_t> data;
    };
    std::vector<QueuedFrame> queue;

    auto wireLink = [&](int aIdx, int bIdx, int32_t linkId) {
        nodes[static_cast<size_t>(aIdx)].router.addRelayLink(linkId);
        nodes[static_cast<size_t>(bIdx)].router.addRelayLink(linkId);
    };
    // Chain links: 1-2 (link 12), 2-3 (link 23), 3-4 (link 34)
    wireLink(0, 1, 12);
    wireLink(1, 2, 23);
    wireLink(2, 3, 34);

    auto targetForLink = [](int srcIdx, int32_t linkId) -> int {
        if (linkId == 12) return (srcIdx == 0) ? 1 : 0;
        if (linkId == 23) return (srcIdx == 1) ? 2 : 1;
        if (linkId == 34) return (srcIdx == 2) ? 3 : 2;
        if (linkId == 13) return (srcIdx == 0) ? 2 : 0;
        return -1;
    };

    for (int i = 0; i < 4; ++i) {
        nodes[static_cast<size_t>(i)].router.setSendCallbacks(
            nullptr,
            [&, i](int32_t linkId, const uint8_t* data, size_t len) {
                const int dst = targetForLink(i, linkId);
                if (dst >= 0) {
                    nodes[static_cast<size_t>(i)].forwards++;
                    queue.push_back({dst, linkId, std::vector<uint8_t>(data, data + len)});
                }
            });
    }

    auto pump = [&]() {
        size_t idx = 0;
        while (idx < queue.size()) {
            CHECK(idx < 200);  // Loop safety guard
            const auto item = queue[idx++];
            motolink::MeshRouter::DecodedPacket dec{};
            if (nodes[static_cast<size_t>(item.dstIdx)].router.processIncoming(
                    motolink::MeshRouter::IngressKind::Relay, item.ingressLinkId, nullptr,
                    item.data.data(), item.data.size(), &dec)) {
                nodes[static_cast<size_t>(item.dstIdx)].received.push_back(dec);
            }
        }
        queue.clear();
    };

    // R1 sends audio -> must arrive at R2 (hop=0), R3 (hop=1), R4 (hop=2)
    const uint8_t voice1[] = {1, 2, 3, 4, 5};
    CHECK(nodes[0].router.sendAudio(1, 960, voice1, sizeof(voice1)));
    pump();
    CHECK(nodes[1].received.size() == 1 && nodes[1].received[0].originNodeId == 1 &&
          nodes[1].received[0].hopCount == 0);
    CHECK(nodes[2].received.size() == 1 && nodes[2].received[0].originNodeId == 1 &&
          nodes[2].received[0].hopCount == 1);
    CHECK(nodes[3].received.size() == 1 && nodes[3].received[0].originNodeId == 1 &&
          nodes[3].received[0].hopCount == 2);

    // R4 sends audio back -> must arrive at R1 (hop=2)
    const uint8_t voice4[] = {9, 8, 7, 6};
    CHECK(nodes[3].router.sendAudio(2, 1920, voice4, sizeof(voice4)));
    pump();
    CHECK(nodes[0].received.size() == 1 && nodes[0].received[0].originNodeId == 4 &&
          nodes[0].received[0].hopCount == 2);

    // Add cyclic triangle link R1<->R3 (link 13): packet must be delivered once each, zero loops!
    wireLink(0, 2, 13);
    CHECK(nodes[0].router.sendAudio(3, 2880, voice1, sizeof(voice1)));
    pump();
    CHECK(nodes[1].received.size() == 3);
    CHECK(nodes[2].received.size() == 3);
    CHECK(nodes[3].received.size() == 2);

    // Pillion mode (ttl=1) on node 1 must NOT relay past immediate neighbor
    motolink::MeshRouter pillionA, pillionB;
    CHECK(pillionA.init(masterKey, 10, false, motolink::kDefaultPillionTtl));
    CHECK(pillionB.init(masterKey, 11, false, motolink::kDefaultPillionTtl));
    pillionA.addRelayLink(99);
    pillionB.addRelayLink(99);
    int pillionFwd = 0;
    std::vector<uint8_t> pillionWire;
    pillionA.setSendCallbacks(nullptr, [&](int32_t, const uint8_t* d, size_t l) {
        pillionWire.assign(d, d + l);
    });
    pillionB.setSendCallbacks(nullptr, [&](int32_t, const uint8_t*, size_t) { ++pillionFwd; });
    CHECK(pillionA.sendAudio(1, 0, voice1, sizeof(voice1)));
    motolink::MeshRouter::DecodedPacket pDec{};
    CHECK(pillionB.processIncoming(motolink::MeshRouter::IngressKind::Relay, 99, nullptr,
                                   pillionWire.data(), pillionWire.size(), &pDec));
    CHECK(pillionFwd == 0);

    std::printf("[PASS] 4-node multi-hop mesh chain (R1<->R2<->R3<->R4), cycle dedup & Pillion ttl=1\n");
}

void testMultiSpeakerMixerSaturatingAndReclaim() {
    motolink::OpusWrapper enc1, enc2, enc3;
    CHECK(enc1.init(motolink::kSampleRate, motolink::kChannels, motolink::kOpusBitrate));
    CHECK(enc2.init(motolink::kSampleRate, motolink::kChannels, motolink::kOpusBitrate));
    CHECK(enc3.init(motolink::kSampleRate, motolink::kChannels, motolink::kOpusBitrate));

    motolink::MultiSpeakerMixer mixer;
    CHECK(mixer.init(motolink::kSampleRate, motolink::kChannels));

    std::array<int16_t, motolink::kFrameSamples> pcm1{}, pcm2{}, pcm3{}, mixed{};
    std::array<uint8_t, motolink::kMaxOpusBytes> b1{}, b2{}, b3{};

    // Push 3 loud simultaneous speakers (amplitude 0.6 each -> sum 1.8 would overflow without clamp)
    for (int f = 0; f < 4; ++f) {
        fillSine(pcm1.data(), pcm1.size(), 500.0, 0.6, static_cast<size_t>(f) * motolink::kFrameSamples);
        fillSine(pcm2.data(), pcm2.size(), 900.0, 0.6, static_cast<size_t>(f) * motolink::kFrameSamples);
        fillSine(pcm3.data(), pcm3.size(), 1400.0, 0.6, static_cast<size_t>(f) * motolink::kFrameSamples);

        const int l1 = enc1.encode(pcm1.data(), static_cast<int>(pcm1.size()), b1.data(), static_cast<int>(b1.size()));
        const int l2 = enc2.encode(pcm2.data(), static_cast<int>(pcm2.size()), b2.data(), static_cast<int>(b2.size()));
        const int l3 = enc3.encode(pcm3.data(), static_cast<int>(pcm3.size()), b3.data(), static_cast<int>(b3.size()));
        CHECK(l1 > 2 && l2 > 2 && l3 > 2);

        mixer.pushPacket(1, static_cast<uint16_t>(f), b1.data(), static_cast<size_t>(l1));
        mixer.pushPacket(2, static_cast<uint16_t>(f), b2.data(), static_cast<size_t>(l2));
        mixer.pushPacket(3, static_cast<uint16_t>(f), b3.data(), static_cast<size_t>(l3));
    }
    CHECK(mixer.activeSpeakerCount() == 3);

    CHECK(mixer.renderFrame(mixed.data()));
    CHECK(computeRms(mixed.data(), mixed.size()) > 0.2);

    // Drain remaining frames + silence ticks until idle slots reclaim cleanly
    for (int t = 0; t < 65; ++t) {
        mixer.renderFrame(mixed.data());
    }
    CHECK(mixer.activeSpeakerCount() == 0);
    CHECK(!mixer.renderFrame(mixed.data()));

    mixer.release();
    std::printf("[PASS] MultiSpeakerMixer 3-talker Opus mix, clamp & idle slot reclamation\n");
}

void testMusicOpusRoundtripAndSilenceGate() {
    motolink::OpusWrapper musicEnc;
    CHECK(musicEnc.initMusic(motolink::kSampleRate, motolink::kChannels, motolink::kMusicOpusBitrate));

    std::array<int16_t, motolink::kFrameSamples> silent{};
    CHECK(!motolink::MusicMixer::isFrameAudible(silent.data(), silent.size()));

    std::array<int16_t, motolink::kFrameSamples> musicFrame{};
    fillSine(musicFrame.data(), musicFrame.size(), 440.0, 0.35, 0);
    CHECK(motolink::MusicMixer::isFrameAudible(musicFrame.data(), musicFrame.size()));

    std::array<uint8_t, motolink::kMaxOpusBytes> encoded{};
    const int len = musicEnc.encode(musicFrame.data(), static_cast<int>(musicFrame.size()),
                                    encoded.data(), static_cast<int>(encoded.size()));
    CHECK(len > 2);

    std::array<int16_t, motolink::kFrameSamples> decoded{};
    const int decSamples = musicEnc.decode(encoded.data(), len, decoded.data(),
                                           static_cast<int>(decoded.size()));
    CHECK(decSamples == static_cast<int>(motolink::kFrameSamples));
    CHECK(computeRms(decoded.data(), decoded.size()) > 0.15);

    std::printf("[PASS] Music Opus 24 kbps roundtrip (%d bytes/frame) & silence gate\n", len);
}

void testFourNodeMusicMeshRelayAndAadSeparation() {
    uint8_t masterKey[motolink::kCryptoKeyBytes]{};
    CHECK(motolink::GroupCrypto::randomBytes(masterKey, sizeof(masterKey)));

    // 4-node chain R1 <-> R2 <-> R3 <-> R4: verify kPacketMeshMusic (0x24) relays properly
    struct NodeSim {
        motolink::MeshRouter router;
        std::vector<motolink::MeshRouter::DecodedPacket> received;
    };
    std::array<NodeSim, 4> nodes;
    for (int i = 0; i < 4; ++i) {
        CHECK(nodes[static_cast<size_t>(i)].router.init(
            masterKey, static_cast<uint16_t>(i + 1), true, motolink::kDefaultGroupTtl));
    }
    struct Queued { int dst; int32_t link; std::vector<uint8_t> data; };
    std::vector<Queued> q;

    auto linkPair = [&](int a, int b, int32_t id) {
        nodes[static_cast<size_t>(a)].router.addRelayLink(id);
        nodes[static_cast<size_t>(b)].router.addRelayLink(id);
    };
    linkPair(0, 1, 12);
    linkPair(1, 2, 23);
    linkPair(2, 3, 34);

    auto target = [](int src, int32_t id) -> int {
        if (id == 12) return src == 0 ? 1 : 0;
        if (id == 23) return src == 1 ? 2 : 1;
        if (id == 34) return src == 2 ? 3 : 2;
        return -1;
    };

    std::vector<uint8_t> firstWire;
    for (int i = 0; i < 4; ++i) {
        nodes[static_cast<size_t>(i)].router.setSendCallbacks(
            nullptr,
            [&, i](int32_t id, const uint8_t* d, size_t l) {
                if (i == 0 && firstWire.empty()) firstWire.assign(d, d + l);
                const int dst = target(i, id);
                if (dst >= 0) q.push_back({dst, id, std::vector<uint8_t>(d, d + l)});
            });
    }

    const uint8_t musicBytes[] = {0x41, 0x42, 0x43, 0x44, 0x45, 0x46};
    CHECK(nodes[0].router.sendMusic(11, 960, musicBytes, sizeof(musicBytes)));
    size_t idx = 0;
    while (idx < q.size()) {
        CHECK(idx < 100);
        const auto item = q[idx++];
        motolink::MeshRouter::DecodedPacket dec{};
        if (nodes[static_cast<size_t>(item.dst)].router.processIncoming(
                motolink::MeshRouter::IngressKind::Relay, item.link, nullptr,
                item.data.data(), item.data.size(), &dec)) {
            nodes[static_cast<size_t>(item.dst)].received.push_back(dec);
        }
    }
    CHECK(nodes[1].received.size() == 1 && nodes[1].received[0].type == motolink::kPacketMeshMusic &&
          nodes[1].received[0].hopCount == 0);
    CHECK(nodes[2].received.size() == 1 && nodes[2].received[0].type == motolink::kPacketMeshMusic &&
          nodes[2].received[0].hopCount == 1);
    CHECK(nodes[3].received.size() == 1 && nodes[3].received[0].type == motolink::kPacketMeshMusic &&
          nodes[3].received[0].hopCount == 2);

    // Cross-type AAD check: flipping type 0x24 -> 0x21 must fail AEAD unlock
    CHECK(!firstWire.empty() && firstWire[0] == motolink::kPacketMeshMusic);
    auto spoofed = firstWire;
    spoofed[0] = motolink::kPacketMeshAudio;
    motolink::GroupCrypto verifier;
    CHECK(verifier.init(masterKey, 9));
    uint8_t outType = 0, outHop = 0;
    uint16_t outOrig = 0, outSeq = 0;
    uint32_t outTs = 0;
    size_t outLen = 0;
    std::array<uint8_t, motolink::kMaxOpusBytes> decOut{};
    CHECK(!verifier.decryptMeshPacket(spoofed.data(), spoofed.size(), &outType, &outOrig, &outSeq,
                                      &outTs, &outHop, decOut.data(), decOut.size(), &outLen));

    std::printf("[PASS] 4-node multi-hop music mesh relay (0x24) & AAD cross-type rejection\n");
}

void testMusicMixerAutoDuckAndListenerToggle() {
    motolink::OpusWrapper musicEnc;
    CHECK(musicEnc.initMusic(motolink::kSampleRate, motolink::kChannels, motolink::kMusicOpusBitrate));

    motolink::MusicMixer mm;
    CHECK(mm.init(motolink::kSampleRate, motolink::kChannels));

    auto pushMusicFrames = [&](uint16_t startSeq, int count) {
        std::array<int16_t, motolink::kFrameSamples> m{};
        std::array<uint8_t, motolink::kMaxOpusBytes> enc{};
        for (int i = 0; i < count; ++i) {
            fillSine(m.data(), m.size(), 330.0, 0.5,
                     static_cast<size_t>(startSeq + i) * motolink::kFrameSamples);
            const int len = musicEnc.encode(m.data(), static_cast<int>(m.size()),
                                            enc.data(), static_cast<int>(enc.size()));
            CHECK(len > 2);
            mm.pushPacket(static_cast<uint16_t>(startSeq + i), enc.data(), static_cast<size_t>(len));
        }
    };

    std::array<int16_t, motolink::kFrameSamples> out{};
    // 1. No voice -> normal music gain (~0.85x)
    pushMusicFrames(0, 4);
    for (int f = 0; f < 3; ++f) {
        out.fill(0);
        CHECK(mm.renderAndMix(out.data(), false));
    }
    const double normalRms = computeRms(out.data(), out.size());
    CHECK(normalRms > 0.20);
    CHECK(std::fabs(mm.currentGain() - motolink::MusicMixer::kNormalGain) < 0.01f);

    // 2. Voice active -> ducked gain (~0.20x, >10 dB drop after 20 ms attack settles)
    pushMusicFrames(4, 2);
    out.fill(0);
    CHECK(mm.renderAndMix(out.data(), true));
    out.fill(0);
    CHECK(mm.renderAndMix(out.data(), true));
    const double duckedRms = computeRms(out.data(), out.size());
    const double dropDb = 20.0 * std::log10(normalRms / std::max(duckedRms, 1e-6));
    CHECK(dropDb > 10.0);
    CHECK(std::fabs(mm.currentGain() - motolink::MusicMixer::kDuckedGain) < 0.01f);

    // 3. Hangover hold keeps music ducked right after speech ends, then smoothly restores
    uint16_t seq = 6;
    pushMusicFrames(seq++, 1);
    out.fill(0);
    CHECK(mm.renderAndMix(out.data(), false));
    CHECK(mm.currentGain() <= motolink::MusicMixer::kDuckedGain + 0.02f);
    for (int f = 0; f < 16; ++f) {
        pushMusicFrames(seq++, 1);
        out.fill(0);
        mm.renderAndMix(out.data(), false);
    }
    CHECK(mm.currentGain() >= motolink::MusicMixer::kNormalGain - 0.05f);

    // 4. Listener disables music -> pure voice-only output, music completely dropped
    mm.setEnabled(false);
    pushMusicFrames(seq, 2);
    out.fill(0);
    CHECK(!mm.renderAndMix(out.data(), false));
    CHECK(computeRms(out.data(), out.size()) == 0.0);

    fillSine(out.data(), out.size(), 800.0, 0.25, 0);
    const double pureVoiceRms = computeRms(out.data(), out.size());
    CHECK(mm.renderAndMix(out.data(), true));
    CHECK(std::fabs(computeRms(out.data(), out.size()) - pureVoiceRms) < 1e-6);

    mm.release();
    std::printf("[PASS] MusicMixer auto-duck (%.1f dB drop), hold/restore & voice-only toggle\n",
                dropDb);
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
    testGroupCryptoMultiSenderAndMutableRelayHeader();
    testGroupCryptoSealOpenBoxAndBlake2b();
    testFourNodeMultiHopChainAndLoopDedup();
    testMultiSpeakerMixerSaturatingAndReclaim();
    testMusicOpusRoundtripAndSilenceGate();
    testFourNodeMusicMeshRelayAndAadSeparation();
    testMusicMixerAutoDuckAndListenerToggle();
    std::printf("ALL MOTOLINK NATIVE TESTS PASSED\n");
    return 0;
}
