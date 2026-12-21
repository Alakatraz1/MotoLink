# MotoLink Releases

## Direct Install (`MotoLink-v2.0.1.apk`)

1. Download **`MotoLink-v2.0.1.apk`** (Android 11–15 / API 30–35, `arm64-v8a` + `armeabi-v7a`) onto **every** rider phone.
2. Tap the APK to install (allow *Install unknown apps* if prompted).
3. Pair each phone with its Bluetooth headset (or wired headset/headphones), turn ON **Wi-Fi** and **Bluetooth**, grant Mic / Bluetooth / Nearby Wi-Fi permissions, and tap **DISABLE BATTERY KILLER**.
4. Choose **PILLION (1-on-1)** or **GROUP RIDE (Mesh)**, enter **Your Name / Channel**, and tap **HOST RIDE**. Share the displayed **4-digit Entry PIN** with riders.
5. On joining phones, tap **JOIN RIDE**, pick the host channel by name from the list, enter the **4-digit PIN**, and ride.

### What's New in `v2.0.1`
- **Fixed critical join failure ("Could not reach… Move closer and retry"):** Moved `sendUdpJoinRequest()` onto `Dispatchers.IO` (fixing `NetworkOnMainThreadException` that aborted every Wi-Fi Direct and Hotspot LAN join in `v2.0.0`), bound join sockets to the matching local `/24` subnet interface, and handled transient `IOException`s cleanly across retries.
- **Hardened cross-OEM Wi-Fi Direct association (Samsung, Realme, Xiaomi, Vivo):** Verified matching SSID before reusing an existing group, removed stale groups before registering the sticky-broadcast receiver, bounded direct-SSID wait times, added a pre-connect `discoverPeers()` pass so `wpa_supplicant` caches the 5 GHz GO channel, and added `confirmFormedGroup()` logging.
- **BLE L2CAP fallback in Pillion Mode + Hotspot LAN beacon fix:** Enabled the BLE L2CAP fallback server in both Pillion and Group modes (stopping it once Pillion connects), added a 6.5 s connect timeout on L2CAP sockets, tagged Hotspot LAN BLE beacons with `FLAG_HOTSPOT_LAN`, and merged BLE + LAN beacons from the same host to eliminate duplicate cards.
- **Rate-limiter & thread-safety fixes:** Reduced `AuthRateLimiter` min packet spacing to `350 ms` so UDP retries aren't falsely rejected, and dispatched host post-join state transitions on `Dispatchers.Main.immediate`.

### Previously in `v2.0.0`
- **Two Ride Modes:** **Pillion Mode** (1-on-1, `ttl=1`) and **Group Mode** (multi-bike mesh, up to 8 riders, 4 concurrent talkers mixed natively in C++20 with saturating clamping).
- **Named Host Channels & 4-Digit PIN Token Auth:** Hosts advertise their channel name over low-power BLE beacons and LAN UDP; joiners see a list of open channels, tap one, and enter the 4-digit PIN. Uses X25519 + BLAKE2b proofs (no plaintext PIN over the air) and a rate-limited host join queue to prevent accidental connects and join-storm races.
- **High-Range Multi-Hop Mesh Relay (`Host ↔ R2 ↔ R3 ↔ R4`):** Hybrid 5 GHz Wi-Fi Direct multi-client star + BLE L2CAP CoC (API 29+, zero pairing dialogs) routed natively in C++20 with TTL, hop count, and loop deduplication. Relay nodes forward original XChaCha20-Poly1305 ciphertext/MAC with zero re-encoding or re-encryption.
- **Auto-Rejoin + Host Failover & Restoration:** Riders who drop out of range automatically rejoin with their stored group token (no PIN re-entry). If the original Host disappears (>10 s), remaining riders deterministically elect an **Interim Host** without collapsing the network; when the original Host returns into range, leadership restores automatically.
- **Preserves All v1.1 Safeguards:** Zero-wakeup `eventfd` RX polling, rock-solid Bluetooth headset stability (output stream never paused on BT routes, transient ducking ignored), true hardware mute, and pure `#000000` AMOLED UI.

> **Note:** All phones in a ride must run `v2.0.1` (protocol-compatible with `v2.0.0`, upgrade strongly recommended on all phones). Debug-signed release fallback (no private keystore committed).
