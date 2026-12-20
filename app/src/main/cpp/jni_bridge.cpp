#include <jni.h>
#include <mutex>
#include <string>

#include "AudioEngine.h"
#include "CryptoSession.h"
#include "Protocol.h"

namespace {
JavaVM* gJvm = nullptr;
std::mutex gCallbackRefMutex;
jclass gBridgeClass = nullptr;
jmethodID gOnSessionReopenedMethod = nullptr;

motolink::AudioEngine& engine() {
    static motolink::AudioEngine instance;
    return instance;
}

void ensureBridgeCallbackCached(JNIEnv* env, jobject thiz) {
    std::lock_guard<std::mutex> lock(gCallbackRefMutex);
    if (gBridgeClass != nullptr && gOnSessionReopenedMethod != nullptr) {
        return;
    }
    jclass localClass = env->GetObjectClass(thiz);
    if (localClass == nullptr) {
        return;
    }
    jmethodID method = env->GetStaticMethodID(localClass, "onNativeSessionReopened", "(I)V");
    if (method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(localClass);
        return;
    }
    jclass globalClass = static_cast<jclass>(env->NewGlobalRef(localClass));
    env->DeleteLocalRef(localClass);
    if (globalClass != nullptr) {
        gBridgeClass = globalClass;
        gOnSessionReopenedMethod = method;
    }
}

void notifySessionReopened(int32_t sessionId) {
    if (gJvm == nullptr || sessionId <= 0) {
        return;
    }

    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(gCallbackRefMutex);
        cls = gBridgeClass;
        mid = gOnSessionReopenedMethod;
    }
    if (cls == nullptr || mid == nullptr) {
        return;
    }

    JNIEnv* env = nullptr;
    bool didAttach = false;
    const jint envState = gJvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envState == JNI_EDETACHED) {
        if (gJvm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            return;
        }
        didAttach = true;
    } else if (envState != JNI_OK || env == nullptr) {
        return;
    }

    env->CallStaticVoidMethod(cls, mid, static_cast<jint>(sessionId));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    if (didAttach) {
        gJvm->DetachCurrentThread();
    }
}
}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    gJvm = vm;
    engine().setSessionReopenedCallback(notifySessionReopened);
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

    volatile uint8_t* p = secret;
    for (size_t i = 0; i < sizeof(secret); ++i) {
        p[i] = 0;
    }
    return result;
}

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeStartEngine(
    JNIEnv* env,
    jobject thiz,
    jstring peerIp,
    jint port,
    jfloat vadThreshold,
    jbyteArray localSecretKey,
    jbyteArray localPublicKey,
    jbyteArray peerPublicKey,
    jboolean isBluetoothRoute) {
    if (peerIp == nullptr || port <= 0 || port > 65535) {
        return JNI_FALSE;
    }

    ensureBridgeCallbackCached(env, thiz);

    const char* ipChars = env->GetStringUTFChars(peerIp, nullptr);
    if (ipChars == nullptr) {
        return JNI_FALSE;
    }
    const std::string ip(ipChars);
    env->ReleaseStringUTFChars(peerIp, ipChars);

    uint8_t secretBuf[motolink::kCryptoKeyBytes]{};
    uint8_t localPubBuf[motolink::kCryptoKeyBytes]{};
    uint8_t peerPubBuf[motolink::kCryptoKeyBytes]{};
    const uint8_t* secretPtr = nullptr;
    const uint8_t* localPubPtr = nullptr;
    const uint8_t* peerPubPtr = nullptr;

    if (localSecretKey != nullptr && localPublicKey != nullptr && peerPublicKey != nullptr) {
        if (env->GetArrayLength(localSecretKey) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
            env->GetArrayLength(localPublicKey) != static_cast<jsize>(motolink::kCryptoKeyBytes) ||
            env->GetArrayLength(peerPublicKey) != static_cast<jsize>(motolink::kCryptoKeyBytes)) {
            return JNI_FALSE;
        }
        env->GetByteArrayRegion(localSecretKey, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<jbyte*>(secretBuf));
        env->GetByteArrayRegion(localPublicKey, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<jbyte*>(localPubBuf));
        env->GetByteArrayRegion(peerPublicKey, 0, static_cast<jsize>(motolink::kCryptoKeyBytes),
                                reinterpret_cast<jbyte*>(peerPubBuf));
        secretPtr = secretBuf;
        localPubPtr = localPubBuf;
        peerPubPtr = peerPubBuf;
    }

    const bool ok = engine().start(ip,
                                   static_cast<uint16_t>(port),
                                   static_cast<float>(vadThreshold),
                                   secretPtr,
                                   localPubPtr,
                                   peerPubPtr,
                                   isBluetoothRoute == JNI_TRUE);

    volatile uint8_t* p = secretBuf;
    for (size_t i = 0; i < sizeof(secretBuf); ++i) {
        p[i] = 0;
    }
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
