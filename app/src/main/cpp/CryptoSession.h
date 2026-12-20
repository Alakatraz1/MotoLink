#pragma once

#include <cstddef>
#include <cstdint>

#include "Protocol.h"

namespace motolink {

/**
 * Ephemeral X25519 + XChaCha20-Poly1305 AEAD session backed by Monocypher 4.0.2.
 *
 * Thread-safety:
 * - init() and reset() must run while TX and RX threads are stopped.
 * - After init(), TX state (txKey_, txSalt_, txCounter_) and RX state (rxKey_, rxSalt_,
 *   rxMaxCounter_, rxReplayMask_) are completely disjoint, so encrypt* (codecThread) and
 *   decryptPacket (rxThread) require zero locks and zero heap allocations on the hot path.
 */
class CryptoSession {
public:
    CryptoSession() = default;
    ~CryptoSession();

    CryptoSession(const CryptoSession&) = delete;
    CryptoSession& operator=(const CryptoSession&) = delete;

    /** Generates an ephemeral X25519 key pair using /dev/urandom. */
    static bool generateKeyPair(uint8_t secretKey[kCryptoKeyBytes],
                                uint8_t publicKey[kCryptoKeyBytes]) noexcept;

    /**
     * Derives directional TX/RX keys and 20-byte nonce salts via X25519 + keyed BLAKE2b.
     * Both peers derive matching opposite-direction keys regardless of host/joiner role.
     */
    bool init(const uint8_t localSecret[kCryptoKeyBytes],
              const uint8_t localPublic[kCryptoKeyBytes],
              const uint8_t peerPublic[kCryptoKeyBytes]) noexcept;

    /** Wipes all key material from memory and marks the session inactive. */
    void reset() noexcept;

    bool isInitialized() const noexcept { return initialized_; }

    /**
     * Encrypts an Opus frame into outPacket:
     *   [0x11:1][seq:2][timestamp:4][counter:4][ciphertext:opusLen][mac:16]
     * Returns total packet length, or 0 on error / counter exhaustion.
     */
    size_t encryptAudio(uint16_t seq,
                        uint32_t timestamp,
                        const uint8_t* opus,
                        size_t opusLen,
                        uint8_t* outPacket,
                        size_t maxOut) noexcept;

    /**
     * Encrypts (authenticates) a keepalive packet into outPacket:
     *   [0x12:1][seq:2][counter:4][mac:16]  (23 bytes)
     * Returns total packet length (23), or 0 on error / counter exhaustion.
     */
    size_t encryptKeepalive(uint16_t seq,
                            uint8_t* outPacket,
                            size_t maxOut) noexcept;

    /**
     * Verifies replay window and AEAD MAC, then decrypts an incoming packet.
     * Outputs logical type kPacketAudio or kPacketKeepalive on success.
     */
    bool decryptPacket(const uint8_t* packet,
                       size_t packetLen,
                       uint8_t* outType,
                       uint16_t* outSeq,
                       uint32_t* outTimestamp,
                       uint8_t* outPayload,
                       size_t maxPayload,
                       size_t* outPayloadLen) noexcept;

private:
    static void buildNonce(uint8_t nonce[kCryptoNonceBytes],
                           const uint8_t salt[kCryptoSaltBytes],
                           uint32_t counter) noexcept;

    bool isCounterAllowed(uint32_t counter) const noexcept;
    void recordCounter(uint32_t counter) noexcept;

    bool initialized_{false};

    // TX state (codecThread only)
    uint8_t txKey_[kCryptoKeyBytes]{};
    uint8_t txSalt_[kCryptoSaltBytes]{};
    uint32_t txCounter_{1};

    // RX state (rxThread only)
    uint8_t rxKey_[kCryptoKeyBytes]{};
    uint8_t rxSalt_[kCryptoSaltBytes]{};
    uint32_t rxMaxCounter_{0};
    uint64_t rxReplayMask_{0};
};

}  // namespace motolink
