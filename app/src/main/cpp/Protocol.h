#pragma once

#include <cstddef>
#include <cstdint>

namespace motolink {

inline constexpr int kSampleRate = 16000;
inline constexpr int kChannels = 1;
inline constexpr int kFrameMs = 60;
inline constexpr size_t kFrameSamples = (kSampleRate * kFrameMs) / 1000;  // 960
inline constexpr int kOpusBitrate = 16000;
inline constexpr int kMusicOpusBitrate = 24000;
inline constexpr size_t kMaxOpusBytes = 512;

inline constexpr uint8_t kPacketAudio = 0x01;
inline constexpr uint8_t kPacketKeepalive = 0x02;
inline constexpr uint8_t kPacketAudioEncrypted = 0x11;
inline constexpr uint8_t kPacketKeepaliveEncrypted = 0x12;

// v2.0 Mesh / Group encrypted packet types (also used for Pillion mode with ttl=1)
inline constexpr uint8_t kPacketMeshAudio = 0x21;
inline constexpr uint8_t kPacketMeshKeepalive = 0x22;
inline constexpr uint8_t kPacketMeshControl = 0x23;
inline constexpr uint8_t kPacketMeshMusic = 0x24;

inline constexpr size_t kMaxMeshPeers = 16;
inline constexpr size_t kMaxUdpPeers = 8;
inline constexpr size_t kMaxRelayLinks = 4;
inline constexpr size_t kMaxActiveSpeakers = 4;
inline constexpr uint8_t kDefaultGroupTtl = 5;
inline constexpr uint8_t kDefaultPillionTtl = 1;

inline constexpr size_t kCryptoKeyBytes = 32;
inline constexpr size_t kCryptoMacBytes = 16;
inline constexpr size_t kCryptoNonceBytes = 24;
inline constexpr size_t kCryptoSaltBytes = 20;

inline constexpr size_t kAudioHeaderBytes = 7;          // [type:1][seq:2][timestamp:4]
inline constexpr size_t kKeepaliveBytes = 4;            // [type:1][seq:2][0x00:1]
inline constexpr size_t kEncAudioHeaderBytes = 11;      // [type:1][seq:2][timestamp:4][counter:4]
inline constexpr size_t kEncKeepaliveHeaderBytes = 7;   // [type:1][seq:2][counter:4]
inline constexpr size_t kEncKeepaliveBytes = kEncKeepaliveHeaderBytes + kCryptoMacBytes;  // 23

// Mesh packet headers:
//   0x21 Audio:     [type:1][originId:2][seq:2][timestamp:4][ttl:1][hopCount:1][counter:4] = 15B
//   0x22 Keepalive: [type:1][originId:2][seq:2][ttl:1][hopCount:1][counter:4]              = 11B
//   0x23 Control:   [type:1][originId:2][seq:2][ttl:1][hopCount:1][counter:4]              = 11B
// Note: ttl and hopCount are mutable during multi-hop relay and excluded from AEAD AAD.
inline constexpr size_t kMeshAudioHeaderBytes = 15;
inline constexpr size_t kMeshAudioAadBytes = 13;
inline constexpr size_t kMeshAudioTtlOffset = 9;
inline constexpr size_t kMeshAudioHopOffset = 10;
inline constexpr size_t kMeshAudioCounterOffset = 11;

inline constexpr size_t kMeshKeepaliveHeaderBytes = 11;
inline constexpr size_t kMeshKeepaliveTotalBytes = kMeshKeepaliveHeaderBytes + kCryptoMacBytes;  // 27
inline constexpr size_t kMeshControlHeaderBytes = 11;
inline constexpr size_t kMeshShortAadBytes = 9;
inline constexpr size_t kMeshShortTtlOffset = 5;
inline constexpr size_t kMeshShortHopOffset = 6;
inline constexpr size_t kMeshShortCounterOffset = 7;

inline constexpr size_t kMaxMeshControlPayloadBytes = 480;
inline constexpr int64_t kKeepaliveIntervalMs = 2500;
inline constexpr size_t kMaxPacketBytes = kEncAudioHeaderBytes + kMaxOpusBytes + kCryptoMacBytes;
inline constexpr size_t kMaxMeshPacketBytes =
    kMeshAudioHeaderBytes + kMaxOpusBytes + kCryptoMacBytes;  // 543

inline void writeU16BE(uint8_t* dst, uint16_t value) {
    dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[1] = static_cast<uint8_t>(value & 0xFFU);
}

inline uint16_t readU16BE(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

inline void writeU32BE(uint8_t* dst, uint32_t value) {
    dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[3] = static_cast<uint8_t>(value & 0xFFU);
}

inline uint32_t readU32BE(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

inline size_t encodeAudioHeader(uint8_t* dst, uint16_t seq, uint32_t timestamp) {
    dst[0] = kPacketAudio;
    writeU16BE(dst + 1, seq);
    writeU32BE(dst + 3, timestamp);
    return kAudioHeaderBytes;
}

inline size_t encodeKeepalivePacket(uint8_t* dst, uint16_t seq) {
    dst[0] = kPacketKeepalive;
    writeU16BE(dst + 1, seq);
    dst[3] = 0x00;
    return kKeepaliveBytes;
}

inline size_t encodeEncAudioHeader(uint8_t* dst,
                                   uint16_t seq,
                                   uint32_t timestamp,
                                   uint32_t counter) {
    dst[0] = kPacketAudioEncrypted;
    writeU16BE(dst + 1, seq);
    writeU32BE(dst + 3, timestamp);
    writeU32BE(dst + 7, counter);
    return kEncAudioHeaderBytes;
}

inline size_t encodeEncKeepaliveHeader(uint8_t* dst, uint16_t seq, uint32_t counter) {
    dst[0] = kPacketKeepaliveEncrypted;
    writeU16BE(dst + 1, seq);
    writeU32BE(dst + 3, counter);
    return kEncKeepaliveHeaderBytes;
}

inline size_t encodeMeshAudioHeader(uint8_t* dst,
                                    uint16_t originNodeId,
                                    uint16_t seq,
                                    uint32_t timestamp,
                                    uint8_t ttl,
                                    uint8_t hopCount,
                                    uint32_t counter) {
    dst[0] = kPacketMeshAudio;
    writeU16BE(dst + 1, originNodeId);
    writeU16BE(dst + 3, seq);
    writeU32BE(dst + 5, timestamp);
    dst[kMeshAudioTtlOffset] = ttl;
    dst[kMeshAudioHopOffset] = hopCount;
    writeU32BE(dst + kMeshAudioCounterOffset, counter);
    return kMeshAudioHeaderBytes;
}

inline size_t encodeMeshMusicHeader(uint8_t* dst,
                                    uint16_t originNodeId,
                                    uint16_t seq,
                                    uint32_t timestamp,
                                    uint8_t ttl,
                                    uint8_t hopCount,
                                    uint32_t counter) {
    dst[0] = kPacketMeshMusic;
    writeU16BE(dst + 1, originNodeId);
    writeU16BE(dst + 3, seq);
    writeU32BE(dst + 5, timestamp);
    dst[kMeshAudioTtlOffset] = ttl;
    dst[kMeshAudioHopOffset] = hopCount;
    writeU32BE(dst + kMeshAudioCounterOffset, counter);
    return kMeshAudioHeaderBytes;
}

inline size_t encodeMeshShortHeader(uint8_t* dst,
                                    uint8_t type,
                                    uint16_t originNodeId,
                                    uint16_t seq,
                                    uint8_t ttl,
                                    uint8_t hopCount,
                                    uint32_t counter) {
    dst[0] = type;
    writeU16BE(dst + 1, originNodeId);
    writeU16BE(dst + 3, seq);
    dst[kMeshShortTtlOffset] = ttl;
    dst[kMeshShortHopOffset] = hopCount;
    writeU32BE(dst + kMeshShortCounterOffset, counter);
    return kMeshKeepaliveHeaderBytes;
}

inline size_t encodeMeshKeepaliveHeader(uint8_t* dst,
                                        uint16_t originNodeId,
                                        uint16_t seq,
                                        uint8_t ttl,
                                        uint8_t hopCount,
                                        uint32_t counter) {
    return encodeMeshShortHeader(dst, kPacketMeshKeepalive, originNodeId, seq, ttl, hopCount,
                                 counter);
}

inline size_t encodeMeshControlHeader(uint8_t* dst,
                                      uint16_t originNodeId,
                                      uint16_t seq,
                                      uint8_t ttl,
                                      uint8_t hopCount,
                                      uint32_t counter) {
    return encodeMeshShortHeader(dst, kPacketMeshControl, originNodeId, seq, ttl, hopCount,
                                 counter);
}

struct MeshHeaderView {
    uint8_t type{0};
    uint16_t originNodeId{0};
    uint16_t seq{0};
    uint32_t timestamp{0};
    uint8_t ttl{0};
    uint8_t hopCount{0};
    uint32_t counter{0};
    size_t headerBytes{0};
};

inline bool readMeshHeader(const uint8_t* src, size_t len, MeshHeaderView* out) {
    if (src == nullptr || out == nullptr || len < kMeshKeepaliveHeaderBytes) {
        return false;
    }
    const uint8_t type = src[0];
    if (type == kPacketMeshAudio || type == kPacketMeshMusic) {
        if (len < kMeshAudioHeaderBytes) {
            return false;
        }
        out->type = type;
        out->originNodeId = readU16BE(src + 1);
        out->seq = readU16BE(src + 3);
        out->timestamp = readU32BE(src + 5);
        out->ttl = src[kMeshAudioTtlOffset];
        out->hopCount = src[kMeshAudioHopOffset];
        out->counter = readU32BE(src + kMeshAudioCounterOffset);
        out->headerBytes = kMeshAudioHeaderBytes;
        return true;
    }
    if (type == kPacketMeshKeepalive || type == kPacketMeshControl) {
        out->type = type;
        out->originNodeId = readU16BE(src + 1);
        out->seq = readU16BE(src + 3);
        out->timestamp = 0;
        out->ttl = src[kMeshShortTtlOffset];
        out->hopCount = src[kMeshShortHopOffset];
        out->counter = readU32BE(src + kMeshShortCounterOffset);
        out->headerBytes = kMeshKeepaliveHeaderBytes;
        return true;
    }
    return false;
}

}  // namespace motolink
