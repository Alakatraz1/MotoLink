package com.motolink.intercom.network

import android.annotation.SuppressLint
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothServerSocket
import android.bluetooth.BluetoothSocket
import android.content.Context
import android.util.Log
import com.motolink.intercom.audio.NativeAudioBridge
import com.motolink.intercom.util.PermissionHelper
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.IOException
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicInteger

/**
 * Multi-hop relay bridge over BLE L2CAP Connection-Oriented Channels (API 29+, zero pairing).
 * Allows riders out of Wi-Fi Direct range (e.g. R3, R4) to chain through any in-range member
 * (Host <-> R2 <-> R3 <-> R4) concurrently with Wi-Fi Direct AND Bluetooth headset audio.
 *
 * Frame format: [uint16_t BE length][payload bytes]
 * - 0xA1..0xA3 payloads are routed to [onAuthFrame] for PIN / Rejoin authentication.
 * - 0x21..0x23 payloads are injected straight into native C++ MeshRouter via JNI.
 */
class BluetoothRelayManager(
    context: Context,
    private val scope: CoroutineScope,
    private val onAuthFrame: (linkId: Int, frame: ByteArray) -> Unit,
    private val onLinkClosed: (linkId: Int) -> Unit
) {
    private val appContext = context.applicationContext
    private val bluetoothManager: BluetoothManager? =
        appContext.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager

    private val nextLinkId = AtomicInteger(1)
    private var serverSocket: BluetoothServerSocket? = null
    private var acceptJob: Job? = null
    @Volatile
    private var currentPsm: Int = 0

    private class LinkSession(
        val linkId: Int,
        val socket: BluetoothSocket,
        val outQueue: Channel<ByteArray>,
        var readerJob: Job? = null,
        var writerJob: Job? = null
    )

    private val links = ConcurrentHashMap<Int, LinkSession>()

    init {
        NativeAudioBridge.onNativeRelayTxListener = { linkId, data ->
            sendFrame(linkId, data)
        }
    }

    val l2capPsm: Int
        get() = currentPsm

    val activeLinkCount: Int
        get() = links.size

    @SuppressLint("MissingPermission")
    fun startServer(): Int {
        stopServer()
        if (!PermissionHelper.hasBluetoothConnect(appContext)) return 0
        val adapter = bluetoothManager?.adapter ?: return 0
        if (!adapter.isEnabled) return 0

        return try {
            val srv = adapter.listenUsingInsecureL2capChannel()
            serverSocket = srv
            val psm = srv.psm
            currentPsm = psm
            Log.i(TAG, "BLE L2CAP relay server listening (PSM=$psm)")

            acceptJob = scope.launch(Dispatchers.IO) {
                while (isActive) {
                    val socket = try {
                        srv.accept()
                    } catch (e: IOException) {
                        if (isActive) Log.w(TAG, "L2CAP accept ended: ${e.message}")
                        break
                    }
                    if (links.size >= MAX_RELAY_LINKS) {
                        runCatching { socket.close() }
                        continue
                    }
                    registerLink(socket)
                }
            }
            psm
        } catch (t: Throwable) {
            Log.w(TAG, "BLE L2CAP server unavailable on this device", t)
            currentPsm = 0
            0
        }
    }

    fun stopServer() {
        acceptJob?.cancel()
        acceptJob = null
        currentPsm = 0
        runCatching { serverSocket?.close() }
        serverSocket = null
    }

    @SuppressLint("MissingPermission")
    suspend fun connectToPeer(device: BluetoothDevice, psm: Int): Int =
        withContext(Dispatchers.IO) {
            if (psm <= 0 || !PermissionHelper.hasBluetoothConnect(appContext)) return@withContext -1
            if (links.size >= MAX_RELAY_LINKS) return@withContext -1
            var socket: BluetoothSocket? = null
            var watchdog: Job? = null
            try {
                socket = device.createInsecureL2capChannel(psm)
                val sockRef = socket
                watchdog = launch {
                    delay(CONNECT_TIMEOUT_MS)
                    Log.w(TAG, "L2CAP connect timed out after ${CONNECT_TIMEOUT_MS}ms (PSM=$psm)")
                    runCatching { sockRef.close() }
                }
                socket.connect()
                watchdog.cancel()
                watchdog = null
                registerLink(socket)
            } catch (t: Throwable) {
                Log.w(TAG, "L2CAP connect to PSM=$psm failed: ${t.message}")
                runCatching { socket?.close() }
                -1
            } finally {
                watchdog?.cancel()
            }
        }

    fun sendFrame(linkId: Int, frame: ByteArray): Boolean {
        if (frame.isEmpty() || frame.size > MAX_FRAME_BYTES) return false
        val session = links[linkId] ?: return false
        return session.outQueue.trySend(frame).isSuccess
    }

    fun closeLink(linkId: Int): Boolean {
        val session = links.remove(linkId) ?: return false
        session.readerJob?.cancel()
        session.writerJob?.cancel()
        session.outQueue.close()
        runCatching { session.socket.close() }
        NativeAudioBridge.removeRelayLink(linkId)
        Log.i(TAG, "Relay link $linkId closed")
        return true
    }

    fun stopAll() {
        stopServer()
        val ids = links.keys.toList()
        ids.forEach { closeLink(it) }
    }

    fun shutdown() {
        stopAll()
        NativeAudioBridge.onNativeRelayTxListener = null
    }

    private fun registerLink(socket: BluetoothSocket): Int {
        val linkId = nextLinkId.getAndIncrement()
        val queue = Channel<ByteArray>(capacity = 32, onBufferOverflow = BufferOverflow.DROP_OLDEST)
        val session = LinkSession(linkId, socket, queue)
        links[linkId] = session
        Log.i(TAG, "BLE L2CAP relay link $linkId established")

        session.writerJob = scope.launch(Dispatchers.IO) {
            try {
                val out = DataOutputStream(socket.outputStream)
                for (frame in queue) {
                    if (frame.size > MAX_FRAME_BYTES) continue
                    out.writeShort(frame.size)
                    out.write(frame)
                    out.flush()
                }
            } catch (_: IOException) {
                // Handled by cleanup
            } finally {
                if (closeLink(linkId)) {
                    onLinkClosed(linkId)
                }
            }
        }

        session.readerJob = scope.launch(Dispatchers.IO) {
            try {
                val input = DataInputStream(socket.inputStream)
                while (isActive) {
                    val len = input.readUnsignedShort()
                    if (len <= 0 || len > MAX_FRAME_BYTES) {
                        throw IOException("Invalid L2CAP frame size: $len")
                    }
                    val frame = ByteArray(len)
                    input.readFully(frame)
                    val type = frame[0]
                    when {
                        type == GroupAuthProtocol.TYPE_JOIN_REQ ||
                            type == GroupAuthProtocol.TYPE_JOIN_OK ||
                            type == GroupAuthProtocol.TYPE_JOIN_DENY -> {
                            onAuthFrame(linkId, frame)
                        }
                        else -> {
                            NativeAudioBridge.injectRelayPacket(linkId, frame)
                        }
                    }
                }
            } catch (_: IOException) {
                // Peer disconnected or out of range
            } finally {
                if (closeLink(linkId)) {
                    onLinkClosed(linkId)
                }
            }
        }

        return linkId
    }

    companion object {
        private const val TAG = "MotoLinkRelay"
        const val MAX_RELAY_LINKS = 3
        private const val MAX_FRAME_BYTES = 1024
        private const val CONNECT_TIMEOUT_MS = 6_500L
    }
}
