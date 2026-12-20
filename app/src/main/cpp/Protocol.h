#pragma once

#include <cstddef>
#include <cstdint>

namespace motolink {

inline constexpr int kSampleRate = 16000;
inline constexpr int kChannels = 1;
inline constexpr int kFrameMs = 60;
inline constexpr size_t kFrameSamples = (kSampleRate * kFrameMs) / 1000;  // 960
inline constexpr int kOpusBitrate = 16000;
inline constexpr size_t kMaxOpusBytes = 512;

inline constexpr uint8_t kPacketAudio = 0x01;
inline constexpr uint8_t kPacketKeepalive = 0x02;

inline constexpr size_t kAudioHeaderBytes = 7;     // [type:1][seq:2][timestamp:4]
inline constexpr size_t kKeepaliveBytes = 4;       // [type:1][seq:2][0x00:1]
inline constexpr int64_t kKeepaliveIntervalMs = 2500;
inline constexpr size_t kMaxPacketBytes = kAudioHeaderBytes + kMaxOpusBytes;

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

}  // namespace motolink
