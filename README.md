# SAOUB:FORGE — Native Windows PC Port

Native Windows x86-64 static recompilation port of **SAOUB:FORGE** (*Sword Art Online: Unleash Blading*) with:
- **ARM64 → x86-64 Static Recompilation Runtime** (`runtime/`) — ANGLE EGL/GLES 2.0/3.0, OpenSL ES → Windows `waveOut` audio, WinHTTP bridge, live keyboard/EditBox input, and FORGE Free Shop integration.
- **Cross-GPU Spatial Upscaling** (`runtime/saoub_upscale.c`) — Works on NVIDIA, AMD, and Intel GPUs (`OFF`, `FSR 1.0`, `AMD CAS`, `NVIDIA NIS`, `Bicubic`, `Anime4K`) with `Windowed` / `Borderless` / `Fullscreen` and Per-Monitor DPI Awareness.
- **Portable Java Bridge** (`backend/src/ForgeBridgeServer.java`) — Connects locally to REFORGE's `OfflineBackend` for saves, Free Shop, 50-week Banner Calendar time travel, and Gift Code generation/redemption.
- **Native Rust Launcher** (`launcher/`) — SAO Alicization-style HUD with live patch notes, auto data download/repair, Display/Graphics/Audio settings, 50-week Banner Calendar, and Gift Code Generator.

> **Disclaimer:** This repository contains **source code and tooling only**. It does **not** include game APKs, proprietary binaries, game data, or copyrighted media assets.

## Project Structure
- `runtime/` — C runtime shims (GLES/ANGLE, OpenSL ES audio, WinHTTP, JNI, FORGE shop, spatial upscalers)
- `launcher/` — Rust (`eframe`/`egui`) native PC launcher
- `backend/src/` — `ForgeBridgeServer.java` and minimal Android compatibility stubs
- `tools/` — ARM64 → C static translator scripts
- `build.py` — Disassemble, translate, compile, and link pipeline

## Requirements (Local Build)
Provide your own **SAOUB:FORGE** APK (`lib/arm64-v8a/libapp.so`) and portable toolchains under `_toolchain/`:
- `_toolchain/llvm-mingw/` (clang + lld)
- `_toolchain/jdk/` (JDK 21)
- `_toolchain/dex2jar/`
- `_toolchain/ffmpeg/` (optional, for launcher background video compression)
- Rust toolchain (`x86_64-pc-windows-gnullvm`)

## Building
1. **Game Executable (`build/saoub.exe`):**
   ```powershell
   python build.py
   # Incremental rebuild after editing runtime/*.c:
   python build.py --skip-translate
   ```
2. **Launcher (`SAOUB-Launcher.exe`):**
   ```powershell
   cd launcher
   cargo build --release
   ```
3. *(Optional)* Place your own background video as `bg.mp4` next to `SAOUB-Launcher.exe`.
