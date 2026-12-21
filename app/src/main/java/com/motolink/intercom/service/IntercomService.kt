package com.motolink.intercom.service

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import com.motolink.intercom.MainActivity
import com.motolink.intercom.R
import com.motolink.intercom.audio.BluetoothAudioRouter
import com.motolink.intercom.audio.MusicShareManager
import com.motolink.intercom.audio.NativeAudioBridge
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.ConnectionState
import com.motolink.intercom.model.DiscoveredChannel
import com.motolink.intercom.model.GroupMember
import com.motolink.intercom.model.IntercomUiState
import com.motolink.intercom.model.NodeRole
import com.motolink.intercom.model.RideMode
import com.motolink.intercom.model.WifiBandPreference
import com.motolink.intercom.network.GroupSessionController
import com.motolink.intercom.util.BatteryOptimizationHelper
import com.motolink.intercom.util.PermissionHelper
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicLong

/**
 * ForegroundService that owns the MotoLink v2.0 intercom session so audio and mesh relay
 * survive screen-off riding in a pocket across Android 11–15.
 *
 * Holds a PARTIAL_WAKE_LOCK strictly while active, and NEVER acquires Wi-Fi high-perf locks.
 */
class IntercomService : Service() {

    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)

    private lateinit var audioRouter: BluetoothAudioRouter
    private lateinit var musicShareManager: MusicShareManager
    private lateinit var sessionController: GroupSessionController
    private lateinit var notificationManager: NotificationManager

    private var wakeLock: PowerManager.WakeLock? = null
    private var foregroundStarted = false
    @Volatile
    private var isEngineActive = false
    private val engineStartGen = AtomicLong(0L)

    override fun onCreate() {
        super.onCreate()
        notificationManager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        createNotificationChannel()

        audioRouter = BluetoothAudioRouter(this) { route, shouldRestartStreams ->
            _uiState.update { it.copy(audioRoute = route) }
            if (isEngineActive) {
                NativeAudioBridge.setBluetoothRoute(route.isBluetooth)
            }
            if (shouldRestartStreams && isEngineActive) {
                serviceScope.launch(Dispatchers.IO) {
                    val newSessionId = NativeAudioBridge.restartAudioStreams()
                    if (newSessionId > 0) {
                        serviceScope.launch(Dispatchers.Main.immediate) {
                            if (isEngineActive) {
                                audioRouter.attachAudioEffects(newSessionId)
                            }
                        }
                    }
                }
            }
            if (foregroundStarted) {
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
            }
        }

        musicShareManager = MusicShareManager(this) {
            serviceScope.launch(Dispatchers.Main.immediate) {
                stopMusicShareInternal()
            }
        }

        NativeAudioBridge.onNativeMusicReceivingChangedListener = { receiving ->
            serviceScope.launch(Dispatchers.Main.immediate) {
                _uiState.update { it.copy(isHostMusicActive = receiving) }
            }
        }

        NativeAudioBridge.onNativeRemoteVoiceActiveListener = { active ->
            serviceScope.launch(Dispatchers.Main.immediate) {
                if (_uiState.value.isSharingMusic) {
                    audioRouter.setHostMusicDucking(active)
                }
            }
        }

        NativeAudioBridge.onNativeSessionReopenedListener = { newSessionId ->
            serviceScope.launch(Dispatchers.Main.immediate) {
                if (isEngineActive && newSessionId > 0) {
                    Log.i(TAG, "Re-attaching HW NS/AEC after Oboe stream recovery (session=$newSessionId)")
                    audioRouter.attachAudioEffects(newSessionId)
                }
            }
        }

        sessionController = GroupSessionController(
            context = this,
            scope = serviceScope,
            callbacks = object : GroupSessionController.Callbacks {
                override fun onStateChanged(state: ConnectionState, message: String) {
                    _uiState.update {
                        it.copy(
                            connectionState = state,
                            statusMessage = message,
                            isEncrypted = (state == ConnectionState.CONNECTED ||
                                state == ConnectionState.RECONNECTING) && isEngineActive
                        )
                    }
                    if (foregroundStarted) {
                        notificationManager.notify(NOTIFICATION_ID, buildNotification())
                    }
                }

                override fun onChannelsUpdated(channels: List<DiscoveredChannel>) {
                    _uiState.update { it.copy(discoveredChannels = channels) }
                }

                override fun onSessionInfoUpdated(
                    channelName: String,
                    entryPin: String?,
                    groupId: Int,
                    localNodeId: Int,
                    role: NodeRole,
                    hopCount: Int,
                    rideMode: RideMode,
                    connectionMode: ConnectionMode,
                    members: List<GroupMember>
                ) {
                    _uiState.update {
                        it.copy(
                            channelName = channelName,
                            entryPin = entryPin,
                            groupId = groupId,
                            localNodeId = localNodeId,
                            nodeRole = role,
                            hopCount = hopCount,
                            rideMode = rideMode,
                            connectionMode = connectionMode,
                            members = members
                        )
                    }
                    if (foregroundStarted) {
                        notificationManager.notify(NOTIFICATION_ID, buildNotification())
                    }
                }

                override fun onStartAudioEngine(
                    groupMasterKey: ByteArray,
                    localNodeId: Int,
                    relayEnabled: Boolean,
                    defaultTtl: Int,
                    primaryPeerIp: String?
                ) {
                    startMeshAudio(groupMasterKey, localNodeId, relayEnabled, defaultTtl, primaryPeerIp)
                }

                override fun onError(message: String) {
                    stopSession(
                        newState = ConnectionState.ERROR,
                        message = message,
                        stopSelfAfter = false
                    )
                }

                override fun onRemoteMusicStateChanged(active: Boolean) {
                    _uiState.update { it.copy(isHostMusicActive = active) }
                }
            }
        )

        refreshEnvironmentState()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_HOST_RIDE -> {
                if (!ensureForeground()) return START_NOT_STICKY
                stopAudioOnly()
                val rideMode = enumOrDefault(intent.getStringExtra(EXTRA_RIDE_MODE), RideMode.PILLION)
                val connMode = enumOrDefault(intent.getStringExtra(EXTRA_CONN_MODE), ConnectionMode.WIFI_DIRECT)
                val wifiBand = enumOrDefault(intent.getStringExtra(EXTRA_WIFI_BAND), WifiBandPreference.PREFER_5GHZ)
                val name = intent.getStringExtra(EXTRA_CHANNEL_NAME).orEmpty().ifBlank { "MotoLink" }
                _uiState.update {
                    it.copy(
                        rideMode = rideMode,
                        connectionMode = connMode,
                        wifiBand = wifiBand,
                        riderName = name,
                        channelName = name,
                        entryPin = null,
                        discoveredChannels = emptyList(),
                        members = emptyList(),
                        isMuted = false,
                        isSharingMusic = false,
                        isHostMusicActive = false,
                        connectionState = ConnectionState.HOSTING,
                        statusMessage = "Creating channel \"$name\"…"
                    )
                }
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
                sessionController.startHost(rideMode, connMode, wifiBand, name, name)
            }

            ACTION_START_DISCOVER -> {
                if (!ensureForeground()) return START_NOT_STICKY
                stopAudioOnly()
                val connMode = enumOrDefault(intent.getStringExtra(EXTRA_CONN_MODE), ConnectionMode.WIFI_DIRECT)
                val riderName = intent.getStringExtra(EXTRA_RIDER_NAME).orEmpty().ifBlank { "Rider" }
                _uiState.update {
                    it.copy(
                        connectionMode = connMode,
                        riderName = riderName,
                        entryPin = null,
                        discoveredChannels = emptyList(),
                        members = emptyList(),
                        isMuted = false,
                        connectionState = ConnectionState.DISCOVERING,
                        statusMessage = "Scanning nearby MotoLink channels…"
                    )
                }
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
                sessionController.startDiscoverChannels(connMode, riderName)
            }

            ACTION_JOIN_CHANNEL -> {
                if (!ensureForeground()) return START_NOT_STICKY
                val groupId = intent.getIntExtra(EXTRA_GROUP_ID, 0)
                val advertiserNodeId = intent.getIntExtra(EXTRA_ADVERTISER_NODE_ID, 0)
                val pin = intent.getStringExtra(EXTRA_PIN).orEmpty()
                val riderName = intent.getStringExtra(EXTRA_RIDER_NAME).orEmpty().ifBlank { "Rider" }
                val target = _uiState.value.discoveredChannels.firstOrNull {
                    it.groupId == groupId && (advertiserNodeId == 0 || it.advertiserNodeId == advertiserNodeId)
                } ?: _uiState.value.discoveredChannels.firstOrNull { it.groupId == groupId }

                if (target == null) {
                    _uiState.update {
                        it.copy(
                            connectionState = ConnectionState.DISCOVERING,
                            statusMessage = "Channel disappeared — please tap another."
                        )
                    }
                    return START_NOT_STICKY
                }
                sessionController.joinChannel(target, pin, riderName)
            }

            ACTION_TOGGLE_MUTE -> {
                val newMuted = !_uiState.value.isMuted
                _uiState.update { it.copy(isMuted = newMuted) }
                if (isEngineActive) {
                    NativeAudioBridge.setMuted(newMuted)
                }
                if (foregroundStarted) {
                    notificationManager.notify(NOTIFICATION_ID, buildNotification())
                }
            }

            ACTION_SET_VOX -> {
                val level = intent.getIntExtra(EXTRA_VOX_LEVEL, _uiState.value.voxLevel)
                    .coerceIn(1, 10)
                _uiState.update { it.copy(voxLevel = level) }
                if (isEngineActive) {
                    NativeAudioBridge.setVadThreshold(NativeAudioBridge.voxLevelToThreshold(level))
                }
            }

            ACTION_START_MUSIC_SHARE -> {
                if (!isEngineActive) return START_NOT_STICKY
                val resultCode = intent.getIntExtra(EXTRA_PROJECTION_RESULT_CODE, Activity.RESULT_CANCELED)
                @Suppress("DEPRECATION")
                val data = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(EXTRA_PROJECTION_DATA, Intent::class.java)
                } else {
                    intent.getParcelableExtra(EXTRA_PROJECTION_DATA)
                }
                if (resultCode != Activity.RESULT_OK || data == null) return START_NOT_STICKY
                if (!ensureForeground(includeMediaProjection = true)) return START_NOT_STICKY
                if (musicShareManager.start(resultCode, data)) {
                    _uiState.update { it.copy(isSharingMusic = true) }
                    sessionController.broadcastMusicState(true)
                    if (foregroundStarted) {
                        notificationManager.notify(NOTIFICATION_ID, buildNotification())
                    }
                } else {
                    _uiState.update {
                        it.copy(statusMessage = "Music share unavailable on this device")
                    }
                }
            }

            ACTION_STOP_MUSIC_SHARE -> {
                stopMusicShareInternal()
            }

            ACTION_TOGGLE_MUSIC_LISTEN -> {
                val newEnabled = !_uiState.value.isMusicListenEnabled
                _uiState.update { it.copy(isMusicListenEnabled = newEnabled) }
                if (isEngineActive) {
                    NativeAudioBridge.setMusicListenEnabled(newEnabled)
                }
            }

            ACTION_DISCONNECT -> {
                stopSession(
                    newState = ConnectionState.IDLE,
                    message = "Ready to ride",
                    stopSelfAfter = true
                )
            }

            ACTION_REFRESH_ROUTE -> {
                refreshEnvironmentState()
            }
        }
        return START_NOT_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        NativeAudioBridge.onNativeSessionReopenedListener = null
        NativeAudioBridge.onNativeMusicReceivingChangedListener = null
        NativeAudioBridge.onNativeRemoteVoiceActiveListener = null
        stopSession(
            newState = ConnectionState.IDLE,
            message = "Ready to ride",
            stopSelfAfter = false
        )
        sessionController.shutdown()
        audioRouter.shutdown()
        serviceScope.cancel()
        super.onDestroy()
    }

    private fun startMeshAudio(
        groupMasterKey: ByteArray,
        localNodeId: Int,
        relayEnabled: Boolean,
        defaultTtl: Int,
        primaryPeerIp: String?
    ) {
        val route = audioRouter.start()
        _uiState.update { it.copy(audioRoute = route) }

        val myGen = engineStartGen.get()
        val threshold = NativeAudioBridge.voxLevelToThreshold(_uiState.value.voxLevel)
        serviceScope.launch(Dispatchers.IO) {
            val started = try {
                if (myGen != engineStartGen.get()) {
                    return@launch
                }
                NativeAudioBridge.startMeshEngine(
                    port = GroupSessionController.AUDIO_PORT,
                    vadThreshold = threshold,
                    groupMasterKey = groupMasterKey,
                    localNodeId = localNodeId,
                    relayEnabled = relayEnabled,
                    defaultTtl = defaultTtl,
                    isBluetoothRoute = route.isBluetooth
                )
            } finally {
                groupMasterKey.fill(0)
            }

            if (myGen != engineStartGen.get()) {
                if (started) NativeAudioBridge.stopEngine()
                return@launch
            }

            if (!started) {
                audioRouter.stop()
                stopSession(
                    newState = ConnectionState.ERROR,
                    message = "Failed to start audio engine",
                    stopSelfAfter = false
                )
                return@launch
            }

            if (!primaryPeerIp.isNullOrBlank()) {
                NativeAudioBridge.addUdpPeer(primaryPeerIp, GroupSessionController.AUDIO_PORT)
            }

            isEngineActive = true
            NativeAudioBridge.setMuted(_uiState.value.isMuted)
            NativeAudioBridge.setMusicListenEnabled(_uiState.value.isMusicListenEnabled)

            // Now that native MeshRouter is open, flush all tracked UDP peers & relay links
            // and send the initial HELLO/ROSTER announcement.
            serviceScope.launch(Dispatchers.Main.immediate) {
                if (myGen == engineStartGen.get() && isEngineActive) {
                    sessionController.onAudioEngineReady()
                }
            }

            val sessionId = NativeAudioBridge.getInputSessionId()
            if (sessionId > 0) {
                serviceScope.launch(Dispatchers.Main.immediate) {
                    if (myGen == engineStartGen.get() && isEngineActive) {
                        audioRouter.attachAudioEffects(sessionId)
                    }
                }
            }

            acquireWakeLock()
            _uiState.update { it.copy(isEncrypted = true, peerIp = primaryPeerIp) }
            if (foregroundStarted) {
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
            }
        }
    }

    private fun stopSession(
        newState: ConnectionState,
        message: String,
        stopSelfAfter: Boolean
    ) {
        sessionController.stop()
        stopAudioOnly()
        releaseWakeLock()

        val route = if (::audioRouter.isInitialized) audioRouter.detectCurrentRoute()
        else _uiState.value.audioRoute

        _uiState.update {
            it.copy(
                connectionState = newState,
                nodeRole = NodeRole.NONE,
                entryPin = null,
                groupId = 0,
                localNodeId = 0,
                hopCount = 0,
                peerIp = null,
                isMuted = false,
                isEncrypted = false,
                isSharingMusic = false,
                isHostMusicActive = false,
                discoveredChannels = emptyList(),
                members = emptyList(),
                audioRoute = route,
                statusMessage = message,
                isBatteryOptimizationIgnored =
                    BatteryOptimizationHelper.isIgnoringBatteryOptimizations(this)
            )
        }

        if (foregroundStarted && !stopSelfAfter) {
            ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
            foregroundStarted = false
        }

        if (stopSelfAfter) {
            if (foregroundStarted) {
                ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
                foregroundStarted = false
            }
            stopSelf()
        }
    }

    private fun stopMusicShareInternal() {
        if (::musicShareManager.isInitialized) {
            musicShareManager.stop()
        }
        if (::audioRouter.isInitialized) {
            audioRouter.setHostMusicDucking(false)
        }
        if (_uiState.value.isSharingMusic) {
            _uiState.update { it.copy(isSharingMusic = false) }
            if (::sessionController.isInitialized) {
                sessionController.broadcastMusicState(false)
            }
            if (foregroundStarted) {
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
            }
        }
    }

    private fun stopAudioOnly() {
        engineStartGen.incrementAndGet()
        if (::musicShareManager.isInitialized) {
            musicShareManager.stop()
        }
        if (::audioRouter.isInitialized) {
            audioRouter.setHostMusicDucking(false)
        }
        if (isEngineActive) {
            isEngineActive = false
            NativeAudioBridge.stopEngine()
        }
        if (::audioRouter.isInitialized) {
            audioRouter.stop()
        }
    }

    private fun ensureForeground(includeMediaProjection: Boolean = false): Boolean {
        if (!PermissionHelper.hasRecordAudio(this)) {
            _uiState.update {
                it.copy(
                    connectionState = ConnectionState.ERROR,
                    statusMessage = "Microphone permission is required"
                )
            }
            return false
        }

        val notification = buildNotification()
        return try {
            var serviceType = 0
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                serviceType = serviceType or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q &&
                PermissionHelper.hasBluetoothConnect(this)
            ) {
                serviceType = serviceType or ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
            }
            if (includeMediaProjection && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                serviceType = serviceType or ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
            }

            ServiceCompat.startForeground(this, NOTIFICATION_ID, notification, serviceType)
            foregroundStarted = true
            true
        } catch (t: Throwable) {
            Log.e(TAG, "Failed to enter foreground service", t)
            _uiState.update {
                it.copy(
                    connectionState = ConnectionState.ERROR,
                    statusMessage = "Cannot start background intercom: ${t.message}"
                )
            }
            false
        }
    }

    private fun acquireWakeLock() {
        if (wakeLock?.isHeld == true) return
        val pm = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "$packageName:IntercomWakeLock")
            .apply {
                setReferenceCounted(false)
                acquire()
            }
        Log.i(TAG, "PARTIAL_WAKE_LOCK acquired for active ride")
    }

    private fun releaseWakeLock() {
        try {
            wakeLock?.let {
                if (it.isHeld) {
                    it.release()
                    Log.i(TAG, "PARTIAL_WAKE_LOCK released")
                }
            }
        } catch (_: Throwable) {
        } finally {
            wakeLock = null
        }
    }

    private fun refreshEnvironmentState() {
        val route = if (::audioRouter.isInitialized) audioRouter.detectCurrentRoute()
        else _uiState.value.audioRoute
        val has5Ghz = if (::sessionController.isInitialized) sessionController.is5GhzSupported() else true
        _uiState.update {
            it.copy(
                audioRoute = route,
                is5GhzSupported = has5Ghz,
                isBatteryOptimizationIgnored =
                    BatteryOptimizationHelper.isIgnoringBatteryOptimizations(this)
            )
        }
    }

    private fun createNotificationChannel() {
        val channel = NotificationChannel(
            CHANNEL_ID,
            getString(R.string.notification_channel_name),
            NotificationManager.IMPORTANCE_LOW
        ).apply {
            description = getString(R.string.notification_channel_desc)
            setShowBadge(false)
            enableVibration(false)
            setSound(null, null)
        }
        notificationManager.createNotificationChannel(channel)
    }

    private fun buildNotification(): Notification {
        val state = _uiState.value
        val openAppIntent = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val contentPending = PendingIntent.getActivity(
            this, 0, openAppIntent, PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val muteIntent = Intent(this, IntercomService::class.java).apply {
            action = ACTION_TOGGLE_MUTE
        }
        val mutePending = PendingIntent.getService(
            this, 1, muteIntent, PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val disconnectIntent = Intent(this, IntercomService::class.java).apply {
            action = ACTION_DISCONNECT
        }
        val disconnectPending = PendingIntent.getService(
            this, 2, disconnectIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )

        val modeTag = if (state.rideMode == RideMode.GROUP) {
            "Group ${state.members.size.coerceAtLeast(1)}/8"
        } else {
            "Pillion"
        }
        val title = when (state.connectionState) {
            ConnectionState.CONNECTED -> when {
                state.isMuted -> "MotoLink • $modeTag (Muted)"
                else -> "MotoLink • $modeTag (E2EE)"
            }
            ConnectionState.RECONNECTING -> "MotoLink • Reconnecting…"
            ConnectionState.HOSTING -> "MotoLink • Hosting ${state.entryPin?.let { "(PIN $it)" } ?: ""}"
            ConnectionState.DISCOVERING -> "MotoLink • Scanning channels"
            ConnectionState.CONNECTING -> "MotoLink • Joining channel"
            else -> "MotoLink"
        }

        val muteLabel = if (state.isMuted) "Unmute" else "Mute"

        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_motolink)
            .setContentTitle(title)
            .setContentText("${state.statusMessage} • ${state.audioRoute.displayName}")
            .setContentIntent(contentPending)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setCategory(NotificationCompat.CATEGORY_CALL)
            .addAction(0, muteLabel, mutePending)
            .addAction(0, "Disconnect", disconnectPending)
            .build()
    }

    private inline fun <reified T : Enum<T>> enumOrDefault(name: String?, default: T): T {
        if (name.isNullOrBlank()) return default
        return runCatching { enumValueOf<T>(name) }.getOrDefault(default)
    }

    companion object {
        private const val TAG = "MotoLinkService"
        private const val CHANNEL_ID = "motolink_intercom"
        private const val NOTIFICATION_ID = 1001

        const val ACTION_HOST_RIDE = "com.motolink.intercom.action.HOST_RIDE"
        const val ACTION_START_DISCOVER = "com.motolink.intercom.action.START_DISCOVER"
        const val ACTION_JOIN_CHANNEL = "com.motolink.intercom.action.JOIN_CHANNEL"
        const val ACTION_TOGGLE_MUTE = "com.motolink.intercom.action.TOGGLE_MUTE"
        const val ACTION_SET_VOX = "com.motolink.intercom.action.SET_VOX"
        const val ACTION_START_MUSIC_SHARE = "com.motolink.intercom.action.START_MUSIC_SHARE"
        const val ACTION_STOP_MUSIC_SHARE = "com.motolink.intercom.action.STOP_MUSIC_SHARE"
        const val ACTION_TOGGLE_MUSIC_LISTEN = "com.motolink.intercom.action.TOGGLE_MUSIC_LISTEN"
        const val ACTION_DISCONNECT = "com.motolink.intercom.action.DISCONNECT"
        const val ACTION_REFRESH_ROUTE = "com.motolink.intercom.action.REFRESH_ROUTE"

        const val EXTRA_RIDE_MODE = "extra_ride_mode"
        const val EXTRA_CONN_MODE = "extra_conn_mode"
        const val EXTRA_WIFI_BAND = "extra_wifi_band"
        const val EXTRA_CHANNEL_NAME = "extra_channel_name"
        const val EXTRA_RIDER_NAME = "extra_rider_name"
        const val EXTRA_GROUP_ID = "extra_group_id"
        const val EXTRA_ADVERTISER_NODE_ID = "extra_advertiser_node_id"
        const val EXTRA_PIN = "extra_pin"
        const val EXTRA_VOX_LEVEL = "extra_vox_level"
        const val EXTRA_PROJECTION_RESULT_CODE = "extra_projection_result_code"
        const val EXTRA_PROJECTION_DATA = "extra_projection_data"

        private val _uiState = MutableStateFlow(IntercomUiState())
        val uiState: StateFlow<IntercomUiState> = _uiState.asStateFlow()

        fun startHost(
            context: Context,
            rideMode: RideMode,
            connectionMode: ConnectionMode,
            wifiBand: WifiBandPreference,
            channelName: String
        ) {
            val intent = Intent(context, IntercomService::class.java).apply {
                action = ACTION_HOST_RIDE
                putExtra(EXTRA_RIDE_MODE, rideMode.name)
                putExtra(EXTRA_CONN_MODE, connectionMode.name)
                putExtra(EXTRA_WIFI_BAND, wifiBand.name)
                putExtra(EXTRA_CHANNEL_NAME, channelName)
            }
            context.startForegroundService(intent)
        }

        fun startMusicShare(context: Context, resultCode: Int, data: Intent) {
            val intent = Intent(context, IntercomService::class.java).apply {
                action = ACTION_START_MUSIC_SHARE
                putExtra(EXTRA_PROJECTION_RESULT_CODE, resultCode)
                putExtra(EXTRA_PROJECTION_DATA, data)
            }
            context.startService(intent)
        }

        fun startDiscover(
            context: Context,
            connectionMode: ConnectionMode,
            riderName: String
        ) {
            val intent = Intent(context, IntercomService::class.java).apply {
                action = ACTION_START_DISCOVER
                putExtra(EXTRA_CONN_MODE, connectionMode.name)
                putExtra(EXTRA_RIDER_NAME, riderName)
            }
            context.startForegroundService(intent)
        }

        fun joinChannel(
            context: Context,
            groupId: Int,
            advertiserNodeId: Int,
            pin: String,
            riderName: String
        ) {
            val intent = Intent(context, IntercomService::class.java).apply {
                action = ACTION_JOIN_CHANNEL
                putExtra(EXTRA_GROUP_ID, groupId)
                putExtra(EXTRA_ADVERTISER_NODE_ID, advertiserNodeId)
                putExtra(EXTRA_PIN, pin)
                putExtra(EXTRA_RIDER_NAME, riderName)
            }
            context.startForegroundService(intent)
        }

        fun sendCommand(context: Context, action: String, voxLevel: Int? = null) {
            val intent = Intent(context, IntercomService::class.java).apply {
                this.action = action
                if (voxLevel != null) {
                    putExtra(EXTRA_VOX_LEVEL, voxLevel)
                }
            }
            context.startService(intent)
        }
    }
}
