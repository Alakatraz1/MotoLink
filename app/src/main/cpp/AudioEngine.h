#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <oboe/Oboe.h>

#include "JitterBuffer.h"
#include "LockFreeRingBuffer.h"
#include "OpusWrapper.h"
#include "Protocol.h"
#include "UdpTransport.h"
#include "VadProcessor.h"

namespace motolink {

/**
 * Full-duplex ultra-low-battery native audio engine.
 * - Oboe AAudio streams (PowerSaving mode, Shared, VoiceCommunication preset).
 * - Lock-free SPSC ring buffers isolate audio callbacks from codec & network threads.
 * - eventfd-backed RX poll(-1) sleeps with zero idle wakeups.
 * - True hardware mute stops capture stream while keeping playback/BT SCO continuously alive.
 * - Idle output stream pause is applied ONLY on non-Bluetooth routes so BT headsets never
 *   disconnect/reconnect or beep during quiet highway stretches.
 * - Optional X25519 + XChaCha20-Poly1305 E2EE in UdpTransport.
 */
class AudioEngine {
public:
    using SessionReopenedCallback = std::function<void(int32_t)>;

    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    void setSessionReopenedCallback(SessionReopenedCallback cb);

    bool start(const std::string& peerIp,
               uint16_t port,
               float vadThreshold,
               const uint8_t* localSecret = nullptr,
               const uint8_t* localPublic = nullptr,
               const uint8_t* peerPublic = nullptr,
               bool isBluetoothRoute = false);
    void stop();

    void setMuted(bool muted) noexcept;
    void setVadThreshold(float threshold) noexcept;
    void setBluetoothRoute(bool isBluetooth) noexcept;

    /**
     * Reopens Oboe input/output streams after Bluetooth route changes without dropping UDP.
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
    void rxLoop();
    void codecLoop();

    static constexpr size_t kRingCapacity = 8192;  // ~512 ms @ 16 kHz mono

    LockFreeRingBuffer<int16_t, kRingCapacity> captureRing_;
    LockFreeRingBuffer<int16_t, kRingCapacity> playbackRing_;

    VadProcessor vad_{kSampleRate};
    OpusWrapper opus_;
    UdpTransport transport_;

    std::mutex jitterMutex_;
    JitterBuffer jitterBuffer_;

    std::mutex callbackMutex_;
    SessionReopenedCallback sessionReopenedCallback_;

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
    std::atomic<int32_t> inputSessionId_{0};

    std::thread rxThread_;
    std::thread codecThread_;
};

}  // namespace motolink
