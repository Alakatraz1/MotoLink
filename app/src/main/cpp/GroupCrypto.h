#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "Protocol.h"

namespace motolink {

/**
 * Group Master Key E2EE backed by Monocypher 4.0.2 (XChaCha20-Poly1305 + BLAKE2b).
 *
 * Each sender derives a unique (key, 20-byte salt) pair from (groupMasterKey, originNodeId)
 * so concurrent speakers in a mesh NEVER reuse a nonce.
 *
 * Mutable relay fields (ttl, hopCount) are excluded from the AEAD Associated Data (AAD)
 * so relay nodes can decrement TTL and increment hop count while forwarding the original
 * ciphertext and MAC without decrypting or re-encrypting.
 *
 * Thread-safety:
 * - init() and reset() run while TX and RX threads are stopped.
 * - After init(), TX state and RX state are disjoint (zero locks on hot path).
 */
class GroupCrypto {
public:
    GroupCrypto() = default;
    ~GroupCrypto();

    GroupCrypto(const GroupCrypto&) = delete;
    GroupCrypto& operator=(const GroupCrypto&) = delete;

    bool init(const uint8_t groupMasterKey[kCryptoKeyBytes], uint16_t localNodeId) noexcept;
    void reset() noexcept;

    bool isInitialized() const noexcept { return initialized_; }
    uint16_t localNodeId() const noexcept { return localNodeId_; }

    size_t encryptMeshAudio(uint16_t seq,
                            uint32_t timestamp,
                            uint8_t ttl,
                            const uint8_t* opus,
                            size_t opusLen,
                            uint8_t* outBuf,
                            size_t maxOut) noexcept;

    size_t encryptMeshMusic(uint16_t seq,
                            uint32_t timestamp,
                            uint8_t ttl,
                            const uint8_t* opus,
                            size_t opusLen,
                            uint8_t* outBuf,
                            size_t maxOut) noexcept;

    size_t encryptMeshKeepalive(uint16_t seq,
                                uint8_t ttl,
                                uint8_t* outBuf,
                                size_t maxOut) noexcept;

    size_t encryptMeshControl(uint16_t seq,
                              uint8_t ttl,
                              const uint8_t* payload,
                              size_t payloadLen,
                              uint8_t* outBuf,
                              size_t maxOut) noexcept;

    bool decryptMeshPacket(const uint8_t* packet,
                           size_t packetLen,
                           uint8_t* outType,
                           uint16_t* outOriginId,
                           uint16_t* outSeq,
                           uint32_t* outTimestamp,
                           uint8_t* outHopCount,
                           uint8_t* outPayload,
                           size_t maxPayload,
                           size_t* outPayloadLen) noexcept;

    // Static crypto primitives reused by Kotlin GroupAuthProtocol via JNI.
    static void blake2bKeyed(const uint8_t* key,
                             size_t keyLen,
                             const uint8_t* msg,
                             size_t msgLen,
                             uint8_t outHash[kCryptoKeyBytes]) noexcept;

    static bool sealBox(const uint8_t localSecret[kCryptoKeyBytes],
                        const uint8_t peerPublic[kCryptoKeyBytes],
                        const uint8_t nonce[kCryptoNonceBytes],
                        const uint8_t* plaintext,
                        size_t len,
                        uint8_t* outCipherAndMac) noexcept;

    static bool openBox(const uint8_t localSecret[kCryptoKeyBytes],
                        const uint8_t peerPublic[kCryptoKeyBytes],
                        const uint8_t nonce[kCryptoNonceBytes],
                        const uint8_t* cipherAndMac,
                        size_t cipherAndMacLen,
                        uint8_t* outPlaintext) noexcept;

    static bool randomBytes(uint8_t* dst, size_t len) noexcept;

private:
    struct PeerRxState {
        bool occupied{false};
        uint16_t nodeId{0};
        uint8_t key[kCryptoKeyBytes]{};
        uint8_t salt[kCryptoSaltBytes]{};
        uint32_t maxCounter{0};
        uint64_t replayMask{0};
        uint64_t lastUseSeq{0};
    };

    static void deriveSenderMaterial(const uint8_t masterKey[kCryptoKeyBytes],
                                     uint16_t nodeId,
                                     uint8_t outKey[kCryptoKeyBytes],
                                     uint8_t outSalt[kCryptoSaltBytes]) noexcept;

    static void buildNonce(uint8_t nonce[kCryptoNonceBytes],
                           const uint8_t salt[kCryptoSaltBytes],
                           uint32_t counter) noexcept;

    static bool isCounterAllowed(const PeerRxState& peer, uint32_t counter) noexcept;
    static void recordCounter(PeerRxState& peer, uint32_t counter) noexcept;

    PeerRxState* getOrCreatePeer(uint16_t originNodeId) noexcept;

    bool initialized_{false};
    uint16_t localNodeId_{0};
    uint8_t groupMasterKey_[kCryptoKeyBytes]{};

    // TX state (codec / sender thread)
    uint8_t txKey_[kCryptoKeyBytes]{};
    uint8_t txSalt_[kCryptoSaltBytes]{};
    uint32_t txCounter_{1};

    // RX state (rx thread only)
    std::array<PeerRxState, kMaxMeshPeers> remotePeers_{};
    uint64_t useSeq_{0};
};

}  // namespace motolink
