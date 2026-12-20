# MotoLink

Ultra-low-battery, zero-bloat, offline Android rider-to-pillion intercom (Android 11–15 / API 30–35).

- **No Internet, No Cloud, No WebRTC, No Accounts, No Analytics.**
- **End-to-End Encrypted (Zero Overhead):** Ephemeral **X25519** key exchange during the UDP handshake + **XChaCha20-Poly1305** AEAD with sliding replay-window protection (vendored Monocypher 4.0.2) on every audio and keepalive packet.
- **Native C++20 Hot Path:** Oboe (`AAudio`, `PowerSaving` mode) + lock-free SPSC ring buffer + 250 Hz wind-cut HPF & adaptive VAD + 60 ms Opus VOIP (16 kbps, DTX on, FEC off, complexity 3) + `eventfd`-backed POSIX UDP sockets with a 2-packet adaptive jitter buffer.
- **Aggressive Silence Suppression & True Mute:** Stops UDP audio transmission completely when nobody is speaking (encrypted keepalive every 2,500 ms), stops the mic capture stream while muted, sleeps RX with zero idle wakeups, and pauses idle speaker/wired output while keeping Bluetooth SCO continuously active.
- **5 GHz Radio Preference:** Requests 5 GHz Wi-Fi Direct (`GROUP_OWNER_BAND_5GHZ`) to avoid 2.4 GHz collisions with Bluetooth headsets, with automatic fallback + Hotspot/LAN UDP broadcast mode for OEMs (Vivo, Redmi/Xiaomi, Realme, Samsung, OnePlus, Motorola, Pixel).
- **AMOLED Zero-GPU Riding UI:** Pure `#000000` background, giant glove-friendly buttons, zero animations, zero waveforms, zero decibel meters.

## Direct APK Download

Download and sideload the pre-built APK directly onto two Android 11–15 phones (`arm64-v8a` + `armeabi-v7a`):

- **Direct link (`releases/`):** [MotoLink-v1.1.0.apk](https://github.com/Alakatraz1/MotoLink/raw/main/releases/MotoLink-v1.1.0.apk)
- **Browse folder:** [releases/](releases/) (install guide included)
- **GitHub Releases:** [Latest Release](https://github.com/Alakatraz1/MotoLink/releases/latest)

## Project Layout

```
app/src/main/cpp/               Native C++20 audio, VAD, Opus, jitter buffer & UDP engine
app/src/main/java/com/motolink/intercom/
  audio/                        JNI bridge & Bluetooth LE/SCO router + HW NS/AEC
  model/                        UI/connection state models
  network/                      5 GHz Wi-Fi Direct + Hotspot LAN broadcast discovery
  service/                      ForegroundService (microphone|connectedDevice) & WakeLock
  util/                         Android 11–15 permissions & battery killer helper
tests/                          Standalone host C++20 unit tests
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
