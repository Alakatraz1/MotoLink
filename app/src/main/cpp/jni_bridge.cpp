#include <jni.h>
#include <mutex>
#include <string>
#include <vector>

#include "AudioEngine.h"
#include "CryptoSession.h"
#include "GroupCrypto.h"
#include "Protocol.h"

namespace {
JavaVM* gJvm = nullptr;
std::mutex gCallbackRefMutex;
jclass gBridgeClass = nullptr;
jmethodID gOnSessionReopenedMethod = nullptr;
jmethodID gOnRelayTxMethod = nullptr;
jmethodID gOnControlPacketMethod = nullptr;
jmethodID gOnMusicReceivingMethod = nullptr;
jmethodID gOnRemoteVoiceMethod = nullptr;

motolink::AudioEngine& engine() {
    static motolink::AudioEngine instance;
    return instance;
}

class ScopedJniEnv {
public:
    ScopedJniEnv() {
        if (gJvm == nullptr) {
            return;
        }
        const jint state = gJvm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (state == JNI_EDETACHED) {
            if (gJvm->AttachCurrentThread(&env_, nullptr) == JNI_OK && env_ != nullptr) {
                didAttach_ = true;
            } else {
                env_ = nullptr;
            }
        } else if (state != JNI_OK) {
            env_ = nullptr;
        }
    }

    ~ScopedJniEnv() {
        if (didAttach_ && gJvm != nullptr) {
            gJvm->DetachCurrentThread();
        }
    }

    JNIEnv* get() const noexcept { return env_; }

private:
    JNIEnv* env_{nullptr};
    bool didAttach_{false};
};

void ensureBridgeCallbacksCached(JNIEnv* env, jobject thiz) {
    std::lock_guard<std::mutex> lock(gCallbackRefMutex);
    if (gBridgeClass != nullptr && gOnSessionReopenedMethod != nullptr &&
        gOnRelayTxMethod != nullptr && gOnControlPacketMethod != nullptr &&
        gOnMusicReceivingMethod != nullptr && gOnRemoteVoiceMethod != nullptr) {
        return;
    }
    jclass localClass = env->GetObjectClass(thiz);
    if (localClass == nullptr) {
        return;
    }
    if (gBridgeClass == nullptr) {
        gBridgeClass = static_cast<jclass>(env->NewGlobalRef(localClass));
    }
    env->DeleteLocalRef(localClass);
    if (gBridgeClass == nullptr) {
        return;
    }

    if (gOnSessionReopenedMethod == nullptr) {
        gOnSessionReopenedMethod =
            env->GetStaticMethodID(gBridgeClass, "onNativeSessionReopened", "(I)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (gOnRelayTxMethod == nullptr) {
        gOnRelayTxMethod =
            env->GetStaticMethodID(gBridgeClass, "onNativeRelayTx", "(I[B)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (gOnControlPacketMethod == nullptr) {
        gOnControlPacketMethod =
            env->GetStaticMethodID(gBridgeClass, "onNativeControlPacket", "(II[B)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (gOnMusicReceivingMethod == nullptr) {
        gOnMusicReceivingMethod =
            env->GetStaticMethodID(gBridgeClass, "onNativeMusicReceivingChanged", "(Z)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (gOnRemoteVoiceMethod == nullptr) {
        gOnRemoteVoiceMethod =
            env->GetStaticMethodID(gBridgeClass, "onNativeRemoteVoiceActive", "(Z)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
}

void notifySessionReopened(int32_t sessionId) {
    if (sessionId <= 0) return;
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnSessionReopenedMethod;
    }
    if (cls == nullptr || mid == nullptr) return;
    ScopedJniEnv scoped;
    JNIEnv* env = scoped.get();
    if (env == nullptr) return;
    env->CallStaticVoidMethod(cls, mid, static_cast<jint>(sessionId));
    if (env->ExceptionCheck()) env->ExceptionClear();
}

void notifyRelayTx(int32_t linkId, const uint8_t* data, size_t len) {
    if (linkId <= 0 || data == nullptr || len == 0) return;
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnRelayTxMethod;
    }
    if (cls == nullptr || mid == nullptr) return;
    ScopedJniEnv scoped;
    JNIEnv* env = scoped.get();
    if (env == nullptr) return;
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(len));
    if (arr == nullptr) return;
    env->SetByteArrayRegion(arr, 0, static_cast<jsize>(len),
                            reinterpret_cast<const jbyte*>(data));
    env->CallStaticVoidMethod(cls, mid, static_cast<jint>(linkId), arr);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(arr);
}

void notifyControlPacket(uint16_t originNodeId,
                         uint8_t hopCount,
                         const uint8_t* data,
                         size_t len) {
    if (data == nullptr || len == 0) return;
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnControlPacketMethod;
    }
    if (cls == nullptr || mid == nullptr) return;
    ScopedJniEnv scoped;
    JNIEnv* env = scoped.get();
    if (env == nullptr) return;
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(len));
    if (arr == nullptr) return;
    env->SetByteArrayRegion(arr, 0, static_cast<jsize>(len),
                            reinterpret_cast<const jbyte*>(data));
    env->CallStaticVoidMethod(cls, mid, static_cast<jint>(originNodeId),
                              static_cast<jint>(hopCount), arr);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(arr);
}

void notifyMusicReceivingChanged(bool receiving) {
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnMusicReceivingMethod;
    }
    if (cls == nullptr || mid == nullptr) return;
    ScopedJniEnv scoped;
    JNIEnv* env = scoped.get();
    if (env == nullptr) return;
    env->CallStaticVoidMethod(cls, mid, receiving ? JNI_TRUE : JNI_FALSE);
    if (env->ExceptionCheck()) env->ExceptionClear();
}

void notifyRemoteVoiceActive(bool active) {
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnRemoteVoiceMethod;
    }
    if (cls == nullptr || mid == nullptr) return;
    ScopedJniEnv scoped;
    JNIEnv* env = scoped.get();
    if (env == nullptr) return;
    env->CallStaticVoidMethod(cls, mid, active ? JNI_TRUE : JNI_FALSE);
    if (env->ExceptionCheck()) env->ExceptionClear();
}

void wipeBytes(uint8_t* buf, size_t len) noexcept {
    volatile uint8_t* p = buf;
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}
}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    gJvm = vm;
    engine().setSessionReopenedCallback(notifySessionReopened);
    engine().setRelayTxCallback(notifyRelayTx);
    engine().setControlPacketCallback(notifyControlPacket);
    engine().setMusicStateCallback(notifyMusicReceivingChanged);
    engine().setRemoteVoiceCallback(notifyRemoteVoiceActive);
    return JNI_VERSION_1_6;
}

JNIEXPORT jbyteArray JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeGenerateKeyPair(
    JNIEnv* env, jobject /*thiz*/) {
    uint8_t secret[motolink::kCryptoKeyBytes]{};
    uint8_t pub[motolink::kCryptoKeyBytes]{};
    if (!motolink::CryptoSession::generateKeyPair(secret, pub)) {
        return nullptr;
    }
    jbyteArray result = env->NewByteArray(static_cast<jsize>(motolink::kCryptoKeyBytes * 2));
    if (result != nullptr) {
        env->SetByteArrayRegion(result, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<const jbyte*>(secret));
        env->SetByteArrayRegion(result, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<const jbyte*>(pub));
    }
    wipeBytes(secret, sizeof(secret));
    return result;
}

JNIEXPORT jbyteArray JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeRandomBytes(
    JNIEnv* env, jobject /*thiz*/, jint length) {
    if (length <= 0 || length > 1024) {
        return nullptr;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(length));
    if (!motolink::GroupCrypto::randomBytes(buf.data(), buf.size())) {
        return nullptr;
    }
    jbyteArray out = env->NewByteArray(length);
    if (out != nullptr) {
        env->SetByteArrayRegion(out, 0, length, reinterpret_cast<const jbyte*>(buf.data()));
    }
    wipeBytes(buf.data(), buf.size());
    return out;
}

JNIEXPORT jbyteArray JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeBlake2bKeyed(
    JNIEnv* env, jobject /*thiz*/, jbyteArray key, jbyteArray msg) {
    if (key == nullptr || msg == nullptr) {
        return nullptr;
    }
    const jsize keyLen = env->GetArrayLength(key);
    const jsize msgLen = env->GetArrayLength(msg);
    if (keyLen < 0 || msgLen < 0 || keyLen > 64 || msgLen > 4096) {
        return nullptr;
    }
    std::vector<uint8_t> keyBuf(static_cast<size_t>(keyLen));
    std::vector<uint8_t> msgBuf(static_cast<size_t>(msgLen));
    if (keyLen > 0) {
        env->GetByteArrayRegion(key, 0, keyLen, reinterpret_cast<jbyte*>(keyBuf.data()));
    }
    if (msgLen > 0) {
        env->GetByteArrayRegion(msg, 0, msgLen, reinterpret_cast<jbyte*>(msgBuf.data()));
    }
    uint8_t hash[motolink::kCryptoKeyBytes]{};
    motolink::GroupCrypto::blake2bKeyed(keyBuf.data(), keyBuf.size(), msgBuf.data(),
                                        msgBuf.size(), hash);
    if (!keyBuf.empty()) {
        wipeBytes(keyBuf.data(), keyBuf.size());
    }
    jbyteArray out = env->NewByteArray(static_cast<jsize>(motolink::kCryptoKeyBytes));
    if (out != nullptr) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<const jbyte*>(hash));
    }
    return out;
}

JNIEXPORT jbyteArray JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSealBox(
    JNIEnv* env,
    jobject /*thiz*/,
    jbyteArray localSecret,
    jbyteArray peerPublic,
    jbyteArray nonce,
    jbyteArray plaintext) {
    if (localSecret == nullptr || peerPublic == nullptr || nonce == nullptr ||
        plaintext == nullptr) {
        return nullptr;
    }
    if (env->GetArrayLength(localSecret) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
        env->GetArrayLength(peerPublic) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
        env->GetArrayLength(nonce) != static_cast<jsize>(motolink::kCryptoNonceBytes)) {
        return nullptr;
    }
    const jsize plainLen = env->GetArrayLength(plaintext);
    if (plainLen < 0 || plainLen > 1024) {
        return nullptr;
    }

    uint8_t secBuf[motolink::kCryptoKeyBytes]{};
    uint8_t pubBuf[motolink::kCryptoKeyBytes]{};
    uint8_t nonceBuf[motolink::kCryptoNonceBytes]{};
    env->GetByteArrayRegion(localSecret, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                            reinterpret_cast<jbyte*>(secBuf));
    env->GetByteArrayRegion(peerPublic, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                            reinterpret_cast<jbyte*>(pubBuf));
    env->GetByteArrayRegion(nonce, 0, static_cast<jsize>(motolink::kCryptoNonceBytes),
                            reinterpret_cast<jbyte*>(nonceBuf));

    std::vector<uint8_t> plainBuf(static_cast<size_t>(plainLen));
    if (plainLen > 0) {
        env->GetByteArrayRegion(plaintext, 0, plainLen, reinterpret_cast<jbyte*>(plainBuf.data()));
    }
    std::vector<uint8_t> outBuf(static_cast<size_t>(plainLen) + motolink::kCryptoMacBytes);

    const bool ok = motolink::GroupCrypto::sealBox(secBuf, pubBuf, nonceBuf, plainBuf.data(),
                                                   plainBuf.size(), outBuf.data());
    wipeBytes(secBuf, sizeof(secBuf));
    if (!plainBuf.empty()) wipeBytes(plainBuf.data(), plainBuf.size());
    if (!ok) {
        return nullptr;
    }

    jbyteArray out = env->NewByteArray(static_cast<jsize>(outBuf.size()));
    if (out != nullptr) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(outBuf.size()),
                                reinterpret_cast<const jbyte*>(outBuf.data()));
    }
    return out;
}

JNIEXPORT jbyteArray JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeOpenBox(
    JNIEnv* env,
    jobject /*thiz*/,
    jbyteArray localSecret,
    jbyteArray peerPublic,
    jbyteArray nonce,
    jbyteArray cipherAndMac) {
    if (localSecret == nullptr || peerPublic == nullptr || nonce == nullptr ||
        cipherAndMac == nullptr) {
        return nullptr;
    }
    if (env->GetArrayLength(localSecret) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
        env->GetArrayLength(peerPublic) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
        env->GetArrayLength(nonce) != static_cast<jsize>(motolink::kCryptoNonceBytes)) {
        return nullptr;
    }
    const jsize cipherLen = env->GetArrayLength(cipherAndMac);
    if (cipherLen < static_cast<jsize>(motolink::kCryptoMacBytes) || cipherLen > 1040) {
        return nullptr;
    }

    uint8_t secBuf[motolink::kCryptoKeyBytes]{};
    uint8_t pubBuf[motolink::kCryptoKeyBytes]{};
    uint8_t nonceBuf[motolink::kCryptoNonceBytes]{};
    env->GetByteArrayRegion(localSecret, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                            reinterpret_cast<jbyte*>(secBuf));
    env->GetByteArrayRegion(peerPublic, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                            reinterpret_cast<jbyte*>(pubBuf));
    env->GetByteArrayRegion(nonce, 0, static_cast<jsize>(motolink::kCryptoNonceBytes),
                            reinterpret_cast<jbyte*>(nonceBuf));

    std::vector<uint8_t> cipherBuf(static_cast<size_t>(cipherLen));
    env->GetByteArrayRegion(cipherAndMac, 0, cipherLen,
                            reinterpret_cast<jbyte*>(cipherBuf.data()));
    const size_t plainLen = static_cast<size_t>(cipherLen) - motolink::kCryptoMacBytes;
    std::vector<uint8_t> plainBuf(plainLen);

    const bool ok = motolink::GroupCrypto::openBox(secBuf, pubBuf, nonceBuf, cipherBuf.data(),
                                                   cipherBuf.size(),
                                                   plainLen > 0 ? plainBuf.data() : nullptr);
    wipeBytes(secBuf, sizeof(secBuf));
    if (!ok) {
        if (!plainBuf.empty()) wipeBytes(plainBuf.data(), plainBuf.size());
        return nullptr;
    }

    jbyteArray out = env->NewByteArray(static_cast<jsize>(plainLen));
    if (out != nullptr && plainLen > 0) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(plainLen),
                                reinterpret_cast<const jbyte*>(plainBuf.data()));
    }
    if (!plainBuf.empty()) wipeBytes(plainBuf.data(), plainBuf.size());
    return out;
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeStartMeshEngine(
    JNIEnv* env,
    jobject thiz,
    jint port,
    jfloat vadThreshold,
    jbyteArray groupMasterKey,
    jint localNodeId,
    jboolean relayEnabled,
    jint defaultTtl,
    jboolean isBluetoothRoute) {
    if (port <= 0 || port > 65535 || groupMasterKey == nullptr ||
        localNodeId <= 0 || localNodeId > 65535 || defaultTtl <= 0 || defaultTtl > 16) {
        return JNI_FALSE;
    }
    if (env->GetArrayLength(groupMasterKey) != static_cast<jsize>(motolink::kCryptoKeyBytes)) {
        return JNI_FALSE;
    }

    ensureBridgeCallbacksCached(env, thiz);

    uint8_t keyBuf[motolink::kCryptoKeyBytes]{};
    env->GetByteArrayRegion(groupMasterKey, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                            reinterpret_cast<jbyte*>(keyBuf));

    const bool ok = engine().startGroup(static_cast<uint16_t>(port),
                                        static_cast<float>(vadThreshold),
                                        keyBuf,
                                        static_cast<uint16_t>(localNodeId),
                                        relayEnabled == JNI_TRUE,
                                        static_cast<uint8_t>(defaultTtl),
                                        isBluetoothRoute == JNI_TRUE);
    wipeBytes(keyBuf, sizeof(keyBuf));
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeStopEngine(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    engine().stop();
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSetMuted(
    JNIEnv* /*env*/, jobject /*thiz*/, jboolean muted) {
    engine().setMuted(muted == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSetVadThreshold(
    JNIEnv* /*env*/, jobject /*thiz*/, jfloat threshold) {
    engine().setVadThreshold(static_cast<float>(threshold));
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSetBluetoothRoute(
    JNIEnv* /*env*/, jobject /*thiz*/, jboolean isBluetooth) {
    engine().setBluetoothRoute(isBluetooth == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSetMusicShareActive(
    JNIEnv* /*env*/, jobject /*thiz*/, jboolean active) {
    engine().setMusicShareActive(active == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSetMusicListenEnabled(
    JNIEnv* /*env*/, jobject /*thiz*/, jboolean enabled) {
    engine().setMusicListenEnabled(enabled == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativePushMusicPcm(
    JNIEnv* env, jobject /*thiz*/, jshortArray samples, jint count) {
    if (samples == nullptr || count <= 0) {
        return;
    }
    const jsize arrLen = env->GetArrayLength(samples);
    const jint clamped = count < arrLen ? count : arrLen;
    if (clamped <= 0) {
        return;
    }
    constexpr jint kStackMax = 2048;
    if (clamped <= kStackMax) {
        int16_t buf[kStackMax]{};
        env->GetShortArrayRegion(samples, 0, clamped, reinterpret_cast<jshort*>(buf));
        engine().pushMusicPcm(buf, static_cast<size_t>(clamped));
    } else {
        std::vector<int16_t> buf(static_cast<size_t>(clamped));
        env->GetShortArrayRegion(samples, 0, clamped, reinterpret_cast<jshort*>(buf.data()));
        engine().pushMusicPcm(buf.data(), buf.size());
    }
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeAddUdpPeer(
    JNIEnv* env, jobject /*thiz*/, jstring peerIp, jint port) {
    if (peerIp == nullptr || port <= 0 || port > 65535) {
        return JNI_FALSE;
    }
    const char* ipChars = env->GetStringUTFChars(peerIp, nullptr);
    if (ipChars == nullptr) {
        return JNI_FALSE;
    }
    const std::string ip(ipChars);
    env->ReleaseStringUTFChars(peerIp, ipChars);
    return engine().addUdpPeer(ip, static_cast<uint16_t>(port)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeRemoveUdpPeer(
    JNIEnv* env, jobject /*thiz*/, jstring peerIp) {
    if (peerIp == nullptr) {
        return;
    }
    const char* ipChars = env->GetStringUTFChars(peerIp, nullptr);
    if (ipChars == nullptr) {
        return;
    }
    const std::string ip(ipChars);
    env->ReleaseStringUTFChars(peerIp, ipChars);
    engine().removeUdpPeer(ip);
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeClearUdpPeers(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    engine().clearUdpPeers();
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeAddRelayLink(
    JNIEnv* /*env*/, jobject /*thiz*/, jint linkId) {
    return engine().addRelayLink(static_cast<int32_t>(linkId)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeRemoveRelayLink(
    JNIEnv* /*env*/, jobject /*thiz*/, jint linkId) {
    engine().removeRelayLink(static_cast<int32_t>(linkId));
}

JNIEXPORT void JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeInjectRelayPacket(
    JNIEnv* env, jobject /*thiz*/, jint linkId, jbyteArray data) {
    if (linkId <= 0 || data == nullptr) {
        return;
    }
    const jsize len = env->GetArrayLength(data);
    if (len <= 0 || static_cast<size_t>(len) > motolink::kMaxMeshPacketBytes) {
        return;
    }
    uint8_t buf[motolink::kMaxMeshPacketBytes]{};
    env->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(buf));
    engine().injectRelayPacket(static_cast<int32_t>(linkId), buf, static_cast<size_t>(len));
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeSendControlPacket(
    JNIEnv* env, jobject /*thiz*/, jbyteArray data) {
    if (data == nullptr) {
        return JNI_FALSE;
    }
    const jsize len = env->GetArrayLength(data);
    if (len <= 0 || static_cast<size_t>(len) > motolink::kMaxMeshControlPayloadBytes) {
        return JNI_FALSE;
    }
    uint8_t buf[motolink::kMaxMeshControlPayloadBytes]{};
    env->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(buf));
    return engine().sendControlPacket(buf, static_cast<size_t>(len)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeRestartAudioStreams(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jint>(engine().restartStreams());
}

JNIEXPORT jint JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeGetInputSessionId(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jint>(engine().getInputSessionId());
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeIsRunning(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    return engine().isRunning() ? JNI_TRUE : JNI_FALSE;
}

}  // extern "C"
