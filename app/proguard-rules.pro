# Keep JNI bridge class, native methods, and native-to-Kotlin callback
-keep class com.motolink.intercom.audio.NativeAudioBridge {
    *;
    public static void onNativeSessionReopened(int);
}
-keepclasseswithmembernames class * {
    native <methods>;
}
