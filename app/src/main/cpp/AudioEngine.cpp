#include "AudioEngine.h"

#include <android/log.h>
#include <array>
#include <chrono>
#include <cstring>

namespace motolink {

namespace {
constexpr const char* kTag = "MotoLinkEngine";
constexpr size_t kMaxPlaybackBacklogSamples = kFrameSamples * 4;  // 240 ms cap
constexpr int kIdleOutputPauseFrames = 100;                       // ~6 seconds of silence
}  // namespace

oboe::DataCallbackResult AudioEngine::InputCallback::onAudioReady(
    oboe::AudioStream* /*stream*/, void* audioData, int32_t numFrames) {
    if (audioData != nullptr && numFrames > 0) {
        engine_.captureRing_.write(static_cast<const int16_t*>(audioData),
                                   static_cast<size_t>(numFrames));
    }
    return oboe::DataCallbackResult::Continue;
}

oboe::DataCallbackResult AudioEngine::OutputCallback::onAudioReady(
    oboe::AudioStream* /*stream*/, void* audioData, int32_t numFrames) {
    if (audioData == nullptr || numFrames <= 0) {
        return oboe::DataCallbackResult::Continue;
    }

    auto* out = static_cast<int16_t*>(audioData);
    const auto requested = static_cast<size_t>(numFrames);
    const size_t readCount = engine_.playbackRing_.read(out, requested);
    if (readCount < requested) {
        std::memset(out + readCount, 0, (requested - readCount) * sizeof(int16_t));
    }
    return oboe::DataCallbackResult::Continue;
}

void AudioEngine::StreamErrorCallback::onErrorAfterClose(
    oboe::AudioStream* /*stream*/, oboe::Result error) {
    __android_log_print(ANDROID_LOG_WARN,
                        kTag,
                        "Oboe stream closed with error: %s — scheduling reopen",
                        oboe::convertToText(error));
    if (engine_.running_.load(std::memory_order_acquire)) {
        engine_.needsStreamRestart_.store(true, std::memory_order_release);
    }
}

AudioEngine::AudioEngine()
    : inputCallback_(*this), outputCallback_(*this), errorCallback_(*this) {}

AudioEngine::~AudioEngine() {
    stop();
}

void AudioEngine::setSessionReopenedCallback(SessionReopenedCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    sessionReopenedCallback_ = std::move(cb);
}

bool AudioEngine::start(const std::string& peerIp,
                        uint16_t port,
                        float vadThreshold,
                        const uint8_t* localSecret,
                        const uint8_t* localPublic,
                        const uint8_t* peerPublic,
                        bool isBluetoothRoute) {
    stop();

    vad_.reset();
    vad_.setThreshold(vadThreshold);
    captureRing_.clear();
    playbackRing_.clear();
    {
        std::lock_guard<std::mutex> lock(jitterMutex_);
        jitterBuffer_.reset();
    }

    isBluetoothRoute_.store(isBluetoothRoute, std::memory_order_release);
    muteChanged_.store(false, std::memory_order_release);
    outputWakeRequested_.store(false, std::memory_order_release);

    if (!opus_.init(kSampleRate, kChannels, kOpusBitrate)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize Opus codec");
        return false;
    }

    if (!transport_.open(peerIp, port)) {
        __android_log_print(ANDROID_LOG_ERROR,
                            kTag,
                            "Failed to open UDP transport to %s:%u",
                            peerIp.c_str(),
                            static_cast<unsigned>(port));
        opus_.release();
        return false;
    }

    if (localSecret != nullptr && localPublic != nullptr && peerPublic != nullptr) {
        if (!transport_.enableEncryption(localSecret, localPublic, peerPublic)) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize E2EE session");
            transport_.close();
            opus_.release();
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lock(streamMutex_);
        if (!openStreamsLocked()) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to open Oboe audio streams");
            closeStreamsLocked();
            transport_.close();
            opus_.release();
            return false;
        }
    }

    needsStreamRestart_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    rxThread_ = std::thread(&AudioEngine::rxLoop, this);
    codecThread_ = std::thread(&AudioEngine::codecLoop, this);

    __android_log_print(ANDROID_LOG_INFO,
                        kTag,
                        "Engine started -> %s:%u (session=%d, vad=%.4f, e2ee=%d, bt=%d)",
                        peerIp.c_str(),
                        static_cast<unsigned>(port),
                        inputSessionId_.load(std::memory_order_relaxed),
                        vadThreshold,
                        transport_.isEncrypted() ? 1 : 0,
                        isBluetoothRoute ? 1 : 0);
    return true;
}

void AudioEngine::stop() {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    // Wake pollReceive(-1) cleanly BEFORE joining rxThread_ to avoid fd-reuse races.
    transport_.signalStop();

    if (rxThread_.joinable()) {
        rxThread_.join();
    }
    if (codecThread_.joinable()) {
        codecThread_.join();
    }

    transport_.close();

    {
        std::lock_guard<std::mutex> lock(streamMutex_);
        closeStreamsLocked();
    }

    opus_.release();
    captureRing_.clear();
    playbackRing_.clear();
    inputSessionId_.store(0, std::memory_order_release);
    needsStreamRestart_.store(false, std::memory_order_release);
    muteChanged_.store(false, std::memory_order_release);
    outputWakeRequested_.store(false, std::memory_order_release);

    if (wasRunning) {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Engine stopped cleanly");
    }
}

void AudioEngine::setMuted(bool muted) noexcept {
    const bool prev = muted_.exchange(muted, std::memory_order_acq_rel);
    if (prev != muted) {
        muteChanged_.store(true, std::memory_order_release);
    }
}

void AudioEngine::setVadThreshold(float threshold) noexcept {
    vad_.setThreshold(threshold);
}

void AudioEngine::setBluetoothRoute(bool isBluetooth) noexcept {
    isBluetoothRoute_.store(isBluetooth, std::memory_order_release);
    if (isBluetooth) {
        outputWakeRequested_.store(true, std::memory_order_release);
    }
}

int32_t AudioEngine::restartStreams() {
    if (!running_.load(std::memory_order_acquire)) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(streamMutex_);
    closeStreamsLocked();
    captureRing_.clear();
    playbackRing_.clear();
    if (!openStreamsLocked()) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to reopen Oboe streams");
        return 0;
    }
    needsStreamRestart_.store(false, std::memory_order_release);
    muteChanged_.store(false, std::memory_order_release);
    const int32_t sessionId = inputSessionId_.load(std::memory_order_acquire);
    __android_log_print(ANDROID_LOG_INFO, kTag, "Oboe streams reopened (session=%d)", sessionId);
    return sessionId;
}

bool AudioEngine::openStreamsLocked() {
    auto openInput = [&](oboe::PerformanceMode perfMode) -> oboe::Result {
        oboe::AudioStreamBuilder builder;
        builder.setDirection(oboe::Direction::Input)
            ->setPerformanceMode(perfMode)
            ->setSharingMode(oboe::SharingMode::Shared)
            ->setFormat(oboe::AudioFormat::I16)
            ->setChannelCount(oboe::ChannelCount::Mono)
            ->setSampleRate(kSampleRate)
            ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
            ->setInputPreset(oboe::InputPreset::VoiceCommunication)
            ->setSessionId(oboe::SessionId::Allocate)
            ->setAudioApi(oboe::AudioApi::AAudio)
            ->setDataCallback(&inputCallback_)
            ->setErrorCallback(&errorCallback_);
        return builder.openStream(inputStream_);
    };

    auto openOutput = [&](oboe::PerformanceMode perfMode) -> oboe::Result {
        oboe::AudioStreamBuilder builder;
        builder.setDirection(oboe::Direction::Output)
            ->setPerformanceMode(perfMode)
            ->setSharingMode(oboe::SharingMode::Shared)
            ->setFormat(oboe::AudioFormat::I16)
            ->setChannelCount(oboe::ChannelCount::Mono)
            ->setSampleRate(kSampleRate)
            ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
            ->setUsage(oboe::Usage::VoiceCommunication)
            ->setContentType(oboe::ContentType::Speech)
            ->setAudioApi(oboe::AudioApi::AAudio)
            ->setDataCallback(&outputCallback_)
            ->setErrorCallback(&errorCallback_);
        return builder.openStream(outputStream_);
    };

    // Prefer PowerSaving mode for 6-12 hr battery life; fallback to None on quirky OEM HALs
    oboe::Result inResult = openInput(oboe::PerformanceMode::PowerSaving);
    if (inResult != oboe::Result::OK) {
        __android_log_print(ANDROID_LOG_WARN,
                            kTag,
                            "Input PowerSaving open failed (%s), retrying None",
                            oboe::convertToText(inResult));
        inResult = openInput(oboe::PerformanceMode::None);
    }
    if (inResult != oboe::Result::OK || !inputStream_) {
        __android_log_print(ANDROID_LOG_ERROR,
                            kTag,
                            "Input stream open failed: %s",
                            oboe::convertToText(inResult));
        return false;
    }

    oboe::Result outResult = openOutput(oboe::PerformanceMode::PowerSaving);
    if (outResult != oboe::Result::OK) {
        __android_log_print(ANDROID_LOG_WARN,
                            kTag,
                            "Output PowerSaving open failed (%s), retrying None",
                            oboe::convertToText(outResult));
        outResult = openOutput(oboe::PerformanceMode::None);
    }
    if (outResult != oboe::Result::OK || !outputStream_) {
        __android_log_print(ANDROID_LOG_ERROR,
                            kTag,
                            "Output stream open failed: %s",
                            oboe::convertToText(outResult));
        return false;
    }

    const int32_t sessionId = static_cast<int32_t>(inputStream_->getSessionId());
    inputSessionId_.store(sessionId > 0 ? sessionId : 0, std::memory_order_release);

    outResult = outputStream_->requestStart();
    if (outResult != oboe::Result::OK) {
        __android_log_print(ANDROID_LOG_ERROR,
                            kTag,
                            "Output requestStart failed: %s",
                            oboe::convertToText(outResult));
        return false;
    }

    if (!muted_.load(std::memory_order_acquire)) {
        inResult = inputStream_->requestStart();
        if (inResult != oboe::Result::OK) {
            __android_log_print(ANDROID_LOG_ERROR,
                                kTag,
                                "Input requestStart failed: %s",
                                oboe::convertToText(inResult));
            return false;
        }
    }

    return true;
}

void AudioEngine::closeStreamsLocked() {
    if (inputStream_) {
        inputStream_->stop();
        inputStream_->close();
        inputStream_.reset();
    }
    if (outputStream_) {
        outputStream_->stop();
        outputStream_->close();
        outputStream_.reset();
    }
}

void AudioEngine::rxLoop() {
    std::array<uint8_t, kMaxOpusBytes> payload{};
    while (running_.load(std::memory_order_acquire)) {
        uint8_t type = 0;
        uint16_t seq = 0;
        uint32_t timestamp = 0;
        size_t payloadLen = 0;

        // Zero-wakeup sleep: blocks indefinitely until a UDP packet or signalStop() arrives.
        if (!transport_.pollReceive(
                -1, &type, &seq, &timestamp, payload.data(), payload.size(), &payloadLen)) {
            continue;
        }

        if (type == kPacketAudio && payloadLen > 0) {
            std::lock_guard<std::mutex> lock(jitterMutex_);
            jitterBuffer_.push(seq, payload.data(), payloadLen);
        }
        // Keepalives are intentionally consumed silently to keep NAT/Wi-Fi link alive.
    }
}

void AudioEngine::codecLoop() {
    using clock = std::chrono::steady_clock;

    std::array<int16_t, kFrameSamples> txPcm{};
    std::array<int16_t, kFrameSamples> rxPcm{};
    std::array<uint8_t, kMaxOpusBytes> encoded{};
    std::array<uint8_t, kMaxOpusBytes> rxPacket{};

    uint16_t txSeq = 0;
    uint32_t txTimestamp = 0;
    int silentPlaybackFrames = 0;
    bool outputPaused = false;
    auto lastTxTime = clock::now();
    auto nextTick = clock::now() + std::chrono::milliseconds(kFrameMs);

    auto resumeOutputIfPaused = [&]() {
        if (!outputPaused) {
            return;
        }
        std::lock_guard<std::mutex> lock(streamMutex_);
        if (outputStream_) {
            const oboe::Result res = outputStream_->requestStart();
            if (res == oboe::Result::OK) {
                outputPaused = false;
            } else {
                __android_log_print(ANDROID_LOG_WARN,
                                    kTag,
                                    "Output resume failed: %s",
                                    oboe::convertToText(res));
            }
        }
    };

    while (running_.load(std::memory_order_acquire)) {
        if (needsStreamRestart_.exchange(false, std::memory_order_acq_rel)) {
            const int32_t newSessionId = restartStreams();
            outputPaused = false;
            silentPlaybackFrames = 0;
            if (newSessionId > 0) {
                SessionReopenedCallback cb;
                {
                    std::lock_guard<std::mutex> lock(callbackMutex_);
                    cb = sessionReopenedCallback_;
                }
                if (cb) {
                    cb(newSessionId);
                }
            }
        }

        // True hardware mute: stop capture stream when muted so mic ADC & DSP sleep.
        // Output stream stays untouched so rider keeps hearing pillion and BT SCO stays locked.
        if (muteChanged_.exchange(false, std::memory_order_acq_rel)) {
            const bool nowMuted = muted_.load(std::memory_order_acquire);
            std::lock_guard<std::mutex> lock(streamMutex_);
            if (inputStream_) {
                if (nowMuted) {
                    inputStream_->requestStop();
                    captureRing_.clear();
                    vad_.reset();
                } else {
                    captureRing_.clear();
                    const oboe::Result res = inputStream_->requestStart();
                    if (res != oboe::Result::OK) {
                        __android_log_print(ANDROID_LOG_WARN,
                                            kTag,
                                            "Input unmute requestStart failed: %s",
                                            oboe::convertToText(res));
                    }
                }
            }
        }

        // --- TX Path: drain all complete 60 ms frames ---
        const bool isMuted = muted_.load(std::memory_order_acquire);
        while (captureRing_.availableRead() >= kFrameSamples) {
            captureRing_.read(txPcm.data(), kFrameSamples);
            if (!isMuted) {
                const bool speechActive = vad_.processFrame(txPcm.data(), kFrameSamples);
                if (speechActive) {
                    const int bytes = opus_.encode(
                        txPcm.data(), static_cast<int>(kFrameSamples), encoded.data(),
                        static_cast<int>(encoded.size()));
                    // With DTX enabled, suppress Opus TOC-only comfort frames (<= 2 bytes)
                    if (bytes > 2) {
                        transport_.sendAudio(txSeq++, txTimestamp, encoded.data(),
                                             static_cast<size_t>(bytes));
                        lastTxTime = clock::now();
                    }
                }
            }
            txTimestamp += static_cast<uint32_t>(kFrameSamples);
        }

        // Guard against capture overflow if system stalled momentarily
        if (captureRing_.availableRead() > kFrameSamples * 4) {
            captureRing_.skip(captureRing_.availableRead() - kFrameSamples);
        }

        // --- Keepalive every 2500 ms when silent ---
        const auto now = clock::now();
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTxTime).count();
        if (elapsedMs >= kKeepaliveIntervalMs) {
            transport_.sendKeepalive(txSeq++);
            lastTxTime = now;
        }

        // --- RX Playback Path: 1 frame every 60 ms tick ---
        const bool isBt = isBluetoothRoute_.load(std::memory_order_acquire);
        if (outputWakeRequested_.exchange(false, std::memory_order_acq_rel) || isBt) {
            if (outputPaused) {
                resumeOutputIfPaused();
                silentPlaybackFrames = 0;
            }
        }

        JitterBuffer::PopResult popResult;
        size_t rxLen = 0;
        {
            std::lock_guard<std::mutex> lock(jitterMutex_);
            popResult = jitterBuffer_.pop(rxPacket.data(), rxPacket.size(), &rxLen);
        }

        if (popResult == JitterBuffer::PopResult::Packet && rxLen > 0) {
            silentPlaybackFrames = 0;
            resumeOutputIfPaused();
            const int decoded = opus_.decode(
                rxPacket.data(), static_cast<int>(rxLen), rxPcm.data(),
                static_cast<int>(kFrameSamples));
            if (decoded > 0) {
                playbackRing_.write(rxPcm.data(), static_cast<size_t>(decoded));
            }
        } else if (popResult == JitterBuffer::PopResult::Plc) {
            silentPlaybackFrames = 0;
            resumeOutputIfPaused();
            const int decoded = opus_.decodePlc(rxPcm.data(), static_cast<int>(kFrameSamples));
            if (decoded > 0) {
                playbackRing_.write(rxPcm.data(), static_cast<size_t>(decoded));
            }
        } else {
            // On PopResult::Silence: skip decode entirely.
            // Pause output stream ONLY on non-Bluetooth routes so BT headsets stay continuously connected.
            if (!isBt) {
                ++silentPlaybackFrames;
                if (silentPlaybackFrames >= kIdleOutputPauseFrames &&
                    !outputPaused &&
                    playbackRing_.availableRead() == 0) {
                    std::lock_guard<std::mutex> lock(streamMutex_);
                    if (outputStream_) {
                        const oboe::Result res = outputStream_->requestPause();
                        if (res == oboe::Result::OK) {
                            outputPaused = true;
                        }
                    }
                }
            } else {
                silentPlaybackFrames = 0;
            }
        }

        // Cap playback backlog to avoid accumulating drift latency
        if (playbackRing_.availableRead() > kMaxPlaybackBacklogSamples) {
            playbackRing_.skip(playbackRing_.availableRead() - kFrameSamples * 2);
        }

        std::this_thread::sleep_until(nextTick);
        nextTick += std::chrono::milliseconds(kFrameMs);
        const auto afterSleep = clock::now();
        if (nextTick < afterSleep - std::chrono::milliseconds(kFrameMs * 2)) {
            nextTick = afterSleep + std::chrono::milliseconds(kFrameMs);
        }
    }
}

}  // namespace motolink
