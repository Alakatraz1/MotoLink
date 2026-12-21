package com.motolink.intercom.network

import android.content.Context
import android.util.Log
import com.motolink.intercom.audio.NativeAudioBridge
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.ConnectionState
import com.motolink.intercom.model.DiscoveredChannel
import com.motolink.intercom.model.GroupMember
import com.motolink.intercom.model.NodeRole
import com.motolink.intercom.model.RideMode
import com.motolink.intercom.model.TransportHint
import com.motolink.intercom.model.WifiBandPreference
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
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
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

/**
 * Coordinates MotoLink v2.0 Pillion & Group Mode sessions:
 * - Named Host channels + 4-digit PIN token auth (zero plaintext PIN, rate-limited host queue).
 * - Hybrid Wi-Fi Direct multi-client star / Hotspot LAN + BLE L2CAP multi-hop mesh relay.
 * - Zero-prompt auto-rejoin when an out-of-range rider comes back into range.
 * - Deterministic Interim Host failover when Host disappears (>10 s) and automatic handover
 *   back to the Original Host when it returns.
 */
class GroupSessionController(
    context: Context,
    private val scope: CoroutineScope,
    private val callbacks: Callbacks
) {
    interface Callbacks {
        fun onStateChanged(state: ConnectionState, message: String)
        fun onChannelsUpdated(channels: List<DiscoveredChannel>)
        fun onSessionInfoUpdated(
            channelName: String,
            entryPin: String?,
            groupId: Int,
            localNodeId: Int,
            role: NodeRole,
            hopCount: Int,
            rideMode: RideMode,
            connectionMode: ConnectionMode,
            members: List<GroupMember>
        )
        fun onStartAudioEngine(
            groupMasterKey: ByteArray,
            localNodeId: Int,
            relayEnabled: Boolean,
            defaultTtl: Int,
            primaryPeerIp: String?
        )
        fun onError(message: String)
        fun onRemoteMusicStateChanged(active: Boolean) {}
    }

    private data class GroupCredentials(
        val groupId: Int,
        val rideMode: RideMode,
        val connectionMode: ConnectionMode,
        val wifiBand: WifiBandPreference,
        val channelName: String,
        val pin: String,
        val groupMasterKey: ByteArray,
        val localNodeId: Int,
        val originalHostId: Int
    )

    private data class TrackedMember(
        val nodeId: Int,
        var name: String,
        var role: NodeRole,
        var hopCount: Int,
        var lastSeenMs: Long,
        var ipAddress: String? = null,
        var relayLinkId: Int? = null
    )

    private val appContext = context.applicationContext
    private val wifiDirectHelper = WifiDirectGroupHelper(appContext, scope)
    private val beaconManager = ChannelBeaconManager(appContext, scope) { list ->
        handleDiscoveredChannelsUpdate(list)
    }
    private val relayManager = BluetoothRelayManager(
        context = appContext,
        scope = scope,
        onAuthFrame = { linkId, frame -> handleRelayAuthFrame(linkId, frame) },
        onLinkClosed = { linkId -> handleRelayLinkClosed(linkId) }
    )

    private val sessionGen = AtomicLong(0L)
    private val authMutex = Mutex()
    private val rateLimiter = GroupAuthProtocol.AuthRateLimiter()

    @Volatile
    private var creds: GroupCredentials? = null
    @Volatile
    private var localRole: NodeRole = NodeRole.NONE
    @Volatile
    private var currentHostId: Int = 0
    @Volatile
    private var epoch: Int = 1
    @Volatile
    private var localHopCount: Int = 0
    @Volatile
    private var localRiderName: String = "Rider"
    @Volatile
    private var engineStarted: Boolean = false
    @Volatile
    private var activeConnectionMode: ConnectionMode = ConnectionMode.WIFI_DIRECT
    @Volatile
    private var activeIs2GhzBand: Boolean = false
    @Volatile
    private var hostMusicSharingActive: Boolean = false
    @Volatile
    private var isDiscoveringForUi: Boolean = false
    @Volatile
    private var isReconnecting: Boolean = false
    @Volatile
    private var lastAnyRxMs: Long = 0L
    @Volatile
    private var lastHostHeartbeatMs: Long = 0L
    @Volatile
    private var lastRejoinAttemptMs: Long = 0L

    private val members = ConcurrentHashMap<Int, TrackedMember>()
    private val pendingRelayAuth = ConcurrentHashMap<Int, CompletableDeferred<ByteArray>>()

    private var authSocket: DatagramSocket? = null
    private var udpListenJob: Job? = null
    private var beaconTxJob: Job? = null
    private var controlLoopJob: Job? = null
    private var actionJob: Job? = null
    private var rejoinJob: Job? = null
    private var hostSecretKey: ByteArray? = null
    private var hostPublicKey: ByteArray? = null

    init {
        NativeAudioBridge.onNativeControlPacketListener = { originNodeId, hopCount, data ->
            val gen = sessionGen.get()
            val copy = data.copyOf()
            scope.launch(Dispatchers.Main.immediate) {
                if (gen == sessionGen.get()) {
                    handleMeshControlPacket(originNodeId, hopCount, copy)
                }
            }
        }
    }

    fun is5GhzSupported(): Boolean = wifiDirectHelper.is5GhzSupported()

    fun broadcastMusicState(active: Boolean) {
        hostMusicSharingActive = active
        if (engineStarted) {
            runCatching {
                NativeAudioBridge.sendControlPacket(GroupAuthProtocol.encodeMusicState(active))
            }
        }
    }

    /** Called by IntercomService once native MeshTransport is fully open and ready for links. */
    fun onAudioEngineReady() {
        val c = creds ?: return
        if (!engineStarted) return
        for (m in members.values) {
            if (m.nodeId == c.localNodeId) continue
            m.ipAddress?.let { NativeAudioBridge.addUdpPeer(it, AUDIO_PORT) }
            m.relayLinkId?.let { if (it > 0) NativeAudioBridge.addRelayLink(it) }
        }
        if (c.rideMode == RideMode.GROUP) {
            if (localRole == NodeRole.ORIGINAL_HOST || localRole == NodeRole.INTERIM_HOST) {
                val pkt = GroupAuthProtocol.encodeHeartbeatRoster(
                    currentHostId = currentHostId,
                    originalHostId = c.originalHostId,
                    epoch = epoch,
                    members = snapshotMembers()
                )
                NativeAudioBridge.sendControlPacket(pkt)
            } else {
                sendMemberHello()
            }
        }
        if (hostMusicSharingActive &&
            (localRole == NodeRole.ORIGINAL_HOST || localRole == NodeRole.INTERIM_HOST)
        ) {
            NativeAudioBridge.sendControlPacket(GroupAuthProtocol.encodeMusicState(true))
        }
    }

    fun startHost(
        rideMode: RideMode,
        connectionMode: ConnectionMode,
        wifiBand: WifiBandPreference,
        rawChannelName: String,
        rawRiderName: String
    ) {
        stop()
        val gen = sessionGen.get()
        activeConnectionMode = connectionMode
        val effectivePrefer5Ghz =
            wifiBand == WifiBandPreference.PREFER_5GHZ && wifiDirectHelper.is5GhzSupported()
        activeIs2GhzBand = !effectivePrefer5Ghz
        localRiderName = GroupAuthProtocol.sanitizeName(rawRiderName, "Host")
        val channelName = GroupAuthProtocol.sanitizeName(rawChannelName, localRiderName)

        if (connectionMode == ConnectionMode.WIFI_DIRECT && !wifiDirectHelper.isWifiEnabled()) {
            callbacks.onError("Please turn ON Wi-Fi on all phones")
            return
        }

        val masterKey = GroupAuthProtocol.generateGroupMasterKey() ?: run {
            callbacks.onError("Unable to initialize secure session keys")
            return
        }
        val keyPair = NativeAudioBridge.generateKeyPair() ?: run {
            masterKey.fill(0)
            callbacks.onError("Unable to generate ephemeral X25519 keys")
            return
        }
        hostSecretKey = keyPair.first
        hostPublicKey = keyPair.second

        val groupId = GroupAuthProtocol.generateGroupId()
        val pin = GroupAuthProtocol.generatePin()
        creds = GroupCredentials(
            groupId = groupId,
            rideMode = rideMode,
            connectionMode = connectionMode,
            wifiBand = if (effectivePrefer5Ghz) WifiBandPreference.PREFER_5GHZ else WifiBandPreference.FORCE_2GHZ,
            channelName = channelName,
            pin = pin,
            groupMasterKey = masterKey,
            localNodeId = 1,
            originalHostId = 1
        )
        localRole = NodeRole.ORIGINAL_HOST
        currentHostId = 1
        epoch = 1
        localHopCount = 0
        engineStarted = false
        isReconnecting = false
        members.clear()
        members[1] = TrackedMember(1, localRiderName, NodeRole.ORIGINAL_HOST, 0, nowMs())

        emitSessionInfo()
        callbacks.onStateChanged(ConnectionState.HOSTING, "Starting channel \"$channelName\"…")

        actionJob = scope.launch(Dispatchers.Main.immediate) {
            if (gen != sessionGen.get()) return@launch

            if (connectionMode == ConnectionMode.WIFI_DIRECT) {
                val ssid = GroupAuthProtocol.wifiDirectSsid(groupId)
                val pass = GroupAuthProtocol.wifiDirectPassphrase(groupId, pin)
                val res = wifiDirectHelper.createHostGroup(
                    ssid, pass, prefer5Ghz = effectivePrefer5Ghz
                )
                if (gen != sessionGen.get()) return@launch
                if (!res.success) {
                    callbacks.onError(
                        "Wi-Fi Direct failed (${wifiDirectHelper.reasonText(res.reason)}). Retry or use Hotspot LAN."
                    )
                    return@launch
                }
                activeIs2GhzBand = !res.is5Ghz
            }

            // Start UDP auth & LAN beacon listener immediately (MIUI-safe: no broadcast reliance)
            startUdpControlListener(gen)

            // Start BLE L2CAP server for multi-hop relay (Group) and cross-OEM fallback (Pillion)
            val psm = relayManager.startServer()

            // Advertise named channel via BLE & LAN UDP beacons
            refreshAdvertising(lowPower = false, psmOverride = psm)
            startLanBeaconTxLoop(gen)

            val bandLabel = if (connectionMode == ConnectionMode.WIFI_DIRECT) {
                if (activeIs2GhzBand) "2.4 GHz" else "5 GHz"
            } else {
                "Hotspot LAN"
            }
            val readyMsg = if (rideMode == RideMode.GROUP) {
                "Group ready ($bandLabel) • Share PIN $pin"
            } else {
                "Hosting ($bandLabel) • Share PIN $pin"
            }
            callbacks.onStateChanged(ConnectionState.HOSTING, readyMsg)
        }
    }

    fun startDiscoverChannels(connectionMode: ConnectionMode, rawRiderName: String) {
        stop()
        val gen = sessionGen.get()
        activeConnectionMode = connectionMode
        localRiderName = GroupAuthProtocol.sanitizeName(rawRiderName, "Rider")
        isDiscoveringForUi = true

        callbacks.onStateChanged(ConnectionState.DISCOVERING, "Scanning nearby MotoLink channels…")
        beaconManager.startScanning(lowLatency = true, preferredMode = connectionMode)
        startUdpControlListener(gen)
    }

    fun joinChannel(channel: DiscoveredChannel, pin: String, rawRiderName: String) {
        val gen = sessionGen.get()
        val trimmedPin = pin.trim()
        if (trimmedPin.length != 4 || !trimmedPin.all { it.isDigit() }) {
            callbacks.onError("Please enter a valid 4-digit PIN")
            return
        }

        localRiderName = GroupAuthProtocol.sanitizeName(rawRiderName, "Rider")
        isDiscoveringForUi = false
        beaconManager.stopScanning()
        actionJob?.cancel()

        callbacks.onStateChanged(
            ConnectionState.CONNECTING,
            "Joining \"${channel.channelName}\"…"
        )

        actionJob = scope.launch(Dispatchers.Main.immediate) {
            val result = performJoinAttempt(
                gen = gen,
                channel = channel,
                pin = trimmedPin,
                rejoinCreds = null
            )
            if (gen != sessionGen.get()) return@launch
            if (!result) {
                // Keep UI clear on error if callback wasn't already emitted
                return@launch
            }
        }
    }

    private suspend fun performJoinAttempt(
        gen: Long,
        channel: DiscoveredChannel,
        pin: String?,
        rejoinCreds: GroupCredentials?
    ): Boolean {
        val joinerKeys = NativeAudioBridge.generateKeyPair() ?: run {
            if (rejoinCreds == null) callbacks.onError("Failed to generate security keys")
            return false
        }
        val jSec = joinerKeys.first
        val jPub = joinerKeys.second

        try {
            val targetGroupId = channel.groupId
            val proof = if (rejoinCreds != null) {
                GroupAuthProtocol.computeRejoinProof(
                    rejoinCreds.groupMasterKey, targetGroupId, jPub, rejoinCreds.localNodeId
                )
            } else {
                GroupAuthProtocol.computePinProof(pin ?: return false, targetGroupId, jPub, localRiderName)
            } ?: run {
                if (rejoinCreds == null) callbacks.onError("Authentication setup failed")
                return false
            }

            val req = GroupAuthProtocol.JoinRequest(
                groupId = targetGroupId,
                isRejoin = rejoinCreds != null,
                claimedNodeId = rejoinCreds?.localNodeId ?: 0,
                joinerPub = jPub,
                proof = proof,
                joinerName = localRiderName
            )
            val reqBytes = GroupAuthProtocol.encodeJoinRequest(req)

            var responseBytes: ByteArray? = null
            var connectedUdpIp: String? = null
            var connectedRelayLinkId: Int = -1

            val effectivePin = rejoinCreds?.pin ?: pin

            // 1. Instant direct LAN UDP attempt when the advertiser's IP is known
            if (!channel.lanHostIp.isNullOrBlank()) {
                responseBytes = sendUdpJoinRequest(channel.lanHostIp, reqBytes)
                if (responseBytes != null) {
                    connectedUdpIp = channel.lanHostIp
                }
            }

            // 2. Wi-Fi Direct association + UDP auth on the group owner IP
            var skippedIncompatible5Ghz = false
            if (responseBytes == null &&
                channel.transportHint == TransportHint.WIFI_DIRECT &&
                activeConnectionMode == ConnectionMode.WIFI_DIRECT &&
                effectivePin != null &&
                wifiDirectHelper.isWifiEnabled()
            ) {
                if (!wifiDirectHelper.is5GhzSupported() && !channel.is2GhzBand) {
                    skippedIncompatible5Ghz = true
                    Log.w(TAG, "Local phone is 2.4 GHz-only while host advertises 5 GHz — trying BLE fallback")
                } else {
                    val ssid = GroupAuthProtocol.wifiDirectSsid(targetGroupId)
                    val pass = GroupAuthProtocol.wifiDirectPassphrase(targetGroupId, effectivePin)
                    val goIp = wifiDirectHelper.connectToHost(ssid, pass, timeoutMs = 15_000L) { msg ->
                        if (gen == sessionGen.get() && rejoinCreds == null) {
                            callbacks.onStateChanged(ConnectionState.CONNECTING, msg)
                        }
                    }
                    if (gen != sessionGen.get()) return false
                    if (!goIp.isNullOrBlank()) {
                        if (rejoinCreds == null) {
                            callbacks.onStateChanged(
                                ConnectionState.CONNECTING,
                                "Authenticating with \"${channel.channelName}\"…"
                            )
                        }
                        responseBytes = sendUdpJoinRequest(goIp, reqBytes)
                        if (responseBytes != null) {
                            connectedUdpIp = goIp
                        }
                    } else {
                        Log.w(TAG, "Wi-Fi Direct connectToHost returned null for ${channel.channelName}")
                    }
                }
            }

            // 3. BLE L2CAP CoC path for multi-hop relay and cross-OEM fallback (Pillion & Group)
            if (responseBytes == null &&
                channel.bleDeviceAddress != null &&
                channel.bleL2capPsm > 0
            ) {
                val dev = beaconManager.getBleDevice(channel.bleDeviceAddress)
                if (dev != null) {
                    if (rejoinCreds == null) {
                        val btMsg = if (channel.transportHint == TransportHint.BLE_RELAY) {
                            "Connecting via Bluetooth relay…"
                        } else {
                            "Trying Bluetooth fallback…"
                        }
                        callbacks.onStateChanged(ConnectionState.CONNECTING, btMsg)
                    }
                    val linkId = relayManager.connectToPeer(dev, channel.bleL2capPsm)
                    if (linkId > 0) {
                        responseBytes = sendRelayJoinRequest(linkId, reqBytes)
                        if (responseBytes != null) {
                            connectedRelayLinkId = linkId
                        } else {
                            relayManager.closeLink(linkId)
                        }
                    }
                }
            }

            if (gen != sessionGen.get()) return false
            if (responseBytes == null) {
                Log.w(
                    TAG,
                    "Join failed for ${channel.channelName} (hint=${channel.transportHint}, " +
                        "lanIp=${channel.lanHostIp}, blePsm=${channel.bleL2capPsm}, mode=$activeConnectionMode)"
                )
                if (rejoinCreds == null) {
                    val errMsg = if (skippedIncompatible5Ghz) {
                        "Host is on 5 GHz (unsupported by this phone). Ask Host to tap 2.4 GHz or use Hotspot LAN."
                    } else {
                        "Could not reach \"${channel.channelName}\". Move closer or try Hotspot LAN."
                    }
                    callbacks.onError(errMsg)
                }
                return false
            }

            if (responseBytes[0] == GroupAuthProtocol.TYPE_JOIN_DENY) {
                val deny = GroupAuthProtocol.decodeJoinDeny(responseBytes)
                val msg = GroupAuthProtocol.denyReasonMessage(deny?.second ?: 0)
                if (connectedRelayLinkId > 0) relayManager.closeLink(connectedRelayLinkId)
                if (rejoinCreds == null) callbacks.onError(msg)
                return false
            }

            val grant = GroupAuthProtocol.decodeJoinOk(responseBytes, targetGroupId, jSec)
            if (grant == null) {
                if (connectedRelayLinkId > 0) relayManager.closeLink(connectedRelayLinkId)
                if (rejoinCreds == null) callbacks.onError("Invalid authentication response from host")
                return false
            }

            // Authenticated! Save group credentials for auto-rejoin & failover.
            val isReturningOriginalHost = rejoinCreds != null &&
                grant.assignedNodeId == grant.originalHostId
            val newCreds = GroupCredentials(
                groupId = grant.groupId,
                rideMode = grant.rideMode,
                connectionMode = activeConnectionMode,
                wifiBand = if (channel.is2GhzBand) WifiBandPreference.FORCE_2GHZ else WifiBandPreference.PREFER_5GHZ,
                channelName = grant.channelName,
                pin = grant.pin,
                groupMasterKey = grant.groupMasterKey,
                localNodeId = grant.assignedNodeId,
                originalHostId = grant.originalHostId
            )
            activeIs2GhzBand = channel.is2GhzBand
            creds = newCreds
            localRole = if (isReturningOriginalHost) NodeRole.ORIGINAL_HOST else NodeRole.MEMBER
            currentHostId = if (isReturningOriginalHost) grant.originalHostId else grant.currentHostId
            epoch = maxOf(epoch, grant.epoch)
            localHopCount = if (isReturningOriginalHost) 0 else (channel.hopCount + 1).coerceAtMost(255)
            lastAnyRxMs = nowMs()
            lastHostHeartbeatMs = nowMs()
            isReconnecting = false

            if (hostSecretKey == null) {
                val kp = NativeAudioBridge.generateKeyPair()
                if (kp != null) {
                    hostSecretKey = kp.first
                    hostPublicKey = kp.second
                }
            }

            members[grant.assignedNodeId] = TrackedMember(
                nodeId = grant.assignedNodeId,
                name = localRiderName,
                role = localRole,
                hopCount = localHopCount,
                lastSeenMs = nowMs()
            )
            // Track upstream peer link so onAudioEngineReady() registers it after MeshTransport opens
            if (channel.advertiserNodeId > 0 && channel.advertiserNodeId != grant.assignedNodeId) {
                members[channel.advertiserNodeId] = TrackedMember(
                    nodeId = channel.advertiserNodeId,
                    name = channel.channelName,
                    role = channel.advertiserRole,
                    hopCount = channel.hopCount,
                    lastSeenMs = nowMs(),
                    ipAddress = connectedUdpIp,
                    relayLinkId = if (connectedRelayLinkId > 0) connectedRelayLinkId else null
                )
            }

            // Start native mesh engine (or attach new link if auto-rejoining!)
            if (!engineStarted) {
                engineStarted = true
                callbacks.onStartAudioEngine(
                    groupMasterKey = grant.groupMasterKey.copyOf(),
                    localNodeId = grant.assignedNodeId,
                    relayEnabled = (grant.rideMode == RideMode.GROUP),
                    defaultTtl = if (grant.rideMode == RideMode.GROUP) 5 else 1,
                    primaryPeerIp = connectedUdpIp
                )
            } else {
                if (connectedUdpIp != null) {
                    NativeAudioBridge.addUdpPeer(connectedUdpIp, AUDIO_PORT)
                }
                if (connectedRelayLinkId > 0) {
                    NativeAudioBridge.addRelayLink(connectedRelayLinkId)
                }
            }

            // Keep UDP listener running for late joiners/LAN beacons; in Group Mode become a relay!
            startUdpControlListener(gen)
            if (grant.rideMode == RideMode.GROUP) {
                val psm = if (relayManager.l2capPsm > 0) relayManager.l2capPsm else relayManager.startServer()
                refreshAdvertising(lowPower = true, psmOverride = psm)
                startLanBeaconTxLoop(gen)
                startControlLoop(gen)
            } else {
                beaconManager.stopAll()
                relayManager.stopServer()
            }

            emitSessionInfo()

            val msg = if (grant.rideMode == RideMode.GROUP) {
                if (localHopCount > 1) "Connected via relay (Hop $localHopCount)"
                else "Connected • ${grant.channelName}"
            } else {
                "Connected • E2EE"
            }
            callbacks.onStateChanged(ConnectionState.CONNECTED, msg)
            return true
        } finally {
            jSec.fill(0)
        }
    }

    fun stop() {
        val activeCreds = creds
        if (engineStarted && activeCreds != null && activeCreds.rideMode == RideMode.GROUP) {
            runCatching {
                NativeAudioBridge.sendControlPacket(
                    GroupAuthProtocol.encodeLeave(activeCreds.localNodeId)
                )
            }
        }

        sessionGen.incrementAndGet()
        actionJob?.cancel()
        actionJob = null
        rejoinJob?.cancel()
        rejoinJob = null
        udpListenJob?.cancel()
        udpListenJob = null
        beaconTxJob?.cancel()
        beaconTxJob = null
        controlLoopJob?.cancel()
        controlLoopJob = null

        runCatching { authSocket?.close() }
        authSocket = null

        pendingRelayAuth.values.forEach { it.cancel() }
        pendingRelayAuth.clear()

        beaconManager.stopAll()
        relayManager.stopAll()
        wifiDirectHelper.teardown()
        rateLimiter.clear()

        creds?.groupMasterKey?.fill(0)
        creds = null
        hostSecretKey?.fill(0)
        hostSecretKey = null
        hostPublicKey = null
        members.clear()
        localRole = NodeRole.NONE
        currentHostId = 0
        epoch = 1
        localHopCount = 0
        engineStarted = false
        activeIs2GhzBand = false
        hostMusicSharingActive = false
        isDiscoveringForUi = false
        isReconnecting = false
    }

    fun shutdown() {
        stop()
        relayManager.shutdown()
        NativeAudioBridge.onNativeControlPacketListener = null
    }

    private fun startUdpControlListener(gen: Long) {
        if (udpListenJob?.isActive == true) return
        udpListenJob = scope.launch(Dispatchers.IO) {
            var socket: DatagramSocket? = null
            try {
                socket = createAuthSocketWithRetry() ?: run {
                    if (!engineStarted && gen == sessionGen.get()) {
                        callbacks.onError("Discovery port $DISCOVERY_PORT busy. Retry.")
                    }
                    return@launch
                }
                authSocket = socket
                val buf = ByteArray(1024)

                while (isActive && gen == sessionGen.get()) {
                    try {
                        val packet = DatagramPacket(buf, buf.size)
                        socket.receive(packet)
                        if (packet.length <= 0) continue
                        val senderAddr = packet.address
                        val senderIp = senderAddr.hostAddress ?: continue
                        if (isLocalAddress(senderAddr)) continue

                        val data = packet.data.copyOfRange(0, packet.length)
                        when (data[0]) {
                            GroupAuthProtocol.TYPE_LAN_BEACON -> {
                                val beacon = GroupAuthProtocol.decodeLanBeacon(data) ?: continue
                                if (creds == null || beacon.groupId == creds?.groupId) {
                                    beaconManager.onLanBeaconReceived(beacon, senderIp)
                                }
                            }

                            GroupAuthProtocol.TYPE_JOIN_REQ -> {
                                scope.launch(Dispatchers.IO) {
                                    val reply = processIncomingJoinRequest(
                                        gen = gen,
                                        raw = data,
                                        sourceKey = "UDP:$senderIp",
                                        peerIp = senderIp,
                                        relayLinkId = null
                                    )
                                    if (reply != null) {
                                        runCatching {
                                            socket.send(
                                                DatagramPacket(reply, reply.size, senderAddr, packet.port)
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    } catch (_: SocketTimeoutException) {
                    } catch (io: IOException) {
                        if (!isActive || gen != sessionGen.get()) return@launch
                        delay(200L)
                    }
                }
            } finally {
                runCatching { socket?.close() }
                if (authSocket === socket) authSocket = null
            }
        }
    }

    private fun startLanBeaconTxLoop(gen: Long) {
        if (beaconTxJob?.isActive == true) return
        beaconTxJob = scope.launch(Dispatchers.IO) {
            while (isActive && gen == sessionGen.get()) {
                val c = creds
                val sock = authSocket
                if (c != null && sock != null && !sock.isClosed) {
                    val beacon = GroupAuthProtocol.LanBeacon(
                        groupId = c.groupId,
                        rideMode = c.rideMode,
                        role = localRole,
                        nodeId = c.localNodeId,
                        hopCount = localHopCount,
                        memberCount = members.size.coerceAtLeast(1),
                        epoch = epoch,
                        bleL2capPsm = relayManager.l2capPsm,
                        channelName = c.channelName,
                        is2GhzBand = activeIs2GhzBand
                    )
                    val bytes = GroupAuthProtocol.encodeLanBeacon(beacon)
                    sendBroadcast(sock, bytes)
                }
                delay(1500L)
            }
        }
    }

    private fun handleRelayAuthFrame(linkId: Int, frame: ByteArray) {
        val gen = sessionGen.get()
        when (frame[0]) {
            GroupAuthProtocol.TYPE_JOIN_OK, GroupAuthProtocol.TYPE_JOIN_DENY -> {
                pendingRelayAuth.remove(linkId)?.complete(frame)
            }

            GroupAuthProtocol.TYPE_JOIN_REQ -> {
                scope.launch(Dispatchers.IO) {
                    val reply = processIncomingJoinRequest(
                        gen = gen,
                        raw = frame,
                        sourceKey = "BLE:$linkId",
                        peerIp = null,
                        relayLinkId = linkId
                    )
                    if (reply != null) {
                        relayManager.sendFrame(linkId, reply)
                    }
                }
            }
        }
    }

    private fun handleRelayLinkClosed(linkId: Int) {
        pendingRelayAuth.remove(linkId)?.cancel()
        val removed = members.entries.firstOrNull { it.value.relayLinkId == linkId }?.key
        if (removed != null && removed != currentHostId) {
            members.remove(removed)
            emitSessionInfo()
        }
    }

    private fun allocateUniqueNodeId(c: GroupCredentials): Int {
        repeat(64) {
            val raw = NativeAudioBridge.randomBytes(2)
            val candidate = if (raw != null && raw.size == 2) {
                (((raw[0].toInt() and 0x7F) shl 8) or (raw[1].toInt() and 0xFF)).coerceIn(2, 32767)
            } else {
                (2..32767).random()
            }
            if (candidate != c.localNodeId && candidate != c.originalHostId && !members.containsKey(candidate)) {
                return candidate
            }
        }
        var fallback = 2
        while (fallback == c.localNodeId || fallback == c.originalHostId || members.containsKey(fallback)) {
            fallback++
        }
        return fallback
    }

    private suspend fun processIncomingJoinRequest(
        gen: Long,
        raw: ByteArray,
        sourceKey: String,
        peerIp: String?,
        relayLinkId: Int?
    ): ByteArray? = authMutex.withLock {
        if (gen != sessionGen.get()) return null
        val c = creds ?: return null
        val hSec = hostSecretKey ?: return null
        val hPub = hostPublicKey ?: return null

        val req = GroupAuthProtocol.decodeJoinRequest(raw) ?: return null
        if (req.groupId != c.groupId) {
            return GroupAuthProtocol.encodeJoinDeny(req.groupId, GroupAuthProtocol.DENY_INVALID_GROUP)
        }

        if (!rateLimiter.allowAttempt(sourceKey)) {
            return GroupAuthProtocol.encodeJoinDeny(req.groupId, GroupAuthProtocol.DENY_RATE_LIMITED)
        }

        // Verify PIN proof or Rejoin proof in constant time
        val expectedProof = if (req.isRejoin) {
            GroupAuthProtocol.computeRejoinProof(
                c.groupMasterKey, c.groupId, req.joinerPub, req.claimedNodeId
            )
        } else {
            GroupAuthProtocol.computePinProof(c.pin, c.groupId, req.joinerPub, req.joinerName)
        }

        if (expectedProof == null || !GroupAuthProtocol.constantTimeEquals(req.proof, expectedProof)) {
            rateLimiter.recordFailure(sourceKey)
            Log.w(TAG, "Rejected join from $sourceKey (invalid proof, rejoin=${req.isRejoin})")
            return GroupAuthProtocol.encodeJoinDeny(req.groupId, GroupAuthProtocol.DENY_WRONG_PIN)
        }

        val maxMembers = if (c.rideMode == RideMode.PILLION) 2 else 8
        val assignedNodeId = if (req.isRejoin && req.claimedNodeId > 0) {
            req.claimedNodeId
        } else {
            if (members.size >= maxMembers) {
                return GroupAuthProtocol.encodeJoinDeny(req.groupId, GroupAuthProtocol.DENY_GROUP_FULL)
            }
            allocateUniqueNodeId(c)
        }

        rateLimiter.recordSuccess(sourceKey)

        val grant = GroupAuthProtocol.GroupJoinGrant(
            groupId = c.groupId,
            assignedNodeId = assignedNodeId,
            originalHostId = c.originalHostId,
            currentHostId = currentHostId,
            epoch = epoch,
            rideMode = c.rideMode,
            groupMasterKey = c.groupMasterKey,
            channelName = c.channelName,
            pin = c.pin
        )
        val okBytes = GroupAuthProtocol.encodeJoinOk(c.groupId, hSec, hPub, req.joinerPub, grant)
            ?: return null

        val memberHop = (localHopCount + 1).coerceAtMost(255)
        members[assignedNodeId] = TrackedMember(
            nodeId = assignedNodeId,
            name = req.joinerName,
            role = if (assignedNodeId == c.originalHostId) NodeRole.ORIGINAL_HOST else NodeRole.MEMBER,
            hopCount = memberHop,
            lastSeenMs = nowMs(),
            ipAddress = peerIp,
            relayLinkId = relayLinkId
        )

        withContext(Dispatchers.Main.immediate) {
            if (gen != sessionGen.get()) return@withContext
            if (!engineStarted) {
                engineStarted = true
                callbacks.onStartAudioEngine(
                    groupMasterKey = c.groupMasterKey.copyOf(),
                    localNodeId = c.localNodeId,
                    relayEnabled = (c.rideMode == RideMode.GROUP),
                    defaultTtl = if (c.rideMode == RideMode.GROUP) 5 else 1,
                    primaryPeerIp = peerIp
                )
                if (c.rideMode == RideMode.GROUP) {
                    startControlLoop(gen)
                    refreshAdvertising(lowPower = true, psmOverride = relayManager.l2capPsm)
                } else {
                    beaconManager.stopAll()
                    relayManager.stopServer()
                }
            } else {
                if (peerIp != null) {
                    NativeAudioBridge.addUdpPeer(peerIp, AUDIO_PORT)
                }
            }
            if (relayLinkId != null && relayLinkId > 0) {
                NativeAudioBridge.addRelayLink(relayLinkId)
            }

            lastAnyRxMs = nowMs()
            if (isReconnecting) {
                isReconnecting = false
            }
            emitSessionInfo()
            val statusMsg = if (c.rideMode == RideMode.GROUP) {
                "Connected • ${members.size}/8 riders"
            } else {
                "Connected • E2EE"
            }
            callbacks.onStateChanged(ConnectionState.CONNECTED, statusMsg)
        }
        return okBytes
    }

    private fun startControlLoop(gen: Long) {
        if (controlLoopJob?.isActive == true) return
        controlLoopJob = scope.launch(Dispatchers.Main.immediate) {
            while (isActive && gen == sessionGen.get()) {
                delay(CONTROL_INTERVAL_MS)
                val c = creds ?: break
                if (c.rideMode != RideMode.GROUP) break

                val now = nowMs()

                // 1. Prune stale remote members (>14 s unseen)
                val pruned = members.entries.removeIf { (nid, m) ->
                    nid != c.localNodeId && now - m.lastSeenMs > MEMBER_TIMEOUT_MS
                }
                if (pruned) emitSessionInfo()

                // 2. Broadcast periodic heartbeat / roster over encrypted mesh control (0x23)
                if (localRole == NodeRole.ORIGINAL_HOST || localRole == NodeRole.INTERIM_HOST) {
                    val roster = snapshotMembers()
                    val pkt = GroupAuthProtocol.encodeHeartbeatRoster(
                        currentHostId = currentHostId,
                        originalHostId = c.originalHostId,
                        epoch = epoch,
                        members = roster
                    )
                    NativeAudioBridge.sendControlPacket(pkt)
                    lastHostHeartbeatMs = now
                } else {
                    sendMemberHello()
                }

                // 3. Auto-rejoin / failover / original host reclaim watchdog
                val activeRemoteCount = members.keys.count { it != c.localNodeId }
                val lostHost = (currentHostId != c.localNodeId) &&
                    (now - lastHostHeartbeatMs > HOST_TIMEOUT_MS)

                if (lostHost && activeRemoteCount > 0) {
                    performHostFailover(c)
                } else if (activeRemoteCount == 0 && (now - lastAnyRxMs > HOST_TIMEOUT_MS)) {
                    if (!isReconnecting) {
                        isReconnecting = true
                        callbacks.onStateChanged(
                            ConnectionState.RECONNECTING,
                            "Out of range — searching for group…"
                        )
                        beaconManager.startScanning(lowLatency = false)
                    }
                    // If this is the original host returning from isolation, keep scanning
                    // for an active Interim Host / member to reclaim leadership cleanly.
                }
            }
        }
    }

    private fun performHostFailover(c: GroupCredentials) {
        val candidateId = members.keys.minOrNull() ?: c.localNodeId
        if (candidateId == currentHostId) return

        epoch++
        currentHostId = candidateId
        lastHostHeartbeatMs = nowMs()

        if (candidateId == c.localNodeId) {
            localRole = if (c.localNodeId == c.originalHostId) {
                NodeRole.ORIGINAL_HOST
            } else {
                NodeRole.INTERIM_HOST
            }
            localHopCount = 0
            members[c.localNodeId]?.let {
                it.role = localRole
                it.hopCount = 0
            }
            Log.i(TAG, "Promoted to $localRole (epoch=$epoch)")
            NativeAudioBridge.sendControlPacket(
                GroupAuthProtocol.encodeEpochEvent(
                    GroupAuthProtocol.CTRL_INTERIM_CLAIM, c.localNodeId, epoch
                )
            )
            if (c.connectionMode == ConnectionMode.WIFI_DIRECT) {
                val gen = sessionGen.get()
                scope.launch(Dispatchers.Main.immediate) {
                    if (gen != sessionGen.get() || localRole != NodeRole.INTERIM_HOST) return@launch
                    val ssid = GroupAuthProtocol.wifiDirectSsid(c.groupId)
                    val pass = GroupAuthProtocol.wifiDirectPassphrase(c.groupId, c.pin)
                    val res = wifiDirectHelper.createHostGroup(
                        ssid, pass, prefer5Ghz = (c.wifiBand == WifiBandPreference.PREFER_5GHZ)
                    )
                    if (res.success) activeIs2GhzBand = !res.is5Ghz
                }
            }
            refreshAdvertising(lowPower = true, psmOverride = relayManager.l2capPsm)
            emitSessionInfo()
            callbacks.onStateChanged(
                ConnectionState.CONNECTED,
                "Host lost — acting as Interim Host"
            )
        } else {
            emitSessionInfo()
        }
    }

    private fun handleMeshControlPacket(originNodeId: Int, hopCount: Int, data: ByteArray) {
        val c = creds ?: return
        if (data.isEmpty()) return
        val now = nowMs()
        lastAnyRxMs = now

        if (isReconnecting) {
            isReconnecting = false
            beaconManager.stopScanning()
            callbacks.onStateChanged(
                ConnectionState.CONNECTED,
                "Back in range • ${members.size.coerceAtLeast(1)}/8 riders"
            )
        }

        when (data[0]) {
            GroupAuthProtocol.CTRL_HEARTBEAT_ROSTER -> {
                val roster = GroupAuthProtocol.decodeHeartbeatRoster(data) ?: return
                if (roster.epoch >= epoch) {
                    epoch = roster.epoch
                    currentHostId = roster.currentHostId
                    lastHostHeartbeatMs = now
                    localHopCount = (hopCount + 1).coerceAtMost(255)
                    for (m in roster.members) {
                        if (m.nodeId == c.localNodeId) continue
                        val existing = members[m.nodeId]
                        if (existing != null) {
                            existing.name = m.name
                            existing.role = m.role
                            existing.hopCount = m.hopCount
                            existing.lastSeenMs = now
                        } else {
                            members[m.nodeId] = TrackedMember(
                                m.nodeId, m.name, m.role, m.hopCount, now
                            )
                        }
                    }
                    emitSessionInfo()
                }
            }

            GroupAuthProtocol.CTRL_MEMBER_HELLO -> {
                val m = GroupAuthProtocol.decodeMemberHello(data) ?: return
                if (m.nodeId == c.localNodeId) return
                val existing = members[m.nodeId]
                if (existing != null) {
                    existing.name = m.name
                    existing.role = m.role
                    existing.hopCount = hopCount
                    existing.lastSeenMs = now
                } else {
                    members[m.nodeId] = TrackedMember(m.nodeId, m.name, m.role, hopCount, now)
                }
                if (m.nodeId == currentHostId) {
                    lastHostHeartbeatMs = now
                }
                emitSessionInfo()
            }

            GroupAuthProtocol.CTRL_INTERIM_CLAIM -> {
                val evt = GroupAuthProtocol.decodeEpochEvent(data) ?: return
                val newHostId = evt.second
                val newEpoch = evt.third
                if (newEpoch >= epoch && newHostId != c.localNodeId) {
                    epoch = newEpoch
                    currentHostId = newHostId
                    lastHostHeartbeatMs = now
                    if (localRole == NodeRole.INTERIM_HOST) {
                        localRole = NodeRole.MEMBER
                    }
                    members[newHostId]?.role = NodeRole.INTERIM_HOST
                    emitSessionInfo()
                }
            }

            GroupAuthProtocol.CTRL_HOST_RECLAIM -> {
                val evt = GroupAuthProtocol.decodeEpochEvent(data) ?: return
                val reclaimingId = evt.second
                val newEpoch = evt.third
                // Only accept reclaim from the authentic Original Host
                if (reclaimingId == c.originalHostId && newEpoch >= epoch) {
                    epoch = newEpoch
                    currentHostId = reclaimingId
                    lastHostHeartbeatMs = now
                    if (localRole == NodeRole.INTERIM_HOST) {
                        NativeAudioBridge.sendControlPacket(
                            GroupAuthProtocol.encodeEpochEvent(
                                GroupAuthProtocol.CTRL_HOST_HANDOVER, reclaimingId, epoch
                            )
                        )
                        localRole = NodeRole.MEMBER
                        wifiDirectHelper.teardown()
                        refreshAdvertising(lowPower = true, psmOverride = relayManager.l2capPsm)
                    }
                    emitSessionInfo()
                    callbacks.onStateChanged(
                        ConnectionState.CONNECTED,
                        "Original Host returned — leadership restored"
                    )
                }
            }

            GroupAuthProtocol.CTRL_HOST_HANDOVER -> {
                val evt = GroupAuthProtocol.decodeEpochEvent(data) ?: return
                val hostId = evt.second
                val newEpoch = evt.third
                if (hostId == c.originalHostId && newEpoch >= epoch) {
                    epoch = newEpoch
                    currentHostId = hostId
                    lastHostHeartbeatMs = now
                    if (c.localNodeId == c.originalHostId) {
                        localRole = NodeRole.ORIGINAL_HOST
                        localHopCount = 0
                        if (c.connectionMode == ConnectionMode.WIFI_DIRECT) {
                            val gen = sessionGen.get()
                            scope.launch(Dispatchers.Main.immediate) {
                                if (gen != sessionGen.get() || localRole != NodeRole.ORIGINAL_HOST) return@launch
                                val ssid = GroupAuthProtocol.wifiDirectSsid(c.groupId)
                                val pass = GroupAuthProtocol.wifiDirectPassphrase(c.groupId, c.pin)
                                val res = wifiDirectHelper.createHostGroup(
                        ssid, pass, prefer5Ghz = (c.wifiBand == WifiBandPreference.PREFER_5GHZ)
                    )
                    if (res.success) activeIs2GhzBand = !res.is5Ghz
                            }
                        }
                        refreshAdvertising(lowPower = true, psmOverride = relayManager.l2capPsm)
                    }
                    emitSessionInfo()
                }
            }

            GroupAuthProtocol.CTRL_LEAVE -> {
                val leftId = GroupAuthProtocol.decodeLeave(data) ?: return
                if (members.remove(leftId) != null) {
                    emitSessionInfo()
                }
            }

            GroupAuthProtocol.CTRL_MUSIC_STATE -> {
                val active = GroupAuthProtocol.decodeMusicState(data) ?: return
                callbacks.onRemoteMusicStateChanged(active)
            }
        }
    }

    private fun handleDiscoveredChannelsUpdate(list: List<DiscoveredChannel>) {
        if (isDiscoveringForUi) {
            callbacks.onChannelsUpdated(list)
            return
        }

        val c = creds ?: return
        if (!isReconnecting) return
        if (rejoinJob?.isActive == true) return
        val now = nowMs()
        if (now - lastRejoinAttemptMs < 3500L) return

        // Prefer BLE_RELAY when the Original Host is reclaiming so it doesn't tear down its own Wi-Fi Direct GO
        val candidates = list.filter { it.groupId == c.groupId }
        val target = if (c.localNodeId == c.originalHostId) {
            candidates.firstOrNull { it.bleDeviceAddress != null && it.bleL2capPsm > 0 }
                ?.let {
                    if (it.transportHint == TransportHint.WIFI_DIRECT) {
                        it.copy(transportHint = TransportHint.BLE_RELAY)
                    } else it
                }
                ?: candidates.firstOrNull()
        } else {
            candidates.firstOrNull()
        } ?: return

        lastRejoinAttemptMs = now
        val gen = sessionGen.get()

        rejoinJob = scope.launch(Dispatchers.Main.immediate) {
            val rejoined = performJoinAttempt(
                gen = gen,
                channel = target,
                pin = c.pin,
                rejoinCreds = c
            )
            if (gen != sessionGen.get()) return@launch
            if (rejoined && c.localNodeId == c.originalHostId) {
                val newEpoch = maxOf(epoch, target.epoch) + 1
                epoch = newEpoch
                currentHostId = c.originalHostId
                localRole = NodeRole.ORIGINAL_HOST
                localHopCount = 0
                NativeAudioBridge.sendControlPacket(
                    GroupAuthProtocol.encodeEpochEvent(
                        GroupAuthProtocol.CTRL_HOST_RECLAIM, c.originalHostId, newEpoch
                    )
                )
                refreshAdvertising(lowPower = true, psmOverride = relayManager.l2capPsm)
                emitSessionInfo()
                callbacks.onStateChanged(
                    ConnectionState.CONNECTED,
                    "Reclaimed group host role"
                )
            }
        }
    }

    private fun sendMemberHello() {
        val c = creds ?: return
        NativeAudioBridge.sendControlPacket(
            GroupAuthProtocol.encodeMemberHello(
                nodeId = c.localNodeId,
                role = localRole,
                hopCount = localHopCount,
                name = localRiderName
            )
        )
    }

    private fun refreshAdvertising(lowPower: Boolean, psmOverride: Int) {
        val c = creds ?: return
        beaconManager.startAdvertising(
            groupId = c.groupId,
            channelName = c.channelName,
            rideMode = c.rideMode,
            role = localRole,
            nodeId = c.localNodeId,
            hopCount = localHopCount,
            memberCount = members.size.coerceAtLeast(1),
            epoch = epoch,
            bleL2capPsm = psmOverride,
            lowPower = lowPower,
            connectionMode = c.connectionMode,
            is2GhzBand = activeIs2GhzBand
        )
    }

    private suspend fun sendUdpJoinRequest(hostIp: String, reqBytes: ByteArray): ByteArray? =
        withContext(Dispatchers.IO) {
            var socket: DatagramSocket? = null
            var boundToSubnet = false
            try {
                val addr = InetAddress.getByName(hostIp)
                val buf = ByteArray(1024)
                repeat(6) { attempt ->
                    val subnetLocal = if (!boundToSubnet) findLocalSubnetAddress(hostIp) else null
                    if (socket == null || (subnetLocal != null && !boundToSubnet)) {
                        runCatching { socket?.close() }
                        socket = if (subnetLocal != null) {
                            boundToSubnet = true
                            Log.i(TAG, "Binding join UDP socket to local ${subnetLocal.hostAddress} for $hostIp")
                            DatagramSocket(InetSocketAddress(subnetLocal, 0)).apply {
                                soTimeout = 400
                            }
                        } else {
                            DatagramSocket().apply {
                                soTimeout = 400
                            }
                        }
                    }

                    val activeSock = socket ?: return@withContext null
                    try {
                        activeSock.send(DatagramPacket(reqBytes, reqBytes.size, addr, DISCOVERY_PORT))
                    } catch (io: IOException) {
                        Log.w(
                            TAG,
                            "UDP send attempt ${attempt + 1} to $hostIp: ${io.javaClass.simpleName}: ${io.message}"
                        )
                        delay(250L)
                        return@repeat
                    }

                    val deadline = nowMs() + 850L
                    while (nowMs() < deadline) {
                        try {
                            val p = DatagramPacket(buf, buf.size)
                            activeSock.receive(p)
                            if (p.length > 0 &&
                                (buf[0] == GroupAuthProtocol.TYPE_JOIN_OK ||
                                    buf[0] == GroupAuthProtocol.TYPE_JOIN_DENY)
                            ) {
                                return@withContext buf.copyOfRange(0, p.length)
                            }
                        } catch (_: SocketTimeoutException) {
                        }
                    }
                }
                null
            } catch (t: Throwable) {
                Log.w(TAG, "UDP join request to $hostIp failed: ${t.javaClass.simpleName}: ${t.message}")
                null
            } finally {
                runCatching { socket?.close() }
            }
        }

    private fun findLocalSubnetAddress(hostIp: String): InetAddress? {
        return try {
            val target = InetAddress.getByName(hostIp)
            if (target !is Inet4Address) return null
            val tb = target.address
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
            while (ifaces.hasMoreElements()) {
                val nif = ifaces.nextElement()
                if (!nif.isUp || nif.isLoopback) continue
                val addrs = nif.inetAddresses
                while (addrs.hasMoreElements()) {
                    val ia = addrs.nextElement()
                    if (ia is Inet4Address && !ia.isLoopbackAddress) {
                        val ab = ia.address
                        if (ab[0] == tb[0] && ab[1] == tb[1] && ab[2] == tb[2]) {
                            return ia
                        }
                    }
                }
            }
            null
        } catch (_: Throwable) {
            null
        }
    }

    private suspend fun sendRelayJoinRequest(linkId: Int, reqBytes: ByteArray): ByteArray? {
        val deferred = CompletableDeferred<ByteArray>()
        pendingRelayAuth[linkId] = deferred
        if (!relayManager.sendFrame(linkId, reqBytes)) {
            pendingRelayAuth.remove(linkId)
            return null
        }
        return withTimeoutOrNull(4500L) {
            deferred.await()
        }.also {
            pendingRelayAuth.remove(linkId)
        }
    }

    private suspend fun createAuthSocketWithRetry(): DatagramSocket? {
        for (attempt in 1..5) {
            try {
                return DatagramSocket(null).apply {
                    reuseAddress = true
                    soTimeout = 350
                    broadcast = true
                    bind(InetSocketAddress(DISCOVERY_PORT))
                }
            } catch (be: BindException) {
                Log.w(TAG, "Port $DISCOVERY_PORT busy (attempt $attempt): ${be.message}")
                delay(200L)
            }
        }
        return null
    }

    private fun sendBroadcast(socket: DatagramSocket, data: ByteArray) {
        val targets = mutableSetOf<InetAddress>()
        runCatching { targets.add(InetAddress.getByName("255.255.255.255")) }
        try {
            val ifaces = NetworkInterface.getNetworkInterfaces()
            while (ifaces != null && ifaces.hasMoreElements()) {
                val nif = ifaces.nextElement()
                if (!nif.isUp || nif.isLoopback) continue
                for (ia in nif.interfaceAddresses) {
                    val b = ia.broadcast
                    if (b is Inet4Address) targets.add(b)
                }
            }
        } catch (_: Throwable) {
        }
        for (t in targets) {
            runCatching { socket.send(DatagramPacket(data, data.size, t, DISCOVERY_PORT)) }
        }
    }

    private fun isLocalAddress(addr: InetAddress): Boolean = try {
        NetworkInterface.getByInetAddress(addr) != null
    } catch (_: Throwable) {
        false
    }

    private fun snapshotMembers(): List<GroupMember> {
        val localId = creds?.localNodeId ?: 0
        return members.values
            .sortedBy { it.nodeId }
            .map {
                GroupMember(
                    nodeId = it.nodeId,
                    name = it.name,
                    role = it.role,
                    hopCount = it.hopCount,
                    isLocal = (it.nodeId == localId)
                )
            }
    }

    private fun emitSessionInfo() {
        val c = creds ?: return
        callbacks.onSessionInfoUpdated(
            channelName = c.channelName,
            entryPin = if (localRole == NodeRole.ORIGINAL_HOST || localRole == NodeRole.INTERIM_HOST) {
                c.pin
            } else null,
            groupId = c.groupId,
            localNodeId = c.localNodeId,
            role = localRole,
            hopCount = localHopCount,
            rideMode = c.rideMode,
            connectionMode = c.connectionMode,
            members = snapshotMembers()
        )
    }

    private fun nowMs(): Long = System.currentTimeMillis()

    companion object {
        private const val TAG = "MotoLinkGroup"
        const val DISCOVERY_PORT = 45678
        const val AUDIO_PORT = 45679
        private const val CONTROL_INTERVAL_MS = 2500L
        private const val HOST_TIMEOUT_MS = 10_000L
        private const val MEMBER_TIMEOUT_MS = 14_000L
    }
}
