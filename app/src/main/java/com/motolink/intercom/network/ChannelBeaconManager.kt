package com.motolink.intercom.network

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothManager
import android.bluetooth.le.AdvertiseCallback
import android.bluetooth.le.AdvertiseData
import android.bluetooth.le.AdvertiseSettings
import android.bluetooth.le.BluetoothLeAdvertiser
import android.bluetooth.le.BluetoothLeScanner
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.util.Log
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.DiscoveredChannel
import com.motolink.intercom.model.NodeRole
import com.motolink.intercom.model.RideMode
import com.motolink.intercom.model.TransportHint
import com.motolink.intercom.util.PermissionHelper
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ConcurrentHashMap

/**
 * Unified named-channel discovery via BLE Manufacturer Beacons (ID 0x4D4C) and LAN UDP beacons.
 * Works reliably across MIUI/HyperOS, Vivo, Realme, Samsung, OnePlus, Motorola, and Pixel
 * (unlike WifiP2pDnsSdServiceInfo, which OEM ROMs frequently throttle or drop).
 */
class ChannelBeaconManager(
    context: Context,
    private val scope: CoroutineScope,
    private val onChannelsUpdated: (List<DiscoveredChannel>) -> Unit
) {
    private val appContext = context.applicationContext
    private val bluetoothManager: BluetoothManager? =
        appContext.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager
    private val bluetoothAdapter: BluetoothAdapter?
        get() = bluetoothManager?.adapter

    private var advertiser: BluetoothLeAdvertiser? = null
    private var scanner: BluetoothLeScanner? = null
    private var isAdvertising = false
    private var isScanning = false
    private var pruneJob: Job? = null
    @Volatile
    private var preferredConnectionMode: ConnectionMode = ConnectionMode.WIFI_DIRECT

    private val channels = ConcurrentHashMap<String, DiscoveredChannel>()
    private val bleDevices = ConcurrentHashMap<String, BluetoothDevice>()

    private val advertiseCallback = object : AdvertiseCallback() {
        override fun onStartSuccess(settingsInEffect: AdvertiseSettings?) {
            Log.i(TAG, "BLE channel beacon active")
        }

        override fun onStartFailure(errorCode: Int) {
            Log.w(TAG, "BLE advertise failed (code=$errorCode)")
            isAdvertising = false
        }
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult?) {
            result ?: return
            handleBleScanResult(result)
        }

        override fun onBatchScanResults(results: MutableList<ScanResult>?) {
            results?.forEach { handleBleScanResult(it) }
        }

        override fun onScanFailed(errorCode: Int) {
            Log.w(TAG, "BLE scan failed (code=$errorCode)")
            isScanning = false
        }
    }

    @SuppressLint("MissingPermission")
    fun startAdvertising(
        groupId: Int,
        channelName: String,
        rideMode: RideMode,
        role: NodeRole,
        nodeId: Int,
        hopCount: Int,
        memberCount: Int,
        epoch: Int,
        bleL2capPsm: Int,
        lowPower: Boolean,
        connectionMode: ConnectionMode = ConnectionMode.WIFI_DIRECT,
        is2GhzBand: Boolean = false
    ) {
        stopAdvertising()
        if (!PermissionHelper.hasBluetoothAdvertise(appContext)) return
        val adapter = bluetoothAdapter ?: return
        if (!adapter.isEnabled) return
        val adv = adapter.bluetoothLeAdvertiser ?: return
        advertiser = adv

        val primaryPayload = ByteBuffer.allocate(14).order(ByteOrder.BIG_ENDIAN).apply {
            put(GroupAuthProtocol.PROTOCOL_VERSION.toByte())
            put(
                GroupAuthProtocol.packFlags(
                    rideMode = rideMode,
                    role = role,
                    isHotspotLan = (connectionMode == ConnectionMode.HOTSPOT_LAN),
                    is2GhzBand = is2GhzBand
                ).toByte()
            )
            putInt(groupId)
            putShort((nodeId and 0xFFFF).toShort())
            put(hopCount.coerceIn(0, 255).toByte())
            put(memberCount.coerceIn(0, 255).toByte())
            put(epoch.coerceIn(0, 255).toByte())
            putShort((bleL2capPsm and 0xFFFF).toShort())
            put(0)
        }.array()

        val nameBytes = GroupAuthProtocol.sanitizeName(channelName, "MotoLink")
            .toByteArray(Charsets.UTF_8)
        val scanRespPayload = ByteBuffer.allocate(4 + nameBytes.size)
            .order(ByteOrder.BIG_ENDIAN)
            .putInt(groupId)
            .put(nameBytes)
            .array()

        val settings = AdvertiseSettings.Builder()
            .setAdvertiseMode(
                if (lowPower) AdvertiseSettings.ADVERTISE_MODE_LOW_POWER
                else AdvertiseSettings.ADVERTISE_MODE_BALANCED
            )
            .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_HIGH)
            .setConnectable(bleL2capPsm > 0)
            .setTimeout(0)
            .build()

        val advData = AdvertiseData.Builder()
            .setIncludeDeviceName(false)
            .setIncludeTxPowerLevel(false)
            .addManufacturerData(MANUFACTURER_ID_HEADER, primaryPayload)
            .build()

        val scanResponse = AdvertiseData.Builder()
            .setIncludeDeviceName(false)
            .setIncludeTxPowerLevel(false)
            .addManufacturerData(MANUFACTURER_ID_NAME, scanRespPayload)
            .build()

        try {
            adv.startAdvertising(settings, advData, scanResponse, advertiseCallback)
            isAdvertising = true
        } catch (t: Throwable) {
            Log.w(TAG, "Unable to start BLE advertising", t)
            isAdvertising = false
        }
    }

    @SuppressLint("MissingPermission")
    fun stopAdvertising() {
        if (!isAdvertising) return
        isAdvertising = false
        runCatching {
            if (PermissionHelper.hasBluetoothAdvertise(appContext)) {
                advertiser?.stopAdvertising(advertiseCallback)
            }
        }
        advertiser = null
    }

    @SuppressLint("MissingPermission")
    fun startScanning(
        lowLatency: Boolean,
        preferredMode: ConnectionMode = ConnectionMode.WIFI_DIRECT
    ) {
        stopScanning()
        preferredConnectionMode = preferredMode
        channels.clear()
        bleDevices.clear()
        emitChannels()

        startPruneLoop()

        if (!PermissionHelper.hasBluetoothScan(appContext)) return
        val adapter = bluetoothAdapter ?: return
        if (!adapter.isEnabled) return
        val sc = adapter.bluetoothLeScanner ?: return
        scanner = sc

        val filter = ScanFilter.Builder()
            .setManufacturerData(MANUFACTURER_ID_HEADER, byteArrayOf(GroupAuthProtocol.PROTOCOL_VERSION.toByte()))
            .build()

        val settings = ScanSettings.Builder()
            .setScanMode(
                if (lowLatency) ScanSettings.SCAN_MODE_LOW_LATENCY
                else ScanSettings.SCAN_MODE_LOW_POWER
            )
            .build()

        try {
            sc.startScan(listOf(filter), settings, scanCallback)
            isScanning = true
            Log.i(TAG, "BLE channel scan started (lowLatency=$lowLatency)")
        } catch (t: Throwable) {
            Log.w(TAG, "Unable to start BLE scan", t)
            isScanning = false
        }
    }

    @SuppressLint("MissingPermission")
    fun stopScanning() {
        pruneJob?.cancel()
        pruneJob = null
        if (isScanning) {
            isScanning = false
            runCatching {
                if (PermissionHelper.hasBluetoothScan(appContext)) {
                    scanner?.stopScan(scanCallback)
                }
            }
        }
        scanner = null
    }

    fun clearDiscovered() {
        channels.clear()
        bleDevices.clear()
        emitChannels()
    }

    fun getBleDevice(address: String): BluetoothDevice? = bleDevices[address]

    fun onLanBeaconReceived(beacon: GroupAuthProtocol.LanBeacon, senderIp: String) {
        val key = "LAN:${beacon.groupId}:$senderIp"
        val channel = DiscoveredChannel(
            groupId = beacon.groupId,
            channelName = beacon.channelName,
            rideMode = beacon.rideMode,
            advertiserRole = beacon.role,
            advertiserNodeId = beacon.nodeId,
            hopCount = beacon.hopCount,
            memberCount = beacon.memberCount,
            epoch = beacon.epoch,
            transportHint = TransportHint.HOTSPOT_LAN,
            bleL2capPsm = beacon.bleL2capPsm,
            lanHostIp = senderIp,
            lastSeenMs = System.currentTimeMillis(),
            is2GhzBand = beacon.is2GhzBand
        )
        channels[key] = channel
        emitChannels()
    }

    fun getCurrentChannels(): List<DiscoveredChannel> = sortedChannels()

    fun stopAll() {
        stopAdvertising()
        stopScanning()
    }

    private fun handleBleScanResult(result: ScanResult) {
        val record = result.scanRecord ?: return
        val bytes = record.getManufacturerSpecificData(MANUFACTURER_ID_HEADER) ?: return
        if (bytes.size < 14 || bytes[0].toInt() != GroupAuthProtocol.PROTOCOL_VERSION) return

        val buf = ByteBuffer.wrap(bytes).order(ByteOrder.BIG_ENDIAN)
        buf.position(1)
        val flags = buf.get().toInt() and 0xFF
        val groupId = buf.int
        val nodeId = buf.short.toInt() and 0xFFFF
        val hop = buf.get().toInt() and 0xFF
        val memberCount = buf.get().toInt() and 0xFF
        val epoch = buf.get().toInt() and 0xFF
        val psm = buf.short.toInt() and 0xFFFF

        val (rideMode, role) = GroupAuthProtocol.unpackFlags(flags)
        val isHotspotLan = GroupAuthProtocol.isHotspotLanFlag(flags)
        val is2GhzBand = GroupAuthProtocol.is2GhzBandFlag(flags)

        // Separate Manufacturer ID for scan response avoids Android SparseArray overwrite bug.
        var name = "MotoLink-${String.format("%04X", groupId and 0xFFFF)}"
        var hasNameInPacket = false
        val nameData = record.getManufacturerSpecificData(MANUFACTURER_ID_NAME)
        if (nameData != null && nameData.size > 4) {
            val respGroup = ByteBuffer.wrap(nameData, 0, 4).order(ByteOrder.BIG_ENDIAN).int
            if (respGroup == groupId) {
                val decoded = String(nameData, 4, nameData.size - 4, Charsets.UTF_8)
                name = GroupAuthProtocol.sanitizeName(decoded, name)
                hasNameInPacket = true
            }
        }

        val address = result.device?.address ?: return
        result.device?.let { bleDevices[address] = it }

        // If advertiser is a direct Host/Interim Host with hop==0, respect its Hotspot LAN flag
        // or prefer Wi-Fi Direct (with automatic BLE L2CAP fallback); if hop > 0 or member relay,
        // connect via BLE L2CAP.
        val transportHint = when {
            role == NodeRole.MEMBER || hop > 0 -> TransportHint.BLE_RELAY
            isHotspotLan -> TransportHint.HOTSPOT_LAN
            else -> TransportHint.WIFI_DIRECT
        }

        val key = "BLE:$groupId:$address"
        val existing = channels[key]
        val resolvedName = if (hasNameInPacket) name else (existing?.channelName ?: name)

        channels[key] = DiscoveredChannel(
            groupId = groupId,
            channelName = resolvedName,
            rideMode = rideMode,
            advertiserRole = role,
            advertiserNodeId = nodeId,
            hopCount = hop,
            memberCount = memberCount,
            epoch = epoch,
            transportHint = transportHint,
            bleDeviceAddress = address,
            bleL2capPsm = psm,
            rssi = result.rssi,
            lastSeenMs = System.currentTimeMillis(),
            is2GhzBand = is2GhzBand
        )
        emitChannels()
    }

    private fun startPruneLoop() {
        pruneJob?.cancel()
        pruneJob = scope.launch(Dispatchers.Default) {
            while (isActive) {
                delay(3000L)
                val now = System.currentTimeMillis()
                val removed = channels.entries.removeIf { now - it.value.lastSeenMs > STALE_CHANNEL_MS }
                if (removed) {
                    emitChannels()
                }
            }
        }
    }

    private fun sortedChannels(): List<DiscoveredChannel> {
        val now = System.currentTimeMillis()
        val preferred = preferredConnectionMode
        val active = channels.values.filter { now - it.lastSeenMs <= STALE_CHANNEL_MS }

        // Merge BLE + LAN beacons from the same (groupId, advertiserNodeId) into one card so
        // joiners have both lanHostIp and BLE L2CAP fallback info without duplicate cards.
        val merged = active
            .groupBy { it.groupId to it.advertiserNodeId }
            .map { (key, entries) ->
                val (groupId, nodeId) = key
                val fallbackName = "MotoLink-${String.format("%04X", groupId and 0xFFFF)}"
                val latest = entries.maxWith(
                    compareBy<DiscoveredChannel>(
                        { it.epoch },
                        { if (it.advertiserRole != NodeRole.NONE) 1 else 0 },
                        { it.lastSeenMs }
                    )
                )
                val bestName = entries
                    .filter { it.channelName != fallbackName && it.channelName.isNotBlank() }
                    .maxByOrNull { it.lastSeenMs }
                    ?.channelName
                    ?: latest.channelName
                val lanEntry = entries
                    .filter { !it.lanHostIp.isNullOrBlank() }
                    .maxByOrNull { it.lastSeenMs }
                val bleEntry = entries
                    .filter { !it.bleDeviceAddress.isNullOrBlank() }
                    .maxByOrNull { it.rssi }
                val hopCount = entries.minOf { it.hopCount }
                val anyHotspotLan = entries.any { it.transportHint == TransportHint.HOTSPOT_LAN }
                val hint = when {
                    hopCount > 0 || latest.advertiserRole == NodeRole.MEMBER ->
                        TransportHint.BLE_RELAY
                    lanEntry != null &&
                        (preferred == ConnectionMode.HOTSPOT_LAN || anyHotspotLan) ->
                        TransportHint.HOTSPOT_LAN
                    anyHotspotLan -> TransportHint.HOTSPOT_LAN
                    else -> TransportHint.WIFI_DIRECT
                }
                DiscoveredChannel(
                    groupId = groupId,
                    channelName = bestName,
                    rideMode = latest.rideMode,
                    advertiserRole = latest.advertiserRole,
                    advertiserNodeId = nodeId,
                    hopCount = hopCount,
                    memberCount = entries.maxOf { it.memberCount },
                    epoch = entries.maxOf { it.epoch },
                    transportHint = hint,
                    bleDeviceAddress = bleEntry?.bleDeviceAddress,
                    bleL2capPsm = bleEntry?.bleL2capPsm?.takeIf { it > 0 }
                        ?: entries.maxOf { it.bleL2capPsm },
                    lanHostIp = lanEntry?.lanHostIp,
                    rssi = bleEntry?.rssi ?: entries.maxOf { it.rssi },
                    lastSeenMs = entries.maxOf { it.lastSeenMs },
                    is2GhzBand = entries.any { it.is2GhzBand }
                )
            }

        return merged.sortedWith(
            compareBy<DiscoveredChannel>(
                { it.hopCount },
                {
                    val matchesPreferred =
                        (preferred == ConnectionMode.HOTSPOT_LAN &&
                            it.transportHint == TransportHint.HOTSPOT_LAN) ||
                            (preferred == ConnectionMode.WIFI_DIRECT &&
                                it.transportHint == TransportHint.WIFI_DIRECT)
                    if (matchesPreferred) 0 else 1
                },
                { -it.rssi }
            )
        )
    }

    private fun emitChannels() {
        val snapshot = sortedChannels()
        scope.launch(Dispatchers.Main.immediate) {
            onChannelsUpdated(snapshot)
        }
    }

    companion object {
        private const val TAG = "MotoLinkBeacon"
        const val MANUFACTURER_ID_HEADER = 0x4D4C
        const val MANUFACTURER_ID_NAME = 0x4D4D
        private const val STALE_CHANNEL_MS = 12_000L
    }
}
