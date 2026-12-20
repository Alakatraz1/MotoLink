# Keep JNI bridge class, native methods, and native-to-Kotlin callbacks
-keep class com.motolink.intercom.audio.NativeAudioBridge {
    *;
    public static void onNativeSessionReopened(int);
    public static void onNativeRelayTx(int, byte[]);
    public static void onNativeControlPacket(int, int, byte[]);
}
-keepclasseswithmembernames class * {
    native <methods>;
}
