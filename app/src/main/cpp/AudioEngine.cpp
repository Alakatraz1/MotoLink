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
constexpr int kMusicSilenceHangoverFrames = 5;                    // 300 ms
constexpr int kHostDuckHoldFrames = 10;                           // 600 ms
constexpr int64_t kMusicTimeoutMs = 2500;

int64_t steadyNowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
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
    : inputCallback_(*this), outputCallback_(*this), errorCallback_(*this) {
    meshTransport_.setRelaySendCallback(
        [this](int32_t linkId, const uint8_t* data, size_t len) {
            RelayTxCallback cb;
            {
                std::lock_guard<std::mutex> lock(callbackMutex_);
                cb = relayTxCallback_;
            }
            if (cb && data != nullptr && len > 0) {
                cb(linkId, data, len);
            }
        });
}

AudioEngine::~AudioEngine() {
    stop();
}

void AudioEngine::setSessionReopenedCallback(SessionReopenedCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    sessionReopenedCallback_ = std::move(cb);
}

void AudioEngine::setRelayTxCallback(RelayTxCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    relayTxCallback_ = std::move(cb);
}

void AudioEngine::setControlPacketCallback(ControlPacketCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    controlPacketCallback_ = std::move(cb);
}

void AudioEngine::setMusicStateCallback(MusicStateCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    musicStateCallback_ = std::move(cb);
}

void AudioEngine::setRemoteVoiceCallback(RemoteVoiceCallback cb) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    remoteVoiceCallback_ = std::move(cb);
}

bool AudioEngine::startGroup(uint16_t bindPort,
                             float vadThreshold,
                             const uint8_t groupMasterKey[kCryptoKeyBytes],
                             uint16_t localNodeId,
                             bool relayEnabled,
                             uint8_t defaultTtl,
                             bool isBluetoothRoute) {
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
    stopLocked();

    if (groupMasterKey == nullptr || localNodeId == 0) {
        return false;
    }

    vad_.reset();
    vad_.setThreshold(vadThreshold);
    captureRing_.clear();
    playbackRing_.clear();
    musicTxRing_.clear();
    isBluetoothRoute_.store(isBluetoothRoute, std::memory_order_release);
    muteChanged_.store(false, std::memory_order_release);
    outputWakeRequested_.store(false, std::memory_order_release);
    musicShareActive_.store(false, std::memory_order_release);
    musicReceivingReported_.store(false, std::memory_order_release);
    remoteVoiceReported_.store(false, std::memory_order_release);
    lastMusicRxMs_.store(0, std::memory_order_release);
    ctrlSeq_.store(0, std::memory_order_release);

    if (!opus_.init(kSampleRate, kChannels, kOpusBitrate)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize Opus encoder");
        return false;
    }

    if (!musicOpus_.initMusic(kSampleRate, kChannels, kMusicOpusBitrate)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize music Opus encoder");
        opus_.release();
        return false;
    }

    if (!mixer_.init(kSampleRate, kChannels)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize MultiSpeakerMixer");
        musicOpus_.release();
        opus_.release();
        return false;
    }

    if (!musicMixer_.init(kSampleRate, kChannels)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to initialize MusicMixer");
        mixer_.release();
        musicOpus_.release();
        opus_.release();
        return false;
    }
    musicMixer_.setEnabled(musicListenEnabled_.load(std::memory_order_acquire));

    if (!meshTransport_.open(bindPort, groupMasterKey, localNodeId, relayEnabled, defaultTtl)) {
        __android_log_print(ANDROID_LOG_ERROR,
                            kTag,
                            "Failed to open MeshTransport on port %u",
                            static_cast<unsigned>(bindPort));
        musicMixer_.release();
        mixer_.release();
        musicOpus_.release();
        opus_.release();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(streamMutex_);
        if (!openStreamsLocked()) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to open Oboe audio streams");
            closeStreamsLocked();
            meshTransport_.close();
            musicMixer_.release();
            mixer_.release();
            musicOpus_.release();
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
                        "Mesh engine started (port=%u, node=%u, relay=%d, ttl=%u, session=%d, bt=%d)",
                        static_cast<unsigned>(bindPort),
                        static_cast<unsigned>(localNodeId),
                        relayEnabled ? 1 : 0,
                        static_cast<unsigned>(defaultTtl),
                        inputSessionId_.load(std::memory_order_relaxed),
                        isBluetoothRoute ? 1 : 0);
    return true;
}

void AudioEngine::stop() {
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
    stopLocked();
}

void AudioEngine::stopLocked() {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    // Wake pollReceive(-1) cleanly BEFORE joining rxThread_ to avoid fd-reuse races.
    meshTransport_.signalStop();

    if (rxThread_.joinable()) {
        rxThread_.join();
    }
    if (codecThread_.joinable()) {
        codecThread_.join();
    }

    meshTransport_.close();

    {
        std::lock_guard<std::mutex> lock(streamMutex_);
        closeStreamsLocked();
    }

    musicMixer_.release();
    mixer_.release();
    musicOpus_.release();
    opus_.release();
    captureRing_.clear();
    playbackRing_.clear();
    musicTxRing_.clear();
    musicShareActive_.store(false, std::memory_order_release);
    musicReceivingReported_.store(false, std::memory_order_release);
    remoteVoiceReported_.store(false, std::memory_order_release);
    lastMusicRxMs_.store(0, std::memory_order_release);
    inputSessionId_.store(0, std::memory_order_release);
    needsStreamRestart_.store(false, std::memory_order_release);
    muteChanged_.store(false, std::memory_order_release);
    outputWakeRequested_.store(false, std::memory_order_release);

    if (wasRunning) {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Mesh engine stopped cleanly");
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

void AudioEngine::setMusicShareActive(bool active) noexcept {
    const bool prev = musicShareActive_.exchange(active, std::memory_order_acq_rel);
    if (!active && prev) {
        musicTxRing_.clear();
        if (remoteVoiceReported_.exchange(false, std::memory_order_acq_rel)) {
            RemoteVoiceCallback cb;
            {
                std::lock_guard<std::mutex> lock(callbackMutex_);
                cb = remoteVoiceCallback_;
            }
            if (cb) {
                cb(false);
            }
        }
    }
}

void AudioEngine::setMusicListenEnabled(bool enabled) noexcept {
    musicListenEnabled_.store(enabled, std::memory_order_release);
    musicMixer_.setEnabled(enabled);
}

void AudioEngine::pushMusicPcm(const int16_t* pcm, size_t samples) noexcept {
    if (!running_.load(std::memory_order_acquire) ||
        !musicShareActive_.load(std::memory_order_acquire) ||
        pcm == nullptr || samples == 0) {
        return;
    }
    musicTxRing_.write(pcm, samples);
}

bool AudioEngine::addUdpPeer(const std::string& ip, uint16_t port) noexcept {
    return meshTransport_.addUdpPeer(ip, port);
}

void AudioEngine::removeUdpPeer(const std::string& ip) noexcept {
    meshTransport_.removeUdpPeer(ip);
}

void AudioEngine::clearUdpPeers() noexcept {
    meshTransport_.clearUdpPeers();
}

bool AudioEngine::addRelayLink(int32_t linkId) noexcept {
    return meshTransport_.addRelayLink(linkId);
}

void AudioEngine::removeRelayLink(int32_t linkId) noexcept {
    meshTransport_.removeRelayLink(linkId);
}

void AudioEngine::injectRelayPacket(int32_t linkId, const uint8_t* data, size_t len) noexcept {
    meshTransport_.injectRelayPacket(linkId, data, len);
}

bool AudioEngine::sendControlPacket(const uint8_t* data, size_t len) noexcept {
    if (!running_.load(std::memory_order_acquire) || data == nullptr || len == 0) {
        return false;
    }
    const auto seq = static_cast<uint16_t>(ctrlSeq_.fetch_add(1, std::memory_order_relaxed));
    return meshTransport_.sendControl(seq, data, len);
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
    MeshRouter::DecodedPacket pkt{};
    while (running_.load(std::memory_order_acquire)) {
        // Zero-wakeup sleep: blocks indefinitely until UDP, relay injection, or signalStop().
        if (!meshTransport_.pollReceive(-1, &pkt)) {
            continue;
        }

        if (pkt.type == kPacketMeshAudio && pkt.payloadLen > 0) {
            mixer_.pushPacket(pkt.originNodeId, pkt.seq, pkt.payload.data(), pkt.payloadLen);
        } else if (pkt.type == kPacketMeshMusic && pkt.payloadLen > 0) {
            lastMusicRxMs_.store(steadyNowMs(), std::memory_order_release);
            if (!musicReceivingReported_.exchange(true, std::memory_order_acq_rel)) {
                MusicStateCallback cb;
                {
                    std::lock_guard<std::mutex> lock(callbackMutex_);
                    cb = musicStateCallback_;
                }
                if (cb) {
                    cb(true);
                }
            }
            if (musicListenEnabled_.load(std::memory_order_acquire)) {
                musicMixer_.pushPacket(pkt.seq, pkt.payload.data(), pkt.payloadLen);
            }
        } else if (pkt.type == kPacketMeshControl && pkt.payloadLen > 0) {
            ControlPacketCallback cb;
            {
                std::lock_guard<std::mutex> lock(callbackMutex_);
                cb = controlPacketCallback_;
            }
            if (cb) {
                cb(pkt.originNodeId, pkt.hopCount, pkt.payload.data(), pkt.payloadLen);
            }
        }
    }
}

void AudioEngine::codecLoop() {
    using clock = std::chrono::steady_clock;

    std::array<int16_t, kFrameSamples> txPcm{};
    std::array<int16_t, kFrameSamples> musicTxPcm{};
    std::array<int16_t, kFrameSamples> rxPcm{};
    std::array<uint8_t, kMaxOpusBytes> encoded{};

    uint16_t txSeq = 0;
    uint32_t txTimestamp = 0;
    uint16_t musicTxSeq = 0;
    uint32_t musicTxTimestamp = 0;
    int musicSilenceHangover = 0;
    int hostDuckHold = 0;
    int silentPlaybackFrames = 0;
    bool outputPaused = false;
    bool prevMusicShare = false;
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
        // Output stream stays untouched so rider keeps hearing group and BT SCO stays locked.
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

        // --- TX Path: drain all complete 60 ms voice frames ---
        const bool isMuted = muted_.load(std::memory_order_acquire);
        bool localSpeakingThisTick = false;
        while (captureRing_.availableRead() >= kFrameSamples) {
            captureRing_.read(txPcm.data(), kFrameSamples);
            if (!isMuted) {
                const bool speechActive = vad_.processFrame(txPcm.data(), kFrameSamples);
                if (speechActive) {
                    localSpeakingThisTick = true;
                    const int bytes = opus_.encode(
                        txPcm.data(), static_cast<int>(kFrameSamples), encoded.data(),
                        static_cast<int>(encoded.size()));
                    // With DTX enabled, suppress Opus TOC-only comfort frames (<= 2 bytes)
                    if (bytes > 2) {
                        meshTransport_.sendAudio(txSeq++, txTimestamp, encoded.data(),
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

        // --- Music TX Path: encode & send 60 ms frames when Host shares music ---
        const bool sharingMusic = musicShareActive_.load(std::memory_order_acquire);
        if (!sharingMusic && prevMusicShare) {
            musicOpus_.resetEncoder();
            musicSilenceHangover = 0;
            hostDuckHold = 0;
        }
        prevMusicShare = sharingMusic;
        if (sharingMusic) {
            while (musicTxRing_.availableRead() >= kFrameSamples) {
                musicTxRing_.read(musicTxPcm.data(), kFrameSamples);
                const bool audible =
                    MusicMixer::isFrameAudible(musicTxPcm.data(), kFrameSamples);
                if (audible) {
                    musicSilenceHangover = kMusicSilenceHangoverFrames;
                } else if (musicSilenceHangover > 0) {
                    --musicSilenceHangover;
                }
                if (audible || musicSilenceHangover > 0) {
                    const int mBytes = musicOpus_.encode(
                        musicTxPcm.data(), static_cast<int>(kFrameSamples), encoded.data(),
                        static_cast<int>(encoded.size()));
                    if (mBytes > 2) {
                        meshTransport_.sendMusic(musicTxSeq++, musicTxTimestamp, encoded.data(),
                                                 static_cast<size_t>(mBytes));
                        lastTxTime = clock::now();
                    }
                }
                musicTxTimestamp += static_cast<uint32_t>(kFrameSamples);
            }
            if (musicTxRing_.availableRead() > kFrameSamples * 4) {
                musicTxRing_.skip(musicTxRing_.availableRead() - kFrameSamples);
            }
        }

        // --- Keepalive every 2500 ms when silent ---
        const auto now = clock::now();
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTxTime).count();
        if (elapsedMs >= kKeepaliveIntervalMs) {
            meshTransport_.sendKeepalive(txSeq++);
            lastTxTime = now;
        }

        // Check remote music timeout on transition only
        if (musicReceivingReported_.load(std::memory_order_acquire)) {
            const int64_t lastRx = lastMusicRxMs_.load(std::memory_order_acquire);
            if (lastRx > 0 && steadyNowMs() - lastRx > kMusicTimeoutMs) {
                if (musicReceivingReported_.exchange(false, std::memory_order_acq_rel)) {
                    MusicStateCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(callbackMutex_);
                        cb = musicStateCallback_;
                    }
                    if (cb) {
                        cb(false);
                    }
                }
            }
        }

        // --- RX Playback Path: mix up to 4 concurrent talkers + auto-ducked music ---
        const bool isBt = isBluetoothRoute_.load(std::memory_order_acquire);
        if (outputWakeRequested_.exchange(false, std::memory_order_acq_rel) || isBt) {
            if (outputPaused) {
                resumeOutputIfPaused();
                silentPlaybackFrames = 0;
            }
        }

        const bool remoteVoiceActive = mixer_.renderFrame(rxPcm.data());
        if (!remoteVoiceActive) {
            rxPcm.fill(0);
        }
        const bool hasAudio = musicMixer_.renderAndMix(
            rxPcm.data(), remoteVoiceActive || localSpeakingThisTick);

        if (sharingMusic) {
            if (remoteVoiceActive) {
                hostDuckHold = kHostDuckHoldFrames;
            } else if (hostDuckHold > 0) {
                --hostDuckHold;
            }
            const bool shouldDuck = (remoteVoiceActive || hostDuckHold > 0);
            if (shouldDuck != remoteVoiceReported_.load(std::memory_order_acquire)) {
                remoteVoiceReported_.store(shouldDuck, std::memory_order_release);
                RemoteVoiceCallback cb;
                {
                    std::lock_guard<std::mutex> lock(callbackMutex_);
                    cb = remoteVoiceCallback_;
                }
                if (cb) {
                    cb(shouldDuck);
                }
            }
        }

        if (hasAudio) {
            silentPlaybackFrames = 0;
            resumeOutputIfPaused();
            playbackRing_.write(rxPcm.data(), kFrameSamples);
        } else {
            // Pause output stream ONLY on non-Bluetooth routes so BT headsets never disconnect/beep.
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
