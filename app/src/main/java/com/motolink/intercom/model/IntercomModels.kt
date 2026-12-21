package com.motolink.intercom.model

enum class RideMode {
    PILLION,
    GROUP
}

enum class ConnectionMode {
    WIFI_DIRECT,
    HOTSPOT_LAN
}

enum class WifiBandPreference {
    PREFER_5GHZ,
    FORCE_2GHZ
}

enum class NodeRole {
    NONE,
    ORIGINAL_HOST,
    INTERIM_HOST,
    MEMBER
}

enum class TransportHint {
    WIFI_DIRECT,
    HOTSPOT_LAN,
    BLE_RELAY
}

enum class ConnectionState {
    IDLE,
    HOSTING,
    DISCOVERING,
    CONNECTING,
    CONNECTED,
    RECONNECTING,
    ERROR
}

data class AudioRouteInfo(
    val displayName: String,
    val isBluetooth: Boolean
)

data class DiscoveredChannel(
    val groupId: Int,
    val channelName: String,
    val rideMode: RideMode,
    val advertiserRole: NodeRole,
    val advertiserNodeId: Int,
    val hopCount: Int,
    val memberCount: Int,
    val epoch: Int,
    val transportHint: TransportHint,
    val bleDeviceAddress: String? = null,
    val bleL2capPsm: Int = 0,
    val lanHostIp: String? = null,
    val rssi: Int = 0,
    val lastSeenMs: Long = System.currentTimeMillis(),
    val is2GhzBand: Boolean = false
) {
    val maxMembers: Int
        get() = if (rideMode == RideMode.PILLION) 2 else 8

    val transportLabel: String
        get() = when {
            hopCount > 0 -> "Relay • Hop $hopCount"
            transportHint == TransportHint.HOTSPOT_LAN -> "Hotspot LAN"
            transportHint == TransportHint.BLE_RELAY -> "BT Relay"
            is2GhzBand -> "Direct 2.4G"
            else -> "Direct 5G"
        }
}

data class GroupMember(
    val nodeId: Int,
    val name: String,
    val role: NodeRole,
    val hopCount: Int,
    val isLocal: Boolean = false
)

data class IntercomUiState(
    val connectionState: ConnectionState = ConnectionState.IDLE,
    val rideMode: RideMode = RideMode.PILLION,
    val connectionMode: ConnectionMode = ConnectionMode.WIFI_DIRECT,
    val wifiBand: WifiBandPreference = WifiBandPreference.PREFER_5GHZ,
    val is5GhzSupported: Boolean = true,
    val nodeRole: NodeRole = NodeRole.NONE,
    val riderName: String = "",
    val channelName: String = "",
    val entryPin: String? = null,
    val groupId: Int = 0,
    val localNodeId: Int = 0,
    val hopCount: Int = 0,
    val peerIp: String? = null,
    val statusMessage: String = "Ready to ride",
    val audioRoute: AudioRouteInfo = AudioRouteInfo("Phone Speaker", isBluetooth = false),
    val isMuted: Boolean = false,
    val voxLevel: Int = 5,
    val isEncrypted: Boolean = false,
    val isSharingMusic: Boolean = false,
    val isHostMusicActive: Boolean = false,
    val isMusicListenEnabled: Boolean = true,
    val isBatteryOptimizationIgnored: Boolean = false,
    val discoveredChannels: List<DiscoveredChannel> = emptyList(),
    val members: List<GroupMember> = emptyList()
)
