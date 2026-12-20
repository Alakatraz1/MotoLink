package com.motolink.intercom.model

enum class ConnectionMode {
    WIFI_DIRECT,
    HOTSPOT_LAN
}

enum class ConnectionState {
    IDLE,
    HOSTING,
    DISCOVERING,
    CONNECTING,
    CONNECTED,
    ERROR
}

data class AudioRouteInfo(
    val displayName: String,
    val isBluetooth: Boolean
)

data class IntercomUiState(
    val connectionState: ConnectionState = ConnectionState.IDLE,
    val connectionMode: ConnectionMode = ConnectionMode.WIFI_DIRECT,
    val peerIp: String? = null,
    val statusMessage: String = "Ready to ride",
    val audioRoute: AudioRouteInfo = AudioRouteInfo("Phone Speaker", isBluetooth = false),
    val isMuted: Boolean = false,
    val voxLevel: Int = 5,
    val isEncrypted: Boolean = false,
    val isBatteryOptimizationIgnored: Boolean = false
)
