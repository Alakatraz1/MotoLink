package com.motolink.intercom.network

import com.motolink.intercom.audio.NativeAudioBridge
import com.motolink.intercom.model.GroupMember
import com.motolink.intercom.model.NodeRole
import com.motolink.intercom.model.RideMode
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale

/**
 * Cryptographic framing and authentication protocol for MotoLink v2.0:
 * - Zero plaintext PIN transmission over the air.
 * - Join requests carry an ephemeral X25519 public key + BLAKE2b keyed proof of the 4-digit PIN
 *   (or a stored groupMasterKey proof for zero-prompt auto-rejoin after range drops).
 * - Host returns an X25519 + XChaCha20-Poly1305 sealed GroupJoinGrant containing the 256-bit
 *   groupMasterKey, assigned nodeId, originalHostId, currentHostId, epoch, and channel name.
 */
object GroupAuthProtocol {

    const val PROTOCOL_VERSION = 2

    const val TYPE_JOIN_REQ: Byte = 0xA1.toByte()
    const val TYPE_JOIN_OK: Byte = 0xA2.toByte()
    const val TYPE_JOIN_DENY: Byte = 0xA3.toByte()
    const val TYPE_LAN_BEACON: Byte = 0xA4.toByte()

    const val DENY_WRONG_PIN: Byte = 0x01
    const val DENY_GROUP_FULL: Byte = 0x02
    const val DENY_RATE_LIMITED: Byte = 0x03
    const val DENY_INVALID_GROUP: Byte = 0x04

    const val CTRL_HEARTBEAT_ROSTER: Byte = 0x01
    const val CTRL_MEMBER_HELLO: Byte = 0x02
    const val CTRL_INTERIM_CLAIM: Byte = 0x03
    const val CTRL_HOST_RECLAIM: Byte = 0x04
    const val CTRL_HOST_HANDOVER: Byte = 0x05
    const val CTRL_LEAVE: Byte = 0x06
    const val CTRL_MUSIC_STATE: Byte = 0x07

    const val FLAG_REJOIN: Byte = 0x01
    const val FLAG_HOTSPOT_LAN: Int = 0x08
    const val FLAG_BAND_2GHZ: Int = 0x10
    const val MAX_NAME_BYTES = 16

    fun sanitizeName(raw: String, fallback: String = "Rider"): String {
        val cleaned = raw.trim().replace(Regex("[\\r\\n\\t]+"), " ").ifBlank { fallback }
        val bytes = cleaned.toByteArray(Charsets.UTF_8)
        if (bytes.size <= MAX_NAME_BYTES) return cleaned
        var len = MAX_NAME_BYTES
        // Avoid splitting multi-byte UTF-8 sequence
        while (len > 0 && (bytes[len].toInt() and 0xC0) == 0x80) {
            len--
        }
        return String(bytes, 0, len, Charsets.UTF_8).trim().ifBlank { fallback }
    }

    fun generatePin(): String {
        val bytes = NativeAudioBridge.randomBytes(4) ?: ByteArray(4) { (it * 7 + 3).toByte() }
        val raw = ((bytes[0].toInt() and 0xFF) shl 24) or
            ((bytes[1].toInt() and 0xFF) shl 16) or
            ((bytes[2].toInt() and 0xFF) shl 8) or
            (bytes[3].toInt() and 0xFF)
        val value = (raw and 0x7FFFFFFF) % 10000
        return String.format(Locale.US, "%04d", value)
    }

    fun generateGroupId(): Int {
        repeat(4) {
            val b = NativeAudioBridge.randomBytes(4) ?: return 0x4D4C2001
            val v = ByteBuffer.wrap(b).order(ByteOrder.BIG_ENDIAN).int
            if (v != 0) return v
        }
        return 0x4D4C2001
    }

    fun generateGroupMasterKey(): ByteArray? = NativeAudioBridge.randomBytes(32)

    fun wifiDirectSsid(groupId: Int): String =
        String.format(Locale.US, "DIRECT-ML-%04X", groupId and 0xFFFF)

    fun wifiDirectPassphrase(groupId: Int, pin: String): String =
        String.format(Locale.US, "ML%08X%s", groupId, pin.take(4).padStart(4, '0'))

    fun constantTimeEquals(a: ByteArray, b: ByteArray): Boolean {
        if (a.size != b.size) return false
        var diff = 0
        for (i in a.indices) {
            diff = diff or (a[i].toInt() xor b[i].toInt())
        }
        return diff == 0
    }

    fun computePinProof(
        pin: String,
        groupId: Int,
        joinerPub: ByteArray,
        joinerName: String
    ): ByteArray? {
        val key = "MLNK-PIN-$pin".toByteArray(Charsets.UTF_8)
        val nameBytes = sanitizeName(joinerName).toByteArray(Charsets.UTF_8)
        val msg = ByteArrayOutputStream().apply {
            write(byteArrayOf('P'.code.toByte(), 'I'.code.toByte(), 'N'.code.toByte()))
            writeIntBE(this, groupId)
            write(joinerPub)
            write(nameBytes)
        }.toByteArray()
        return NativeAudioBridge.blake2bKeyed(key, msg)
    }

    fun computeRejoinProof(
        groupMasterKey: ByteArray,
        groupId: Int,
        joinerPub: ByteArray,
        nodeId: Int
    ): ByteArray? {
        val msg = ByteArrayOutputStream().apply {
            write(byteArrayOf('R'.code.toByte(), 'J'.code.toByte(), 'N'.code.toByte()))
            writeIntBE(this, groupId)
            writeShortBE(this, nodeId)
            write(joinerPub)
        }.toByteArray()
        return NativeAudioBridge.blake2bKeyed(groupMasterKey, msg)
    }

    data class JoinRequest(
        val groupId: Int,
        val isRejoin: Boolean,
        val claimedNodeId: Int,
        val joinerPub: ByteArray,
        val proof: ByteArray,
        val joinerName: String
    )

    fun encodeJoinRequest(req: JoinRequest): ByteArray {
        val nameBytes = sanitizeName(req.joinerName).toByteArray(Charsets.UTF_8)
        return ByteArrayOutputStream().apply {
            write(TYPE_JOIN_REQ.toInt())
            write(PROTOCOL_VERSION)
            write(if (req.isRejoin) FLAG_REJOIN.toInt() else 0)
            writeIntBE(this, req.groupId)
            writeShortBE(this, req.claimedNodeId)
            write(req.joinerPub) // 32 bytes
            write(req.proof)     // 32 bytes
            write(nameBytes.size)
            write(nameBytes)
        }.toByteArray()
    }

    fun decodeJoinRequest(data: ByteArray): JoinRequest? {
        if (data.size < 74 || data[0] != TYPE_JOIN_REQ || data[1].toInt() != PROTOCOL_VERSION) {
            return null
        }
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(2)
        val flags = buf.get()
        val groupId = buf.int
        val claimedNodeId = buf.short.toInt() and 0xFFFF
        val pub = ByteArray(32).also { buf.get(it) }
        val proof = ByteArray(32).also { buf.get(it) }
        val nameLen = (buf.get().toInt() and 0xFF).coerceAtMost(buf.remaining())
        val nameBytes = ByteArray(nameLen).also { buf.get(it) }
        val name = sanitizeName(String(nameBytes, Charsets.UTF_8))
        return JoinRequest(
            groupId = groupId,
            isRejoin = (flags.toInt() and FLAG_REJOIN.toInt()) != 0,
            claimedNodeId = claimedNodeId,
            joinerPub = pub,
            proof = proof,
            joinerName = name
        )
    }

    data class GroupJoinGrant(
        val groupId: Int,
        val assignedNodeId: Int,
        val originalHostId: Int,
        val currentHostId: Int,
        val epoch: Int,
        val rideMode: RideMode,
        val groupMasterKey: ByteArray,
        val channelName: String,
        val pin: String
    )

    fun encodeJoinOk(
        groupId: Int,
        hostSecret: ByteArray,
        hostPublic: ByteArray,
        joinerPub: ByteArray,
        grant: GroupJoinGrant
    ): ByteArray? {
        val nonce = NativeAudioBridge.randomBytes(24) ?: return null
        val nameBytes = sanitizeName(grant.channelName, "MotoLink").toByteArray(Charsets.UTF_8)
        val pinBytes = grant.pin.take(4).padStart(4, '0').toByteArray(Charsets.UTF_8)
        val plain = ByteArrayOutputStream().apply {
            writeIntBE(this, grant.groupId)
            writeShortBE(this, grant.assignedNodeId)
            writeShortBE(this, grant.originalHostId)
            writeShortBE(this, grant.currentHostId)
            writeShortBE(this, grant.epoch)
            write(if (grant.rideMode == RideMode.GROUP) 1 else 0)
            write(grant.groupMasterKey) // 32 bytes
            write(pinBytes)             // 4 bytes (allows Interim Host to advertise/validate late joiners)
            write(nameBytes.size)
            write(nameBytes)
        }.toByteArray()

        val sealed = NativeAudioBridge.sealBox(hostSecret, joinerPub, nonce, plain)
        plain.fill(0)
        if (sealed == null) return null

        return ByteArrayOutputStream().apply {
            write(TYPE_JOIN_OK.toInt())
            write(PROTOCOL_VERSION)
            writeIntBE(this, groupId)
            write(hostPublic) // 32 bytes
            write(nonce)      // 24 bytes
            writeShortBE(this, sealed.size)
            write(sealed)
        }.toByteArray()
    }

    fun decodeJoinOk(
        data: ByteArray,
        expectedGroupId: Int,
        joinerSecret: ByteArray
    ): GroupJoinGrant? {
        if (data.size < 64 || data[0] != TYPE_JOIN_OK || data[1].toInt() != PROTOCOL_VERSION) {
            return null
        }
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(2)
        val groupId = buf.int
        if (groupId != expectedGroupId) return null
        val hostPub = ByteArray(32).also { buf.get(it) }
        val nonce = ByteArray(24).also { buf.get(it) }
        val sealedLen = buf.short.toInt() and 0xFFFF
        if (sealedLen > buf.remaining() || sealedLen < 16) return null
        val sealed = ByteArray(sealedLen).also { buf.get(it) }

        val plain = NativeAudioBridge.openBox(joinerSecret, hostPub, nonce, sealed) ?: return null
        if (plain.size < 50) {
            plain.fill(0)
            return null
        }
        val pbuf = ByteBuffer.wrap(plain).order(ByteOrder.BIG_ENDIAN)
        val gId = pbuf.int
        if (gId != expectedGroupId) {
            plain.fill(0)
            return null
        }
        val assignedNodeId = pbuf.short.toInt() and 0xFFFF
        val originalHostId = pbuf.short.toInt() and 0xFFFF
        val currentHostId = pbuf.short.toInt() and 0xFFFF
        val epoch = pbuf.short.toInt() and 0xFFFF
        val rideMode = if (pbuf.get().toInt() == 1) RideMode.GROUP else RideMode.PILLION
        val masterKey = ByteArray(32).also { pbuf.get(it) }
        val pinBytes = ByteArray(4).also { pbuf.get(it) }
        val nameLen = (pbuf.get().toInt() and 0xFF).coerceAtMost(pbuf.remaining())
        val nameBytes = ByteArray(nameLen).also { pbuf.get(it) }
        plain.fill(0)

        return GroupJoinGrant(
            groupId = gId,
            assignedNodeId = assignedNodeId,
            originalHostId = originalHostId,
            currentHostId = currentHostId,
            epoch = epoch,
            rideMode = rideMode,
            groupMasterKey = masterKey,
            channelName = sanitizeName(String(nameBytes, Charsets.UTF_8), "MotoLink"),
            pin = String(pinBytes, Charsets.UTF_8)
        )
    }

    fun encodeJoinDeny(groupId: Int, reason: Byte): ByteArray =
        ByteArrayOutputStream().apply {
            write(TYPE_JOIN_DENY.toInt())
            write(PROTOCOL_VERSION)
            writeIntBE(this, groupId)
            write(reason.toInt())
        }.toByteArray()

    fun decodeJoinDeny(data: ByteArray): Pair<Int, Byte>? {
        if (data.size < 7 || data[0] != TYPE_JOIN_DENY || data[1].toInt() != PROTOCOL_VERSION) {
            return null
        }
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(2)
        return buf.int to buf.get()
    }

    fun denyReasonMessage(reason: Byte): String = when (reason) {
        DENY_WRONG_PIN -> "Wrong 4-digit PIN"
        DENY_GROUP_FULL -> "Channel is full"
        DENY_RATE_LIMITED -> "Too many attempts. Wait 30s."
        DENY_INVALID_GROUP -> "Channel no longer active"
        else -> "Join request rejected"
    }

    data class LanBeacon(
        val groupId: Int,
        val rideMode: RideMode,
        val role: NodeRole,
        val nodeId: Int,
        val hopCount: Int,
        val memberCount: Int,
        val epoch: Int,
        val bleL2capPsm: Int,
        val channelName: String,
        val is2GhzBand: Boolean = false
    )

    fun encodeLanBeacon(beacon: LanBeacon): ByteArray {
        val nameBytes = sanitizeName(beacon.channelName, "MotoLink").toByteArray(Charsets.UTF_8)
        return ByteArrayOutputStream().apply {
            write(TYPE_LAN_BEACON.toInt())
            write(PROTOCOL_VERSION)
            writeIntBE(this, beacon.groupId)
            write(packFlags(beacon.rideMode, beacon.role, is2GhzBand = beacon.is2GhzBand))
            writeShortBE(this, beacon.nodeId)
            write(beacon.hopCount.coerceIn(0, 255))
            write(beacon.memberCount.coerceIn(0, 255))
            write(beacon.epoch.coerceIn(0, 255))
            writeShortBE(this, beacon.bleL2capPsm)
            write(nameBytes.size)
            write(nameBytes)
        }.toByteArray()
    }

    fun decodeLanBeacon(data: ByteArray): LanBeacon? {
        if (data.size < 15 || data[0] != TYPE_LAN_BEACON || data[1].toInt() != PROTOCOL_VERSION) {
            return null
        }
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(2)
        val groupId = buf.int
        val flags = buf.get().toInt() and 0xFF
        val nodeId = buf.short.toInt() and 0xFFFF
        val hop = buf.get().toInt() and 0xFF
        val memberCount = buf.get().toInt() and 0xFF
        val epoch = buf.get().toInt() and 0xFF
        val psm = buf.short.toInt() and 0xFFFF
        val nameLen = (buf.get().toInt() and 0xFF).coerceAtMost(buf.remaining())
        val nameBytes = ByteArray(nameLen).also { buf.get(it) }
        val (mode, role) = unpackFlags(flags)
        return LanBeacon(
            groupId = groupId,
            rideMode = mode,
            role = role,
            nodeId = nodeId,
            hopCount = hop,
            memberCount = memberCount,
            epoch = epoch,
            bleL2capPsm = psm,
            channelName = sanitizeName(String(nameBytes, Charsets.UTF_8), "MotoLink"),
            is2GhzBand = is2GhzBandFlag(flags)
        )
    }

    fun packFlags(
        rideMode: RideMode,
        role: NodeRole,
        isHotspotLan: Boolean = false,
        is2GhzBand: Boolean = false
    ): Int {
        val modeBit = if (rideMode == RideMode.GROUP) 0x01 else 0x00
        val roleBits = when (role) {
            NodeRole.ORIGINAL_HOST -> 1
            NodeRole.INTERIM_HOST -> 2
            NodeRole.MEMBER -> 3
            NodeRole.NONE -> 0
        } shl 1
        val lanBit = if (isHotspotLan) FLAG_HOTSPOT_LAN else 0
        val bandBit = if (is2GhzBand) FLAG_BAND_2GHZ else 0
        return modeBit or roleBits or lanBit or bandBit
    }

    fun isHotspotLanFlag(flags: Int): Boolean = (flags and FLAG_HOTSPOT_LAN) != 0

    fun is2GhzBandFlag(flags: Int): Boolean = (flags and FLAG_BAND_2GHZ) != 0

    fun unpackFlags(flags: Int): Pair<RideMode, NodeRole> {
        val mode = if ((flags and 0x01) != 0) RideMode.GROUP else RideMode.PILLION
        val role = when ((flags shr 1) and 0x03) {
            1 -> NodeRole.ORIGINAL_HOST
            2 -> NodeRole.INTERIM_HOST
            3 -> NodeRole.MEMBER
            else -> NodeRole.NONE
        }
        return mode to role
    }

    // --- Encrypted Mesh Control Payloads (type 0x23) ---

    fun encodeHeartbeatRoster(
        currentHostId: Int,
        originalHostId: Int,
        epoch: Int,
        members: List<GroupMember>
    ): ByteArray {
        val capped = members.take(8)
        return ByteArrayOutputStream().apply {
            write(CTRL_HEARTBEAT_ROSTER.toInt())
            writeShortBE(this, currentHostId)
            writeShortBE(this, originalHostId)
            writeShortBE(this, epoch)
            write(capped.size)
            for (m in capped) {
                val nb = sanitizeName(m.name).toByteArray(Charsets.UTF_8)
                writeShortBE(this, m.nodeId)
                write(packFlags(RideMode.GROUP, m.role))
                write(m.hopCount.coerceIn(0, 255))
                write(nb.size)
                write(nb)
            }
        }.toByteArray()
    }

    data class RosterPayload(
        val currentHostId: Int,
        val originalHostId: Int,
        val epoch: Int,
        val members: List<GroupMember>
    )

    fun decodeHeartbeatRoster(data: ByteArray): RosterPayload? {
        if (data.size < 8 || data[0] != CTRL_HEARTBEAT_ROSTER) return null
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(1)
        val currentHostId = buf.short.toInt() and 0xFFFF
        val originalHostId = buf.short.toInt() and 0xFFFF
        val epoch = buf.short.toInt() and 0xFFFF
        val count = (buf.get().toInt() and 0xFF).coerceAtMost(8)
        val members = ArrayList<GroupMember>(count)
        repeat(count) {
            if (buf.remaining() < 5) return@repeat
            val nid = buf.short.toInt() and 0xFFFF
            val (_, role) = unpackFlags(buf.get().toInt() and 0xFF)
            val hop = buf.get().toInt() and 0xFF
            val nl = (buf.get().toInt() and 0xFF).coerceAtMost(buf.remaining())
            val nb = ByteArray(nl).also { buf.get(it) }
            members.add(GroupMember(nid, sanitizeName(String(nb, Charsets.UTF_8)), role, hop))
        }
        return RosterPayload(currentHostId, originalHostId, epoch, members)
    }

    fun encodeMemberHello(nodeId: Int, role: NodeRole, hopCount: Int, name: String): ByteArray {
        val nb = sanitizeName(name).toByteArray(Charsets.UTF_8)
        return ByteArrayOutputStream().apply {
            write(CTRL_MEMBER_HELLO.toInt())
            writeShortBE(this, nodeId)
            write(packFlags(RideMode.GROUP, role))
            write(hopCount.coerceIn(0, 255))
            write(nb.size)
            write(nb)
        }.toByteArray()
    }

    fun decodeMemberHello(data: ByteArray): GroupMember? {
        if (data.size < 6 || data[0] != CTRL_MEMBER_HELLO) return null
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(1)
        val nodeId = buf.short.toInt() and 0xFFFF
        val (_, role) = unpackFlags(buf.get().toInt() and 0xFF)
        val hop = buf.get().toInt() and 0xFF
        val nl = (buf.get().toInt() and 0xFF).coerceAtMost(buf.remaining())
        val nb = ByteArray(nl).also { buf.get(it) }
        return GroupMember(nodeId, sanitizeName(String(nb, Charsets.UTF_8)), role, hop)
    }

    fun encodeEpochEvent(type: Byte, nodeId: Int, epoch: Int): ByteArray =
        ByteArrayOutputStream().apply {
            write(type.toInt())
            writeShortBE(this, nodeId)
            writeShortBE(this, epoch)
        }.toByteArray()

    fun decodeEpochEvent(data: ByteArray): Triple<Byte, Int, Int>? {
        if (data.size < 5) return null
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        val type = buf.get()
        val nodeId = buf.short.toInt() and 0xFFFF
        val epoch = buf.short.toInt() and 0xFFFF
        return Triple(type, nodeId, epoch)
    }

    fun encodeLeave(nodeId: Int): ByteArray =
        ByteArrayOutputStream().apply {
            write(CTRL_LEAVE.toInt())
            writeShortBE(this, nodeId)
        }.toByteArray()

    fun decodeLeave(data: ByteArray): Int? {
        if (data.size < 3 || data[0] != CTRL_LEAVE) return null
        val buf = ByteBuffer.wrap(data).order(ByteOrder.BIG_ENDIAN)
        buf.position(1)
        return buf.short.toInt() and 0xFFFF
    }

    fun encodeMusicState(active: Boolean): ByteArray =
        byteArrayOf(CTRL_MUSIC_STATE, if (active) 1 else 0)

    fun decodeMusicState(data: ByteArray): Boolean? {
        if (data.size < 2 || data[0] != CTRL_MUSIC_STATE) return null
        return data[1].toInt() != 0
    }

    /**
     * Thread-safe per-source join rate limiter to eliminate join-storm races and PIN brute-forcing.
     */
    class AuthRateLimiter {
        private data class Entry(
            var lastAttemptMs: Long = 0L,
            var failures: Int = 0,
            var cooldownUntilMs: Long = 0L
        )

        private val entries = HashMap<String, Entry>()

        @Synchronized
        fun allowAttempt(sourceKey: String, nowMs: Long = System.currentTimeMillis()): Boolean {
            if (entries.size > 64) {
                entries.entries.removeIf { nowMs - it.value.lastAttemptMs > 60_000L }
            }
            val entry = entries.getOrPut(sourceKey) { Entry() }
            if (nowMs < entry.cooldownUntilMs) return false
            if (nowMs - entry.lastAttemptMs < 350L) return false
            entry.lastAttemptMs = nowMs
            return true
        }

        @Synchronized
        fun recordFailure(sourceKey: String, nowMs: Long = System.currentTimeMillis()) {
            val entry = entries.getOrPut(sourceKey) { Entry() }
            entry.failures++
            if (entry.failures >= 5) {
                entry.cooldownUntilMs = nowMs + 30_000L
                entry.failures = 0
            }
        }

        @Synchronized
        fun recordSuccess(sourceKey: String) {
            entries.remove(sourceKey)
        }

        @Synchronized
        fun clear() {
            entries.clear()
        }
    }

    private fun writeIntBE(out: ByteArrayOutputStream, value: Int) {
        out.write((value ushr 24) and 0xFF)
        out.write((value ushr 16) and 0xFF)
        out.write((value ushr 8) and 0xFF)
        out.write(value and 0xFF)
    }

    private fun writeShortBE(out: ByteArrayOutputStream, value: Int) {
        out.write((value ushr 8) and 0xFF)
        out.write(value and 0xFF)
    }
}
