package com.motolink.intercom

import android.os.Bundle
import android.view.View
import android.widget.SeekBar
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.motolink.intercom.databinding.ActivityMainBinding
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.ConnectionState
import com.motolink.intercom.model.IntercomUiState
import com.motolink.intercom.service.IntercomService
import com.motolink.intercom.util.BatteryOptimizationHelper
import com.motolink.intercom.util.PermissionHelper
import kotlinx.coroutines.launch

/**
 * Single-screen, zero-GPU AMOLED black riding UI.
 * All audio/network/service logic lives inside [IntercomService] and native C++20.
 */
class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private var selectedMode = ConnectionMode.WIFI_DIRECT
    private var pendingServiceAction: String? = null

    private val permissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { _ ->
        val action = pendingServiceAction
        pendingServiceAction = null
        if (PermissionHelper.hasRecordAudio(this) && action != null) {
            IntercomService.sendCommand(this, action)
        } else if (!PermissionHelper.hasRecordAudio(this)) {
            Toast.makeText(this, R.string.permissions_needed, Toast.LENGTH_LONG).show()
        }
        refreshBatteryUi()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        setupClicks()
        observeUiState()
    }

    override fun onResume() {
        super.onResume()
        refreshBatteryUi()
        IntercomService.sendCommand(this, IntercomService.ACTION_REFRESH_ROUTE)
    }

    private fun setupClicks() {
        binding.btnModeWifiDirect.setOnClickListener {
            selectedMode = ConnectionMode.WIFI_DIRECT
            updateModeToggleUi()
        }

        binding.btnModeHotspot.setOnClickListener {
            selectedMode = ConnectionMode.HOTSPOT_LAN
            updateModeToggleUi()
        }

        binding.btnHostRide.setOnClickListener {
            runWithPermissions(IntercomService.ACTION_HOST_WIFI_DIRECT)
        }

        binding.btnJoinRide.setOnClickListener {
            runWithPermissions(IntercomService.ACTION_JOIN_WIFI_DIRECT)
        }

        binding.btnHotspotFind.setOnClickListener {
            runWithPermissions(IntercomService.ACTION_HOTSPOT_FIND)
        }

        binding.btnCancel.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_DISCONNECT)
        }

        binding.btnMuteMic.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_TOGGLE_MUTE)
        }

        binding.btnDisconnect.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_DISCONNECT)
        }

        binding.btnBatteryOpt.setOnClickListener {
            BatteryOptimizationHelper.requestIgnoreBatteryOptimizations(this)
        }

        binding.seekVox.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
                val level = progress + 1
                binding.tvVoxLabel.text = "Wind / VOX Sensitivity: $level / 10"
                if (fromUser) {
                    IntercomService.sendCommand(
                        this@MainActivity,
                        IntercomService.ACTION_SET_VOX,
                        voxLevel = level
                    )
                }
            }

            override fun onStartTrackingTouch(seekBar: SeekBar?) {}
            override fun onStopTrackingTouch(seekBar: SeekBar?) {}
        })

        updateModeToggleUi()
    }

    private fun observeUiState() {
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                IntercomService.uiState.collect { state ->
                    renderState(state)
                }
            }
        }
    }

    private fun renderState(state: IntercomUiState) {
        val stateLabel = when (state.connectionState) {
            ConnectionState.IDLE -> "IDLE"
            ConnectionState.HOSTING -> "HOSTING"
            ConnectionState.DISCOVERING -> "SEARCHING"
            ConnectionState.CONNECTING -> "CONNECTING"
            ConnectionState.CONNECTED -> if (state.isEncrypted) "CONNECTED • E2EE" else "CONNECTED"
            ConnectionState.ERROR -> "ERROR"
        }
        val stateColor = when (state.connectionState) {
            ConnectionState.CONNECTED -> R.color.accent_green
            ConnectionState.HOSTING, ConnectionState.DISCOVERING, ConnectionState.CONNECTING ->
                R.color.accent_amber
            ConnectionState.ERROR -> R.color.accent_red
            ConnectionState.IDLE -> R.color.text_secondary
        }
        binding.tvConnectionState.text = stateLabel
        binding.tvConnectionState.setTextColor(ContextCompat.getColor(this, stateColor))

        val routePrefix = if (state.audioRoute.isBluetooth) "BT Headset" else "Audio"
        binding.tvAudioRoute.text = "$routePrefix: ${state.audioRoute.displayName}"
        binding.tvAudioRoute.setTextColor(
            ContextCompat.getColor(
                this,
                if (state.audioRoute.isBluetooth) R.color.accent_green else R.color.text_secondary
            )
        )

        binding.tvStatusMessage.text = state.statusMessage

        when (state.connectionState) {
            ConnectionState.IDLE, ConnectionState.ERROR -> {
                binding.panelDisconnected.visibility = View.VISIBLE
                binding.panelConnecting.visibility = View.GONE
                binding.panelConnected.visibility = View.GONE
            }

            ConnectionState.HOSTING, ConnectionState.DISCOVERING, ConnectionState.CONNECTING -> {
                binding.panelDisconnected.visibility = View.GONE
                binding.panelConnecting.visibility = View.VISIBLE
                binding.panelConnected.visibility = View.GONE
                binding.tvConnectingDetail.text = state.statusMessage
            }

            ConnectionState.CONNECTED -> {
                binding.panelDisconnected.visibility = View.GONE
                binding.panelConnecting.visibility = View.GONE
                binding.panelConnected.visibility = View.VISIBLE

                if (state.isMuted) {
                    binding.btnMuteMic.setText(R.string.btn_unmute_mic)
                    binding.btnMuteMic.setBackgroundResource(R.drawable.bg_btn_amber)
                } else {
                    binding.btnMuteMic.setText(R.string.btn_mute_mic)
                    binding.btnMuteMic.setBackgroundResource(R.drawable.bg_btn_green)
                }

                val expectedProgress = (state.voxLevel - 1).coerceIn(0, 9)
                if (binding.seekVox.progress != expectedProgress) {
                    binding.seekVox.progress = expectedProgress
                }
                binding.tvVoxLabel.text = "Wind / VOX Sensitivity: ${state.voxLevel} / 10"
            }
        }

        updateBatteryButton(state.isBatteryOptimizationIgnored)
    }

    private fun updateModeToggleUi() {
        val isWifiDirect = selectedMode == ConnectionMode.WIFI_DIRECT
        binding.btnModeWifiDirect.setBackgroundResource(
            if (isWifiDirect) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnModeWifiDirect.setTextColor(
            ContextCompat.getColor(
                this,
                if (isWifiDirect) R.color.text_primary else R.color.text_secondary
            )
        )
        binding.btnModeHotspot.setBackgroundResource(
            if (!isWifiDirect) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnModeHotspot.setTextColor(
            ContextCompat.getColor(
                this,
                if (!isWifiDirect) R.color.text_primary else R.color.text_secondary
            )
        )
        binding.groupWifiDirect.visibility = if (isWifiDirect) View.VISIBLE else View.GONE
        binding.groupHotspotLan.visibility = if (!isWifiDirect) View.VISIBLE else View.GONE
    }

    private fun refreshBatteryUi() {
        updateBatteryButton(BatteryOptimizationHelper.isIgnoringBatteryOptimizations(this))
    }

    private fun updateBatteryButton(ignored: Boolean) {
        if (ignored) {
            binding.btnBatteryOpt.setText(R.string.btn_battery_opt_ok)
            binding.btnBatteryOpt.setTextColor(ContextCompat.getColor(this, R.color.accent_green))
        } else {
            binding.btnBatteryOpt.setText(R.string.btn_battery_opt_fix)
            binding.btnBatteryOpt.setTextColor(ContextCompat.getColor(this, R.color.accent_amber))
        }
    }

    private fun runWithPermissions(action: String) {
        val missing = PermissionHelper.missingPermissions(this)
        if (missing.isEmpty()) {
            IntercomService.sendCommand(this, action)
        } else {
            pendingServiceAction = action
            permissionLauncher.launch(missing)
        }
    }
}
