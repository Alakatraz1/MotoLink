#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include "MeshRouter.h"
#include "Protocol.h"

namespace motolink {

/**
 * POSIX non-blocking UDP socket + eventfd zero-wakeup transport backing MeshRouter.
 * Combines direct Wi-Fi Direct / LAN UDP peers and injected BLE L2CAP relay frames
 * in a single poll(-1) loop with zero periodic wakeups.
 */
class MeshTransport {
public:
    MeshTransport() = default;
    ~MeshTransport();

    MeshTransport(const MeshTransport&) = delete;
    MeshTransport& operator=(const MeshTransport&) = delete;

    void setRelaySendCallback(MeshRouter::RelaySendFn relaySend);

    bool open(uint16_t bindPort,
              const uint8_t groupMasterKey[kCryptoKeyBytes],
              uint16_t localNodeId,
              bool relayEnabled,
              uint8_t defaultTtl);
    void signalStop() noexcept;
    void close() noexcept;

    bool isOpen() const noexcept { return sockFd_.load(std::memory_order_acquire) >= 0; }

    bool addUdpPeer(const std::string& ip, uint16_t port) noexcept {
        return router_.addUdpPeer(ip, port);
    }
    void removeUdpPeer(const std::string& ip) noexcept { router_.removeUdpPeer(ip); }
    void clearUdpPeers() noexcept { router_.clearUdpPeers(); }

    bool addRelayLink(int32_t linkId) noexcept { return router_.addRelayLink(linkId); }
    void removeRelayLink(int32_t linkId) noexcept { router_.removeRelayLink(linkId); }
    void clearRelayLinks() noexcept { router_.clearRelayLinks(); }

    /** Thread-safe injection of a raw framed mesh packet received over a BLE L2CAP relay link. */
    void injectRelayPacket(int32_t linkId, const uint8_t* data, size_t len) noexcept;

    bool sendAudio(uint16_t seq, uint32_t timestamp, const uint8_t* opus, size_t len) noexcept {
        return router_.sendAudio(seq, timestamp, opus, len);
    }
    bool sendMusic(uint16_t seq, uint32_t timestamp, const uint8_t* opus, size_t len) noexcept {
        return router_.sendMusic(seq, timestamp, opus, len);
    }
    bool sendKeepalive(uint16_t seq) noexcept { return router_.sendKeepalive(seq); }
    bool sendControl(uint16_t seq, const uint8_t* payload, size_t len) noexcept {
        return router_.sendControl(seq, payload, len);
    }

    /**
     * Blocks up to timeoutMs (or indefinitely when timeoutMs < 0) until a valid
     * authenticated mesh packet arrives via UDP or relay queue, or signalStop() is called.
     */
    bool pollReceive(int timeoutMs, MeshRouter::DecodedPacket* outDecoded) noexcept;

private:
    struct RelayRxSlot {
        int32_t linkId{0};
        size_t len{0};
        std::array<uint8_t, kMaxMeshPacketBytes> data{};
    };

    static constexpr size_t kRelayRxQueueSize = 32;

    void sendUdpRaw(const sockaddr_in& dst, const uint8_t* data, size_t len) noexcept;
    void wakePoll() noexcept;
    void drainWakeFd() noexcept;
    bool popRelayRx(RelayRxSlot* outSlot) noexcept;

    std::atomic<int> sockFd_{-1};
    std::atomic<int> wakeFd_{-1};
    std::atomic<bool> stopping_{false};

    MeshRouter router_;
    std::mutex relayCbMutex_;
    MeshRouter::RelaySendFn relaySendFn_;

    std::mutex relayRxMutex_;
    std::array<RelayRxSlot, kRelayRxQueueSize> relayRxQueue_{};
    size_t relayRxHead_{0};
    size_t relayRxTail_{0};
    size_t relayRxCount_{0};
};

}  // namespace motolink
