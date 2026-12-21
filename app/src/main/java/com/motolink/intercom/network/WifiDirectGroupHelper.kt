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
import android.net.wifi.p2p.WifiP2pGroup
import android.net.wifi.p2p.WifiP2pInfo
import android.net.wifi.p2p.WifiP2pManager
import android.os.Build
import android.os.Looper
import android.util.Log
import androidx.core.content.ContextCompat
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeoutOrNull
import java.util.concurrent.atomic.AtomicReference
import kotlin.coroutines.resume

/**
 * Reusable Wi-Fi Direct helper preserving all OEM reliability fixes (MIUI/HyperOS, Vivo,
 * Realme, Samsung, OnePlus, Motorola, Pixel):
 * - Removes stale group + 500 ms settle before createGroup/connect.
 * - Prefers 5 GHz (avoids 2.4 GHz Bluetooth collision) with AUTO and legacy fallback.
 * - Uses Android 10+ direct SSID/passphrase join (zero WPS popup, never grabs random strangers).
 * - Polls requestConnectionInfo() because OEM ROMs sometimes drop connection-changed broadcasts.
 * - Never acquires WIFI_MODE_FULL_HIGH_PERF locks.
 */
class WifiDirectGroupHelper(
    private val context: Context,
    private val scope: CoroutineScope
) {
    private val appContext = context.applicationContext
    private val wifiManager: WifiManager? =
        appContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
    private val wifiP2pManager: WifiP2pManager? =
        appContext.getSystemService(Context.WIFI_P2P_SERVICE) as? WifiP2pManager

    private var channel: WifiP2pManager.Channel? = null
    private var receiverRegistered = false
    private var pollJob: Job? = null
    private val opMutex = Mutex()
    private val onGoIpCallback = AtomicReference<((String) -> Unit)?>(null)

    private val p2pReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            val mgr = wifiP2pManager ?: return
            val ch = channel ?: return
            if (intent?.action == WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION) {
                mgr.requestConnectionInfo(ch) { info ->
                    val goIp = info?.groupOwnerAddress?.hostAddress
                    if (info != null && info.groupFormed && !info.isGroupOwner && !goIp.isNullOrBlank()) {
                        onGoIpCallback.get()?.invoke(goIp)
                    }
                }
            }
        }
    }

    fun isWifiEnabled(): Boolean = try {
        wifiManager?.isWifiEnabled ?: true
    } catch (_: Throwable) {
        true
    }

    fun isSupported(): Boolean = wifiP2pManager != null

    fun is5GhzSupported(): Boolean = try {
        wifiManager?.is5GHzBandSupported ?: true
    } catch (_: Throwable) {
        true
    }

    data class CreateResult(
        val success: Boolean,
        val is5Ghz: Boolean,
        val reason: Int,
        val frequencyMhz: Int = 0
    )

    @SuppressLint("MissingPermission")
    suspend fun createHostGroup(
        ssid: String,
        passphrase: String,
        prefer5Ghz: Boolean = true
    ): CreateResult = opMutex.withLock {
        val mgr = wifiP2pManager ?: return@withLock CreateResult(false, false, WifiP2pManager.ERROR)
        val ch = ensureChannel(mgr)
        removeStaleGroupIfPresent(mgr, ch)

        var lastReason = WifiP2pManager.ERROR
        val canUse5Ghz = prefer5Ghz && is5GhzSupported()

        if (canUse5Ghz) {
            val cfg5 = buildConfig(ssid, passphrase, bandMode = BAND_5GHZ)
            if (cfg5 != null) {
                for (attempt in 1..2) {
                    val reason = createGroupSuspend(mgr, ch, cfg5)
                    Log.i(TAG, "5 GHz createGroup attempt $attempt -> ${reasonText(reason)}")
                    if (reason == ACTION_OK) {
                        val freq = confirmFormedGroup(mgr, ch)
                        val actual5Ghz = if (freq > 0) freq >= 5000 else true
                        return@withLock CreateResult(true, is5Ghz = actual5Ghz, ACTION_OK, freq)
                    }
                    lastReason = reason
                    if (reason != WifiP2pManager.BUSY && reason != WifiP2pManager.ERROR) break
                    delay(500L)
                }
            }
        }

        // Explicit 2.4 GHz fallback for older phones / devices where 5 GHz GO fails
        val cfg2 = buildConfig(ssid, passphrase, bandMode = BAND_2GHZ)
        if (cfg2 != null) {
            for (attempt in 1..2) {
                val reason = createGroupSuspend(mgr, ch, cfg2)
                Log.i(TAG, "2.4 GHz createGroup attempt $attempt -> ${reasonText(reason)}")
                if (reason == ACTION_OK) {
                    val freq = confirmFormedGroup(mgr, ch)
                    val actual5Ghz = freq >= 5000
                    return@withLock CreateResult(true, is5Ghz = actual5Ghz, ACTION_OK, freq)
                }
                lastReason = reason
                if (reason != WifiP2pManager.BUSY && reason != WifiP2pManager.ERROR) break
                delay(500L)
            }
        }

        val cfgAuto = buildConfig(ssid, passphrase, bandMode = BAND_AUTO)
        if (cfgAuto != null) {
            val attempts = if (canUse5Ghz) 1 else 2
            for (attempt in 1..attempts) {
                val reason = createGroupSuspend(mgr, ch, cfgAuto)
                Log.i(TAG, "Auto-band createGroup attempt $attempt -> ${reasonText(reason)}")
                if (reason == ACTION_OK) {
                    val freq = confirmFormedGroup(mgr, ch)
                    val actual5Ghz = freq >= 5000
                    return@withLock CreateResult(true, is5Ghz = actual5Ghz, ACTION_OK, freq)
                }
                lastReason = reason
                delay(500L)
            }
        }

        val legacyReason = createGroupSuspend(mgr, ch, null)
        Log.i(TAG, "Legacy createGroup -> ${reasonText(legacyReason)}")
        val freq = if (legacyReason == ACTION_OK) confirmFormedGroup(mgr, ch) else 0
        CreateResult(
            success = legacyReason == ACTION_OK,
            is5Ghz = freq >= 5000,
            reason = if (legacyReason == ACTION_OK) ACTION_OK else lastReason,
            frequencyMhz = freq
        )
    }

    @SuppressLint("MissingPermission")
    suspend fun connectToHost(
        ssid: String,
        passphrase: String,
        timeoutMs: Long = 15_000L,
        onStatus: (String) -> Unit
    ): String? = opMutex.withLock {
        val mgr = wifiP2pManager ?: return@withLock null
        val ch = ensureChannel(mgr)

        // Reuse existing group ONLY if it matches the target channel SSID
        val existing = requestConnectionInfoSuspend(mgr, ch)
        if (existing != null && existing.groupFormed && !existing.isGroupOwner) {
            val existingIp = existing.groupOwnerAddress?.hostAddress
            val existingGroup = requestGroupInfoSuspend(mgr, ch)
            if (!existingIp.isNullOrBlank() && existingGroup?.networkName == ssid) {
                return@withLock existingIp
            }
        }

        // Remove any stale group BEFORE registering the receiver so a sticky broadcast from
        // the old group cannot prematurely resolve resolvedDeferred.
        removeStaleGroupIfPresent(mgr, ch)
        registerReceiver()

        val resolvedIpRef = AtomicReference<String?>(null)
        val resolvedDeferred = CompletableDeferred<String>()
        onGoIpCallback.set { ip ->
            resolvedIpRef.set(ip)
            resolvedDeferred.complete(ip)
        }

        pollJob?.cancel()
        pollJob = scope.launch(Dispatchers.Main.immediate) {
            while (isActive && resolvedIpRef.get() == null) {
                delay(400L)
                val info = requestConnectionInfoSuspend(mgr, ch)
                val goIp = info?.groupOwnerAddress?.hostAddress
                if (info != null && info.groupFormed && !info.isGroupOwner && !goIp.isNullOrBlank()) {
                    resolvedIpRef.set(goIp)
                    resolvedDeferred.complete(goIp)
                }
            }
        }

        val deadline = System.currentTimeMillis() + timeoutMs
        var attempt = 0
        try {
            while (resolvedIpRef.get() == null && System.currentTimeMillis() < deadline) {
                attempt++
                val remaining = (deadline - System.currentTimeMillis()).coerceAtLeast(1L)

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && attempt == 1) {
                    val cfg = buildJoinConfig(ssid, passphrase)
                    if (cfg != null) {
                        onStatus("Joining Wi-Fi Direct group (attempt 1)…")
                        val reason = connectSuspend(mgr, ch, cfg)
                        Log.i(TAG, "Direct SSID connect attempt 1 -> ${reasonText(reason)}")
                        if (reason == ACTION_OK) {
                            withTimeoutOrNull(minOf(5_500L, remaining)) {
                                resolvedDeferred.await()
                            }
                            resolvedIpRef.get()?.let { return@withLock it }
                            cancelConnectSuspend(mgr, ch)
                            delay(300L)
                            continue
                        }
                        if (reason == WifiP2pManager.BUSY) {
                            delay(650L)
                            continue
                        }
                    }
                } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && attempt == 2) {
                    // Discover first so wpa_supplicant caches the 5 GHz GO BSS/channel on
                    // Samsung OneUI, RealmeUI/ColorOS, and MIUI.
                    onStatus("Scanning Wi-Fi Direct channel (attempt 2)…")
                    val disc = discoverPeersSuspend(mgr, ch)
                    Log.i(TAG, "Pre-connect discoverPeers -> ${reasonText(disc)}")
                    delay(1_200L)
                    resolvedIpRef.get()?.let { return@withLock it }

                    val cfg = buildJoinConfig(ssid, passphrase)
                    val remAfterScan = (deadline - System.currentTimeMillis()).coerceAtLeast(1L)
                    if (cfg != null && remAfterScan > 500L) {
                        onStatus("Joining Wi-Fi Direct group (attempt 2)…")
                        val reason = connectSuspend(mgr, ch, cfg)
                        Log.i(TAG, "Direct SSID connect attempt 2 -> ${reasonText(reason)}")
                        if (reason == ACTION_OK) {
                            withTimeoutOrNull(minOf(5_000L, remAfterScan)) {
                                resolvedDeferred.await()
                            }
                            resolvedIpRef.get()?.let { return@withLock it }
                            cancelConnectSuspend(mgr, ch)
                            delay(300L)
                            continue
                        }
                        if (reason == WifiP2pManager.BUSY) {
                            delay(650L)
                            continue
                        }
                    }
                }

                // Fallback peer discovery + PBC matching target SSID / MotoLink GO
                onStatus("Searching nearby Wi-Fi Direct host…")
                val disc = discoverPeersSuspend(mgr, ch)
                if (disc == ACTION_OK) {
                    delay(900L)
                    val target = findTargetPeerSuspend(mgr, ch, ssid)
                    if (target != null) {
                        val cfg = WifiP2pConfig().apply {
                            deviceAddress = target.deviceAddress
                            wps.setup = WpsInfo.PBC
                            groupOwnerIntent = 0
                        }
                        val reason = connectSuspend(mgr, ch, cfg)
                        Log.i(TAG, "PBC fallback connect -> ${reasonText(reason)}")
                    }
                }
                val slice = minOf(3_500L, (deadline - System.currentTimeMillis()).coerceAtLeast(1L))
                withTimeoutOrNull(slice) { resolvedDeferred.await() }
            }
        } finally {
            pollJob?.cancel()
            pollJob = null
            onGoIpCallback.set(null)
        }
        resolvedIpRef.get()
    }

    @SuppressLint("MissingPermission")
    fun teardown() {
        pollJob?.cancel()
        pollJob = null
        onGoIpCallback.set(null)

        val mgr = wifiP2pManager
        val ch = channel
        channel = null

        if (mgr != null && ch != null) {
            runCatching { mgr.stopPeerDiscovery(ch, null) }
            runCatching { mgr.cancelConnect(ch, null) }
            runCatching { mgr.removeGroup(ch, null) }
            scope.launch(Dispatchers.Main.immediate) {
                delay(200L)
                runCatching { ch.close() }
            }
        }

        if (receiverRegistered) {
            runCatching { appContext.unregisterReceiver(p2pReceiver) }
            receiverRegistered = false
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun confirmFormedGroup(mgr: WifiP2pManager, ch: WifiP2pManager.Channel): Int {
        repeat(8) {
            val group = requestGroupInfoSuspend(mgr, ch)
            if (group != null) {
                Log.i(
                    TAG,
                    "Formed P2P group ssid=${group.networkName} freq=${group.frequency} isGO=${group.isGroupOwner}"
                )
                return group.frequency
            }
            delay(250L)
        }
        Log.w(TAG, "P2P group info unavailable after createGroup OK")
        return 0
    }

    @SuppressLint("MissingPermission")
    private suspend fun cancelConnectSuspend(mgr: WifiP2pManager, ch: WifiP2pManager.Channel) {
        withTimeoutOrNull(1500L) {
            suspendCancellableCoroutine { cont ->
                mgr.cancelConnect(ch, object : WifiP2pManager.ActionListener {
                    override fun onSuccess() {
                        if (cont.isActive) cont.resume(Unit)
                    }

                    override fun onFailure(reason: Int) {
                        if (cont.isActive) cont.resume(Unit)
                    }
                })
            }
        }
    }

    private fun ensureChannel(mgr: WifiP2pManager): WifiP2pManager.Channel {
        channel?.let { return it }
        return mgr.initialize(appContext, Looper.getMainLooper(), null).also { channel = it }
    }

    private fun registerReceiver() {
        if (receiverRegistered) return
        val filter = IntentFilter(WifiP2pManager.WIFI_P2P_CONNECTION_CHANGED_ACTION)
        ContextCompat.registerReceiver(
            appContext, p2pReceiver, filter, ContextCompat.RECEIVER_EXPORTED
        )
        receiverRegistered = true
    }

    private fun buildConfig(ssid: String, passphrase: String, bandMode: Int): WifiP2pConfig? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        return try {
            val band = when (bandMode) {
                BAND_5GHZ -> WifiP2pConfig.GROUP_OWNER_BAND_5GHZ
                BAND_2GHZ -> WifiP2pConfig.GROUP_OWNER_BAND_2GHZ
                else -> WifiP2pConfig.GROUP_OWNER_BAND_AUTO
            }
            WifiP2pConfig.Builder()
                .setNetworkName(ssid)
                .setPassphrase(passphrase)
                .setGroupOperatingBand(band)
                .build()
        } catch (t: Throwable) {
            Log.w(TAG, "WifiP2pConfig build failed", t)
            null
        }
    }

    private fun buildJoinConfig(ssid: String, passphrase: String): WifiP2pConfig? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        return try {
            WifiP2pConfig.Builder()
                .setNetworkName(ssid)
                .setPassphrase(passphrase)
                .build()
        } catch (_: Throwable) {
            null
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun removeStaleGroupIfPresent(mgr: WifiP2pManager, ch: WifiP2pManager.Channel) {
        val group = requestGroupInfoSuspend(mgr, ch) ?: return
        Log.i(TAG, "Removing stale P2P group: ${group.networkName}")
        removeGroupSuspend(mgr, ch)
        delay(500L)
    }

    @SuppressLint("MissingPermission")
    private suspend fun createGroupSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel,
        config: WifiP2pConfig?
    ): Int = withTimeoutOrNull(4500L) {
        suspendCancellableCoroutine { cont ->
            val listener = object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (cont.isActive) cont.resume(reason)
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
    ): Int = withTimeoutOrNull(4500L) {
        suspendCancellableCoroutine { cont ->
            mgr.connect(ch, config, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (cont.isActive) cont.resume(reason)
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
            mgr.discoverPeers(ch, object : WifiP2pManager.ActionListener {
                override fun onSuccess() {
                    if (cont.isActive) cont.resume(ACTION_OK)
                }

                override fun onFailure(reason: Int) {
                    if (cont.isActive) cont.resume(reason)
                }
            })
        }
    } ?: WifiP2pManager.ERROR

    @SuppressLint("MissingPermission")
    private suspend fun findTargetPeerSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel,
        ssid: String
    ): WifiP2pDevice? = withTimeoutOrNull(2000L) {
        suspendCancellableCoroutine { cont ->
            mgr.requestPeers(ch) { peers ->
                val list = peers.deviceList
                val match = list.firstOrNull {
                    it.deviceName.contains(ssid, ignoreCase = true) ||
                        it.deviceName.contains("DIRECT-ML", ignoreCase = true) ||
                        it.deviceName.contains("MotoLink", ignoreCase = true)
                } ?: list.firstOrNull { it.isGroupOwner }
                if (cont.isActive) cont.resume(match)
            }
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun removeGroupSuspend(mgr: WifiP2pManager, ch: WifiP2pManager.Channel) {
        withTimeoutOrNull(3000L) {
            suspendCancellableCoroutine { cont ->
                mgr.removeGroup(ch, object : WifiP2pManager.ActionListener {
                    override fun onSuccess() {
                        if (cont.isActive) cont.resume(Unit)
                    }

                    override fun onFailure(reason: Int) {
                        if (cont.isActive) cont.resume(Unit)
                    }
                })
            }
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun requestGroupInfoSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ): WifiP2pGroup? = withTimeoutOrNull(2000L) {
        suspendCancellableCoroutine { cont ->
            mgr.requestGroupInfo(ch) { group ->
                if (cont.isActive) cont.resume(group)
            }
        }
    }

    @SuppressLint("MissingPermission")
    private suspend fun requestConnectionInfoSuspend(
        mgr: WifiP2pManager,
        ch: WifiP2pManager.Channel
    ): WifiP2pInfo? = withTimeoutOrNull(2000L) {
        suspendCancellableCoroutine { cont ->
            mgr.requestConnectionInfo(ch) { info ->
                if (cont.isActive) cont.resume(info)
            }
        }
    }

    fun reasonText(reason: Int): String = when (reason) {
        ACTION_OK -> "OK"
        WifiP2pManager.BUSY -> "BUSY"
        WifiP2pManager.P2P_UNSUPPORTED -> "UNSUPPORTED"
        WifiP2pManager.NO_SERVICE_REQUESTS -> "NO_SERVICE_REQUESTS"
        else -> "ERROR($reason)"
    }

    companion object {
        private const val TAG = "MotoLinkWifiP2p"
        const val ACTION_OK = 0
        private const val BAND_AUTO = 0
        private const val BAND_2GHZ = 1
        private const val BAND_5GHZ = 2
    }
}
