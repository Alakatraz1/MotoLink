#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include <netinet/in.h>

namespace motolink {

/**
 * Minimal POSIX UDP socket transport with zero heap allocations on TX/RX.
 * Sends 60 ms Opus audio packets with a 7-byte header and 4-byte keepalives when idle.
 */
class UdpTransport {
public:
    UdpTransport() = default;
    ~UdpTransport();

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    bool open(const std::string& peerIp, uint16_t port);
    void close() noexcept;

    bool isOpen() const noexcept { return sockFd_.load(std::memory_order_acquire) >= 0; }

    bool sendAudio(uint16_t seq, uint32_t timestamp, const uint8_t* payload, size_t len) noexcept;
    bool sendKeepalive(uint16_t seq) noexcept;

    /**
     * Blocks up to timeoutMs waiting for a UDP packet via poll().
     * Returns true when a valid MotoLink packet (AUDIO or KEEPALIVE) was received.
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
    sockaddr_in peerAddr_{};
};

}  // namespace motolink
