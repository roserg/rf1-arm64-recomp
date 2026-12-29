# Architecture — RF1 ARM64 Static Recompilation Port

## Overview

This project runs the Windows x86-32 binary of **Red Faction (2001, v1.20)** natively on **ARM64** (Android & HarmonyOS NEXT) without dynamic translation, JIT, or CPU emulation:

1. **Build-Time Static Lifter (`tools/rf_recomp.py`):**
   - Uses Capstone to decode Red Faction's `.text` section (`0x00401000`–`0x00588252`).
   - Discovers direct `CALL` targets, PE entry / `_cinit` static constructors, `.rdata`/`.data` vtables and callbacks, 16-byte-aligned functions, and indirect code-pointer literals via iterative fixpoint closure (~9,348 functions).
   - Translates x86-32 integer, branch, string, and x87 FPU instructions into C++20 functions operating on a lightweight `CpuCtx` register/FPU state struct (`native/recomp/rf_recomp_rt.h`).
   - Emits 9 balanced C++20 translation units (`rf_recomp_gen_0..7.cpp`, `rf_recomp_gen_extra.cpp`) plus a flat O(1) indirect-call dispatch table (`g_aot_dispatch[]` in `rf_recomp_table.cpp`).

2. **32-Bit Guest Memory Arena (`native/vm/`):**
   - `rf_vm.cpp` + `pe_loader.cpp` map `RF.exe` at its original 32-bit virtual image base (`0x00400000`) inside a dedicated host-backed 32-bit address arena, complete with a 32-bit guest heap, stack, TEB, and thunk table.
   - `vpp_reader.cpp` indexes Red Faction `.vpp` packs (and optional `-mod` overrides).

3. **Native Shims (`native/shims/`):**
   - **`win32_shims.cpp`:** Implements ~230 Win32 imports (`KERNEL32`, `USER32`, `ADVAPI32`, `WINMM`, `MSACM32`, `WSOCK32`, `GDI32`, `ole32`, `binkw32`) including POSIX file I/O, timers, high-FPS frame pacing, and BSD socket networking for LAN/Direct-IP multiplayer.
   - **`gr_gles3.cpp` + `vpp_assets.cpp`:** Hooks Red Faction's internal `gr_d3d_*` functions directly and renders 2D UI, fonts (`gr_d3d_lock`/`unlock`), `GSolid` Geo-Mod level geometry, lightmaps, decals, water, skybox, particles, and skinned `VifMesh` models on an offscreen FBO at the selected target resolution using OpenGL ES 3.0.
   - **`audio_android.cpp` / `audio_ohos.cpp`:** Hooks `rf::snd_pc_*` directly and mixes PCM/IMA-ADPCM/WAV sound effects, 3D voices, dialogs, and music streams through AAudio (Android) and OHAudio (HarmonyOS).
   - **`input_shim.h`:** Bridges touch look/tap, virtual twin-stick HUD, physical gamepads, and Keyboard/Mouse (including pointer lock / raw delta aiming) directly into Red Faction's input state.

4. **Platform Shells (`android/` and `harmony/`):**
   - **`android/`:** Kotlin `MainActivity` + `SurfaceView` + JNI (`native/platform/android_rf1.cpp`), supporting Android Pointer Capture, GameController input, virtual controls overlay, resolution/mod/custom-map settings, and external storage access.
   - **`harmony/`:** ArkTS `EntryAbility` / `Index.ets` + `XComponent` + N-API (`native/platform/ohos_rf1.cpp`), supporting HarmonyOS `WindowManager` cursor lock + raw mouse filter, GameControllerKit (`gamepad_ohos.cpp`), and DocumentViewPicker folder access.

## Repository Layout

```text
├── native/
│   ├── CMakeLists.txt          # Shared CMake build for Android & HarmonyOS
│   ├── platform/               # android_rf1.cpp, ohos_rf1.cpp
│   ├── vm/                     # pe_loader, vpp_reader, rf_vm
│   ├── shims/                  # win32_shims, gr_gles3, vpp_assets, input_shim, audio_*
│   └── recomp/                 # rf_recomp_rt.*, rf_hot_native.cpp (+ locally generated shards)
├── android/                    # Gradle / Kotlin Android shell (com.rf1.mobile)
├── harmony/                    # DevEco / ArkTS HarmonyOS shell (rsg.game.rf1)
├── tools/
│   ├── rf_recomp.py            # x86-32 -> C++20 static AOT recompiler
│   ├── rf_disasm.py            # Cross-platform Capstone x86-32 decoder wrapper
│   ├── build_android.ps1       # Android build helper
│   └── build_hap.ps1           # HarmonyOS build helper
├── ARCHITECTURE.md
├── LICENSE
├── NOTICE
├── README.md
└── requirements.txt
```
