package com.motolink.intercom.network

import android.annotation.SuppressLint
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.wifi.WifiManager
import android.net.wifi.WpsInfo
import android.net.wifi.p2p.WifiP2pConfig
import android.net.wifi.p2p.WifiP2pDevice
import android.net.wifi.p2p.WifiP2pInfo
import android.net.wifi.p2p.WifiP2pManager
import android.os.Build
import android.os.Looper
import android.util.Log
import androidx.core.content.ContextCompat
import com.motolink.intercom.audio.NativeAudioBridge
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withTimeoutOrNull
import java.io.IOException
import java.net.BindException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.SocketTimeoutException
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlin.coroutines.resume

/**
 * Dual-mode local peer discovery engineered for reliability across Android OEMs
 * (Xiaomi/Redmi MIUI/HyperOS, Vivo, Realme, Samsung, OnePlus, Motorola, Pixel).
 *
 * 1. Wi-Fi Direct (Primary):
 *    - Host creates a deterministic group (`DIRECT-ML-MotoLink` / `MotoLink5GHz`) preferring
 *      5 GHz (`GROUP_OWNER_BAND_5GHZ`) with automatic fallback to `GROUP_OWNER_BAND_AUTO` and
 *      legacy `createGroup()`. Immediately starts the UDP handshake listener (does not depend
 *      solely on `CONNECTION_STATE_CHANGE` broadcasts, which OEM ROMs can drop or deny).
 *    - Joiner uses Android 10+ direct SSID/passphrase join (no WPS popup, no random peer pick),
 *      falls back to `discoverPeers()` + peer selection, and actively polls
 *      `requestConnectionInfo()` so `groupOwnerAddress == null` races never fail the session.
 * 2. Hotspot / Local LAN (Secondary):
 *    - UDP broadcast discovery across `255.255.255.255` and all active IPv4 subnet broadcasts.
 *
 * Zero `WIFI_MODE_FULL_HIGH_PERF` locks are ever acquired.
 */
class PeerDiscoveryManager(
    private val context: Context,
    private val scope: CoroutineScope,
    private val onStatus: (String) -> Unit,
    private val onPeerFound: (
        peerIp: String,
        localSecretKey: ByteArray,
        localPublicKey: ByteArray,
        peerPublicKey: ByteArray
    ) -> Unit,
    private val onError: (String) -> Unit
) {
    private val appContext = context.applicationContext
    private val wifiManager: WifiManager? =
        appContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
    private val wifiP2pManager: WifiP2pManager? =
        appContext.getSystemService(Context.WIFI_P2P_SERVICE) as? WifiP2pManager

    private var channel: WifiP2pManager.Channel? = null
    private var p2pReceiverRegistered = false

    private val sessionGen = AtomicLong(0L)
    @Volatile
    private var peerFoundEmitted = false
    @Volatile
    private var isHostRole = false
    @Volatile
    private var connectAttemptInFlight = false
    @Volatile
    private var handshakeStarted = false
    @Volatile
    private var currentPeerInfoIp: String? = null

    private var flowJob: Job? = null
    private var connectionPollJob: Job? = null
    private var discoveryJob: Job? = null
    @Volatile
    private var discoverySocket: DatagramSocket? = null

    @Volatile
    private var localSecretKey: ByteArray? = null
    @Volatile
    private var localPublicKey: ByteArray? = null
    @Volatile
    private var localPublicHex: String = ""

    private val p2pReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            val gen = sessionGen.get()
            val mgr = wifiP2pManager ?: return
            val ch = channel ?: return
            when (intent?.action) {
                WifiP2pManager.WIFI_P2P_STATE_CHANGED_ACTION -> {
                    val state = intent.getIntExtra(WifiP2pManager.EXTRA_WIFI_STATE, -1)
                    if (state == WifiP2pManager.WIFI_P2P_STATE_DISABLED && !isWifiEnabled()) {
                        postError(gen, "Please turn ON Wi-Fi on both phones")
                    }
                }

                WifiP2pManager.WIFI_P2P_PEERS_CHANGED_ACTION -> {
                    if (!isHostRole && !connectAttemptInFlight && !peerFoundEmitted) {
                        requestAndConnectPeer(gen, mgr, ch)
                    }
                }

                WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION -> {
                    if (peerFoundEmitted) return
                    mgr.requestConnectionInfo(ch) { info ->
                        if (gen == sessionGen.get() && info != null && info.groupFormed) {
                            handleGroupFormed(gen, info)
                        }
                    }
                }
            }
        }
    }

    @SuppressLint("MissingPermission")
    fun startHostWifiDirect() {
        stop()
        val gen = sessionGen.get()
        if (!ensureWifiReady(gen)) return
        if (!initEphemeralKeys(gen)) return

        val mgr = wifiP2pManager ?: run {
            postError(gen, "Wi-Fi Direct not supported. Use Hotspot LAN mode.")
            return
        }
        val ch = mgr.initialize(appContext, Looper.getMainLooper(), null)
        channel = ch
        isHostRole = true
        peerFoundEmitted = false
        connectAttemptInFlight = false
        handshakeStarted = false
        currentPeerInfoIp = null

        registerP2pReceiver()
        postStatus(gen, "Preparing 5 GHz Wi-Fi Direct group…")

        flowJob = scope.launch(Dispatchers.Main.immediate) {
            removeStaleGroupIfPresent(mgr, ch)
            if (!isActive || gen != sessionGen.get()) return@launch

            val result = createHostGroupWithRetries(gen, mgr, ch)
            if (!isActive || gen != sessionGen.get()) return@launch

            if (!result.success) {
                postError(
                    gen,
                    "Wi-Fi Direct failed (${reasonText(result.reason)}). Retry or use Hotspot LAN mode."
                )
                return@launch
            }

            if (result.is5Ghz) {
                postStatus(gen, "Hosting (5 GHz). Tap JOIN RIDE on pillion phone.")
            } else {
                postStatus(gen, "Hosting. Tap JOIN RIDE on pillion phone.")
            }

            // Start the UDP handshake listener IMMEDIATELY without waiting for
            // CONNECTION_STATE_CHANGE broadcast (OEM ROMs like MIUI can drop/deny it).
            startWifiDirectGoHandshake(gen)
            startConnectionInfoPolling(gen, mgr, ch, intervalMs = 600L)
        }
    }

    @SuppressLint("MissingPermission")
    fun startJoinWifiDirect() {
        stop()
        val gen = sessionGen.get()
        if (!ensureWifiReady(gen)) return
        if (!initEphemeralKeys(gen)) return

        val mgr = wifiP2pManager ?: run {
            postError(gen, "Wi-Fi Direct not supported. Use Hotspot LAN mode.")
            return
        }
        val ch = mgr.initialize(appContext, Looper.getMainLooper(), null)
        channel = ch
        isHostRole = false
        peerFoundEmitted = false
        connectAttemptInFlight = false
        handshakeStarted = false
        currentPeerInfoIp = null

        registerP2pReceiver()
        postStatus(gen, "Connecting to rider phone…")
        startConnectionInfoPolling(gen, mgr, ch, intervalMs = 500L)

        flowJob = scope.launch(Dispatchers.Main.immediate) {
            // If already attached to a MotoLink group, let polling/handshake take over immediately.
            val existingInfo = requestConnectionInfoSuspend(mgr, ch)
            if (!isActive || gen != sessionGen.get()) return@launch
            if (existingInfo != null && existingInfo.groupFormed) {
                handleGroupFormed(gen, existingInfo)
                return@launch
            }

            removeStaleGroupIfPresent(mgr, ch)
            if (!isActive || gen != sessionGen.get()) return@launch

            var attempt = 0
            var discoveryStarted = false
            while (isActive && gen == sessionGen.get() && !peerFoundEmitted && !handshakeStarted) {
                attempt++

                // Fast path (Android 10+): connect straight to Host's deterministic SSID/passphrase.
                // Zero invitation popup and never accidentally connects to a stranger's TV/phone.
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && attempt <= 3) {
                    val directConfig = buildDirectJoinConfig()
                    if (directConfig != null) {
                        postStatus(gen, "Joining MotoLink host (attempt $attempt)…")
                        val reason = connectSuspend(mgr, ch, directConfig)
                        Log.i(TAG, "Direct SSID connect attempt $attempt -> ${reasonText(reason)}")
                        if (reason == ACTION_OK) {
                            // Give P2P negotiation + DHCP up to 4.5 s before retrying
                            waitUntilHandshakeOrTimeout(gen, 4500L)
                            if (!isActive || gen != sessionGen.get() || peerFoundEmitted || handshakeStarted) {
                                return@launch
                            }
                            continue
                        }
                        if (reason == WifiP2pManager.BUSY) {
                            delay(700L)
                            continue
                        }
                    }
                }

                // Fallback path: peer discovery + matching MotoLink/Group Owner peer
                if (!discoveryStarted || attempt % 3 == 0) {
                    postStatus(gen, "Scanning nearby Wi-Fi Direct peers…")
                    val discReason = discoverPeersSuspend(mgr, ch)
                    Log.i(TAG, "discoverPeers attempt $attempt -> ${reasonText(discReason)}")
                    discoveryStarted = (discReason == ACTION_OK)
                    if (discReason == ACTION_OK) {
                        requestAndConnectPeer(gen, mgr, ch)
                    }
                } else {
                    requestAndConnectPeer(gen, mgr, ch)
                }

                waitUntilHandshakeOrTimeout(gen, 3000L)
            }
        }
    }

    /**
     * Hotspot / Local LAN UDP broadcast discovery.
     * Finds the other phone in < 1 second across 255.255.255.255 and subnet broadcast addresses.
     */
    fun startHotspotLanDiscovery() {
        stop()
        val gen = sessionGen.get()
        peerFoundEmitted = false
        if (!initEphemeralKeys(gen)) return
        postStatus(gen, "Scanning hotspot / LAN for MotoLink peer…")

        val nodeId = UUID.randomUUID().toString().take(8)
        val helloBytes = "$LAN_HELLO_PREFIX$nodeId:$localPublicHex".toByteArray(Charsets.UTF_8)
        val ackBytes = "$LAN_ACK_PREFIX$nodeId:$localPublicHex".toByteArray(Charsets.UTF_8)

        discoveryJob = scope.launch(Dispatchers.IO) {
            var socket: DatagramSocket? = null
            try {
                socket = createDiscoverySocketWithRetry(broadcast = true)
                if (socket == null) {
                    postError(gen, "Discovery port busy. Please retry.")
                    return@launch
                }
                discoverySocket = socket
                val buf = ByteArray(256)
                var lastBroadcastMs = 0L

                while (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                    val now = System.currentTimeMillis()
                    if (now - lastBroadcastMs >= 500L) {
                        lastBroadcastMs = now
                        sendToAllBroadcastTargets(socket, helloBytes)
                    }

                    try {
                        val packet = DatagramPacket(buf, buf.size)
                        socket.receive(packet)
                        val msg = String(packet.data, 0, packet.length, Charsets.UTF_8).trim()

                        val isHello = msg.startsWith(LAN_HELLO_PREFIX)
                        val isAck = msg.startsWith(LAN_ACK_PREFIX)
                        if (!isHello && !isAck) continue

                        val rest = if (isHello) {
                            msg.removePrefix(LAN_HELLO_PREFIX)
                        } else {
                            msg.removePrefix(LAN_ACK_PREFIX)
                        }
                        val parts = rest.split(":", limit = 2)
                        if (parts.size != 2) continue
                        val remoteId = parts[0]
                        if (remoteId.isBlank() || remoteId == nodeId) continue
                        val peerPub = decodeHexKey(parts[1]) ?: continue

                        val peerAddr = packet.address
                        val peerIp = peerAddr.hostAddress ?: continue
                        if (isLocalAddress(peerAddr)) continue

                        // Reply with several unicast ACKs so the peer transitions immediately too
                        repeat(3) {
                            runCatching {
                                socket.send(
                                    DatagramPacket(ackBytes, ackBytes.size, peerAddr, DISCOVERY_PORT)
                                )
                            }
                        }
                        postPeerFound(gen, peerIp, peerPub)
                        return@launch
                    } catch (_: SocketTimeoutException) {
                        // Next loop iteration sends another broadcast
                    } catch (io: IOException) {
                        if (!isActive || gen != sessionGen.get()) return@launch
                        Log.w(TAG, "Transient LAN socket error: ${io.message}")
                        delay(250L)
                    }
                }
            } catch (t: Throwable) {
                if (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                    Log.w(TAG, "Hotspot LAN discovery error", t)
                    postError(gen, "LAN discovery failed. Verify both phones share the same hotspot.")
                }
            } finally {
                runCatching { socket?.close() }
                if (discoverySocket === socket) discoverySocket = null
            }
        }
    }

    @SuppressLint("MissingPermission")
    fun stop() {
        sessionGen.incrementAndGet()

        flowJob?.cancel()
        flowJob = null

        connectionPollJob?.cancel()
        connectionPollJob = null

        discoveryJob?.cancel()
        discoveryJob = null

        runCatching { discoverySocket?.close() }
        discoverySocket = null

        val mgr = wifiP2pManager
        val ch = channel
        channel = null

        if (mgr != null && ch != null) {
            runCatching { mgr.stopPeerDiscovery(ch, null) }
            runCatching { mgr.cancelConnect(ch, null) }
            runCatching { mgr.removeGroup(ch, null) }
            // Close the channel slightly later so the async IPC teardown commands reach WifiP2pService.
            scope.launch(Dispatchers.Main.immediate) {
                delay(200L)
                runCatching { ch.close() }
            }
        }

        if (p2pReceiverRegistered) {
            runCatching { context.unregisterReceiver(p2pReceiver) }
            p2pReceiverRegistered = false
        }

        isHostRole = false
        connectAttemptInFlight = false
        handshakeStarted = false
        peerFoundEmitted = false
        currentPeerInfoIp = null
        clearEphemeralKeys()
    }

    private fun ensureWifiReady(gen: Long): Boolean {
        if (!isWifiEnabled()) {
            postError(gen, "Please turn ON Wi-Fi on both phones")
            return false
        }
        return true
    }

    private fun isWifiEnabled(): Boolean {
        return try {
            wifiManager?.isWifiEnabled ?: true
        } catch (_: Throwable) {
            true
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun removeStaleGroupIfPresent(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ) {
        val group = requestGroupInfoSuspend(mgr, ch) ?: return
        Log.i(TAG, "Removing stale P2P group: ${group.networkName}")
        removeGroupSuspend(mgr, ch)
        // Give wpa_supplicant & p2p0.DHCP time to finish tearing down before createGroup/connect
        delay(500L)
    }

    private data class GroupCreateResult(val success: Boolean, val is5Ghz: Boolean, val reason: Int)

    @SuppressLint("MissingPermission")
    private suspend fun createHostGroupWithRetries(
        gen: Long,
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ): GroupCreateResult {
        var lastReason = WifiP2pManager.ERROR

        // Attempt 1: 5 GHz with deterministic SSID/passphrase (avoids 2.4 GHz BT interference)
        val config5Ghz = buildHostConfig(use5Ghz = true)
        if (config5Ghz != null) {
            for (attempt in 1..3) {
                if (gen != sessionGen.get()) return GroupCreateResult(false, false, lastReason)
                val reason = createGroupSuspend(mgr, ch, config5Ghz)
                Log.i(TAG, "5 GHz createGroup attempt $attempt -> ${reasonText(reason)}")
                if (reason == ACTION_OK) return GroupCreateResult(true, is5Ghz = true, ACTION_OK)
                lastReason = reason
                if (reason != WifiP2pManager.BUSY && reason != WifiP2pManager.ERROR) {
                    break
                }
                delay(600L)
            }
        }

        // Fallback 1: Auto band with the SAME deterministic SSID/passphrase (zero-popup direct join)
        val configAuto = buildHostConfig(use5Ghz = false)
        if (configAuto != null) {
            for (attempt in 1..2) {
                if (gen != sessionGen.get()) return GroupCreateResult(false, false, lastReason)
                val reason = createGroupSuspend(mgr, ch, configAuto)
                Log.i(TAG, "Auto-band createGroup attempt $attempt -> ${reasonText(reason)}")
                if (reason == ACTION_OK) return GroupCreateResult(true, is5Ghz = false, ACTION_OK)
                lastReason = reason
                delay(600L)
            }
        }

        // Fallback 2: legacy createGroup() without custom config
        if (gen != sessionGen.get()) return GroupCreateResult(false, false, lastReason)
        val legacyReason = createGroupSuspend(mgr, ch, null)
        Log.i(TAG, "Legacy createGroup -> ${reasonText(legacyReason)}")
        return GroupCreateResult(legacyReason == ACTION_OK, is5Ghz = false, legacyReason)
    }

    private fun buildHostConfig(use5Ghz: Boolean): WifiP2pConfig? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        return try {
            val band = if (use5Ghz) {
                WifiP2pConfig.GROUP_OWNER_BAND_5GHZ
            } else {
                WifiP2pConfig.GROUP_OWNER_BAND_AUTO
            }
            WifiP2pConfig.Builder()
                .setNetworkName(P2P_GROUP_NAME)
                .setPassphrase(P2P_PASSPHRASE)
                .setGroupOperatingBand(band)
                .build()
        } catch (t: Throwable) {
            Log.w(TAG, "WifiP2pConfig build failed (use5Ghz=$use5Ghz)", t)
            null
        }
    }

    private fun buildDirectJoinConfig(): WifiP2pConfig? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        return try {
            WifiP2pConfig.Builder()
                .setNetworkName(P2P_GROUP_NAME)
                .setPassphrase(P2P_PASSPHRASE)
                .build()
        } catch (t: Throwable) {
            Log.w(TAG, "Direct join WifiP2pConfig build failed", t)
            null
        }
    }

    private fun startConnectionInfoPolling(
        gen: Long,
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel,
        intervalMs: Long
    ) {
        connectionPollJob?.cancel()
        connectionPollJob = scope.launch(Dispatchers.Main.immediate) {
            while (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                delay(intervalMs)
                if (!isActive || gen != sessionGen.get() || peerFoundEmitted) break
                val info = requestConnectionInfoSuspend(mgr, ch)
                if (info != null && info.groupFormed) {
                    handleGroupFormed(gen, info)
                }
            }
        }
    }

    private suspend fun waitUntilHandshakeOrTimeout(gen: Long, timeoutMs: Long) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (gen == sessionGen.get() && !peerFoundEmitted && !handshakeStarted) {
            if (System.currentTimeMillis() >= deadline) return
            delay(200L)
        }
    }

    @SuppressLint("MissingPermission")
    private fun requestAndConnectPeer(gen: Long, mgr: WifiP2pManager, ch: WifiP2pManager.Channel) {
        mgr.requestPeers(ch) { peerList ->
            if (gen != sessionGen.get() || connectAttemptInFlight || peerFoundEmitted || handshakeStarted) {
                return@requestPeers
            }
            val devices = peerList.deviceList
            if (devices.isEmpty()) return@requestPeers

            val target = pickBestPeer(devices) ?: return@requestPeers
            connectAttemptInFlight = true
            postStatus(gen, "Connecting to ${target.deviceName.ifBlank { "Rider" }}…")

            val config = WifiP2pConfig().apply {
                deviceAddress = target.deviceAddress
                wps.setup = WpsInfo.PBC
                groupOwnerIntent = 0  // Prefer the HOST phone to stay Group Owner
            }

            mgr.connect(ch, config, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    Log.i(TAG, "Wi-Fi Direct connect initiated to ${target.deviceAddress}")
                    // Allow retry later if negotiation silently times out
                    scope.launch(Dispatchers.Main.immediate) {
                        delay(5000L)
                        if (gen == sessionGen.get() && !handshakeStarted && !peerFoundEmitted) {
                            connectAttemptInFlight = false
                        }
                    }
                }

                override fun onFailure(reason: Int) {
                    Log.w(TAG, "Wi-Fi Direct connect failed (${reasonText(reason)})")
                    connectAttemptInFlight = false
                }
            })
        }
    }

    private fun pickBestPeer(devices: Collection<WifiP2pDevice>): WifiP2pDevice? {
        return devices.firstOrNull {
            it.deviceName.contains("MotoLink", ignoreCase = true) ||
                it.deviceName.contains("DIRECT-ML", ignoreCase = true)
        } ?: devices.firstOrNull { it.isGroupOwner }
            ?: devices.firstOrNull()
    }

    private fun handleGroupFormed(gen: Long, info: WifiP2pInfo) {
        if (gen != sessionGen.get() || peerFoundEmitted) return

        val goIp = info.groupOwnerAddress?.hostAddress
        if (info.isGroupOwner) {
            if (!handshakeStarted) {
                handshakeStarted = true
                postStatus(gen, "Group ready. Waiting for peer handshake…")
                startWifiDirectGoHandshake(gen)
            }
            return
        }

        // Group formed on Joiner, but p2p0 tethering takes ~30-200 ms to assign GO IP.
        // Do NOT emit an error here — keep polling until groupOwnerAddress is populated.
        if (goIp.isNullOrBlank()) {
            postStatus(gen, "Group formed, waiting for host IP…")
            return
        }

        if (!handshakeStarted || currentPeerInfoIp != goIp) {
            handshakeStarted = true
            currentPeerInfoIp = goIp
            postStatus(gen, "Handshaking with host ($goIp)…")
            startWifiDirectClientHandshake(gen, goIp)
        }
    }

    private fun startWifiDirectGoHandshake(gen: Long) {
        if (discoveryJob?.isActive == true && isHostRole) return
        discoveryJob?.cancel()
        discoveryJob = scope.launch(Dispatchers.IO) {
            var socket: DatagramSocket? = null
            try {
                socket = createDiscoverySocketWithRetry(broadcast = false)
                if (socket == null) {
                    postError(gen, "Handshake port busy. Please retry.")
                    return@launch
                }
                discoverySocket = socket
                val buf = ByteArray(256)
                val ackBytes = "$P2P_ACK_PREFIX$localPublicHex".toByteArray(Charsets.UTF_8)

                var ackUntilMs = 0L
                while (isActive && gen == sessionGen.get()) {
                    if (peerFoundEmitted && System.currentTimeMillis() >= ackUntilMs) {
                        return@launch
                    }

                    try {
                        val packet = DatagramPacket(buf, buf.size)
                        socket.receive(packet)
                        val msg = String(packet.data, 0, packet.length, Charsets.UTF_8).trim()
                        if (msg.startsWith(P2P_HELLO_PREFIX)) {
                            val peerPub = decodeHexKey(msg.removePrefix(P2P_HELLO_PREFIX)) ?: continue
                            val peerAddr = packet.address
                            val peerIp = peerAddr.hostAddress ?: continue
                            repeat(3) {
                                runCatching {
                                    socket.send(
                                        DatagramPacket(ackBytes, ackBytes.size, peerAddr, DISCOVERY_PORT)
                                    )
                                }
                            }
                            if (!peerFoundEmitted) {
                                ackUntilMs = System.currentTimeMillis() + 1500L
                                postPeerFound(gen, peerIp, peerPub)
                            }
                        }
                    } catch (_: SocketTimeoutException) {
                        // Keep waiting / finishing ACK tail cleanly
                    } catch (io: IOException) {
                        if (!isActive || gen != sessionGen.get()) return@launch
                        Log.w(TAG, "Transient GO UDP handshake error: ${io.message}")
                        delay(250L)
                    }
                }
            } catch (t: Throwable) {
                if (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                    Log.w(TAG, "GO UDP handshake error", t)
                    postError(gen, "Handshake error. Try Hotspot LAN mode.")
                }
            } finally {
                runCatching { socket?.close() }
                if (discoverySocket === socket) discoverySocket = null
            }
        }
    }

    private fun startWifiDirectClientHandshake(gen: Long, groupOwnerIp: String) {
        discoveryJob?.cancel()
        discoveryJob = scope.launch(Dispatchers.IO) {
            var socket: DatagramSocket? = null
            try {
                socket = createDiscoverySocketWithRetry(broadcast = false)
                if (socket == null) {
                    postError(gen, "Handshake port busy. Please retry.")
                    return@launch
                }
                discoverySocket = socket
                val goAddr = InetAddress.getByName(groupOwnerIp)
                val helloBytes = "$P2P_HELLO_PREFIX$localPublicHex".toByteArray(Charsets.UTF_8)
                val buf = ByteArray(256)

                while (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                    try {
                        socket.send(
                            DatagramPacket(helloBytes, helloBytes.size, goAddr, DISCOVERY_PORT)
                        )
                        val packet = DatagramPacket(buf, buf.size)
                        socket.receive(packet)
                        val msg = String(packet.data, 0, packet.length, Charsets.UTF_8).trim()
                        if (msg.startsWith(P2P_ACK_PREFIX)) {
                            val peerPub = decodeHexKey(msg.removePrefix(P2P_ACK_PREFIX)) ?: continue
                            postPeerFound(gen, groupOwnerIp, peerPub)
                            return@launch
                        }
                    } catch (_: SocketTimeoutException) {
                        // Re-send HELLO quickly
                    } catch (io: IOException) {
                        if (!isActive || gen != sessionGen.get()) return@launch
                        // Momentary ENETUNREACH while p2p0 interface/route finishes setup is normal.
                        Log.w(TAG, "Transient client UDP handshake error: ${io.message}")
                    }
                    delay(250L)
                }
            } catch (t: Throwable) {
                if (isActive && gen == sessionGen.get() && !peerFoundEmitted) {
                    Log.w(TAG, "Client UDP handshake error", t)
                    postError(gen, "Handshake error. Try Hotspot LAN mode.")
                }
            } finally {
                runCatching { socket?.close() }
                if (discoverySocket === socket) discoverySocket = null
            }
        }
    }

    private suspend fun createDiscoverySocketWithRetry(broadcast: Boolean): DatagramSocket? {
        for (attempt in 1..5) {
            try {
                return DatagramSocket(null).apply {
                    reuseAddress = true
                    soTimeout = 300
                    if (broadcast) this.broadcast = true
                    bind(InetSocketAddress(DISCOVERY_PORT))
                }
            } catch (be: BindException) {
                Log.w(TAG, "Port $DISCOVERY_PORT busy on attempt $attempt: ${be.message}")
                delay(200L)
            }
        }
        return null
    }

    private fun registerP2pReceiver() {
        if (p2pReceiverRegistered) return
        val filter = IntentFilter().apply {
            addAction(WifiP2pManager.WIFI_P2P_STATE_CHANGED_ACTION)
            addAction(WifiP2pManager.WIFI_P2P_PEERS_CHANGED_ACTION)
            addAction(WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION)
        }
        ContextCompat.registerReceiver(
            context,
            p2pReceiver,
            filter,
            ContextCompat.RECEIVER_EXPORTED
        )
        p2pReceiverRegistered = true
    }

    private fun sendToAllBroadcastTargets(socket: DatagramSocket, data: ByteArray) {
        val targets = mutableSetOf<InetAddress>()
        runCatching { targets.add(InetAddress.getByName("255.255.255.255")) }

        try {
            val interfaces = NetworkInterface.getNetworkInterfaces()
            while (interfaces != null && interfaces.hasMoreElements()) {
                val nif = interfaces.nextElement()
                if (!nif.isUp || nif.isLoopback) continue
                for (ifAddr in nif.interfaceAddresses) {
                    val bcast = ifAddr.broadcast
                    if (bcast is Inet4Address) {
                        targets.add(bcast)
                    }
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to enumerate broadcast interfaces", t)
        }

        for (target in targets) {
            runCatching { socket.send(DatagramPacket(data, data.size, target, DISCOVERY_PORT)) }
        }
    }

    private fun isLocalAddress(addr: InetAddress): Boolean {
        return try {
            NetworkInterface.getByInetAddress(addr) != null
        } catch (_: Throwable) {
            false
        }
    }

    private fun postStatus(gen: Long, message: String) {
        scope.launch(Dispatchers.Main.immediate) {
            if (gen == sessionGen.get()) {
                onStatus(message)
            }
        }
    }

    private fun postError(gen: Long, message: String) {
        scope.launch(Dispatchers.Main.immediate) {
            if (gen == sessionGen.get()) {
                onError(message)
            }
        }
    }

    private fun postPeerFound(gen: Long, peerIp: String, peerPublicKey: ByteArray) {
        if (gen != sessionGen.get() || peerFoundEmitted) return
        val secretCopy = localSecretKey?.copyOf() ?: run {
            postError(gen, "Failed to read E2EE session key")
            return
        }
        val publicCopy = localPublicKey?.copyOf() ?: run {
            secretCopy.fill(0)
            postError(gen, "Failed to read E2EE public key")
            return
        }
        peerFoundEmitted = true
        localSecretKey?.fill(0)
        localSecretKey = null
        Log.i(TAG, "Peer discovered with E2EE key: $peerIp")
        scope.launch(Dispatchers.Main.immediate) {
            if (gen == sessionGen.get()) {
                onPeerFound(peerIp, secretCopy, publicCopy, peerPublicKey)
            } else {
                secretCopy.fill(0)
            }
        }
    }

    private fun initEphemeralKeys(gen: Long): Boolean {
        val pair = NativeAudioBridge.generateKeyPair()
        if (pair == null || pair.first.size != KEY_BYTES || pair.second.size != KEY_BYTES) {
            postError(gen, "Failed to generate E2EE session key")
            return false
        }
        clearEphemeralKeys()
        localSecretKey = pair.first
        localPublicKey = pair.second
        localPublicHex = encodeHexKey(pair.second)
        return true
    }

    private fun clearEphemeralKeys() {
        localSecretKey?.fill(0)
        localSecretKey = null
        localPublicKey = null
        localPublicHex = ""
    }

    private fun encodeHexKey(bytes: ByteArray): String {
        val hex = CharArray(bytes.size * 2)
        val digits = "0123456789abcdef"
        for (i in bytes.indices) {
            val v = bytes[i].toInt() and 0xFF
            hex[i * 2] = digits[v ushr 4]
            hex[i * 2 + 1] = digits[v and 0x0F]
        }
        return String(hex)
    }

    private fun decodeHexKey(hex: String): ByteArray? {
        if (hex.length != KEY_BYTES * 2) return null
        val out = ByteArray(KEY_BYTES)
        for (i in 0 until KEY_BYTES) {
            val hi = hex[i * 2].digitToIntOrNull(16) ?: return null
            val lo = hex[i * 2 + 1].digitToIntOrNull(16) ?: return null
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }

    @SuppressLint("MissingPermission")
    private suspend fun requestGroupInfoSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ) = withTimeoutOrNull(1500L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            mgr.requestGroupInfo(ch) { group ->
                if (resumed.compareAndSet(false, true) && cont.isActive) {
                    cont.resume(group)
                }
            }
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun requestConnectionInfoSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ) = withTimeoutOrNull(1500L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            mgr.requestConnectionInfo(ch) { info ->
                if (resumed.compareAndSet(false, true) && cont.isActive) {
                    cont.resume(info)
                }
            }
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun removeGroupSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ): Int = withTimeoutOrNull(2500L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            mgr.removeGroup(ch, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(reason)
                }
            })
        }
    } ?: WifiP2pManager.ERROR

    @SuppressLint("MissingPermission")
    private suspend fun createGroupSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel,
        config: WifiP2pConfig?
    ): Int = withTimeoutOrNull(4000L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            val listener = object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(reason)
                }
            }
            if (config != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                mgr.createGroup(ch, config, listener)
            } else {
                mgr.createGroup(ch, listener)
            }
        }
    } ?: WifiP2pManager.ERROR

    @SuppressLint("MissingPermission")
    private suspend fun connectSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel,
        config: WifiP2pConfig
    ): Int = withTimeoutOrNull(4000L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            mgr.connect(ch, config, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(reason)
                }
            })
        }
    } ?: WifiP2pManager.ERROR

    @SuppressLint("MissingPermission")
    private suspend fun discoverPeersSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ): Int = withTimeoutOrNull(3000L) {
        suspendCancellableCoroutine { cont ->
            val resumed = AtomicBoolean(false)
            mgr.discoverPeers(ch, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (resumed.compareAndSet(false, true) && cont.isActive) cont.resume(reason)
                }
            })
        }
    } ?: WifiP2pManager.ERROR

    private fun reasonText(reason: Int): String = when (reason) {
        ACTION_OK -> "OK"
        WifiP2pManager.ERROR -> "ERROR"
        WifiP2pManager.P2P_UNSUPPORTED -> "UNSUPPORTED"
        WifiP2pManager.BUSY -> "BUSY"
        WifiP2pManager.NO_SERVICE_REQUESTS -> "NO_SERVICE_REQUESTS"
        else -> "CODE_$reason"
    }

    companion object {
        private const val TAG = "MotoLinkDiscovery"
        const val DISCOVERY_PORT = 45678
        const val AUDIO_PORT = 45679

        private const val ACTION_OK = -1
        private const val KEY_BYTES = 32
        private const val P2P_GROUP_NAME = "DIRECT-ML-MotoLink"
        private const val P2P_PASSPHRASE = "MotoLink5GHz"
        private const val P2P_HELLO_PREFIX = "MLNK_HELLO2:"
        private const val P2P_ACK_PREFIX = "MLNK_ACK2:"
        private const val LAN_HELLO_PREFIX = "MLNK_LAN_HELLO2:"
        private const val LAN_ACK_PREFIX = "MLNK_LAN_ACK2:"
    }
}
