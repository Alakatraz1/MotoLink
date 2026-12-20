#include "MeshTransport.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace motolink {

MeshTransport::~MeshTransport() {
    close();
}

void MeshTransport::setRelaySendCallback(MeshRouter::RelaySendFn relaySend) {
    MeshRouter::RelaySendFn copy;
    {
        std::lock_guard<std::mutex> lock(relayCbMutex_);
        relaySendFn_ = std::move(relaySend);
        copy = relaySendFn_;
    }
    router_.setSendCallbacks(
        [this](const sockaddr_in& dst, const uint8_t* data, size_t len) {
            sendUdpRaw(dst, data, len);
        },
        std::move(copy));
}

bool MeshTransport::open(uint16_t bindPort,
                         const uint8_t groupMasterKey[kCryptoKeyBytes],
                         uint16_t localNodeId,
                         bool relayEnabled,
                         uint8_t defaultTtl) {
    close();
    stopping_.store(false, std::memory_order_release);

    if (!router_.init(groupMasterKey, localNodeId, relayEnabled, defaultTtl)) {
        return false;
    }

    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        router_.reset();
        return false;
    }

    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    // Expedited Forwarding DSCP (0xB8) for VoIP Wi-Fi WMM priority without high-perf locks.
    const int dscpEf = 0xB8;
    ::setsockopt(fd, IPPROTO_IP, IP_TOS, &dscpEf, sizeof(dscpEf));

    sockaddr_in localAddr{};
    localAddr.sin_family = AF_INET;
    localAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    localAddr.sin_port = htons(bindPort);

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&localAddr), sizeof(localAddr)) != 0) {
        ::close(fd);
        router_.reset();
        return false;
    }

    const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) {
        ::close(fd);
        router_.reset();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(relayRxMutex_);
        relayRxHead_ = 0;
        relayRxTail_ = 0;
        relayRxCount_ = 0;
    }

    MeshRouter::RelaySendFn relayCopy;
    {
        std::lock_guard<std::mutex> lock(relayCbMutex_);
        relayCopy = relaySendFn_;
    }
    router_.setSendCallbacks(
        [this](const sockaddr_in& dst, const uint8_t* data, size_t len) {
            sendUdpRaw(dst, data, len);
        },
        std::move(relayCopy));
    sockFd_.store(fd, std::memory_order_release);
    wakeFd_.store(efd, std::memory_order_release);
    return true;
}

void MeshTransport::signalStop() noexcept {
    stopping_.store(true, std::memory_order_release);
    wakePoll();
}

void MeshTransport::close() noexcept {
    signalStop();
    const int fd = sockFd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) {
        ::close(fd);
    }
    const int efd = wakeFd_.exchange(-1, std::memory_order_acq_rel);
    if (efd >= 0) {
        ::close(efd);
    }
    {
        std::lock_guard<std::mutex> lock(relayRxMutex_);
        relayRxHead_ = 0;
        relayRxTail_ = 0;
        relayRxCount_ = 0;
    }
    router_.reset();
}

void MeshTransport::sendUdpRaw(const sockaddr_in& dst,
                               const uint8_t* data,
                               size_t len) noexcept {
    const int fd = sockFd_.load(std::memory_order_acquire);
    if (fd < 0 || data == nullptr || len == 0) {
        return;
    }
    ::sendto(fd, data, len, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
}

void MeshTransport::wakePoll() noexcept {
    const int efd = wakeFd_.load(std::memory_order_acquire);
    if (efd >= 0) {
        const uint64_t val = 1;
        const ssize_t ignored = ::write(efd, &val, sizeof(val));
        (void)ignored;
    }
}

void MeshTransport::drainWakeFd() noexcept {
    const int efd = wakeFd_.load(std::memory_order_acquire);
    if (efd >= 0) {
        uint64_t val = 0;
        while (::read(efd, &val, sizeof(val)) > 0) {
        }
    }
}

void MeshTransport::injectRelayPacket(int32_t linkId,
                                      const uint8_t* data,
                                      size_t len) noexcept {
    if (linkId <= 0 || data == nullptr || len == 0 || len > kMaxMeshPacketBytes) {
        return;
    }
    if (stopping_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(relayRxMutex_);
        if (relayRxCount_ == kRelayRxQueueSize) {
            // Drop oldest packet to keep real-time voice latency bounded
            relayRxHead_ = (relayRxHead_ + 1) % kRelayRxQueueSize;
            --relayRxCount_;
        }
        auto& slot = relayRxQueue_[relayRxTail_];
        slot.linkId = linkId;
        slot.len = len;
        std::memcpy(slot.data.data(), data, len);
        relayRxTail_ = (relayRxTail_ + 1) % kRelayRxQueueSize;
        ++relayRxCount_;
    }
    wakePoll();
}

bool MeshTransport::popRelayRx(RelayRxSlot* outSlot) noexcept {
    std::lock_guard<std::mutex> lock(relayRxMutex_);
    if (relayRxCount_ == 0) {
        return false;
    }
    *outSlot = relayRxQueue_[relayRxHead_];
    relayRxHead_ = (relayRxHead_ + 1) % kRelayRxQueueSize;
    --relayRxCount_;
    return true;
}

bool MeshTransport::pollReceive(int timeoutMs, MeshRouter::DecodedPacket* outDecoded) noexcept {
    RelayRxSlot relaySlot{};
    std::array<uint8_t, kMaxMeshPacketBytes> udpBuf{};

    while (!stopping_.load(std::memory_order_acquire)) {
        // 1. Drain any pending relay packets first
        while (popRelayRx(&relaySlot)) {
            if (router_.processIncoming(MeshRouter::IngressKind::Relay,
                                        relaySlot.linkId,
                                        nullptr,
                                        relaySlot.data.data(),
                                        relaySlot.len,
                                        outDecoded)) {
                return true;
            }
        }

        // 2. Drain any ready UDP packet
        const int fd = sockFd_.load(std::memory_order_acquire);
        const int efd = wakeFd_.load(std::memory_order_acquire);
        if (fd < 0 || efd < 0) {
            return false;
        }

        sockaddr_in srcAddr{};
        socklen_t srcLen = sizeof(srcAddr);
        const ssize_t n = ::recvfrom(fd,
                                     udpBuf.data(),
                                     udpBuf.size(),
                                     MSG_DONTWAIT,
                                     reinterpret_cast<sockaddr*>(&srcAddr),
                                     &srcLen);
        if (n > 0) {
            if (router_.processIncoming(MeshRouter::IngressKind::Udp,
                                        0,
                                        &srcAddr,
                                        udpBuf.data(),
                                        static_cast<size_t>(n),
                                        outDecoded)) {
                return true;
            }
            continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return false;
        }

        // 3. Sleep cleanly until UDP packet, relay injection, or signalStop()
        struct pollfd fds[2]{};
        fds[0].fd = fd;
        fds[0].events = POLLIN;
        fds[1].fd = efd;
        fds[1].events = POLLIN;

        const int ready = ::poll(fds, 2, timeoutMs);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (ready == 0) {
            return false;
        }
        if ((fds[1].revents & POLLIN) != 0) {
            drainWakeFd();
            if (stopping_.load(std::memory_order_acquire)) {
                return false;
            }
        }
    }
    return false;
}

}  // namespace motolink
