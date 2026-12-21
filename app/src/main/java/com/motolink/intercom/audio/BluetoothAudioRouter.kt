package com.motolink.intercom.audio

import android.bluetooth.BluetoothHeadset
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.media.AudioAttributes
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.media.audiofx.AcousticEchoCanceler
import android.media.audiofx.NoiseSuppressor
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import androidx.annotation.RequiresApi
import androidx.core.content.ContextCompat
import com.motolink.intercom.model.AudioRouteInfo
import java.util.concurrent.Executors

/**
 * Manages Bluetooth headset routing (LE Audio, SCO, neckbands, TWS, helmet intercoms),
 * wired headsets/headphones, AudioFocus, and hardware NS/AEC attachment across
 * Android 11 (API 30) through Android 15 (API 35).
 *
 * Designed specifically so headsets stay continuously connected with ZERO disconnect/reconnect
 * loops or spurious SCO beeps.
 */
class BluetoothAudioRouter(
    private val context: Context,
    private val onRouteChanged: (route: AudioRouteInfo, shouldRestartStreams: Boolean) -> Unit
) {
    private val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
    private val mainHandler = Handler(Looper.getMainLooper())
    private val listenerExecutor = Executors.newSingleThreadExecutor()

    private var active = false
    private var receiverRegistered = false
    private var deviceCallbackRegistered = false
    private var commListenerRegistered = false
    private var lastRoute = AudioRouteInfo("Phone Speaker", isBluetooth = false)

    private var currentCommDeviceId: Int? = null
    private var scoConnectedForCurrentDevice = false
    private var scoRetryScheduled = false
    private var scoRetryAttempted = false
    private var lastRestartUptimeMs = 0L
    private var scoRetryRunnable: Runnable? = null
    private var audioFocusRequest: AudioFocusRequest? = null
    private var musicDuckFocusRequest: AudioFocusRequest? = null

    private var noiseSuppressor: NoiseSuppressor? = null
    private var echoCanceler: AcousticEchoCanceler? = null

    private var commDeviceListener: AudioManager.OnCommunicationDeviceChangedListener? = null

    private val audioFocusListener = AudioManager.OnAudioFocusChangeListener { focusChange ->
        // Intentionally ignore transient dips / ducking so navigation or notifications
        // never tear down the Bluetooth SCO link during a ride.
        when (focusChange) {
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                Log.d(TAG, "Audio focus ducked (keeping BT SCO connected)")
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> {
                Log.d(TAG, "Audio focus transient loss (keeping BT SCO connected)")
            }
            AudioManager.AUDIOFOCUS_LOSS -> {
                Log.i(TAG, "Audio focus lost (not disconnecting headset automatically)")
            }
            AudioManager.AUDIOFOCUS_GAIN -> {
                Log.d(TAG, "Audio focus regained")
            }
        }
    }

    private val audioDeviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
            if (!active) return
            if (addedDevices.orEmpty().any { isCommunicationHeadset(it.type) }) {
                mainHandler.post { applyPreferredRoute(forceRestart = true) }
            }
        }

        override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>?) {
            if (!active) return
            if (removedDevices.orEmpty().any { isCommunicationHeadset(it.type) }) {
                mainHandler.post { applyPreferredRoute(forceRestart = true) }
            }
        }
    }

    private val btReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            if (!active || intent == null) return
            when (intent.action) {
                BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED -> {
                    val state = intent.getIntExtra(
                        BluetoothHeadset.EXTRA_STATE,
                        BluetoothHeadset.STATE_DISCONNECTED
                    )
                    if (state == BluetoothHeadset.STATE_CONNECTED ||
                        state == BluetoothHeadset.STATE_DISCONNECTED
                    ) {
                        scoConnectedForCurrentDevice = false
                        scoRetryAttempted = false
                        cancelScoRetry()
                        mainHandler.postDelayed({
                            if (active) applyPreferredRoute(forceRestart = true)
                        }, 400)
                    }
                }

                AudioManager.ACTION_SCO_AUDIO_STATE_UPDATED -> {
                    val scoState = intent.getIntExtra(
                        AudioManager.EXTRA_SCO_AUDIO_STATE,
                        AudioManager.SCO_AUDIO_STATE_ERROR
                    )
                    when (scoState) {
                        AudioManager.SCO_AUDIO_STATE_CONNECTED -> {
                            cancelScoRetry()
                            if (!scoConnectedForCurrentDevice) {
                                scoConnectedForCurrentDevice = true
                                val route = detectCurrentRoute()
                                Log.i(TAG, "BT SCO connected — rebinding audio streams (${route.displayName})")
                                emitRoute(route, forceRestart = true, bypassDebounce = true)
                            }
                        }

                        AudioManager.SCO_AUDIO_STATE_DISCONNECTED -> {
                            scoConnectedForCurrentDevice = false
                            val route = detectCurrentRoute()
                            // Update UI route only; do NOT aggressively loop startBluetoothSco().
                            emitRoute(route, forceRestart = false)
                        }
                    }
                }
            }
        }
    }

    fun start(): AudioRouteInfo {
        if (active) return lastRoute
        active = true
        currentCommDeviceId = null
        scoConnectedForCurrentDevice = false
        scoRetryScheduled = false
        scoRetryAttempted = false
        lastRestartUptimeMs = 0L

        requestVoiceAudioFocus()
        audioManager.mode = AudioManager.MODE_IN_COMMUNICATION
        registerCallbacks()
        return applyPreferredRoute(forceRestart = false)
    }

    fun stop() {
        if (!active) return
        active = false

        cancelScoRetry()
        releaseAudioEffects()
        unregisterCallbacks()

        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                audioManager.clearCommunicationDevice()
            } else {
                @Suppress("DEPRECATION")
                if (audioManager.isBluetoothScoOn) {
                    audioManager.isBluetoothScoOn = false
                }
                @Suppress("DEPRECATION")
                audioManager.stopBluetoothSco()
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Error clearing BT communication route", t)
        }

        try {
            @Suppress("DEPRECATION")
            audioManager.isSpeakerphoneOn = false
            audioManager.mode = AudioManager.MODE_NORMAL
        } catch (t: Throwable) {
            Log.w(TAG, "Error restoring AudioManager mode", t)
        }

        setHostMusicDucking(false)
        abandonVoiceAudioFocus()
        currentCommDeviceId = null
        scoConnectedForCurrentDevice = false
        scoRetryAttempted = false
    }

    fun shutdown() {
        stop()
        listenerExecutor.shutdownNow()
    }

    /** Returns the best currently connected audio route (works even while idle for UI preview). */
    fun detectCurrentRoute(): AudioRouteInfo {
        return try {
            val devices = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val ble = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLE_HEADSET }
                if (ble != null) {
                    return AudioRouteInfo(safeDeviceName(ble, "BT LE Headset"), isBluetooth = true)
                }
            }
            val sco = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO }
            if (sco != null) {
                return AudioRouteInfo(safeDeviceName(sco, "BT Headset"), isBluetooth = true)
            }
            val a2dp = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP }
            if (a2dp != null && !active) {
                return AudioRouteInfo(safeDeviceName(a2dp, "BT Audio"), isBluetooth = true)
            }
            val wired = devices.firstOrNull {
                it.type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
                    it.type == AudioDeviceInfo.TYPE_USB_HEADSET
            }
            if (wired != null) {
                return AudioRouteInfo(safeDeviceName(wired, "Wired Headset"), isBluetooth = false)
            }
            val headphones = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES }
            if (headphones != null) {
                return AudioRouteInfo(safeDeviceName(headphones, "Wired Headphones"), isBluetooth = false)
            }
            AudioRouteInfo("Phone Speaker", isBluetooth = false)
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to inspect audio devices", t)
            AudioRouteInfo("Phone Speaker", isBluetooth = false)
        }
    }

    /**
     * Attaches Android's hardware NoiseSuppressor & AcousticEchoCanceler to the Oboe input session
     * when supported by the device HAL. Safely no-ops on devices where effects are unavailable.
     */
    fun attachAudioEffects(sessionId: Int) {
        releaseAudioEffects()
        if (sessionId <= 0) return

        try {
            if (NoiseSuppressor.isAvailable()) {
                noiseSuppressor = NoiseSuppressor.create(sessionId)?.apply {
                    enabled = true
                }
                Log.i(TAG, "Hardware NoiseSuppressor attached (session=$sessionId)")
            }
        } catch (t: Throwable) {
            Log.w(TAG, "NoiseSuppressor unavailable or failed", t)
        }

        try {
            if (AcousticEchoCanceler.isAvailable()) {
                echoCanceler = AcousticEchoCanceler.create(sessionId)?.apply {
                    enabled = true
                }
                Log.i(TAG, "Hardware AcousticEchoCanceler attached (session=$sessionId)")
            }
        } catch (t: Throwable) {
            Log.w(TAG, "AcousticEchoCanceler unavailable or failed", t)
        }
    }

    fun releaseAudioEffects() {
        try {
            noiseSuppressor?.release()
        } catch (_: Throwable) {
        } finally {
            noiseSuppressor = null
        }

        try {
            echoCanceler?.release()
        } catch (_: Throwable) {
        } finally {
            echoCanceler = null
        }
    }

    /**
     * Gently ducks the Host's own media player (Spotify, YT Music, etc.) while a remote rider
     * is speaking so the Host hears voice clearly over music without disturbing BT SCO.
     */
    fun setHostMusicDucking(duck: Boolean) {
        try {
            if (duck) {
                if (musicDuckFocusRequest != null) return
                val attrs = AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                    .build()
                val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK)
                    .setAudioAttributes(attrs)
                    .setOnAudioFocusChangeListener({ /* keep main BT SCO untouched */ }, mainHandler)
                    .build()
                musicDuckFocusRequest = req
                audioManager.requestAudioFocus(req)
            } else {
                val req = musicDuckFocusRequest ?: return
                musicDuckFocusRequest = null
                audioManager.abandonAudioFocusRequest(req)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Host music ducking toggle failed", t)
            if (!duck) musicDuckFocusRequest = null
        }
    }

    private fun requestVoiceAudioFocus() {
        try {
            val attrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                .build()
            val req = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(attrs)
                .setOnAudioFocusChangeListener(audioFocusListener, mainHandler)
                .build()
            audioFocusRequest = req
            val result = audioManager.requestAudioFocus(req)
            Log.i(TAG, "requestAudioFocus -> $result")
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to request audio focus", t)
        }
    }

    private fun abandonVoiceAudioFocus() {
        val req = audioFocusRequest ?: return
        audioFocusRequest = null
        try {
            audioManager.abandonAudioFocusRequest(req)
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to abandon audio focus", t)
        }
    }

    private fun applyPreferredRoute(forceRestart: Boolean): AudioRouteInfo {
        val route = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            applyRouteApi31()
        } else {
            applyRouteApi30()
        }
        emitRoute(route, forceRestart = forceRestart)
        return route
    }

    @RequiresApi(Build.VERSION_CODES.S)
    private fun applyRouteApi31(): AudioRouteInfo {
        return try {
            val available = audioManager.availableCommunicationDevices
            val target = available.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLE_HEADSET }
                ?: available.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO }
                ?: available.firstOrNull { it.type == AudioDeviceInfo.TYPE_WIRED_HEADSET }
                ?: available.firstOrNull { it.type == AudioDeviceInfo.TYPE_USB_HEADSET }
                ?: available.firstOrNull { it.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES }

            if (target != null) {
                val isNewDevice = currentCommDeviceId != target.id
                currentCommDeviceId = target.id
                val ok = audioManager.setCommunicationDevice(target)
                val isBle = target.type == AudioDeviceInfo.TYPE_BLE_HEADSET
                val isSco = target.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO
                val isBt = isBle || isSco
                if (isBle) {
                    scoConnectedForCurrentDevice = true
                    cancelScoRetry()
                } else if (isSco && isNewDevice) {
                    scoConnectedForCurrentDevice = false
                    scheduleSingleScoRetry(target)
                } else if (!isBt) {
                    scoConnectedForCurrentDevice = false
                    cancelScoRetry()
                }
                val fallbackLabel = when {
                    isBle -> "BT LE Headset"
                    isSco -> "BT Headset"
                    target.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES -> "Wired Headphones"
                    else -> "Wired Headset"
                }
                Log.i(TAG, "API 31+ setCommunicationDevice(${target.type}, id=${target.id}) -> $ok")
                AudioRouteInfo(safeDeviceName(target, fallbackLabel), isBluetooth = isBt)
            } else {
                cancelScoRetry()
                scoConnectedForCurrentDevice = false
                currentCommDeviceId = null
                audioManager.clearCommunicationDevice()

                val wiredHeadphones = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
                    .firstOrNull { it.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES }
                if (wiredHeadphones != null) {
                    @Suppress("DEPRECATION")
                    audioManager.isSpeakerphoneOn = false
                    AudioRouteInfo(
                        safeDeviceName(wiredHeadphones, "Wired Headphones"),
                        isBluetooth = false
                    )
                } else {
                    @Suppress("DEPRECATION")
                    audioManager.isSpeakerphoneOn = true
                    AudioRouteInfo("Phone Speaker", isBluetooth = false)
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "API 31+ BT routing failed", t)
            detectCurrentRoute()
        }
    }

    @Suppress("DEPRECATION")
    private fun applyRouteApi30(): AudioRouteInfo {
        return try {
            val devices = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
            val bt = devices.firstOrNull {
                it.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO ||
                    it.type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP
            }
            if (bt != null && audioManager.isBluetoothScoAvailableOffCall) {
                audioManager.isSpeakerphoneOn = false
                audioManager.startBluetoothSco()
                audioManager.isBluetoothScoOn = true
                if (currentCommDeviceId != bt.id) {
                    currentCommDeviceId = bt.id
                    scoConnectedForCurrentDevice = false
                    scheduleSingleScoRetry(null)
                }
                AudioRouteInfo(safeDeviceName(bt, "BT Headset"), isBluetooth = true)
            } else {
                cancelScoRetry()
                scoConnectedForCurrentDevice = false
                audioManager.isBluetoothScoOn = false
                audioManager.stopBluetoothSco()

                val wired = devices.firstOrNull {
                    it.type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
                        it.type == AudioDeviceInfo.TYPE_USB_HEADSET ||
                        it.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
                }
                if (wired != null) {
                    currentCommDeviceId = wired.id
                    audioManager.isSpeakerphoneOn = false
                    val fallback = if (wired.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES) {
                        "Wired Headphones"
                    } else {
                        "Wired Headset"
                    }
                    AudioRouteInfo(safeDeviceName(wired, fallback), isBluetooth = false)
                } else {
                    currentCommDeviceId = null
                    audioManager.isSpeakerphoneOn = true
                    AudioRouteInfo("Phone Speaker", isBluetooth = false)
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "API 30 SCO routing failed", t)
            AudioRouteInfo("Phone Speaker", isBluetooth = false)
        }
    }

    private fun scheduleSingleScoRetry(api31Device: AudioDeviceInfo?) {
        if (scoRetryAttempted || scoRetryScheduled) return
        scoRetryScheduled = true
        val runnable = Runnable {
            scoRetryScheduled = false
            if (!active || scoConnectedForCurrentDevice || scoRetryAttempted) return@Runnable
            scoRetryAttempted = true
            try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    val target = api31Device ?: audioManager.availableCommunicationDevices
                        .firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO }
                    if (target != null) {
                        val ok = audioManager.setCommunicationDevice(target)
                        Log.i(TAG, "Single SCO retry setCommunicationDevice -> $ok")
                    }
                } else {
                    @Suppress("DEPRECATION")
                    if (audioManager.isBluetoothScoAvailableOffCall) {
                        audioManager.startBluetoothSco()
                        audioManager.isBluetoothScoOn = true
                        Log.i(TAG, "Single SCO retry startBluetoothSco()")
                    }
                }
            } catch (t: Throwable) {
                Log.w(TAG, "Single SCO retry failed", t)
            }
        }
        scoRetryRunnable = runnable
        mainHandler.postDelayed(runnable, SCO_RETRY_DELAY_MS)
    }

    private fun cancelScoRetry() {
        scoRetryRunnable?.let { mainHandler.removeCallbacks(it) }
        scoRetryRunnable = null
        scoRetryScheduled = false
    }

    private fun registerCallbacks() {
        if (!deviceCallbackRegistered) {
            audioManager.registerAudioDeviceCallback(audioDeviceCallback, mainHandler)
            deviceCallbackRegistered = true
        }

        if (!receiverRegistered) {
            val filter = IntentFilter().apply {
                addAction(BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED)
                addAction(AudioManager.ACTION_SCO_AUDIO_STATE_UPDATED)
            }
            ContextCompat.registerReceiver(
                context,
                btReceiver,
                filter,
                ContextCompat.RECEIVER_EXPORTED
            )
            receiverRegistered = true
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && !commListenerRegistered) {
            val listener = AudioManager.OnCommunicationDeviceChangedListener { device ->
                if (!active) return@OnCommunicationDeviceChangedListener
                mainHandler.post {
                    if (!active) return@post
                    val newId = device?.id
                    val isSameDevice = newId == currentCommDeviceId
                    val route = if (device != null &&
                        (device.type == AudioDeviceInfo.TYPE_BLE_HEADSET ||
                            device.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO)
                    ) {
                        AudioRouteInfo(safeDeviceName(device, "BT Headset"), isBluetooth = true)
                    } else if (device != null &&
                        (device.type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
                            device.type == AudioDeviceInfo.TYPE_USB_HEADSET)
                    ) {
                        AudioRouteInfo(safeDeviceName(device, "Wired Headset"), isBluetooth = false)
                    } else if (device != null && device.type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES) {
                        AudioRouteInfo(safeDeviceName(device, "Wired Headphones"), isBluetooth = false)
                    } else {
                        AudioRouteInfo("Phone Speaker", isBluetooth = false)
                    }

                    if (isSameDevice) {
                        // Prevent self-triggered restart loops
                        emitRoute(route, forceRestart = false)
                    } else {
                        currentCommDeviceId = newId
                        scoConnectedForCurrentDevice = (device?.type == AudioDeviceInfo.TYPE_BLE_HEADSET)
                        emitRoute(route, forceRestart = true)
                    }
                }
            }
            commDeviceListener = listener
            audioManager.addOnCommunicationDeviceChangedListener(listenerExecutor, listener)
            commListenerRegistered = true
        }
    }

    private fun unregisterCallbacks() {
        if (deviceCallbackRegistered) {
            try {
                audioManager.unregisterAudioDeviceCallback(audioDeviceCallback)
            } catch (_: Throwable) {
            }
            deviceCallbackRegistered = false
        }
        if (receiverRegistered) {
            try {
                context.unregisterReceiver(btReceiver)
            } catch (_: Throwable) {
            }
            receiverRegistered = false
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && commListenerRegistered) {
            try {
                commDeviceListener?.let { audioManager.removeOnCommunicationDeviceChangedListener(it) }
            } catch (_: Throwable) {
            }
            commDeviceListener = null
            commListenerRegistered = false
        }
    }

    private fun emitRoute(
        route: AudioRouteInfo,
        forceRestart: Boolean,
        bypassDebounce: Boolean = false
    ) {
        val changed = route != lastRoute
        lastRoute = route
        val now = SystemClock.uptimeMillis()
        val canRestart = forceRestart &&
            (bypassDebounce || now - lastRestartUptimeMs >= RESTART_DEBOUNCE_MS)
        if (canRestart) {
            lastRestartUptimeMs = now
        }
        if (changed || canRestart) {
            onRouteChanged(route, canRestart)
        }
    }

    private fun safeDeviceName(device: AudioDeviceInfo, fallback: String): String {
        return try {
            val raw = device.productName?.toString()?.trim()
            if (!raw.isNullOrEmpty() && !raw.equals("android", ignoreCase = true)) {
                raw
            } else {
                fallback
            }
        } catch (_: SecurityException) {
            fallback
        }
    }

    private fun isCommunicationHeadset(type: Int): Boolean {
        val isBle = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            type == AudioDeviceInfo.TYPE_BLE_HEADSET
        return isBle ||
            type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO ||
            type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP ||
            type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
            type == AudioDeviceInfo.TYPE_USB_HEADSET ||
            type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
    }

    companion object {
        private const val TAG = "MotoLinkBT"
        private const val SCO_RETRY_DELAY_MS = 1500L
        private const val RESTART_DEBOUNCE_MS = 600L
    }
}
