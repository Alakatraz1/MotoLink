package com.motolink.intercom.audio

import android.bluetooth.BluetoothHeadset
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.audiofx.AcousticEchoCanceler
import android.media.audiofx.NoiseSuppressor
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.annotation.RequiresApi
import androidx.core.content.ContextCompat
import com.motolink.intercom.model.AudioRouteInfo
import java.util.concurrent.Executors

/**
 * Manages Bluetooth headset routing (LE Audio, SCO, neckbands, TWS, helmet intercoms)
 * and hardware NS/AEC attachment across Android 11 (API 30) through Android 15 (API 35).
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

    private var noiseSuppressor: NoiseSuppressor? = null
    private var echoCanceler: AcousticEchoCanceler? = null

    private var commDeviceListener: AudioManager.OnCommunicationDeviceChangedListener? = null

    private val audioDeviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
            if (!active) return
            if (addedDevices.orEmpty().any { isCommunicationHeadset(it.type) }) {
                mainHandler.post { applyPreferredRoute(restartStreams = true) }
            }
        }

        override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>?) {
            if (!active) return
            if (removedDevices.orEmpty().any { isCommunicationHeadset(it.type) }) {
                mainHandler.post { applyPreferredRoute(restartStreams = true) }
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
                        mainHandler.postDelayed({ applyPreferredRoute(restartStreams = true) }, 400)
                    }
                }

                AudioManager.ACTION_SCO_AUDIO_STATE_UPDATED -> {
                    val scoState = intent.getIntExtra(
                        AudioManager.EXTRA_SCO_AUDIO_STATE,
                        AudioManager.SCO_AUDIO_STATE_ERROR
                    )
                    if (scoState == AudioManager.SCO_AUDIO_STATE_CONNECTED ||
                        scoState == AudioManager.SCO_AUDIO_STATE_DISCONNECTED
                    ) {
                        val route = detectCurrentRoute()
                        emitRoute(route, restartStreams = false)
                    }
                }
            }
        }
    }

    fun start(): AudioRouteInfo {
        if (active) return lastRoute
        active = true

        audioManager.mode = AudioManager.MODE_IN_COMMUNICATION
        registerCallbacks()
        return applyPreferredRoute(restartStreams = false)
    }

    fun stop() {
        if (!active) return
        active = false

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
            audioManager.isSpeakerphoneOn = false
            audioManager.mode = AudioManager.MODE_NORMAL
        } catch (t: Throwable) {
            Log.w(TAG, "Error restoring AudioManager mode", t)
        }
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
                    val name = safeDeviceName(ble, "BT LE Headset")
                    return AudioRouteInfo(name, isBluetooth = true)
                }
            }
            val sco = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO }
            if (sco != null) {
                val name = safeDeviceName(sco, "BT Headset")
                return AudioRouteInfo(name, isBluetooth = true)
            }
            val a2dp = devices.firstOrNull { it.type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP }
            if (a2dp != null && !active) {
                val name = safeDeviceName(a2dp, "BT Audio")
                return AudioRouteInfo(name, isBluetooth = true)
            }
            val wired = devices.firstOrNull {
                it.type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
                    it.type == AudioDeviceInfo.TYPE_USB_HEADSET
            }
            if (wired != null) {
                return AudioRouteInfo(safeDeviceName(wired, "Wired Headset"), isBluetooth = false)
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

    private fun applyPreferredRoute(restartStreams: Boolean): AudioRouteInfo {
        val route = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            applyRouteApi31()
        } else {
            applyRouteApi30()
        }
        emitRoute(route, restartStreams)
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

            if (target != null) {
                val ok = audioManager.setCommunicationDevice(target)
                val isBt = target.type == AudioDeviceInfo.TYPE_BLE_HEADSET ||
                    target.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO
                val fallbackLabel = if (isBt) "BT Headset" else "Wired Headset"
                Log.i(TAG, "API 31+ setCommunicationDevice(${target.type}) -> $ok")
                AudioRouteInfo(safeDeviceName(target, fallbackLabel), isBluetooth = isBt)
            } else {
                audioManager.clearCommunicationDevice()
                @Suppress("DEPRECATION")
                audioManager.isSpeakerphoneOn = true
                AudioRouteInfo("Phone Speaker", isBluetooth = false)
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
                AudioRouteInfo(safeDeviceName(bt, "BT Headset"), isBluetooth = true)
            } else {
                audioManager.isBluetoothScoOn = false
                audioManager.stopBluetoothSco()
                audioManager.isSpeakerphoneOn = true
                AudioRouteInfo("Phone Speaker", isBluetooth = false)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "API 30 SCO routing failed", t)
            AudioRouteInfo("Phone Speaker", isBluetooth = false)
        }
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
                } else {
                    AudioRouteInfo("Phone Speaker", isBluetooth = false)
                }
                mainHandler.post { emitRoute(route, restartStreams = false) }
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

    private fun emitRoute(route: AudioRouteInfo, restartStreams: Boolean) {
        val changed = route != lastRoute
        lastRoute = route
        if (changed || restartStreams) {
            onRouteChanged(route, restartStreams && changed)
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
            type == AudioDeviceInfo.TYPE_USB_HEADSET
    }

    companion object {
        private const val TAG = "MotoLinkBT"
    }
}
