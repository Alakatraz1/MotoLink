#include "UdpTransport.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace motolink {

UdpTransport::~UdpTransport() {
    close();
}

bool UdpTransport::open(const std::string& peerIp, uint16_t port) {
    close();

    std::memset(&peerAddr_, 0, sizeof(peerAddr_));
    peerAddr_.sin_family = AF_INET;
    peerAddr_.sin_port = htons(port);
    if (inet_pton(AF_INET, peerIp.c_str(), &peerAddr_.sin_addr) != 1) {
        return false;
    }

    const int wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd < 0) {
        return false;
    }

    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ::close(wakeFd);
        return false;
    }

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    // Hint Wi-Fi WMM Voice Access Category (DSCP EF) without holding high-perf Wi-Fi locks
    int tos = 0xB8;
    ::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

    // Modest socket buffers (16 KB) keep memory lean and prevent bufferbloat
    int bufSize = 16384;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSize, sizeof(bufSize));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));

    sockaddr_in localAddr{};
    localAddr.sin_family = AF_INET;
    localAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    localAddr.sin_port = htons(port);

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&localAddr), sizeof(localAddr)) < 0) {
        ::close(fd);
        ::close(wakeFd);
        return false;
    }

    stopping_.store(false, std::memory_order_release);
    encrypted_.store(false, std::memory_order_release);
    wakeFd_.store(wakeFd, std::memory_order_release);
    sockFd_.store(fd, std::memory_order_release);
    return true;
}

void UdpTransport::signalStop() noexcept {
    stopping_.store(true, std::memory_order_release);
    const int wakeFd = wakeFd_.load(std::memory_order_acquire);
    if (wakeFd >= 0) {
        const uint64_t one = 1;
        ssize_t ret;
        do {
            ret = ::write(wakeFd, &one, sizeof(one));
        } while (ret < 0 && errno == EINTR);
    }
}

void UdpTransport::close() noexcept {
    signalStop();

    const int fd = sockFd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
    }

    const int wakeFd = wakeFd_.exchange(-1, std::memory_order_acq_rel);
    if (wakeFd >= 0) {
        ::close(wakeFd);
    }

    encrypted_.store(false, std::memory_order_release);
    crypto_.reset();
}

bool UdpTransport::enableEncryption(const uint8_t localSecret[kCryptoKeyBytes],
                                    const uint8_t localPublic[kCryptoKeyBytes],
                                    const uint8_t peerPublic[kCryptoKeyBytes]) noexcept {
    if (!crypto_.init(localSecret, localPublic, peerPublic)) {
        encrypted_.store(false, std::memory_order_release);
        return false;
    }
    encrypted_.store(true, std::memory_order_release);
    return true;
}

bool UdpTransport::sendAudio(uint16_t seq,
                             uint32_t timestamp,
                             const uint8_t* payload,
                             size_t len) noexcept {
    const int fd = sockFd_.load(std::memory_order_acquire);
    if (fd < 0 || payload == nullptr || len == 0 || len > kMaxOpusBytes) {
        return false;
    }

    uint8_t packet[kMaxPacketBytes];
    size_t totalLen = 0;

    if (encrypted_.load(std::memory_order_acquire)) {
        totalLen = crypto_.encryptAudio(seq, timestamp, payload, len, packet, sizeof(packet));
        if (totalLen == 0) {
            return false;
        }
    } else {
        const size_t headerLen = encodeAudioHeader(packet, seq, timestamp);
        std::memcpy(packet + headerLen, payload, len);
        totalLen = headerLen + len;
    }

    const ssize_t sent = ::sendto(
        fd,
        packet,
        totalLen,
        MSG_NOSIGNAL,
        reinterpret_cast<const sockaddr*>(&peerAddr_),
        sizeof(peerAddr_));
    return sent == static_cast<ssize_t>(totalLen);
}

bool UdpTransport::sendKeepalive(uint16_t seq) noexcept {
    const int fd = sockFd_.load(std::memory_order_acquire);
    if (fd < 0) {
        return false;
    }

    uint8_t packet[kEncKeepaliveBytes];
    size_t totalLen = 0;

    if (encrypted_.load(std::memory_order_acquire)) {
        totalLen = crypto_.encryptKeepalive(seq, packet, sizeof(packet));
        if (totalLen == 0) {
            return false;
        }
    } else {
        totalLen = encodeKeepalivePacket(packet, seq);
    }

    const ssize_t sent = ::sendto(
        fd,
        packet,
        totalLen,
        MSG_NOSIGNAL,
        reinterpret_cast<const sockaddr*>(&peerAddr_),
        sizeof(peerAddr_));
    return sent == static_cast<ssize_t>(totalLen);
}

bool UdpTransport::pollReceive(int timeoutMs,
                               uint8_t* outType,
                               uint16_t* outSeq,
                               uint32_t* outTimestamp,
                               uint8_t* outPayload,
                               size_t maxPayload,
                               size_t* outPayloadLen) noexcept {
    if (stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    const int fd = sockFd_.load(std::memory_order_acquire);
    const int wakeFd = wakeFd_.load(std::memory_order_acquire);
    if (fd < 0) {
        return false;
    }

    pollfd pfds[2]{};
    nfds_t nfds = 1;
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;

    if (wakeFd >= 0) {
        pfds[1].fd = wakeFd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        nfds = 2;
    }

    const int pollRet = ::poll(pfds, nfds, timeoutMs);
    if (pollRet <= 0) {
        return false;
    }
    if ((nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)) != 0) ||
        stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    if ((pfds[0].revents & POLLIN) == 0) {
        return false;
    }

    uint8_t rxBuf[kMaxPacketBytes];
    sockaddr_in srcAddr{};
    socklen_t srcLen = sizeof(srcAddr);
    const ssize_t n = ::recvfrom(
        fd, rxBuf, sizeof(rxBuf), 0, reinterpret_cast<sockaddr*>(&srcAddr), &srcLen);

    if (n <= 0) {
        return false;
    }

    // Ignore packets from unexpected hosts on a shared hotspot LAN
    if (srcAddr.sin_addr.s_addr != peerAddr_.sin_addr.s_addr) {
        return false;
    }

    if (encrypted_.load(std::memory_order_acquire)) {
        // Strictly reject plaintext or tampered/replayed packets when E2EE is enabled
        return crypto_.decryptPacket(rxBuf,
                                     static_cast<size_t>(n),
                                     outType,
                                     outSeq,
                                     outTimestamp,
                                     outPayload,
                                     maxPayload,
                                     outPayloadLen);
    }

    if (n < static_cast<ssize_t>(kKeepaliveBytes)) {
        return false;
    }

    const uint8_t type = rxBuf[0];
    const uint16_t seq = readU16BE(rxBuf + 1);

    if (type == kPacketKeepalive) {
        if (outType != nullptr) *outType = type;
        if (outSeq != nullptr) *outSeq = seq;
        if (outTimestamp != nullptr) *outTimestamp = 0;
        if (outPayloadLen != nullptr) *outPayloadLen = 0;
        return true;
    }

    if (type == kPacketAudio && n > static_cast<ssize_t>(kAudioHeaderBytes)) {
        const uint32_t ts = readU32BE(rxBuf + 3);
        const size_t payloadLen = static_cast<size_t>(n) - kAudioHeaderBytes;
        if (payloadLen > maxPayload || outPayload == nullptr) {
            return false;
        }
        if (outType != nullptr) *outType = type;
        if (outSeq != nullptr) *outSeq = seq;
        if (outTimestamp != nullptr) *outTimestamp = ts;
        std::memcpy(outPayload, rxBuf + kAudioHeaderBytes, payloadLen);
        if (outPayloadLen != nullptr) *outPayloadLen = payloadLen;
        return true;
    }

    return false;
}

}  // namespace motolink
