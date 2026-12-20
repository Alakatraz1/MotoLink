package com.motolink.intercom.audio

import androidx.annotation.Keep
import kotlin.math.pow

/**
 * Thin JNI wrapper around the native C++20 MotoLink audio, E2EE & UDP engine.
 * Zero Java/Kotlin allocations or callbacks occur in the real-time audio path.
 */
object NativeAudioBridge {

    @Volatile
    var onNativeSessionReopenedListener: ((Int) -> Unit)? = null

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

    /** Generates an ephemeral X25519 key pair: Pair(secretKey32, publicKey32). */
    fun generateKeyPair(): Pair<ByteArray, ByteArray>? {
        val packed = nativeGenerateKeyPair() ?: return null
        if (packed.size != 64) {
            packed.fill(0)
            return null
        }
        val secret = packed.copyOfRange(0, 32)
        val publicKey = packed.copyOfRange(32, 64)
        packed.fill(0)
        return secret to publicKey
    }

    fun startEngine(
        peerIp: String,
        port: Int,
        vadThreshold: Float,
        localSecretKey: ByteArray,
        localPublicKey: ByteArray,
        peerPublicKey: ByteArray,
        isBluetoothRoute: Boolean
    ): Boolean = nativeStartEngine(
        peerIp,
        port,
        vadThreshold,
        localSecretKey,
        localPublicKey,
        peerPublicKey,
        isBluetoothRoute
    )

    fun stopEngine() = nativeStopEngine()

    fun setMuted(muted: Boolean) = nativeSetMuted(muted)

    fun setVadThreshold(threshold: Float) = nativeSetVadThreshold(threshold)

    fun setBluetoothRoute(isBluetooth: Boolean) = nativeSetBluetoothRoute(isBluetooth)

    /** Reopens Oboe streams after BT route change without dropping UDP. Returns new session ID. */
    fun restartAudioStreams(): Int = nativeRestartAudioStreams()

    fun getInputSessionId(): Int = nativeGetInputSessionId()

    fun isRunning(): Boolean = nativeIsRunning()

    /** Invoked by native C++ ONLY when Oboe reopens a stream after an error so HW NS/AEC re-attach. */
    @Keep
    @JvmStatic
    fun onNativeSessionReopened(sessionId: Int) {
        if (sessionId > 0) {
            onNativeSessionReopenedListener?.invoke(sessionId)
        }
    }

    private external fun nativeGenerateKeyPair(): ByteArray?
    private external fun nativeStartEngine(
        peerIp: String,
        port: Int,
        vadThreshold: Float,
        localSecretKey: ByteArray?,
        localPublicKey: ByteArray?,
        peerPublicKey: ByteArray?,
        isBluetoothRoute: Boolean
    ): Boolean
    private external fun nativeStopEngine()
    private external fun nativeSetMuted(muted: Boolean)
    private external fun nativeSetVadThreshold(threshold: Float)
    private external fun nativeSetBluetoothRoute(isBluetooth: Boolean)
    private external fun nativeRestartAudioStreams(): Int
    private external fun nativeGetInputSessionId(): Int
    private external fun nativeIsRunning(): Boolean
}
