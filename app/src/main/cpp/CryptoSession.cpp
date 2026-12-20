#include "CryptoSession.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "third_party/monocypher.h"

namespace motolink {

namespace {
constexpr uint8_t kDomainAtoB[] = "MLNK-v1-AtoB";
constexpr uint8_t kDomainBtoA[] = "MLNK-v1-BtoA";
constexpr size_t kDomainLen = 12;
constexpr size_t kKdfInputLen = kDomainLen + kCryptoKeyBytes + kCryptoKeyBytes;
constexpr size_t kKdfOutputLen = 64;

bool readRandomBytes(uint8_t* dst, size_t len) noexcept {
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

bool isAllZero(const uint8_t* buf, size_t len) noexcept {
    uint8_t acc = 0;
    for (size_t i = 0; i < len; ++i) {
        acc |= buf[i];
    }
    return acc == 0;
}
}  // namespace

CryptoSession::~CryptoSession() {
    reset();
}

bool CryptoSession::generateKeyPair(uint8_t secretKey[kCryptoKeyBytes],
                                    uint8_t publicKey[kCryptoKeyBytes]) noexcept {
    if (secretKey == nullptr || publicKey == nullptr) {
        return false;
    }
    if (!readRandomBytes(secretKey, kCryptoKeyBytes)) {
        crypto_wipe(secretKey, kCryptoKeyBytes);
        return false;
    }
    crypto_x25519_public_key(publicKey, secretKey);
    return true;
}

bool CryptoSession::init(const uint8_t localSecret[kCryptoKeyBytes],
                         const uint8_t localPublic[kCryptoKeyBytes],
                         const uint8_t peerPublic[kCryptoKeyBytes]) noexcept {
    reset();
    if (localSecret == nullptr || localPublic == nullptr || peerPublic == nullptr) {
        return false;
    }

    const int cmp = std::memcmp(localPublic, peerPublic, kCryptoKeyBytes);
    if (cmp == 0) {
        return false;
    }

    uint8_t rawShared[kCryptoKeyBytes]{};
    crypto_x25519(rawShared, localSecret, peerPublic);
    if (isAllZero(rawShared, kCryptoKeyBytes)) {
        crypto_wipe(rawShared, sizeof(rawShared));
        return false;
    }

    const uint8_t* pubMin = (cmp < 0) ? localPublic : peerPublic;
    const uint8_t* pubMax = (cmp < 0) ? peerPublic : localPublic;

    uint8_t kdfInput[kKdfInputLen]{};
    uint8_t abOut[kKdfOutputLen]{};
    uint8_t baOut[kKdfOutputLen]{};

    std::memcpy(kdfInput, kDomainAtoB, kDomainLen);
    std::memcpy(kdfInput + kDomainLen, pubMin, kCryptoKeyBytes);
    std::memcpy(kdfInput + kDomainLen + kCryptoKeyBytes, pubMax, kCryptoKeyBytes);
    crypto_blake2b_keyed(abOut, kKdfOutputLen, rawShared, kCryptoKeyBytes, kdfInput, kKdfInputLen);

    std::memcpy(kdfInput, kDomainBtoA, kDomainLen);
    crypto_blake2b_keyed(baOut, kKdfOutputLen, rawShared, kCryptoKeyBytes, kdfInput, kKdfInputLen);

    const uint8_t* txSource = (cmp < 0) ? abOut : baOut;
    const uint8_t* rxSource = (cmp < 0) ? baOut : abOut;

    std::memcpy(txKey_, txSource, kCryptoKeyBytes);
    std::memcpy(txSalt_, txSource + kCryptoKeyBytes, kCryptoSaltBytes);
    std::memcpy(rxKey_, rxSource, kCryptoKeyBytes);
    std::memcpy(rxSalt_, rxSource + kCryptoKeyBytes, kCryptoSaltBytes);

    crypto_wipe(rawShared, sizeof(rawShared));
    crypto_wipe(kdfInput, sizeof(kdfInput));
    crypto_wipe(abOut, sizeof(abOut));
    crypto_wipe(baOut, sizeof(baOut));

    txCounter_ = 1;
    rxMaxCounter_ = 0;
    rxReplayMask_ = 0;
    initialized_ = true;
    return true;
}

void CryptoSession::reset() noexcept {
    crypto_wipe(txKey_, sizeof(txKey_));
    crypto_wipe(txSalt_, sizeof(txSalt_));
    crypto_wipe(rxKey_, sizeof(rxKey_));
    crypto_wipe(rxSalt_, sizeof(rxSalt_));
    txCounter_ = 1;
    rxMaxCounter_ = 0;
    rxReplayMask_ = 0;
    initialized_ = false;
}

void CryptoSession::buildNonce(uint8_t nonce[kCryptoNonceBytes],
                               const uint8_t salt[kCryptoSaltBytes],
                               uint32_t counter) noexcept {
    std::memcpy(nonce, salt, kCryptoSaltBytes);
    writeU32BE(nonce + kCryptoSaltBytes, counter);
}

bool CryptoSession::isCounterAllowed(uint32_t counter) const noexcept {
    if (counter == 0) {
        return false;
    }
    if (rxMaxCounter_ == 0 || counter > rxMaxCounter_) {
        return true;
    }
    const uint32_t diff = rxMaxCounter_ - counter;
    if (diff >= 64) {
        return false;
    }
    return ((rxReplayMask_ >> diff) & 1ULL) == 0ULL;
}

void CryptoSession::recordCounter(uint32_t counter) noexcept {
    if (rxMaxCounter_ == 0) {
        rxMaxCounter_ = counter;
        rxReplayMask_ = 1ULL;
        return;
    }
    if (counter > rxMaxCounter_) {
        const uint32_t shift = counter - rxMaxCounter_;
        if (shift >= 64) {
            rxReplayMask_ = 1ULL;
        } else {
            rxReplayMask_ = (rxReplayMask_ << shift) | 1ULL;
        }
        rxMaxCounter_ = counter;
    } else {
        const uint32_t diff = rxMaxCounter_ - counter;
        if (diff < 64) {
            rxReplayMask_ |= (1ULL << diff);
        }
    }
}

size_t CryptoSession::encryptAudio(uint16_t seq,
                                   uint32_t timestamp,
                                   const uint8_t* opus,
                                   size_t opusLen,
                                   uint8_t* outPacket,
                                   size_t maxOut) noexcept {
    if (!initialized_ || opus == nullptr || outPacket == nullptr || opusLen == 0) {
        return 0;
    }
    if (txCounter_ == 0) {
        return 0;
    }
    const size_t totalLen = kEncAudioHeaderBytes + opusLen + kCryptoMacBytes;
    if (totalLen > maxOut) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen = encodeEncAudioHeader(outPacket, seq, timestamp, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(outPacket + hdrLen,
                     outPacket + hdrLen + opusLen,
                     txKey_,
                     nonce,
                     outPacket,
                     hdrLen,
                     opus,
                     opusLen);
    return totalLen;
}

size_t CryptoSession::encryptKeepalive(uint16_t seq,
                                       uint8_t* outPacket,
                                       size_t maxOut) noexcept {
    if (!initialized_ || outPacket == nullptr) {
        return 0;
    }
    if (txCounter_ == 0 || maxOut < kEncKeepaliveBytes) {
        return 0;
    }

    const uint32_t counter = txCounter_++;
    const size_t hdrLen = encodeEncKeepaliveHeader(outPacket, seq, counter);

    uint8_t nonce[kCryptoNonceBytes]{};
    buildNonce(nonce, txSalt_, counter);

    crypto_aead_lock(nullptr,
                     outPacket + hdrLen,
                     txKey_,
                     nonce,
                     outPacket,
                     hdrLen,
                     nullptr,
                     0);
    return kEncKeepaliveBytes;
}

bool CryptoSession::decryptPacket(const uint8_t* packet,
                                  size_t packetLen,
                                  uint8_t* outType,
                                  uint16_t* outSeq,
                                  uint32_t* outTimestamp,
                                  uint8_t* outPayload,
                                  size_t maxPayload,
                                  size_t* outPayloadLen) noexcept {
    if (!initialized_ || packet == nullptr || packetLen < kEncKeepaliveBytes) {
        return false;
    }

    const uint8_t type = packet[0];
    const uint16_t seq = readU16BE(packet + 1);

    if (type == kPacketKeepaliveEncrypted) {
        if (packetLen != kEncKeepaliveBytes) {
            return false;
        }
        const uint32_t counter = readU32BE(packet + 3);
        if (!isCounterAllowed(counter)) {
            return false;
        }

        uint8_t nonce[kCryptoNonceBytes]{};
        buildNonce(nonce, rxSalt_, counter);

        const int ok = crypto_aead_unlock(nullptr,
                                          packet + kEncKeepaliveHeaderBytes,
                                          rxKey_,
                                          nonce,
                                          packet,
                                          kEncKeepaliveHeaderBytes,
                                          nullptr,
                                          0);
        if (ok != 0) {
            return false;
        }

        recordCounter(counter);
        if (outType != nullptr) *outType = kPacketKeepalive;
        if (outSeq != nullptr) *outSeq = seq;
        if (outTimestamp != nullptr) *outTimestamp = 0;
        if (outPayloadLen != nullptr) *outPayloadLen = 0;
        return true;
    }

    if (type == kPacketAudioEncrypted) {
        if (packetLen <= kEncAudioHeaderBytes + kCryptoMacBytes) {
            return false;
        }
        const size_t cipherLen = packetLen - kEncAudioHeaderBytes - kCryptoMacBytes;
        if (cipherLen > maxPayload || outPayload == nullptr) {
            return false;
        }

        const uint32_t timestamp = readU32BE(packet + 3);
        const uint32_t counter = readU32BE(packet + 7);
        if (!isCounterAllowed(counter)) {
            return false;
        }

        uint8_t nonce[kCryptoNonceBytes]{};
        buildNonce(nonce, rxSalt_, counter);

        const uint8_t* cipherPtr = packet + kEncAudioHeaderBytes;
        const uint8_t* macPtr = cipherPtr + cipherLen;
        const int ok = crypto_aead_unlock(outPayload,
                                          macPtr,
                                          rxKey_,
                                          nonce,
                                          packet,
                                          kEncAudioHeaderBytes,
                                          cipherPtr,
                                          cipherLen);
        if (ok != 0) {
            return false;
        }

        recordCounter(counter);
        if (outType != nullptr) *outType = kPacketAudio;
        if (outSeq != nullptr) *outSeq = seq;
        if (outTimestamp != nullptr) *outTimestamp = timestamp;
        if (outPayloadLen != nullptr) *outPayloadLen = cipherLen;
        return true;
    }

    return false;
}

}  // namespace motolink
