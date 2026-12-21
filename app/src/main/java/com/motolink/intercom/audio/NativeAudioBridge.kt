package com.motolink.intercom.audio

import androidx.annotation.Keep
import kotlin.math.pow

/**
 * Thin JNI wrapper around the native C++20 MotoLink audio, Group E2EE, mesh router & UDP engine.
 * Zero Java/Kotlin allocations or callbacks occur in the real-time audio path.
 */
object NativeAudioBridge {

    @Volatile
    var onNativeSessionReopenedListener: ((Int) -> Unit)? = null

    @Volatile
    var onNativeRelayTxListener: ((linkId: Int, data: ByteArray) -> Unit)? = null

    @Volatile
    var onNativeControlPacketListener: ((originNodeId: Int, hopCount: Int, data: ByteArray) -> Unit)? =
        null

    @Volatile
    var onNativeMusicReceivingChangedListener: ((receiving: Boolean) -> Unit)? = null

    @Volatile
    var onNativeRemoteVoiceActiveListener: ((active: Boolean) -> Unit)? = null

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

    fun randomBytes(length: Int): ByteArray? = nativeRandomBytes(length)

    fun blake2bKeyed(key: ByteArray, msg: ByteArray): ByteArray? = nativeBlake2bKeyed(key, msg)

    fun sealBox(
        localSecret: ByteArray,
        peerPublic: ByteArray,
        nonce: ByteArray,
        plaintext: ByteArray
    ): ByteArray? = nativeSealBox(localSecret, peerPublic, nonce, plaintext)

    fun openBox(
        localSecret: ByteArray,
        peerPublic: ByteArray,
        nonce: ByteArray,
        cipherAndMac: ByteArray
    ): ByteArray? = nativeOpenBox(localSecret, peerPublic, nonce, cipherAndMac)

    fun startMeshEngine(
        port: Int,
        vadThreshold: Float,
        groupMasterKey: ByteArray,
        localNodeId: Int,
        relayEnabled: Boolean,
        defaultTtl: Int,
        isBluetoothRoute: Boolean
    ): Boolean = nativeStartMeshEngine(
        port,
        vadThreshold,
        groupMasterKey,
        localNodeId,
        relayEnabled,
        defaultTtl,
        isBluetoothRoute
    )

    fun stopEngine() = nativeStopEngine()

    fun setMuted(muted: Boolean) = nativeSetMuted(muted)

    fun setVadThreshold(threshold: Float) = nativeSetVadThreshold(threshold)

    fun setBluetoothRoute(isBluetooth: Boolean) = nativeSetBluetoothRoute(isBluetooth)

    fun setMusicShareActive(active: Boolean) = nativeSetMusicShareActive(active)

    fun setMusicListenEnabled(enabled: Boolean) = nativeSetMusicListenEnabled(enabled)

    fun pushMusicPcm(samples: ShortArray, count: Int) = nativePushMusicPcm(samples, count)

    fun addUdpPeer(peerIp: String, port: Int): Boolean = nativeAddUdpPeer(peerIp, port)

    fun removeUdpPeer(peerIp: String) = nativeRemoveUdpPeer(peerIp)

    fun clearUdpPeers() = nativeClearUdpPeers()

    fun addRelayLink(linkId: Int): Boolean = nativeAddRelayLink(linkId)

    fun removeRelayLink(linkId: Int) = nativeRemoveRelayLink(linkId)

    fun injectRelayPacket(linkId: Int, data: ByteArray) = nativeInjectRelayPacket(linkId, data)

    fun sendControlPacket(data: ByteArray): Boolean = nativeSendControlPacket(data)

    /** Reopens Oboe streams after BT route change without dropping mesh links. Returns new session ID. */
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

    /** Invoked by native C++ MeshRouter when a mesh frame must be sent over a BLE L2CAP relay link. */
    @Keep
    @JvmStatic
    fun onNativeRelayTx(linkId: Int, data: ByteArray) {
        if (linkId > 0) {
            onNativeRelayTxListener?.invoke(linkId, data)
        }
    }

    /** Invoked by native C++ rxLoop when an authenticated Group Control packet (0x23) arrives. */
    @Keep
    @JvmStatic
    fun onNativeControlPacket(originNodeId: Int, hopCount: Int, data: ByteArray) {
        onNativeControlPacketListener?.invoke(originNodeId, hopCount, data)
    }

    /** Invoked by native C++ only on transition when remote music starts or times out. */
    @Keep
    @JvmStatic
    fun onNativeMusicReceivingChanged(receiving: Boolean) {
        onNativeMusicReceivingChangedListener?.invoke(receiving)
    }

    /** Invoked by native C++ only on transition while Host shares music so local media ducks. */
    @Keep
    @JvmStatic
    fun onNativeRemoteVoiceActive(active: Boolean) {
        onNativeRemoteVoiceActiveListener?.invoke(active)
    }

    private external fun nativeGenerateKeyPair(): ByteArray?
    private external fun nativeRandomBytes(length: Int): ByteArray?
    private external fun nativeBlake2bKeyed(key: ByteArray, msg: ByteArray): ByteArray?
    private external fun nativeSealBox(
        localSecret: ByteArray,
        peerPublic: ByteArray,
        nonce: ByteArray,
        plaintext: ByteArray
    ): ByteArray?
    private external fun nativeOpenBox(
        localSecret: ByteArray,
        peerPublic: ByteArray,
        nonce: ByteArray,
        cipherAndMac: ByteArray
    ): ByteArray?
    private external fun nativeStartMeshEngine(
        port: Int,
        vadThreshold: Float,
        groupMasterKey: ByteArray,
        localNodeId: Int,
        relayEnabled: Boolean,
        defaultTtl: Int,
        isBluetoothRoute: Boolean
    ): Boolean
    private external fun nativeStopEngine()
    private external fun nativeSetMuted(muted: Boolean)
    private external fun nativeSetVadThreshold(threshold: Float)
    private external fun nativeSetBluetoothRoute(isBluetooth: Boolean)
    private external fun nativeSetMusicShareActive(active: Boolean)
    private external fun nativeSetMusicListenEnabled(enabled: Boolean)
    private external fun nativePushMusicPcm(samples: ShortArray, count: Int)
    private external fun nativeAddUdpPeer(peerIp: String, port: Int): Boolean
    private external fun nativeRemoveUdpPeer(peerIp: String)
    private external fun nativeClearUdpPeers()
    private external fun nativeAddRelayLink(linkId: Int): Boolean
    private external fun nativeRemoveRelayLink(linkId: Int)
    private external fun nativeInjectRelayPacket(linkId: Int, data: ByteArray)
    private external fun nativeSendControlPacket(data: ByteArray): Boolean
    private external fun nativeRestartAudioStreams(): Int
    private external fun nativeGetInputSessionId(): Int
    private external fun nativeIsRunning(): Boolean
}
