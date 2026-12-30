# RF1 ARM64 Static Recompilation Port (Android & HarmonyOS)

An unofficial, **100% pure native ARM64 Ahead-of-Time (AOT) static recompilation** and OpenGL ES 3.0 engine compatibility layer for **Red Faction (2001, PC v1.20)** targeting **Android** (`arm64-v8a`) and **HarmonyOS NEXT** (`arm64-v8a`).

No x86 emulator, no JIT, and no translation layers are used at runtime — `tools/rf_recomp.py` statically translates the x86-32 code of your own `RF.exe` (v1.20) into C++20 shards compiled directly to native ARM64 machine code alongside native Win32, OpenGL ES 3.0, audio, and input shims.

> **Legal Notice:** This repository does **not** include `RF.exe`, `.vpp` game archives, original icons/artwork, or pre-generated AOT C++ output. You must provide your own legally owned PC copy of Red Faction v1.20. See [NOTICE](NOTICE).

---

## Features
- **Zero-emulator Pure Native ARM64 AOT:** Statically recompiles ~9,300+ functions from `RF.exe` v1.20 into native ARM64 C++20 (100% W^X-safe, high FPS up to 120+ FPS).
- **Native OpenGL ES 3.0 Renderer:** Replaces Red Faction's `gr_d3d_*` layer with native GLES3 rendering — Geo-Mod destructible `GSolid` geometry, lightmaps, dynamic lighting/decals, skinned `VifMesh` characters & weapons, skybox, water surfaces, particles, fog, thermal/railgun scanner, and Hor+ widescreen scaling.
- **Native Audio:** Full PCM/ADPCM/WAV sound effects, 3D positional audio, dialogs, and ambient/music streams via **AAudio** (Android) and **OHAudio** (HarmonyOS).
- **Controls:** On-screen virtual twin-stick + touch buttons, Player-Space gyroscope aiming (`OFF` / `ON` / `ADS/Fire`, sensitivity & Invert Y), physical Bluetooth/USB gamepads, and full Keyboard & Mouse/trackpad support (pointer capture / raw deltas + scroll wheel).
- **Resolutions:** Selectable `800x600`, `1280x960`, `1600x1200`, `Native/2` (default), and `Native` display resolutions.
- **Mods, Custom Levels & LAN Multiplayer:** Supports `-mod` folders (`mods/`), custom `.rfl` maps (`user_maps/single` & `user_maps/multi`), and direct-IP / LAN multiplayer over POSIX sockets.

---

## Prerequisites

1. **Red Faction PC v1.20** (Steam, GOG, or retail patched to v1.20):
   - Expected `RF.exe` SHA-256: `b8fb9ab4c9bfc6f2868c30839d6cfc69f84b8c25d7e54eee1325f5b633c9b836`
   - Game data files (`RF.exe`, `*.vpp`, etc.) to copy onto your device.
2. **Python 3.9+** with Capstone:
   ```bash
   pip install -r requirements.txt
   ```
3. **Platform SDKs:**
   - **Android:** Android SDK (API 36), NDK `29.0.14206865`, CMake `3.31.6`, JDK 17.
   - **HarmonyOS:** DevEco Studio 6.1+ (HarmonyOS SDK `6.1.1(24)`).

---

## Step 1: Generate AOT C++ Code Locally

Run the static recompiler against your legally owned `RF.exe` (v1.20):

```bash
python tools/rf_recomp.py --exe /path/to/RF.exe --out native/recomp
```

This verifies the SHA-256 of `RF.exe` and generates `rf_recomp_decls.h`, `rf_recomp_extra_decls.h`, `rf_recomp_gen_0.cpp` .. `rf_recomp_gen_7.cpp`, `rf_recomp_gen_extra.cpp`, and `rf_recomp_table.cpp` inside `native/recomp/`.

---

## Step 2: Build the App

### Android (`arm64-v8a`)
```bash
cd android
./gradlew :app:assembleRelease
```
Or on Windows PowerShell:
```powershell
powershell -ExecutionPolicy Bypass -File tools/build_android.ps1 -Variant Release
```
- Output: `android/app/build/outputs/apk/release/app-release.apk`
- *(Optional)* For custom release signing, create `android/keystore.properties` with `storeFile`, `storePassword`, `keyAlias`, and `keyPassword`. Otherwise Gradle falls back to the debug keystore.

### HarmonyOS (`arm64-v8a`)
1. Copy `harmony/build-profile.json5.example` to `harmony/build-profile.json5`.
2. Open `harmony/` in **DevEco Studio** and configure your local Signing Configs (`File -> Project Structure -> Signing Configs`).
3. Build from DevEco Studio or PowerShell:
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/build_hap.ps1
   ```
- Output: `harmony/entry/build/default/outputs/default/entry-default-signed.hap`

---

## Step 3: Copy Game Files & Play

1. Copy your PC Red Faction v1.20 folder (`RF.exe` + all `.vpp` archives, plus optional `mods/` and `user_maps/`) to your device (e.g., `/sdcard/Documents/Red Faction` on Android, or Documents on HarmonyOS).
2. Launch the **RF** app and select your Red Faction folder when prompted (or on Android, place it directly in `/sdcard/Documents/Red Faction`).

---

## Architecture

See [ARCHITECTURE.md](ARCHITECTURE.md) for details on the guest memory arena, AOT calling convention, Win32 shims, and GLES3 renderer pipeline.

## License

Source code in this repository is licensed under the [MIT License](LICENSE). See [NOTICE](NOTICE) for third-party credits and legal disclaimers.
