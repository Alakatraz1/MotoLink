# MotoLink Releases

## Direct Install (`MotoLink-v1.1.0.apk`)

1. Download **`MotoLink-v1.1.0.apk`** (Android 11–15 / API 30–35, `arm64-v8a` + `armeabi-v7a`) onto **both** phones.
2. Tap the APK to install (allow *Install unknown apps* if prompted).
3. Pair each phone with its Bluetooth headset (or wired headset/headphones on Android 11–15), turn ON Wi-Fi on both phones, grant Mic / Bluetooth / Nearby Wi-Fi permissions, and tap **DISABLE BATTERY KILLER**.
4. Phone A taps **HOST RIDE** → Phone B taps **JOIN RIDE** (or switch both to **Hotspot LAN Mode → AUTO-FIND ON HOTSPOT** if an OEM ROM blocks Wi-Fi Direct).
5. Verify the status badge reads **`CONNECTED • E2EE`**, adjust **Wind / VOX Sensitivity (1–10)**, lock the screen, and ride.

### What's New in `v1.1.0`
- **Rock-Solid Bluetooth Routing:** Fixes the BT SCO startup race, adds `AudioFocus` (ignoring transient ducking so nav/notifications never disconnect the headset), adds a single one-shot SCO retry, re-attaches hardware NS/AEC after Oboe stream recovery, and fixes wired/3-pole headphone routing on Android 11–15.
- **Deep Battery Optimizations:** Zero-wakeup `eventfd` RX polling (`poll(-1)`), true hardware mic stop when **MUTE MIC** is tapped, Opus complexity tuned `5 → 3`, and safe idle output stream pause on speaker/wired routes only (Bluetooth output stays active so headsets never disconnect/reconnect or beep).
- **Zero-Overhead End-to-End Encryption (E2EE):** Vendored Monocypher 4.0.2 ephemeral **X25519** key exchange during the UDP handshake + **XChaCha20-Poly1305** AEAD and 64-packet sliding replay-window protection on every audio and keepalive packet.

> **Note:** Both phones must run `v1.1.0+` because the handshake now exchanges ephemeral X25519 public keys and rejects plaintext UDP packets. Debug-signed release fallback (no private keystore committed). Check GitHub Releases for tagged builds.
