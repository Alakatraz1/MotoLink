package com.motolink.intercom.service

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
import com.motolink.intercom.audio.NativeAudioBridge
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.ConnectionState
import com.motolink.intercom.model.IntercomUiState
import com.motolink.intercom.network.PeerDiscoveryManager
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

/**
 * ForegroundService that owns the MotoLink intercom session so audio survives screen-off
 * riding in a pocket across Android 11–15 (including aggressive OEM battery managers).
 *
 * Holds a PARTIAL_WAKE_LOCK strictly while connected, and NEVER acquires Wi-Fi high-perf locks.
 */
class IntercomService : Service() {

    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)

    private lateinit var audioRouter: BluetoothAudioRouter
    private lateinit var discoveryManager: PeerDiscoveryManager
    private lateinit var notificationManager: NotificationManager

    private var wakeLock: PowerManager.WakeLock? = null
    private var foregroundStarted = false
    private var isEngineActive = false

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

        NativeAudioBridge.onNativeSessionReopenedListener = { newSessionId ->
            serviceScope.launch(Dispatchers.Main.immediate) {
                if (isEngineActive && newSessionId > 0) {
                    Log.i(TAG, "Re-attaching HW NS/AEC after Oboe stream recovery (session=$newSessionId)")
                    audioRouter.attachAudioEffects(newSessionId)
                }
            }
        }

        discoveryManager = PeerDiscoveryManager(
            context = this,
            scope = serviceScope,
            onStatus = { message ->
                _uiState.update { it.copy(statusMessage = message) }
                if (foregroundStarted) {
                    notificationManager.notify(NOTIFICATION_ID, buildNotification())
                }
            },
            onPeerFound = { peerIp, localSecretKey, localPublicKey, peerPublicKey ->
                startConnectedAudio(peerIp, localSecretKey, localPublicKey, peerPublicKey)
            },
            onError = { message ->
                stopSession(
                    newState = ConnectionState.ERROR,
                    message = message,
                    stopSelfAfter = false
                )
            }
        )

        refreshEnvironmentState()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_HOST_WIFI_DIRECT -> {
                if (!ensureForeground()) return START_NOT_STICKY
                stopAudioOnly()
                _uiState.update {
                    it.copy(
                        connectionMode = ConnectionMode.WIFI_DIRECT,
                        connectionState = ConnectionState.HOSTING,
                        peerIp = null,
                        isMuted = false,
                        statusMessage = "Preparing 5 GHz Wi-Fi Direct group…"
                    )
                }
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
                discoveryManager.startHostWifiDirect()
            }

            ACTION_JOIN_WIFI_DIRECT -> {
                if (!ensureForeground()) return START_NOT_STICKY
                stopAudioOnly()
                _uiState.update {
                    it.copy(
                        connectionMode = ConnectionMode.WIFI_DIRECT,
                        connectionState = ConnectionState.DISCOVERING,
                        peerIp = null,
                        isMuted = false,
                        statusMessage = "Connecting to rider phone…"
                    )
                }
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
                discoveryManager.startJoinWifiDirect()
            }

            ACTION_HOTSPOT_FIND -> {
                if (!ensureForeground()) return START_NOT_STICKY
                stopAudioOnly()
                _uiState.update {
                    it.copy(
                        connectionMode = ConnectionMode.HOTSPOT_LAN,
                        connectionState = ConnectionState.DISCOVERING,
                        peerIp = null,
                        isMuted = false,
                        statusMessage = "Scanning hotspot / LAN for peer…"
                    )
                }
                notificationManager.notify(NOTIFICATION_ID, buildNotification())
                discoveryManager.startHotspotLanDiscovery()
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
        stopSession(
            newState = ConnectionState.IDLE,
            message = "Ready to ride",
            stopSelfAfter = false
        )
        audioRouter.shutdown()
        serviceScope.cancel()
        super.onDestroy()
    }

    private fun startConnectedAudio(
        peerIp: String,
        localSecretKey: ByteArray,
        localPublicKey: ByteArray,
        peerPublicKey: ByteArray
    ) {
        val currentState = _uiState.value.connectionState
        if (currentState == ConnectionState.CONNECTING || currentState == ConnectionState.CONNECTED) {
            localSecretKey.fill(0)
            return
        }
        _uiState.update {
            it.copy(
                connectionState = ConnectionState.CONNECTING,
                peerIp = peerIp,
                isEncrypted = false,
                statusMessage = "Starting encrypted audio link ($peerIp)…"
            )
        }
        if (foregroundStarted) {
            notificationManager.notify(NOTIFICATION_ID, buildNotification())
        }

        val route = audioRouter.start()
        _uiState.update { it.copy(audioRoute = route) }

        val threshold = NativeAudioBridge.voxLevelToThreshold(_uiState.value.voxLevel)
        serviceScope.launch(Dispatchers.IO) {
            val started = try {
                NativeAudioBridge.startEngine(
                    peerIp = peerIp,
                    port = PeerDiscoveryManager.AUDIO_PORT,
                    vadThreshold = threshold,
                    localSecretKey = localSecretKey,
                    localPublicKey = localPublicKey,
                    peerPublicKey = peerPublicKey,
                    isBluetoothRoute = route.isBluetooth
                )
            } finally {
                localSecretKey.fill(0)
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

            isEngineActive = true
            NativeAudioBridge.setMuted(_uiState.value.isMuted)

            val sessionId = NativeAudioBridge.getInputSessionId()
            if (sessionId > 0) {
                serviceScope.launch(Dispatchers.Main.immediate) {
                    if (isEngineActive) {
                        audioRouter.attachAudioEffects(sessionId)
                    }
                }
            }

            acquireWakeLock()

            _uiState.update {
                it.copy(
                    connectionState = ConnectionState.CONNECTED,
                    peerIp = peerIp,
                    isEncrypted = true,
                    statusMessage = "Connected • E2EE • $peerIp"
                )
            }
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
        discoveryManager.stop()
        stopAudioOnly()
        releaseWakeLock()

        val route = if (::audioRouter.isInitialized) audioRouter.detectCurrentRoute()
        else _uiState.value.audioRoute

        _uiState.update {
            it.copy(
                connectionState = newState,
                peerIp = null,
                isMuted = false,
                isEncrypted = false,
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

    private fun stopAudioOnly() {
        if (isEngineActive) {
            isEngineActive = false
            NativeAudioBridge.stopEngine()
        }
        if (::audioRouter.isInitialized) {
            audioRouter.stop()
        }
    }

    private fun ensureForeground(): Boolean {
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
        _uiState.update {
            it.copy(
                audioRoute = route,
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

        val title = when (state.connectionState) {
            ConnectionState.CONNECTED -> when {
                state.isMuted && state.isEncrypted -> "MotoLink • Connected (E2EE, Muted)"
                state.isMuted -> "MotoLink • Connected (Muted)"
                state.isEncrypted -> "MotoLink • Connected (E2EE)"
                else -> "MotoLink • Connected"
            }
            ConnectionState.HOSTING -> "MotoLink • Hosting ride"
            ConnectionState.DISCOVERING -> "MotoLink • Searching for peer"
            ConnectionState.CONNECTING -> "MotoLink • Connecting"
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

    companion object {
        private const val TAG = "MotoLinkService"
        private const val CHANNEL_ID = "motolink_intercom"
        private const val NOTIFICATION_ID = 1001

        const val ACTION_HOST_WIFI_DIRECT = "com.motolink.intercom.action.HOST_WIFI_DIRECT"
        const val ACTION_JOIN_WIFI_DIRECT = "com.motolink.intercom.action.JOIN_WIFI_DIRECT"
        const val ACTION_HOTSPOT_FIND = "com.motolink.intercom.action.HOTSPOT_FIND"
        const val ACTION_TOGGLE_MUTE = "com.motolink.intercom.action.TOGGLE_MUTE"
        const val ACTION_SET_VOX = "com.motolink.intercom.action.SET_VOX"
        const val ACTION_DISCONNECT = "com.motolink.intercom.action.DISCONNECT"
        const val ACTION_REFRESH_ROUTE = "com.motolink.intercom.action.REFRESH_ROUTE"
        const val EXTRA_VOX_LEVEL = "extra_vox_level"

        private val _uiState = MutableStateFlow(IntercomUiState())
        val uiState: StateFlow<IntercomUiState> = _uiState.asStateFlow()

        fun sendCommand(context: Context, action: String, voxLevel: Int? = null) {
            val intent = Intent(context, IntercomService::class.java).apply {
                this.action = action
                if (voxLevel != null) {
                    putExtra(EXTRA_VOX_LEVEL, voxLevel)
                }
            }
            val startsSession = action == ACTION_HOST_WIFI_DIRECT ||
                action == ACTION_JOIN_WIFI_DIRECT ||
                action == ACTION_HOTSPOT_FIND
            if (startsSession) {
                context.startForegroundService(intent)
            } else {
                context.startService(intent)
            }
        }
    }
}
