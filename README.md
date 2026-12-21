# MotoLink

Ultra-low-battery, zero-bloat, offline Android intercom — **Pillion (1-on-1)** and **Group Mesh (multi-bike relay)** (Android 11–15 / API 30–35).

- **No Internet, No Cloud, No WebRTC, No Accounts, No Analytics.**
- **Two Ride Modes:** **Pillion Mode** (1-on-1) and **Group Mode** (up to 8 riders, 4 concurrent talkers mixed in C++20).
- **Named Channels & 4-Digit PIN Auth:** Host advertises a named channel with a random 4-digit PIN (BLE + LAN UDP beacons). Joiners pick a channel by name and authenticate with X25519 + BLAKE2b proofs (zero plaintext PIN, rate-limited host queue).
- **High-Range Multi-Hop Relay (`Host ↔ R2 ↔ R3 ↔ R4`):** Hybrid 5 GHz Wi-Fi Direct star + BLE L2CAP CoC relay bridges routed natively in C++20 with TTL, hop count, and loop deduplication. Zero re-encoding, end-to-end encrypted (`XChaCha20-Poly1305`, vendored Monocypher 4.0.2).
- **Auto-Rejoin + Host Failover & Restoration:** Out-of-range riders auto-rejoin via stored group token without re-entering PIN; if the Host vanishes (>10 s), an Interim Host is elected seamlessly and leadership returns automatically when the Original Host comes back.
- **Older Phone Support (2.4 GHz Fallback):** Prefers 5 GHz Wi-Fi Direct, automatically falls back to `2.4 GHz → Auto`, and includes a manual **5 GHz (Best) / 2.4 GHz (Older Phones)** Host toggle. 2.4 GHz-only joiners skip incompatible 5 GHz groups and fall back to BLE L2CAP.
- **Host Music Sharing with Native Auto-Ducking:** Host taps **SHARE MUSIC** (`AudioPlaybackCapture`, excluding voice comms so zero echo loop) to stream 24 kbps `OPUS_APPLICATION_AUDIO` music (`0x24`, XChaCha20-Poly1305) across the mesh. Native C++20 `MusicMixer` ducks music **-12.5 dB** in ~20 ms whenever anyone speaks (600 ms hold), and each listener can toggle **MUSIC: OFF (VOICE ONLY)** locally while still relaying songs downstream.
- **Native C++20 Hot Path:** Oboe (`AAudio`, `PowerSaving` mode) + lock-free SPSC ring buffer + 250 Hz wind-cut HPF & adaptive VAD + 60 ms Opus VOIP (16 kbps, DTX on, FEC off, complexity 3) + `eventfd` zero-wakeup RX loop.
- **Rock-Solid Bluetooth & Battery:** Stops mic capture on mute, pauses idle speaker/wired output while keeping BT SCO continuously alive, and uses pure `#000000` AMOLED UI with zero animations.

## Direct APK Download

Download and sideload the pre-built APK directly onto Android 11–15 phones (`arm64-v8a` + `armeabi-v7a`):

- **Direct link (`releases/`):** [MotoLink-v2.1.0.apk](https://github.com/Alakatraz1/MotoLink/raw/main/releases/MotoLink-v2.1.0.apk)
- **Browse folder:** [releases/](releases/) (install guide included)
- **GitHub Releases:** [Latest Release](https://github.com/Alakatraz1/MotoLink/releases/latest)

## Project Layout

```
app/src/main/cpp/               Native C++20 audio, VAD, Opus, mixer, mesh router & Group E2EE
app/src/main/java/com/motolink/intercom/
  audio/                        JNI bridge & Bluetooth LE/SCO router + HW NS/AEC
  model/                        UI, channel, member & mesh state models
  network/                      Group auth, BLE/LAN beacons, L2CAP relay, Wi-Fi Direct & session controller
  service/                      ForegroundService (microphone|connectedDevice) & WakeLock
  util/                         Android 11–15 permissions & battery killer helper
tests/                          Standalone host C++20 unit tests (15/15 passing)
```

## Build

Requires **JDK 17 or 21**, Android SDK (API 35), NDK `27.3.13750724`, and CMake `3.22.1`.

```bash
export JAVA_HOME=/usr/lib/jvm/java-17-openjdk-amd64
./gradlew assembleDebug assembleRelease
```

If no `keystore.properties` file exists at the project root, release builds automatically fall back to debug signing so you can immediately sideload the APK.

## OEM Background Tips (Vivo / Redmi / Realme / Samsung)

1. Tap **DISABLE BATTERY KILLER** inside MotoLink to grant Unrestricted battery access.
2. On **Xiaomi/Redmi (MIUI/HyperOS)**, **Vivo (FuntouchOS)**, and **Realme (ColorOS)**: enable *Autostart* and lock MotoLink in the Recents screen for 6–12 hour rides.
3. For maximum battery savings: enable **Airplane Mode**, then turn back on **Wi-Fi** and **Bluetooth**.

## License

MIT — see [LICENSE](LICENSE).
