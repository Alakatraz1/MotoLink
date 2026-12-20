#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include <netinet/in.h>

#include "CryptoSession.h"
#include "Protocol.h"

namespace motolink {

/**
 * Minimal POSIX UDP socket transport with zero heap allocations on TX/RX.
 * - Uses eventfd so pollReceive(-1, ...) sleeps with zero periodic wakeups until
 *   a packet arrives or signalStop() is called.
 * - Optionally encrypts/authenticates all packets with X25519 + XChaCha20-Poly1305.
 */
class UdpTransport {
public:
    UdpTransport() = default;
    ~UdpTransport();

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    bool open(const std::string& peerIp, uint16_t port);
    /** Wakes any thread blocked in pollReceive(-1, ...) without closing fds yet. */
    void signalStop() noexcept;
    void close() noexcept;

    bool enableEncryption(const uint8_t localSecret[kCryptoKeyBytes],
                          const uint8_t localPublic[kCryptoKeyBytes],
                          const uint8_t peerPublic[kCryptoKeyBytes]) noexcept;

    bool isEncrypted() const noexcept { return encrypted_.load(std::memory_order_acquire); }
    bool isOpen() const noexcept { return sockFd_.load(std::memory_order_acquire) >= 0; }

    bool sendAudio(uint16_t seq, uint32_t timestamp, const uint8_t* payload, size_t len) noexcept;
    bool sendKeepalive(uint16_t seq) noexcept;

    /**
     * Blocks up to timeoutMs (or indefinitely if timeoutMs < 0) waiting for a UDP packet
     * or a stop signal via eventfd. Returns true for a valid AUDIO or KEEPALIVE packet.
     */
    bool pollReceive(int timeoutMs,
                     uint8_t* outType,
                     uint16_t* outSeq,
                     uint32_t* outTimestamp,
                     uint8_t* outPayload,
                     size_t maxPayload,
                     size_t* outPayloadLen) noexcept;

private:
    std::atomic<int> sockFd_{-1};
    std::atomic<int> wakeFd_{-1};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> encrypted_{false};
    CryptoSession crypto_;
    sockaddr_in peerAddr_{};
};

}  // namespace motolink
