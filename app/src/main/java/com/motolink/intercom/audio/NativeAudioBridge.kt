package com.motolink.intercom.audio

import kotlin.math.pow

/**
 * Thin JNI wrapper around the native C++20 MotoLink audio & UDP engine.
 * Zero Java/Kotlin allocations or callbacks occur in the real-time audio path.
 */
object NativeAudioBridge {

    init {
        System.loadLibrary("motolink_native")
    }

    /**
     * Maps the rider-facing Wind / VOX Sensitivity slider (1..10) to the native RMS energy
     * threshold in normalized [0.0..1.0] units:
     *   1  = very sensitive (quiet garage / slow city riding)
     *   5  = balanced default
     *   10 = aggressive wind/exhaust rejection (highway speeds)
     */
    fun voxLevelToThreshold(level: Int): Float {
        val clamped = level.coerceIn(1, 10)
        // Exponential curve from ~0.008 (level 1) to ~0.105 (level 10)
        val t = (clamped - 1) / 9.0
        return (0.008 * 13.125.pow(t)).toFloat()
    }

    fun startEngine(peerIp: String, port: Int, vadThreshold: Float): Boolean =
        nativeStartEngine(peerIp, port, vadThreshold)

    fun stopEngine() = nativeStopEngine()

    fun setMuted(muted: Boolean) = nativeSetMuted(muted)

    fun setVadThreshold(threshold: Float) = nativeSetVadThreshold(threshold)

    /** Reopens Oboe streams after BT route change without dropping UDP. Returns new session ID. */
    fun restartAudioStreams(): Int = nativeRestartAudioStreams()

    fun getInputSessionId(): Int = nativeGetInputSessionId()

    fun isRunning(): Boolean = nativeIsRunning()

    private external fun nativeStartEngine(peerIp: String, port: Int, vadThreshold: Float): Boolean
    private external fun nativeStopEngine()
    private external fun nativeSetMuted(muted: Boolean)
    private external fun nativeSetVadThreshold(threshold: Float)
    private external fun nativeRestartAudioStreams(): Int
    private external fun nativeGetInputSessionId(): Int
    private external fun nativeIsRunning(): Boolean
}
