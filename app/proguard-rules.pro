# Keep JNI bridge class and all native methods
-keep class com.motolink.intercom.audio.NativeAudioBridge { *; }
-keepclasseswithmembernames class * {
    native <methods>;
}
