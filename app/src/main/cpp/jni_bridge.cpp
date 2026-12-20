#include <jni.h>
#include <string>

#include "AudioEngine.h"

namespace {
motolink::AudioEngine& engine() {
    static motolink::AudioEngine instance;
    return instance;
}
}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_motolink_intercom_audio_NativeAudioBridge_nativeStartEngine(
    JNIEnv* env, jobject /*thiz*/, jstring peerIp, jint port, jfloat vadThreshold) {
    if (peerIp == nullptr || port <= 0 || port > 65535) {
        return JNI_FALSE;
    }

    const char* ipChars = env->GetStringUTFChars(peerIp, nullptr);
    if (ipChars == nullptr) {
        return JNI_FALSE;
    }
    const std::string ip(ipChars);
    env->ReleaseStringUTFChars(peerIp, ipChars);

    const bool ok = engine().start(ip, static_cast<uint16_t>(port), static_cast<float>(vadThreshold));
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
