package com.motolink.intercom

import android.app.Activity
import android.content.Context
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.text.InputFilter
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.motolink.intercom.databinding.ActivityMainBinding
import com.motolink.intercom.model.ConnectionMode
import com.motolink.intercom.model.ConnectionState
import com.motolink.intercom.model.DiscoveredChannel
import com.motolink.intercom.model.IntercomUiState
import com.motolink.intercom.model.NodeRole
import com.motolink.intercom.model.RideMode
import com.motolink.intercom.model.WifiBandPreference
import com.motolink.intercom.service.IntercomService
import com.motolink.intercom.util.BatteryOptimizationHelper
import com.motolink.intercom.util.PermissionHelper
import kotlinx.coroutines.launch

/**
 * Single-screen, zero-GPU AMOLED black riding UI for MotoLink v2.0.
 * Supports Pillion & Group Mesh modes, named channel discovery, and 4-digit PIN entry.
 */
class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private var selectedRideMode = RideMode.PILLION
    private var selectedConnMode = ConnectionMode.WIFI_DIRECT
    private var selectedWifiBand = WifiBandPreference.PREFER_5GHZ
    private var deviceSupports5Ghz = true
    private var pendingAction: (() -> Unit)? = null
    private var lastRenderedChannelsSignature: String = ""

    private val musicCaptureLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        val data = result.data
        if (result.resultCode == Activity.RESULT_OK && data != null) {
            IntercomService.startMusicShare(this, result.resultCode, data)
        } else {
            Toast.makeText(this, "Music sharing cancelled", Toast.LENGTH_SHORT).show()
        }
    }

    private val permissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { _ ->
        val action = pendingAction
        pendingAction = null
        if (PermissionHelper.hasRecordAudio(this) && action != null) {
            action()
        } else if (!PermissionHelper.hasRecordAudio(this)) {
            Toast.makeText(this, R.string.permissions_needed, Toast.LENGTH_LONG).show()
        }
        refreshBatteryUi()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val defaultName = Build.MODEL.orEmpty().take(16).ifBlank { "Rider" }
        binding.etRiderName.setText(prefs.getString(KEY_RIDER_NAME, defaultName))

        setupClicks()
        observeUiState()
    }

    override fun onResume() {
        super.onResume()
        refreshBatteryUi()
        IntercomService.sendCommand(this, IntercomService.ACTION_REFRESH_ROUTE)
    }

    private fun setupClicks() {
        binding.btnRidePillion.setOnClickListener {
            selectedRideMode = RideMode.PILLION
            updateToggleUis()
        }

        binding.btnRideGroup.setOnClickListener {
            selectedRideMode = RideMode.GROUP
            updateToggleUis()
        }

        binding.btnModeWifiDirect.setOnClickListener {
            selectedConnMode = ConnectionMode.WIFI_DIRECT
            updateToggleUis()
        }

        binding.btnModeHotspot.setOnClickListener {
            selectedConnMode = ConnectionMode.HOTSPOT_LAN
            updateToggleUis()
        }

        binding.btnBand5Ghz.setOnClickListener {
            if (deviceSupports5Ghz) {
                selectedWifiBand = WifiBandPreference.PREFER_5GHZ
                updateToggleUis()
            } else {
                Toast.makeText(this, "5 GHz Wi-Fi not supported on this phone", Toast.LENGTH_SHORT).show()
            }
        }

        binding.btnBand2Ghz.setOnClickListener {
            selectedWifiBand = WifiBandPreference.FORCE_2GHZ
            updateToggleUis()
        }

        binding.btnHostRide.setOnClickListener {
            val name = saveAndReadRiderName()
            runWithPermissions {
                IntercomService.startHost(
                    this, selectedRideMode, selectedConnMode, selectedWifiBand, name
                )
            }
        }

        binding.btnJoinRide.setOnClickListener {
            val name = saveAndReadRiderName()
            runWithPermissions {
                IntercomService.startDiscover(this, selectedConnMode, name)
            }
        }

        binding.btnDiscoverCancel.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_DISCONNECT)
        }

        binding.btnCancel.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_DISCONNECT)
        }

        binding.btnMuteMic.setOnClickListener {
            IntercomService.sendCommand(this, IntercomService.ACTION_TOGGLE_MUTE)
        }

        binding.btnMusicAction.setOnClickListener {
            val state = IntercomService.uiState.value
            val isHostRole = state.nodeRole == NodeRole.ORIGINAL_HOST ||
                state.nodeRole == NodeRole.INTERIM_HOST
            if (isHostRole) {
                if (state.isSharingMusic) {
                    IntercomService.sendCommand(this, IntercomService.ACTION_STOP_MUSIC_SHARE)
                } else {
                    val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as? MediaProjectionManager
                    if (mpm != null) {
                        musicCaptureLauncher.launch(mpm.createScreenCaptureIntent())
                    } else {
                        Toast.makeText(this, "Music sharing unavailable on this phone", Toast.LENGTH_SHORT).show()
                    }
                }
            } else {
                IntercomService.sendCommand(this, IntercomService.ACTION_TOGGLE_MUSIC_LISTEN)
            }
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

        updateToggleUis()
    }

    private fun saveAndReadRiderName(): String {
        val raw = binding.etRiderName.text?.toString().orEmpty().trim()
        val finalName = raw.ifBlank { Build.MODEL.orEmpty().take(16).ifBlank { "Rider" } }
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_RIDER_NAME, finalName)
            .apply()
        return finalName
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
            ConnectionState.DISCOVERING -> "SCANNING"
            ConnectionState.CONNECTING -> "JOINING"
            ConnectionState.RECONNECTING -> "RECONNECTING"
            ConnectionState.CONNECTED -> if (state.isEncrypted) "CONNECTED • E2EE" else "CONNECTED"
            ConnectionState.ERROR -> "ERROR"
        }
        val stateColor = when (state.connectionState) {
            ConnectionState.CONNECTED -> R.color.accent_green
            ConnectionState.HOSTING, ConnectionState.DISCOVERING,
            ConnectionState.CONNECTING, ConnectionState.RECONNECTING -> R.color.accent_amber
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

        if (deviceSupports5Ghz != state.is5GhzSupported) {
            deviceSupports5Ghz = state.is5GhzSupported
            if (!deviceSupports5Ghz) {
                selectedWifiBand = WifiBandPreference.FORCE_2GHZ
            }
            updateToggleUis()
        }

        when (state.connectionState) {
            ConnectionState.IDLE, ConnectionState.ERROR -> {
                binding.panelDisconnected.visibility = View.VISIBLE
                binding.panelDiscover.visibility = View.GONE
                binding.panelConnecting.visibility = View.GONE
                binding.panelConnected.visibility = View.GONE
                lastRenderedChannelsSignature = ""
            }

            ConnectionState.DISCOVERING -> {
                binding.panelDisconnected.visibility = View.GONE
                binding.panelDiscover.visibility = View.VISIBLE
                binding.panelConnecting.visibility = View.GONE
                binding.panelConnected.visibility = View.GONE
                renderDiscoveredChannels(state.discoveredChannels)
            }

            ConnectionState.HOSTING, ConnectionState.CONNECTING -> {
                binding.panelDisconnected.visibility = View.GONE
                binding.panelDiscover.visibility = View.GONE
                binding.panelConnecting.visibility = View.VISIBLE
                binding.panelConnected.visibility = View.GONE
                binding.tvConnectingDetail.text = state.statusMessage
                if (!state.entryPin.isNullOrBlank()) {
                    binding.cardHostPin.visibility = View.VISIBLE
                    binding.tvHostingChannelName.text = state.channelName.ifBlank { "MotoLink" }
                    binding.tvHostPinValue.text = state.entryPin
                } else {
                    binding.cardHostPin.visibility = View.GONE
                }
            }

            ConnectionState.CONNECTED, ConnectionState.RECONNECTING -> {
                binding.panelDisconnected.visibility = View.GONE
                binding.panelDiscover.visibility = View.GONE
                binding.panelConnecting.visibility = View.GONE
                binding.panelConnected.visibility = View.VISIBLE

                val roleLabel = when (state.nodeRole) {
                    NodeRole.ORIGINAL_HOST -> "HOST"
                    NodeRole.INTERIM_HOST -> "INTERIM HOST"
                    NodeRole.MEMBER -> if (state.hopCount > 1) "HOP ${state.hopCount}" else "MEMBER"
                    NodeRole.NONE -> ""
                }
                val modeLabel = if (state.rideMode == RideMode.GROUP) {
                    "Group ${state.members.size.coerceAtLeast(1)}/8"
                } else {
                    "Pillion"
                }
                binding.tvActiveChannelInfo.text =
                    listOf(state.channelName.ifBlank { "MotoLink" }, modeLabel, roleLabel)
                        .filter { it.isNotBlank() }
                        .joinToString(" • ")

                if (!state.entryPin.isNullOrBlank()) {
                    binding.tvActivePinBadge.visibility = View.VISIBLE
                    binding.tvActivePinBadge.text = "PIN: ${state.entryPin}"
                } else {
                    binding.tvActivePinBadge.visibility = View.GONE
                }

                val rosterText = if (state.members.isEmpty()) {
                    "Riders: waiting…"
                } else {
                    "Riders: " + state.members.joinToString(", ") { m ->
                        when (m.role) {
                            NodeRole.ORIGINAL_HOST -> "${m.name} (H)"
                            NodeRole.INTERIM_HOST -> "${m.name} (IH)"
                            else -> m.name
                        }
                    }
                }
                binding.tvRosterLine.text = rosterText

                if (state.isMuted) {
                    binding.btnMuteMic.setText(R.string.btn_unmute_mic)
                    binding.btnMuteMic.setBackgroundResource(R.drawable.bg_btn_amber)
                } else {
                    binding.btnMuteMic.setText(R.string.btn_mute_mic)
                    binding.btnMuteMic.setBackgroundResource(R.drawable.bg_btn_green)
                }

                val isHostRole = state.nodeRole == NodeRole.ORIGINAL_HOST ||
                    state.nodeRole == NodeRole.INTERIM_HOST
                if (isHostRole) {
                    if (state.isSharingMusic) {
                        binding.btnMusicAction.setText(R.string.btn_stop_music)
                        binding.btnMusicAction.setBackgroundResource(R.drawable.bg_btn_amber)
                        binding.tvMusicStatus.text = "Sharing music • Auto-ducks when riders talk"
                    } else {
                        binding.btnMusicAction.setText(R.string.btn_share_music)
                        binding.btnMusicAction.setBackgroundResource(R.drawable.bg_btn_blue)
                        binding.tvMusicStatus.text = "Play Spotify / YT Music & tap to share"
                    }
                } else {
                    if (state.isMusicListenEnabled) {
                        binding.btnMusicAction.setText(R.string.btn_music_listen_on)
                        binding.btnMusicAction.setBackgroundResource(R.drawable.bg_toggle_selected)
                        binding.tvMusicStatus.text = if (state.isHostMusicActive) {
                            "Host music active • Auto-ducks on voice"
                        } else {
                            "Ready for host music • Auto-ducks on voice"
                        }
                    } else {
                        binding.btnMusicAction.setText(R.string.btn_music_listen_off)
                        binding.btnMusicAction.setBackgroundResource(R.drawable.bg_toggle_unselected)
                        binding.tvMusicStatus.text = "Voice-only mode (music muted locally)"
                    }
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

    private fun renderDiscoveredChannels(channels: List<DiscoveredChannel>) {
        val signature = channels.joinToString("|") {
            "${it.groupId}:${it.advertiserNodeId}:${it.channelName}:${it.memberCount}:${it.hopCount}:${it.transportLabel}"
        }
        if (signature == lastRenderedChannelsSignature) return
        lastRenderedChannelsSignature = signature

        val container = binding.containerChannels
        container.removeAllViews()

        if (channels.isEmpty()) {
            val empty = TextView(this).apply {
                text = getString(R.string.discover_empty)
                setTextColor(ContextCompat.getColor(context, R.color.text_secondary))
                textSize = 15f
                gravity = Gravity.CENTER
                setPadding(16, 48, 16, 48)
            }
            container.addView(empty)
            return
        }

        val dp = resources.displayMetrics.density
        for (channel in channels) {
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setBackgroundResource(R.drawable.bg_card_dark)
                val pad = (16 * dp).toInt()
                setPadding(pad, pad, pad, pad)
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply {
                    bottomMargin = (10 * dp).toInt()
                }
                isClickable = true
                isFocusable = true
                setOnClickListener { showPinEntryDialog(channel) }
            }

            val title = TextView(this).apply {
                text = channel.channelName
                setTextColor(ContextCompat.getColor(context, R.color.text_primary))
                textSize = 19f
                setTypeface(typeface, android.graphics.Typeface.BOLD)
            }

            val modeText = if (channel.rideMode == RideMode.GROUP) {
                "GROUP • ${channel.memberCount}/${channel.maxMembers}"
            } else {
                "PILLION"
            }
            val meta = TextView(this).apply {
                text = "$modeText • ${channel.transportLabel}"
                setTextColor(ContextCompat.getColor(context, R.color.accent_green))
                textSize = 13f
                setPadding(0, (4 * dp).toInt(), 0, 0)
            }

            card.addView(title)
            card.addView(meta)
            container.addView(card)
        }
    }

    private fun showPinEntryDialog(channel: DiscoveredChannel) {
        val dp = resources.displayMetrics.density
        val input = EditText(this).apply {
            inputType = InputType.TYPE_CLASS_NUMBER
            filters = arrayOf(InputFilter.LengthFilter(4))
            hint = "4-digit PIN"
            gravity = Gravity.CENTER
            textSize = 28f
            setTextColor(ContextCompat.getColor(context, R.color.text_primary))
            setHintTextColor(ContextCompat.getColor(context, R.color.text_muted))
            setPadding((16 * dp).toInt(), (16 * dp).toInt(), (16 * dp).toInt(), (16 * dp).toInt())
        }

        val dialog = AlertDialog.Builder(this, androidx.appcompat.R.style.Theme_AppCompat_Dialog_Alert)
            .setTitle("Join \"${channel.channelName}\"")
            .setMessage("Enter the 4-digit entry PIN shown on the host phone.")
            .setView(input)
            .setPositiveButton("JOIN") { _, _ ->
                val pin = input.text?.toString().orEmpty().trim()
                if (pin.length != 4) {
                    Toast.makeText(this, "Enter exactly 4 digits", Toast.LENGTH_SHORT).show()
                } else {
                    val name = saveAndReadRiderName()
                    IntercomService.joinChannel(
                        context = this,
                        groupId = channel.groupId,
                        advertiserNodeId = channel.advertiserNodeId,
                        pin = pin,
                        riderName = name
                    )
                }
            }
            .setNegativeButton("CANCEL", null)
            .create()
        dialog.show()
    }

    private fun updateToggleUis() {
        val isPillion = selectedRideMode == RideMode.PILLION
        binding.btnRidePillion.setBackgroundResource(
            if (isPillion) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnRidePillion.setTextColor(
            ContextCompat.getColor(this, if (isPillion) R.color.text_primary else R.color.text_secondary)
        )
        binding.btnRideGroup.setBackgroundResource(
            if (!isPillion) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnRideGroup.setTextColor(
            ContextCompat.getColor(this, if (!isPillion) R.color.text_primary else R.color.text_secondary)
        )

        val isWifiDirect = selectedConnMode == ConnectionMode.WIFI_DIRECT
        binding.btnModeWifiDirect.setBackgroundResource(
            if (isWifiDirect) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnModeWifiDirect.setTextColor(
            ContextCompat.getColor(this, if (isWifiDirect) R.color.text_primary else R.color.text_secondary)
        )
        binding.btnModeHotspot.setBackgroundResource(
            if (!isWifiDirect) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnModeHotspot.setTextColor(
            ContextCompat.getColor(this, if (!isWifiDirect) R.color.text_primary else R.color.text_secondary)
        )

        binding.rowWifiBand.visibility = if (isWifiDirect) View.VISIBLE else View.GONE
        val is5Ghz = selectedWifiBand == WifiBandPreference.PREFER_5GHZ && deviceSupports5Ghz
        binding.btnBand5Ghz.isEnabled = deviceSupports5Ghz
        binding.btnBand5Ghz.alpha = if (deviceSupports5Ghz) 1.0f else 0.4f
        binding.btnBand5Ghz.setBackgroundResource(
            if (is5Ghz) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnBand5Ghz.setTextColor(
            ContextCompat.getColor(this, if (is5Ghz) R.color.text_primary else R.color.text_secondary)
        )
        binding.btnBand2Ghz.setBackgroundResource(
            if (!is5Ghz) R.drawable.bg_toggle_selected else R.drawable.bg_toggle_unselected
        )
        binding.btnBand2Ghz.setTextColor(
            ContextCompat.getColor(this, if (!is5Ghz) R.color.text_primary else R.color.text_secondary)
        )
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

    private fun runWithPermissions(action: () -> Unit) {
        val missing = PermissionHelper.missingPermissions(this)
        if (missing.isEmpty()) {
            action()
        } else {
            pendingAction = action
            permissionLauncher.launch(missing)
        }
    }

    companion object {
        private const val PREFS_NAME = "motolink_prefs"
        private const val KEY_RIDER_NAME = "rider_name"
    }
}
