#include "GroupCrypto.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "third_party/monocypher.h"

namespace motolink {

namespace {
constexpr uint8_t kSenderDomain[] = "MLNK-v2-SND";
constexpr size_t kSenderDomainLen = 11;
constexpr size_t kKdfInputLen = kSenderDomainLen + 2;
constexpr size_t kKdfOutputLen = kCryptoKeyBytes + kCryptoSaltBytes;  // 52 bytes
constexpr uint8_t kBoxDomain[] = "MLNK-v2-BOX";
constexpr size_t kBoxDomainLen = 11;

bool isAllZero(const uint8_t* buf, size_t len) noexcept {
    uint8_t acc = 0;
    for (size_t i = 0; i < len; ++i) {
        acc |= buf[i];
    }
    return acc == 0;
}

bool deriveBoxKey(const uint8_t localSecret[kCryptoKeyBytes],
                  const uint8_t peerPublic[kCryptoKeyBytes],
                  uint8_t outKey[kCryptoKeyBytes]) noexcept {
    uint8_t rawShared[kCryptoKeyBytes]{};
    crypto_x25519(rawShared, localSecret, peerPublic);
    if (isAllZero(rawShared, kCryptoKeyBytes)) {
        crypto_wipe(rawShared, sizeof(rawShared));
        return false;
    }
    crypto_blake2b_keyed(outKey, kCryptoKeyBytes, rawShared, kCryptoKeyBytes, kBoxDomain,
                         kBoxDomainLen);
    crypto_wipe(rawShared, sizeof(rawShared));
    return true;
}

void buildAudioAad(uint8_t aad[kMeshAudioAadBytes],
                   uint8_t type,
                   uint16_t originNodeId,
                   uint16_t seq,
                   uint32_t timestamp,
                   uint32_t counter) noexcept {
    aad[0] = type;
    writeU16BE(aad + 1, originNodeId);
    writeU16BE(aad + 3, seq);
    writeU32BE(aad + 5, timestamp);
    writeU32BE(aad + 9, counter);
}

void buildShortAad(uint8_t aad[kMeshShortAadBytes],
                   uint8_t type,
                   uint16_t originNodeId,
                   uint16_t seq,
                   uint32_t counter) noexcept {
    aad[0] = type;
    writeU16BE(aad + 1, originNodeId);
    writeU16BE(aad + 3, seq);
    writeU32BE(aad + 5, counter);
}
}  // namespace

GroupCrypto::~GroupCrypto() {
    reset();
}

bool GroupCrypto::init(const uint8_t groupMasterKey[kCryptoKeyBytes],
                       uint16_t localNodeId) noexcept {
    reset();
    if (groupMasterKey == nullptr || localNodeId == 0) {
        return false;
    }
    if (isAllZero(groupMasterKey, kCryptoKeyBytes)) {
        return false;
    }

    std::memcpy(groupMasterKey_, groupMasterKey, kCryptoKeyBytes);
    localNodeId_ = localNodeId;
    deriveSenderMaterial(groupMasterKey_, localNodeId_, txKey_, txSalt_);
    txCounter_ = 1;
    useSeq_ = 0;
    initialized_ = true;
    return true;
}

void GroupCrypto::reset() noexcept {
    crypto_wipe(groupMasterKey_, sizeof(groupMasterKey_));
    crypto_wipe(txKey_, sizeof(txKey_));
    crypto_wipe(txSalt_, sizeof(txSalt_));
    for (auto& peer : remotePeers_) {
        crypto_wipe(peer.key, sizeof(peer.key));
        crypto_wipe(peer.salt, sizeof(peer.salt));
        peer.occupied = false;
        peer.nodeId = 0;
        peer.maxCounter = 0;
        peer.replayMask = 0;
        peer.lastUseSeq = 0;
    }
    localNodeId_ = 0;
    txCounter_ = 1;
    useSeq_ = 0;
    initialized_ = false;
}

void GroupCrypto::deriveSenderMaterial(const uint8_t masterKey[kCryptoKeyBytes],
                                       uint16_t nodeId,
                                       uint8_t outKey[kCryptoKeyBytes],
                                       uint8_t outSalt[kCryptoSaltBytes]) noexcept {
    uint8_t info[kKdfInputLen]{};
    std::memcpy(info, kSenderDomain, kSenderDomainLen);
    writeU16BE(info + kSenderDomainLen, nodeId);

    uint8_t derived[kKdfOutputLen]{};
    crypto_blake2b_keyed(derived, kKdfOutputLen, masterKey, kCryptoKeyBytes, info, kKdfInputLen);
    std::memcpy(outKey, derived, kCryptoKeyBytes);
    std::memcpy(outSalt, derived + kCryptoKeyBytes, kCryptoSaltBytes);
    crypto_wipe(derived, sizeof(derived));
}

void GroupCrypto::buildNonce(uint8_t nonce[kCryptoNonceBytes],
                             const uint8_t salt[kCryptoSaltBytes],
                             uint32_t counter) noexcept {
    std::memcpy(nonce, salt, kCryptoSaltBytes);
    writeU32BE(nonce + kCryptoSaltBytes, counter);
}

bool GroupCrypto::isCounterAllowed(const PeerRxState& peer, uint32_t counter) noexcept {
    if (counter == 0) {
        return false;
    }
    if (peer.maxCounter == 0 || counter > peer.maxCounter) {
        return true;
    }
    const uint32_t diff = peer.maxCounter - counter;
    if (diff >= 64) {
        return false;
    }
    return ((peer.replayMask >> diff) & 1ULL) == 0ULL;
}

void GroupCrypto::recordCounter(PeerRxState& peer, uint32_t counter) noexcept {
    if (peer.maxCounter == 0) {
        peer.maxCounter = counter;
        peer.replayMask = 1ULL;
        return;
    }
    if (counter > peer.maxCounter) {
        const uint32_t shift = counter - peer.maxCounter;
        if (shift >= 64) {
            peer.replayMask = 1ULL;
        } else {
            peer.replayMask = (peer.replayMask << shift) | 1ULL;
        }
        peer.maxCounter = counter;
    } else {
        const uint32_t diff = peer.maxCounter - counter;
        if (diff < 64) {
            peer.replayMask |= (1ULL << diff);
        }
    }
}

GroupCrypto::PeerRxState* GroupCrypto::getOrCreatePeer(uint16_t originNodeId) noexcept {
    PeerRxState* freeSlot = nullptr;
    PeerRxState* lruSlot = &remotePeers_[0];

    for (auto& slot : remotePeers_) {
        if (slot.occupied && slot.nodeId == originNodeId) {
            slot.lastUseSeq = ++useSeq_;
            return &slot;
        }
        if (!slot.occupied && freeSlot == nullptr) {
            freeSlot = &slot;
        }
        if (slot.lastUseSeq < lruSlot->lastUseSeq) {
            lruSlot = &slot;
        }
    }

    PeerRxState* target = (freeSlot != nullptr) ? freeSlot : lruSlot;
    crypto_wipe(target->key, sizeof(target->key));
    crypto_wipe(target->salt, sizeof(target->salt));
    target->occupied = true;
    target->nodeId = originNodeId;
    target->maxCounter = 0;
    target->replayMask = 0;
    target->lastUseSeq = ++useSeq_;
    deriveSenderMaterial(groupMasterKey_, originNodeId, target->key, target->salt);
    return target;
}

size_t GroupCrypto::encryptMeshAudio(uint16_t seq,
                                     uint32_t timestamp,
                                     uint8_t ttl,
                                     const uint8_t* opus,
                                     size_t opusLen,
                                     uint8_t* outBuf,
                                     size_t maxOut) noexcept {
    if (!initialized_ || opus == nullptr || outBuf == nullptr || opusLen == 0 ||
        opusLen > kMaxOpusBytes || txCounter_ == 0) {
        return 0;
    }
    const size_t totalLen = kMeshAudioHeaderBytes + opusLen + kCryptoMacBytes;
    if (totalLen > maxOut) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen =
        encodeMeshAudioHeader(outBuf, localNodeId_, seq, timestamp, ttl, 0, counter);

    uint8_t aad[kMeshAudioAadBytes]{};
    buildAudioAad(aad, kPacketMeshAudio, localNodeId_, seq, timestamp, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(outBuf + hdrLen,
                     outBuf + hdrLen + opusLen,
                     txKey_,
                     nonce,
                     aad,
                     sizeof(aad),
                     opus,
                     opusLen);
    return totalLen;
}

size_t GroupCrypto::encryptMeshMusic(uint16_t seq,
                                     uint32_t timestamp,
                                     uint8_t ttl,
                                     const uint8_t* opus,
                                     size_t opusLen,
                                     uint8_t* outBuf,
                                     size_t maxOut) noexcept {
    if (!initialized_ || opus == nullptr || outBuf == nullptr || opusLen == 0 ||
        opusLen > kMaxOpusBytes || txCounter_ == 0) {
        return 0;
    }
    const size_t totalLen = kMeshAudioHeaderBytes + opusLen + kCryptoMacBytes;
    if (totalLen > maxOut) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen =
        encodeMeshMusicHeader(outBuf, localNodeId_, seq, timestamp, ttl, 0, counter);

    uint8_t aad[kMeshAudioAadBytes]{};
    buildAudioAad(aad, kPacketMeshMusic, localNodeId_, seq, timestamp, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(outBuf + hdrLen,
                     outBuf + hdrLen + opusLen,
                     txKey_,
                     nonce,
                     aad,
                     sizeof(aad),
                     opus,
                     opusLen);
    return totalLen;
}

size_t GroupCrypto::encryptMeshKeepalive(uint16_t seq,
                                         uint8_t ttl,
                                         uint8_t* outBuf,
                                         size_t maxOut) noexcept {
    if (!initialized_ || outBuf == nullptr || txCounter_ == 0 ||
        maxOut < kMeshKeepaliveTotalBytes) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen =
        encodeMeshKeepaliveHeader(outBuf, localNodeId_, seq, ttl, 0, counter);

    uint8_t aad[kMeshShortAadBytes]{};
    buildShortAad(aad, kPacketMeshKeepalive, localNodeId_, seq, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(nullptr,
                     outBuf + hdrLen,
                     txKey_,
                     nonce,
                     aad,
                     sizeof(aad),
                     nullptr,
                     0);
    return kMeshKeepaliveTotalBytes;
}

size_t GroupCrypto::encryptMeshControl(uint16_t seq,
                                       uint8_t ttl,
                                       const uint8_t* payload,
                                       size_t payloadLen,
                                       uint8_t* outBuf,
                                       size_t maxOut) noexcept {
    if (!initialized_ || payload == nullptr || outBuf == nullptr || payloadLen == 0 ||
        payloadLen > kMaxMeshControlPayloadBytes || txCounter_ == 0) {
        return 0;
    }
    const size_t totalLen = kMeshControlHeaderBytes + payloadLen + kCryptoMacBytes;
    if (totalLen > maxOut) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen =
        encodeMeshControlHeader(outBuf, localNodeId_, seq, ttl, 0, counter);

    uint8_t aad[kMeshShortAadBytes]{};
    buildShortAad(aad, kPacketMeshControl, localNodeId_, seq, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(outBuf + hdrLen,
                     outBuf + hdrLen + payloadLen,
                     txKey_,
                     nonce,
                     aad,
                     sizeof(aad),
                     payload,
                     payloadLen);
    return totalLen;
}

bool GroupCrypto::decryptMeshPacket(const uint8_t* packet,
                                    size_t packetLen,
                                    uint8_t* outType,
                                    uint16_t* outOriginId,
                                    uint16_t* outSeq,
                                    uint32_t* outTimestamp,
                                    uint8_t* outHopCount,
                                    uint8_t* outPayload,
                                    size_t maxPayload,
                                    size_t* outPayloadLen) noexcept {
    if (!initialized_ || packet == nullptr) {
        return false;
    }

    MeshHeaderView hdr{};
    if (!readMeshHeader(packet, packetLen, &hdr)) {
        return false;
    }
    if (hdr.originNodeId == 0 || hdr.originNodeId == localNodeId_) {
        return false;
    }
    if (packetLen < hdr.headerBytes + kCryptoMacBytes) {
        return false;
    }

    PeerRxState* peer = getOrCreatePeer(hdr.originNodeId);
    if (peer == nullptr || !isCounterAllowed(*peer, hdr.counter)) {
        return false;
    }

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, peer->salt, hdr.counter);

    const size_t cipherLen = packetLen - hdr.headerBytes - kCryptoMacBytes;
    const uint8_t* cipherPtr = packet + hdr.headerBytes;
    const uint8_t* macPtr = cipherPtr + cipherLen;

    int ok = -1;
    if (hdr.type == kPacketMeshAudio || hdr.type == kPacketMeshMusic) {
        if (cipherLen == 0 || cipherLen > maxPayload || outPayload == nullptr) {
            return false;
        }
        uint8_t aad[kMeshAudioAadBytes]{};
        buildAudioAad(aad, hdr.type, hdr.originNodeId, hdr.seq, hdr.timestamp, hdr.counter);
        ok = crypto_aead_unlock(outPayload, macPtr, peer->key, nonce, aad, sizeof(aad),
                                cipherPtr, cipherLen);
    } else if (hdr.type == kPacketMeshKeepalive) {
        if (cipherLen != 0) {
            return false;
        }
        uint8_t aad[kMeshShortAadBytes]{};
        buildShortAad(aad, hdr.type, hdr.originNodeId, hdr.seq, hdr.counter);
        ok = crypto_aead_unlock(nullptr, macPtr, peer->key, nonce, aad, sizeof(aad),
                                nullptr, 0);
    } else if (hdr.type == kPacketMeshControl) {
        if (cipherLen == 0 || cipherLen > maxPayload || outPayload == nullptr) {
            return false;
        }
        uint8_t aad[kMeshShortAadBytes]{};
        buildShortAad(aad, hdr.type, hdr.originNodeId, hdr.seq, hdr.counter);
        ok = crypto_aead_unlock(outPayload, macPtr, peer->key, nonce, aad, sizeof(aad),
                                cipherPtr, cipherLen);
    }

    if (ok != 0) {
        return false;
    }

    recordCounter(*peer, hdr.counter);
    if (outType != nullptr) *outType = hdr.type;
    if (outOriginId != nullptr) *outOriginId = hdr.originNodeId;
    if (outSeq != nullptr) *outSeq = hdr.seq;
    if (outTimestamp != nullptr) *outTimestamp = hdr.timestamp;
    if (outHopCount != nullptr) *outHopCount = hdr.hopCount;
    if (outPayloadLen != nullptr) *outPayloadLen = cipherLen;
    return true;
}

void GroupCrypto::blake2bKeyed(const uint8_t* key,
                               size_t keyLen,
                               const uint8_t* msg,
                               size_t msgLen,
                               uint8_t outHash[kCryptoKeyBytes]) noexcept {
    if (outHash == nullptr) {
        return;
    }
    crypto_blake2b_keyed(outHash, kCryptoKeyBytes, key, keyLen, msg, msgLen);
}

bool GroupCrypto::sealBox(const uint8_t localSecret[kCryptoKeyBytes],
                          const uint8_t peerPublic[kCryptoKeyBytes],
                          const uint8_t nonce[kCryptoNonceBytes],
                          const uint8_t* plaintext,
                          size_t len,
                          uint8_t* outCipherAndMac) noexcept {
    if (localSecret == nullptr || peerPublic == nullptr || nonce == nullptr ||
        outCipherAndMac == nullptr || (len > 0 && plaintext == nullptr)) {
        return false;
    }
    uint8_t boxKey[kCryptoKeyBytes]{};
    if (!deriveBoxKey(localSecret, peerPublic, boxKey)) {
        return false;
    }
    crypto_aead_lock(outCipherAndMac,
                     outCipherAndMac + len,
                     boxKey,
                     nonce,
                     kBoxDomain,
                     kBoxDomainLen,
                     plaintext,
                     len);
    crypto_wipe(boxKey, sizeof(boxKey));
    return true;
}

bool GroupCrypto::openBox(const uint8_t localSecret[kCryptoKeyBytes],
                          const uint8_t peerPublic[kCryptoKeyBytes],
                          const uint8_t nonce[kCryptoNonceBytes],
                          const uint8_t* cipherAndMac,
                          size_t cipherAndMacLen,
                          uint8_t* outPlaintext) noexcept {
    if (localSecret == nullptr || peerPublic == nullptr || nonce == nullptr ||
        cipherAndMac == nullptr || cipherAndMacLen < kCryptoMacBytes) {
        return false;
    }
    const size_t plainLen = cipherAndMacLen - kCryptoMacBytes;
    if (plainLen > 0 && outPlaintext == nullptr) {
        return false;
    }
    uint8_t boxKey[kCryptoKeyBytes]{};
    if (!deriveBoxKey(localSecret, peerPublic, boxKey)) {
        return false;
    }
    const int ok = crypto_aead_unlock(plainLen > 0 ? outPlaintext : nullptr,
                                      cipherAndMac + plainLen,
                                      boxKey,
                                      nonce,
                                      kBoxDomain,
                                      kBoxDomainLen,
                                      plainLen > 0 ? cipherAndMac : nullptr,
                                      plainLen);
    crypto_wipe(boxKey, sizeof(boxKey));
    return ok == 0;
}

bool GroupCrypto::randomBytes(uint8_t* dst, size_t len) noexcept {
    if (dst == nullptr && len > 0) {
        return false;
    }
    if (len == 0) {
        return true;
    }
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    size_t offset = 0;
    while (offset < len) {
        const ssize_t n = ::read(fd, dst + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
}

}  // namespace motolink
