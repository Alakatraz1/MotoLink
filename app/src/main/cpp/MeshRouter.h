#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include <netinet/in.h>

#include "GroupCrypto.h"
#include "Protocol.h"

namespace motolink {

/**
 * Pure C++20 multi-hop mesh packet router (zero Android/Oboe dependencies, host-testable).
 *
 * - Authenticates every incoming packet against GroupCrypto before relaying so attackers
 *   cannot trigger relay storms.
 * - Forwards authenticated packets across UDP peers and BLE relay links with zero
 *   re-encryption (only ttl - 1 and hopCount + 1 are mutated).
 * - Per-origin (originNodeId, counter) 64-packet sliding dedup window breaks all loops.
 */
class MeshRouter {
public:
    enum class IngressKind {
        Udp,
        Relay
    };

    struct DecodedPacket {
        uint8_t type{0};
        uint16_t originNodeId{0};
        uint16_t seq{0};
        uint32_t timestamp{0};
        uint8_t hopCount{0};
        size_t payloadLen{0};
        std::array<uint8_t, kMaxOpusBytes> payload{};
    };

    using UdpSendFn = std::function<void(const sockaddr_in& dst, const uint8_t* data, size_t len)>;
    using RelaySendFn = std::function<void(int32_t linkId, const uint8_t* data, size_t len)>;

    MeshRouter() = default;
    ~MeshRouter();

    MeshRouter(const MeshRouter&) = delete;
    MeshRouter& operator=(const MeshRouter&) = delete;

    void setSendCallbacks(UdpSendFn udpSend, RelaySendFn relaySend);

    bool init(const uint8_t groupMasterKey[kCryptoKeyBytes],
              uint16_t localNodeId,
              bool relayEnabled,
              uint8_t defaultTtl) noexcept;
    void reset() noexcept;

    bool isInitialized() const noexcept { return initialized_; }
    uint16_t localNodeId() const noexcept { return localNodeId_; }

    bool addUdpPeer(const std::string& ip, uint16_t port) noexcept;
    void removeUdpPeer(const std::string& ip) noexcept;
    void clearUdpPeers() noexcept;
    size_t udpPeerCount() const noexcept;

    bool addRelayLink(int32_t linkId) noexcept;
    void removeRelayLink(int32_t linkId) noexcept;
    void clearRelayLinks() noexcept;
    size_t relayLinkCount() const noexcept;

    bool sendAudio(uint16_t seq,
                   uint32_t timestamp,
                   const uint8_t* opus,
                   size_t opusLen) noexcept;
    bool sendMusic(uint16_t seq,
                   uint32_t timestamp,
                   const uint8_t* opus,
                   size_t opusLen) noexcept;
    bool sendKeepalive(uint16_t seq) noexcept;
    bool sendControl(uint16_t seq, const uint8_t* payload, size_t payloadLen) noexcept;

    /**
     * Authenticates, deduplicates, auto-registers authenticated UDP peers, relays if
     * ttl > 1 and relayEnabled_, and fills outDecoded on success.
     */
    bool processIncoming(IngressKind kind,
                         int32_t ingressId,
                         const sockaddr_in* srcUdpAddr,
                         const uint8_t* rawPacket,
                         size_t rawLen,
                         DecodedPacket* outDecoded) noexcept;

private:
    struct DedupState {
        bool occupied{false};
        uint16_t originNodeId{0};
        uint32_t maxCounter{0};
        uint64_t seenMask{0};
        uint64_t lastUseSeq{0};
    };

    struct UdpPeerEntry {
        bool active{false};
        uint32_t ipv4AddrNet{0};
        uint16_t portNet{0};
        sockaddr_in addr{};
    };

    struct RelayLinkEntry {
        bool active{false};
        int32_t linkId{0};
    };

    bool checkAndMarkDedup(uint16_t originNodeId, uint32_t counter) noexcept;
    void autoRegisterUdpPeer(const sockaddr_in& srcAddr) noexcept;
    void fanOut(const uint8_t* data,
                size_t len,
                bool excludeIngress,
                IngressKind ingressKind,
                int32_t ingressId,
                const sockaddr_in* excludeUdpAddr) noexcept;

    bool initialized_{false};
    uint16_t localNodeId_{0};
    bool relayEnabled_{true};
    uint8_t defaultTtl_{kDefaultGroupTtl};

    GroupCrypto crypto_;

    std::mutex dedupMutex_;
    std::array<DedupState, kMaxMeshPeers> dedupTable_{};
    uint64_t dedupUseSeq_{0};

    mutable std::mutex linkMutex_;
    std::array<UdpPeerEntry, kMaxUdpPeers> udpPeers_{};
    std::array<RelayLinkEntry, kMaxRelayLinks> relayLinks_{};

    std::mutex cbMutex_;
    UdpSendFn udpSendFn_;
    RelaySendFn relaySendFn_;

    std::mutex txCryptoMutex_;
    std::mutex rxCryptoMutex_;
};

}  // namespace motolink
