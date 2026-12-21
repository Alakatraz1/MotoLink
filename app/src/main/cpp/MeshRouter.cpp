#include "MeshRouter.h"

#include <arpa/inet.h>
#include <cstring>

namespace motolink {

MeshRouter::~MeshRouter() {
    reset();
}

void MeshRouter::setSendCallbacks(UdpSendFn udpSend, RelaySendFn relaySend) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    udpSendFn_ = std::move(udpSend);
    relaySendFn_ = std::move(relaySend);
}

bool MeshRouter::init(const uint8_t groupMasterKey[kCryptoKeyBytes],
                      uint16_t localNodeId,
                      bool relayEnabled,
                      uint8_t defaultTtl) noexcept {
    reset();
    if (defaultTtl == 0) {
        return false;
    }
    if (!crypto_.init(groupMasterKey, localNodeId)) {
        return false;
    }
    localNodeId_ = localNodeId;
    relayEnabled_ = relayEnabled;
    defaultTtl_ = defaultTtl;
    initialized_ = true;
    return true;
}

void MeshRouter::reset() noexcept {
    initialized_ = false;
    localNodeId_ = 0;
    relayEnabled_ = true;
    defaultTtl_ = kDefaultGroupTtl;
    {
        std::lock_guard<std::mutex> txLock(txCryptoMutex_);
        std::lock_guard<std::mutex> rxLock(rxCryptoMutex_);
        crypto_.reset();
    }
    {
        std::lock_guard<std::mutex> lock(dedupMutex_);
        for (auto& entry : dedupTable_) {
            entry = DedupState{};
        }
        dedupUseSeq_ = 0;
    }
    {
        std::lock_guard<std::mutex> lock(linkMutex_);
        for (auto& p : udpPeers_) {
            p = UdpPeerEntry{};
        }
        for (auto& r : relayLinks_) {
            r = RelayLinkEntry{};
        }
    }
}

bool MeshRouter::addUdpPeer(const std::string& ip, uint16_t port) noexcept {
    if (ip.empty() || port == 0) {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        return false;
    }

    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : udpPeers_) {
        if (entry.active && entry.ipv4AddrNet == addr.sin_addr.s_addr) {
            entry.portNet = addr.sin_port;
            entry.addr = addr;
            return true;
        }
    }
    for (auto& entry : udpPeers_) {
        if (!entry.active) {
            entry.active = true;
            entry.ipv4AddrNet = addr.sin_addr.s_addr;
            entry.portNet = addr.sin_port;
            entry.addr = addr;
            return true;
        }
    }
    return false;
}

void MeshRouter::removeUdpPeer(const std::string& ip) noexcept {
    in_addr parsed{};
    if (::inet_pton(AF_INET, ip.c_str(), &parsed) != 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : udpPeers_) {
        if (entry.active && entry.ipv4AddrNet == parsed.s_addr) {
            entry = UdpPeerEntry{};
        }
    }
}

void MeshRouter::clearUdpPeers() noexcept {
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : udpPeers_) {
        entry = UdpPeerEntry{};
    }
}

size_t MeshRouter::udpPeerCount() const noexcept {
    std::lock_guard<std::mutex> lock(linkMutex_);
    size_t count = 0;
    for (const auto& entry : udpPeers_) {
        if (entry.active) {
            ++count;
        }
    }
    return count;
}

bool MeshRouter::addRelayLink(int32_t linkId) noexcept {
    if (linkId <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : relayLinks_) {
        if (entry.active && entry.linkId == linkId) {
            return true;
        }
    }
    for (auto& entry : relayLinks_) {
        if (!entry.active) {
            entry.active = true;
            entry.linkId = linkId;
            return true;
        }
    }
    return false;
}

void MeshRouter::removeRelayLink(int32_t linkId) noexcept {
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : relayLinks_) {
        if (entry.active && entry.linkId == linkId) {
            entry = RelayLinkEntry{};
        }
    }
}

void MeshRouter::clearRelayLinks() noexcept {
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : relayLinks_) {
        entry = RelayLinkEntry{};
    }
}

size_t MeshRouter::relayLinkCount() const noexcept {
    std::lock_guard<std::mutex> lock(linkMutex_);
    size_t count = 0;
    for (const auto& entry : relayLinks_) {
        if (entry.active) {
            ++count;
        }
    }
    return count;
}

bool MeshRouter::sendAudio(uint16_t seq,
                           uint32_t timestamp,
                           const uint8_t* opus,
                           size_t opusLen) noexcept {
    if (!initialized_) {
        return false;
    }
    std::array<uint8_t, kMaxMeshPacketBytes> packet{};
    size_t len = 0;
    {
        std::lock_guard<std::mutex> lock(txCryptoMutex_);
        len = crypto_.encryptMeshAudio(seq, timestamp, defaultTtl_, opus, opusLen,
                                       packet.data(), packet.size());
    }
    if (len == 0) {
        return false;
    }
    fanOut(packet.data(), len, false, IngressKind::Udp, 0, nullptr);
    return true;
}

bool MeshRouter::sendMusic(uint16_t seq,
                           uint32_t timestamp,
                           const uint8_t* opus,
                           size_t opusLen) noexcept {
    if (!initialized_) {
        return false;
    }
    std::array<uint8_t, kMaxMeshPacketBytes> packet{};
    size_t len = 0;
    {
        std::lock_guard<std::mutex> lock(txCryptoMutex_);
        len = crypto_.encryptMeshMusic(seq, timestamp, defaultTtl_, opus, opusLen,
                                       packet.data(), packet.size());
    }
    if (len == 0) {
        return false;
    }
    fanOut(packet.data(), len, false, IngressKind::Udp, 0, nullptr);
    return true;
}

bool MeshRouter::sendKeepalive(uint16_t seq) noexcept {
    if (!initialized_) {
        return false;
    }
    std::array<uint8_t, kMeshKeepaliveTotalBytes> packet{};
    size_t len = 0;
    {
        std::lock_guard<std::mutex> lock(txCryptoMutex_);
        len = crypto_.encryptMeshKeepalive(seq, defaultTtl_, packet.data(), packet.size());
    }
    if (len == 0) {
        return false;
    }
    fanOut(packet.data(), len, false, IngressKind::Udp, 0, nullptr);
    return true;
}

bool MeshRouter::sendControl(uint16_t seq, const uint8_t* payload, size_t payloadLen) noexcept {
    if (!initialized_) {
        return false;
    }
    std::array<uint8_t, kMaxMeshPacketBytes> packet{};
    size_t len = 0;
    {
        std::lock_guard<std::mutex> lock(txCryptoMutex_);
        len = crypto_.encryptMeshControl(seq, defaultTtl_, payload, payloadLen,
                                         packet.data(), packet.size());
    }
    if (len == 0) {
        return false;
    }
    fanOut(packet.data(), len, false, IngressKind::Udp, 0, nullptr);
    return true;
}

bool MeshRouter::checkAndMarkDedup(uint16_t originNodeId, uint32_t counter) noexcept {
    if (counter == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(dedupMutex_);
    DedupState* freeSlot = nullptr;
    DedupState* lruSlot = &dedupTable_[0];
    DedupState* match = nullptr;

    for (auto& entry : dedupTable_) {
        if (entry.occupied && entry.originNodeId == originNodeId) {
            match = &entry;
            break;
        }
        if (!entry.occupied && freeSlot == nullptr) {
            freeSlot = &entry;
        }
        if (entry.lastUseSeq < lruSlot->lastUseSeq) {
            lruSlot = &entry;
        }
    }

    if (match == nullptr) {
        match = (freeSlot != nullptr) ? freeSlot : lruSlot;
        match->occupied = true;
        match->originNodeId = originNodeId;
        match->maxCounter = counter;
        match->seenMask = 1ULL;
        match->lastUseSeq = ++dedupUseSeq_;
        return true;
    }

    match->lastUseSeq = ++dedupUseSeq_;
    if (counter > match->maxCounter) {
        const uint32_t shift = counter - match->maxCounter;
        match->seenMask = (shift >= 64) ? 1ULL : ((match->seenMask << shift) | 1ULL);
        match->maxCounter = counter;
        return true;
    }

    const uint32_t diff = match->maxCounter - counter;
    if (diff >= 64) {
        return false;
    }
    const uint64_t bit = 1ULL << diff;
    if ((match->seenMask & bit) != 0ULL) {
        return false;
    }
    match->seenMask |= bit;
    return true;
}

void MeshRouter::autoRegisterUdpPeer(const sockaddr_in& srcAddr) noexcept {
    if (srcAddr.sin_family != AF_INET || srcAddr.sin_addr.s_addr == 0 || srcAddr.sin_port == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(linkMutex_);
    for (auto& entry : udpPeers_) {
        if (entry.active && entry.ipv4AddrNet == srcAddr.sin_addr.s_addr) {
            entry.portNet = srcAddr.sin_port;
            entry.addr = srcAddr;
            return;
        }
    }
    for (auto& entry : udpPeers_) {
        if (!entry.active) {
            entry.active = true;
            entry.ipv4AddrNet = srcAddr.sin_addr.s_addr;
            entry.portNet = srcAddr.sin_port;
            entry.addr = srcAddr;
            return;
        }
    }
}

void MeshRouter::fanOut(const uint8_t* data,
                        size_t len,
                        bool excludeIngress,
                        IngressKind ingressKind,
                        int32_t ingressId,
                        const sockaddr_in* excludeUdpAddr) noexcept {
    UdpSendFn udpCb;
    RelaySendFn relayCb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        udpCb = udpSendFn_;
        relayCb = relaySendFn_;
    }

    std::array<sockaddr_in, kMaxUdpPeers> udpTargets{};
    size_t udpCount = 0;
    std::array<int32_t, kMaxRelayLinks> relayTargets{};
    size_t relayCount = 0;

    {
        std::lock_guard<std::mutex> lock(linkMutex_);
        if (udpCb) {
            for (const auto& entry : udpPeers_) {
                if (!entry.active) {
                    continue;
                }
                if (excludeIngress && ingressKind == IngressKind::Udp &&
                    excludeUdpAddr != nullptr &&
                    entry.ipv4AddrNet == excludeUdpAddr->sin_addr.s_addr) {
                    continue;
                }
                udpTargets[udpCount++] = entry.addr;
            }
        }
        if (relayCb) {
            for (const auto& entry : relayLinks_) {
                if (!entry.active) {
                    continue;
                }
                if (excludeIngress && ingressKind == IngressKind::Relay &&
                    entry.linkId == ingressId) {
                    continue;
                }
                relayTargets[relayCount++] = entry.linkId;
            }
        }
    }

    for (size_t i = 0; i < udpCount; ++i) {
        udpCb(udpTargets[i], data, len);
    }
    for (size_t i = 0; i < relayCount; ++i) {
        relayCb(relayTargets[i], data, len);
    }
}

bool MeshRouter::processIncoming(IngressKind kind,
                                 int32_t ingressId,
                                 const sockaddr_in* srcUdpAddr,
                                 const uint8_t* rawPacket,
                                 size_t rawLen,
                                 DecodedPacket* outDecoded) noexcept {
    if (!initialized_ || rawPacket == nullptr || rawLen == 0 || rawLen > kMaxMeshPacketBytes) {
        return false;
    }

    MeshHeaderView hdr{};
    if (!readMeshHeader(rawPacket, rawLen, &hdr)) {
        return false;
    }
    if (hdr.originNodeId == 0 || hdr.originNodeId == localNodeId_) {
        return false;
    }

    // Decrypt and verify AEAD MAC BEFORE marking dedup / relaying so forged packets
    // cannot pollute the dedup window or trigger relay storms.
    uint8_t decType = 0;
    uint16_t decOrigin = 0;
    uint16_t decSeq = 0;
    uint32_t decTs = 0;
    uint8_t decHop = 0;
    size_t decLen = 0;
    std::array<uint8_t, kMaxOpusBytes> decPayload{};

    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(rxCryptoMutex_);
        ok = crypto_.decryptMeshPacket(rawPacket,
                                       rawLen,
                                       &decType,
                                       &decOrigin,
                                       &decSeq,
                                       &decTs,
                                       &decHop,
                                       decPayload.data(),
                                       decPayload.size(),
                                       &decLen);
    }
    if (!ok) {
        return false;
    }

    // Mark seen in dedup table for loop-free forwarding across multiple paths.
    if (!checkAndMarkDedup(hdr.originNodeId, hdr.counter)) {
        return false;
    }

    // Learn authenticated UDP peers automatically (critical for Wi-Fi Direct GO star fan-out).
    if (kind == IngressKind::Udp && srcUdpAddr != nullptr) {
        autoRegisterUdpPeer(*srcUdpAddr);
    }

    // Relay original ciphertext + MAC with only ttl - 1 and hopCount + 1 (zero re-encryption).
    if (relayEnabled_ && hdr.ttl > 1) {
        std::array<uint8_t, kMaxMeshPacketBytes> fwd{};
        std::memcpy(fwd.data(), rawPacket, rawLen);
        const uint8_t nextTtl = static_cast<uint8_t>(hdr.ttl - 1);
        const uint8_t nextHop = static_cast<uint8_t>(hdr.hopCount < 255 ? hdr.hopCount + 1 : 255);
        if (hdr.type == kPacketMeshAudio || hdr.type == kPacketMeshMusic) {
            fwd[kMeshAudioTtlOffset] = nextTtl;
            fwd[kMeshAudioHopOffset] = nextHop;
        } else {
            fwd[kMeshShortTtlOffset] = nextTtl;
            fwd[kMeshShortHopOffset] = nextHop;
        }
        fanOut(fwd.data(), rawLen, true, kind, ingressId, srcUdpAddr);
    }

    if (outDecoded != nullptr) {
        outDecoded->type = decType;
        outDecoded->originNodeId = decOrigin;
        outDecoded->seq = decSeq;
        outDecoded->timestamp = decTs;
        outDecoded->hopCount = decHop;
        outDecoded->payloadLen = decLen;
        if (decLen > 0) {
            std::memcpy(outDecoded->payload.data(), decPayload.data(), decLen);
        }
    }
    return true;
}

}  // namespace motolink
