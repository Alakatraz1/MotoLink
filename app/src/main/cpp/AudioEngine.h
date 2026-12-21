#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <oboe/Oboe.h>

#include "LockFreeRingBuffer.h"
#include "MeshTransport.h"
#include "MultiSpeakerMixer.h"
#include "MusicMixer.h"
#include "OpusWrapper.h"
#include "Protocol.h"
#include "VadProcessor.h"

namespace motolink {

/**
 * Full-duplex ultra-low-battery native mesh audio engine.
 * - Oboe AAudio streams (PowerSaving mode, Shared, VoiceCommunication preset).
 * - Lock-free SPSC ring buffers isolate audio callbacks from codec & network threads.
 * - eventfd-backed RX poll(-1) handles BOTH UDP and BLE L2CAP relay packets with zero idle wakeups.
 * - MultiSpeakerMixer decodes and saturating-mixes up to 4 concurrent talkers.
 * - True hardware mute stops capture stream while keeping playback/BT SCO continuously alive.
 * - Idle output stream pause is applied ONLY on non-Bluetooth routes so BT headsets never
 *   disconnect/reconnect or beep during quiet highway stretches.
 */
class AudioEngine {
public:
    using SessionReopenedCallback = std::function<void(int32_t)>;
    using RelayTxCallback = std::function<void(int32_t, const uint8_t*, size_t)>;
    using ControlPacketCallback =
        std::function<void(uint16_t, uint8_t, const uint8_t*, size_t)>;
    using MusicStateCallback = std::function<void(bool)>;
    using RemoteVoiceCallback = std::function<void(bool)>;

    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    void setSessionReopenedCallback(SessionReopenedCallback cb);
    void setRelayTxCallback(RelayTxCallback cb);
    void setControlPacketCallback(ControlPacketCallback cb);
    void setMusicStateCallback(MusicStateCallback cb);
    void setRemoteVoiceCallback(RemoteVoiceCallback cb);

    bool startGroup(uint16_t bindPort,
                    float vadThreshold,
                    const uint8_t groupMasterKey[kCryptoKeyBytes],
                    uint16_t localNodeId,
                    bool relayEnabled,
                    uint8_t defaultTtl,
                    bool isBluetoothRoute);
    void stop();

    void setMuted(bool muted) noexcept;
    void setVadThreshold(float threshold) noexcept;
    void setBluetoothRoute(bool isBluetooth) noexcept;

    void setMusicShareActive(bool active) noexcept;
    void setMusicListenEnabled(bool enabled) noexcept;
    void pushMusicPcm(const int16_t* pcm, size_t samples) noexcept;

    bool addUdpPeer(const std::string& ip, uint16_t port) noexcept;
    void removeUdpPeer(const std::string& ip) noexcept;
    void clearUdpPeers() noexcept;

    bool addRelayLink(int32_t linkId) noexcept;
    void removeRelayLink(int32_t linkId) noexcept;
    void injectRelayPacket(int32_t linkId, const uint8_t* data, size_t len) noexcept;

    bool sendControlPacket(const uint8_t* data, size_t len) noexcept;

    /**
     * Reopens Oboe input/output streams after Bluetooth route changes without dropping mesh links.
     * Returns the new input audio session ID (> 0) for attaching hardware NS/AEC, or 0 on error.
     */
    int32_t restartStreams();

    int32_t getInputSessionId() const noexcept {
        return inputSessionId_.load(std::memory_order_acquire);
    }

    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    class InputCallback final : public oboe::AudioStreamDataCallback {
    public:
        explicit InputCallback(AudioEngine& engine) : engine_(engine) {}
        oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream,
                                              void* audioData,
                                              int32_t numFrames) override;

    private:
        AudioEngine& engine_;
    };

    class OutputCallback final : public oboe::AudioStreamDataCallback {
    public:
        explicit OutputCallback(AudioEngine& engine) : engine_(engine) {}
        oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream,
                                              void* audioData,
                                              int32_t numFrames) override;

    private:
        AudioEngine& engine_;
    };

    class StreamErrorCallback final : public oboe::AudioStreamErrorCallback {
    public:
        explicit StreamErrorCallback(AudioEngine& engine) : engine_(engine) {}
        void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;

    private:
        AudioEngine& engine_;
    };

    bool openStreamsLocked();
    void closeStreamsLocked();
    void stopLocked();
    void rxLoop();
    void codecLoop();

    static constexpr size_t kRingCapacity = 8192;  // ~512 ms @ 16 kHz mono

    std::mutex lifecycleMutex_;
    LockFreeRingBuffer<int16_t, kRingCapacity> captureRing_;
    LockFreeRingBuffer<int16_t, kRingCapacity> playbackRing_;
    LockFreeRingBuffer<int16_t, kRingCapacity> musicTxRing_;

    VadProcessor vad_{kSampleRate};
    OpusWrapper opus_;
    OpusWrapper musicOpus_;
    MultiSpeakerMixer mixer_;
    MusicMixer musicMixer_;
    MeshTransport meshTransport_;

    std::mutex callbackMutex_;
    SessionReopenedCallback sessionReopenedCallback_;
    RelayTxCallback relayTxCallback_;
    ControlPacketCallback controlPacketCallback_;
    MusicStateCallback musicStateCallback_;
    RemoteVoiceCallback remoteVoiceCallback_;

    std::mutex streamMutex_;
    std::shared_ptr<oboe::AudioStream> inputStream_;
    std::shared_ptr<oboe::AudioStream> outputStream_;
    InputCallback inputCallback_;
    OutputCallback outputCallback_;
    StreamErrorCallback errorCallback_;

    std::atomic<bool> running_{false};
    std::atomic<bool> muted_{false};
    std::atomic<bool> muteChanged_{false};
    std::atomic<bool> isBluetoothRoute_{false};
    std::atomic<bool> outputWakeRequested_{false};
    std::atomic<bool> needsStreamRestart_{false};
    std::atomic<bool> musicShareActive_{false};
    std::atomic<bool> musicListenEnabled_{true};
    std::atomic<bool> musicReceivingReported_{false};
    std::atomic<bool> remoteVoiceReported_{false};
    std::atomic<int64_t> lastMusicRxMs_{0};
    std::atomic<int32_t> inputSessionId_{0};
    std::atomic<uint32_t> ctrlSeq_{0};

    std::thread rxThread_;
    std::thread codecThread_;
};

}  // namespace motolink
