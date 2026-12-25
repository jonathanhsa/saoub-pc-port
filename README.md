<div align="center">

<img src="launcher/assets/bg_banner.png" alt="SAOUB:FORGE Native Windows PC Port" width="100%" />

<br/>

<img src="launcher/assets/icon.png" alt="SAOUB:FORGE Icon" width="96" height="96" style="border-radius: 18px;" />

# SAOUB:FORGE — Native Windows PC Port

**A lightweight native Windows x86-64 static recompilation port of *Sword Art Online: Unleash Blading* (`Alicization Rising Steel`), powered by ANGLE, a portable FORGE bridge, and a custom Rust launcher.**

[![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D4?style=for-the-badge&logo=windows&logoColor=white)](https://github.com/jonathanhsa/saoub-pc-port)
[![Runtime](https://img.shields.io/badge/Runtime-ARM64%20→%20x86--64%20Recomp-2CE5D4?style=for-the-badge&logo=c&logoColor=09101A)](runtime/)
[![Launcher](https://img.shields.io/badge/Launcher-Rust%20%2B%20egui-DEA584?style=for-the-badge&logo=rust&logoColor=09101A)](launcher/)
[![Graphics](https://img.shields.io/badge/Graphics-ANGLE%20GLES%203.0%20%2F%20D3D11-8B5CF6?style=for-the-badge)](runtime/saoub_upscale.c)
[![Game Revival](https://img.shields.io/badge/Revival-REFORGE%20Collective-F5C556?style=for-the-badge)](https://reforgeproject.online)
[![Discord](https://img.shields.io/badge/Join%20Discord-Community-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://discord.gg/ckkPY3qcTM)

<br/>

[Quick Start](#-quick-start-for-players) • [Features](#-features) • [Upscaling](#-cross-gpu-upscaling) • [Architecture](#-architecture) • [Build Guide](#-build-guide) • [Discord](https://discord.gg/ckkPY3qcTM) • [Disclaimer](#-disclaimer)

</div>

---

> [!IMPORTANT]
> **Source Code & Tooling Only:** This repository does **not** include game APKs, proprietary binaries, game data, or copyrighted media assets. You must supply your own **SAOUB:FORGE** APK (`lib/arm64-v8a/libapp.so`) to build and run locally.

---

## 🚀 Quick Start (For Players)

Follow these 5 steps to play **SAOUB:FORGE** on Windows 10/11 (x64):

### Step 1 — Download the Portable Runtime Pack (~10 MB)
- Go to **[Releases v1.0.0](https://github.com/jonathanhsa/saoub-pc-port/releases/tag/v1.0.0)**
- Download **`SAOUB-PC-Launcher-v1.0.0.zip`**
- Extract it to a folder such as `C:\Games\SAOUB-PC\`

> Included: `SAOUB-Launcher.exe`, ANGLE Direct3D 11 DLLs (`libEGL.dll`, `libGLESv2.dll`, `d3dcompiler_47.dll`), `libwinpthread-1.dll`, `ForgeBridgeServer` classes, `gson.jar`, `org-json.jar`, `build.py`, and `Run-SAOUB.bat`.

### Step 2 — Get Your Own SAOUB:FORGE APK
- Download the latest **`SAOUB-FORGE-*.apk`** (tested on **`v2.0.26`**) from **[reforgeproject.online/download](https://reforgeproject.online/download/)**
- Open **`SAOUB-Launcher.exe`** and click **`SELECT / UPDATE APK`** — the launcher automatically extracts `libapp.so`, converts `classes.dex` / `classes2.dex` via `dex2jar`, updates `FORGE` content overlays (`OfflineContent`), and rebuilds `saoub.exe` incrementally without touching your save data!
- *(Or manually extract `lib/arm64-v8a/libapp.so` → `C:\Games\SAOUB-PC\apk_lib\libapp.so`)*

### Step 3 — One-Time Local Setup (`_toolchain/`)
Place portable toolchains inside `C:\Games\SAOUB-PC\_toolchain\`:
- **`python`** + **`llvm-mingw`** → build `build\saoub.exe` from your APK:
  ```powershell
  cd C:\Games\SAOUB-PC
  python build.py
  ```
- **`jdk`** (Temurin JDK 21) + **`dex2jar`** → convert `classes.dex` and `classes2.dex` from your APK into:
  - `C:\Games\SAOUB-PC\build\backend\classes1.jar`
  - `C:\Games\SAOUB-PC\build\backend\forge_backend.jar`

### Step 4 — Download Game Data (~4.5 GB)
- Launch **`SAOUB-Launcher.exe`**
- Click **`DOWNLOAD`** — the launcher automatically fetches and extracts the game data directly from `dl.reforgeproject.online` (pause/resume supported)

### Step 5 — Recommended Sharp Visual Settings & Play!
- Open **Settings → Graphics & Upscaling**:
  - **Display Mode:** `BORDERLESS`
  - **Upscaling Technology:** `ANIME4K` *(or `FSR 1.0`)*
  - **Render Scale:** `150%` *(use `100%` for weaker GPUs)*
  - **Anisotropic Sharp Textures:** `ON`
- Click **`SAVE & APPLY`**, then hit **`START GAME`**!

*(Optional)* Place any looping `.mp4` video named **`bg.mp4`** beside `SAOUB-Launcher.exe` (or pick one via the menu) for a live animated launcher background. Need help? **[Join our Discord](https://discord.gg/ckkPY3qcTM)**!

---

## ✨ Features

| Category | What's Included |
| :--- | :--- |
| **Native Performance** | Static **ARM64 → x86-64** recompilation (`saoub.exe`) — no Android emulator overhead, lightweight memory footprint, and `timeBeginPeriod(1)` hybrid frame pacing. |
| **Display & DPI** | Per-Monitor **DPI Aware V2** (`Windowed`, `Borderless`, and exclusive `Fullscreen`), `720p`–`4K` presets, `75%`–`200%` internal render scale, `30 / 45 / 60 / 120 / Uncapped` FPS limiter, V-Sync, and `Alt+Enter` / `F11` quick toggle. |
| **Cross-GPU Upscaling & FrameGen** | Built-in **OpenGL ES 2.0/3.0** spatial post-process shaders (`saoub_upscale.c`) + **Cross-GPU Optical-Flow Frame Generation (`2X / 3X`)** working on **NVIDIA, AMD, and Intel** GPUs + 8× anisotropic texture filtering. |
| **Cardinal Telemetry OSD** | SAO Alicization × RTSS-style in-game benchmark card (`saoub_osd.c`, **`F10`** cycles `OFF / COMPACT / FULL`, **`Shift+F10`** moves corner) with **GPU 3-fan icon**, **FPS / 1% Low / Avg**, **live Frametime waveform**, **DXGI VRAM bar**, **Session timer**, **CPU name + per-core equalizer + GHz**, **Game/Free/Installed RAM**, and **Windows version**. |
| **Audio Engine** | Real **OpenSL ES → Windows `waveOut`** bridge (`shims_opensles.c`) with a jitter-free **80 ms coalescing ring buffer** (`THREAD_PRIORITY_TIME_CRITICAL`) for smooth Cricket Audio BGM, SFX, and voice playback + auto-mute on Alt-Tab. |
| **In-Game Video Player** | Native **Windows Media Foundation (`IMFSourceReader`)** MP4 decoder (`saoub_video.c`) composited over ANGLE GLES 2.0 for opening, cutscenes, and gacha animations (zero external DLLs). |
| **PC Input & Controls** | Full mouse-to-touch drag/click, **`WASD` / Arrow keys** virtual analog stick for field exploration, battle hotkeys (`1/2/3`, `4/R`, `Space`, `Q/E`), and live PC keyboard typing for in-game `EditBox` inputs. |
| **1-Click APK Updater** | Built-in **SELECT / UPDATE APK** workflow with automatic FORGE `.plt..text` code-cave detection (`2.0.26+`), `dex2jar` backend rebuild, `OfflineContent` overlay sync, and save-safe incremental recompilation. |
| **SAO Rust Launcher** | Frameless **Alicization HUD** launcher (`eframe`/`egui`) with live patch notes from `reforgeproject.online`, auto game data download/pause/resume/repair, and custom MP4 background support. |
| **50-Week Banner Calendar** | Browse the full **50-week scout & event schedule** with live banner artwork from `reforgeproject.online/calendar/`, character search, and **time-jump** directly into any week (`OfflineCalendar.moveWeek`). |
| **Gift Code Generator** | Browse **1,890 official presets** (`Diamond Cubes`, `Forge Points`, `Skip Tickets`, characters, weapons, armor, rings, materials, outfits, songs) and generate valid `FRG-` codes or redeem straight to your active save. |
| **FORGE Free Shop** | End-to-end local bridge connecting `OfflineBackend` catalog, balance, and purchases directly into the in-game Shop JNI. |

---

## 🔍 Cross-GPU Upscaling

Mobile 2D assets can look soft on large desktop monitors. Select any universal spatial shader in **Settings → Graphics & Upscaling**:

| Mode | Description | GPU Support |
| :--- | :--- | :---: |
| **`ANIME4K`** | 2D edge-aware line-art sharpening — tuned for anime sprites & crisp UI edges | NVIDIA / AMD / Intel |
| **`FSR 1.0`** | Edge-adaptive spatial upscale + RCAS contrast-adaptive sharpening | NVIDIA / AMD / Intel |
| **`AMD CAS`** | Lightweight Contrast Adaptive Sharpening with minimal overhead | NVIDIA / AMD / Intel |
| **`NVIDIA NIS`** | Directional 5-tap sharpening with halo clamping | NVIDIA / AMD / Intel |
| **`BICUBIC`** | Catmull-Rom 16-tap smooth interpolation | NVIDIA / AMD / Intel |
| **`OFF`** | Standard hardware bilinear filtering | NVIDIA / AMD / Intel |

> [!TIP]
> **Recommended for sharp anime visuals:** `BORDERLESS` + **`ANIME4K`** (or `FSR 1.0`) + **`150%` Render Scale** + **Anisotropic Sharp Textures ON**.

> [!NOTE]
> Temporal AI upscalers (**DLSS 2/3/4**, **FSR 2/3/4**, **XeSS 1/2**) require 3D per-pixel motion vectors, depth buffers, and jittered camera projection. Because *SAOUB* uses a **2D Cocos2d-x / OpenGL ES** renderer, those temporal modes cannot be activated on any GPU — instead, **Cross-GPU Optical-Flow Frame Generation (`OFF / 2X / 3X`)** runs a lightweight GLES 2.0 motion-vector interpolation shader with static-UI & scene-cut anti-ghosting guards on any GPU.

---

## 🏗 Architecture

```mermaid
flowchart LR
    L["SAOUB-Launcher.exe\n(Rust + egui)"] -->|Spawns & Configures| G["saoub.exe\n(ARM64→x86-64 Recomp)"]
    L -->|Starts & Controls| B["ForgeBridgeServer\n(Java 21 Localhost:28080)"]
    G -->|OpenGL ES 2/3| A["ANGLE\n(Direct3D 11)"]
    A -->|Post-Process| U["Spatial Upscaler\n(FSR1 / CAS / NIS / Anime4K)"]
    G -->|OpenSL ES| W["Windows waveOut\n(Cricket Audio)"]
    G -->|WinHTTP / Shop / Assets| B
    B -->|Saves / Calendar / Codes| R["REFORGE OfflineBackend\n(Local Save Slot)"]
```

---

## 📂 Project Layout

```text
saoub-pc-port/
├── build.py                # Disassemble (incl. FORGE code caves), translate, compile & link pipeline
├── known_entries.txt       # Runtime-discovered ARM64 entry points
├── Run-SAOUB.bat           # Quick direct launch helper
├── runtime/                # C runtime shims
│   ├── main_saoub.c        #   Win32 window, DPI, display modes, frame pacer, WASD/hotkeys, EditBox
│   ├── shims_gles.c        #   ANGLE EGL / OpenGL ES 2.0/3.0 shim + anisotropic filtering
│   ├── saoub_upscale.c     #   Cross-GPU GLES spatial upscaler + 2X/3X optical-flow FrameGen
│   ├── saoub_osd.c         #   RivaTuner-style in-game Performance OSD (GPU/CPU/RAM/FPS/Latency)
│   ├── saoub_video.c       #   Windows Media Foundation MP4 video player + GLES overlay
│   ├── shims_opensles.c    #   OpenSL ES → Windows waveOut 80ms ring-buffer PCM audio backend
│   ├── saoub_http.c        #   WinHTTP bridge to localhost ForgeBridgeServer
│   ├── saoub_shop.c/.h     #   FORGE Free Shop catalog, balance & purchase client
│   ├── jni.c / rt.c        #   Emulated JavaVM/JNIEnv & ARM64 runtime core
│   └── ...                 #   POSIX/bionic compatibility shims
├── backend/src/            # ForgeBridgeServer.java + minimal Android stubs
├── launcher/               # Native Rust (eframe/egui) launcher
│   ├── src/main.rs         #   Main HUD, downloader, repair, Settings console
│   ├── src/calendar.rs     #   50-week Banner Calendar & Time Travel modal
│   ├── src/codes.rs        #   Gift Code & Resource Generator modal
│   ├── src/ui_kit.rs       #   Custom SAO Alicization UI widgets & vector icons
│   └── src/video.rs        #   Hardware Media Foundation MP4 background player
└── tools/                  # ARM64 → C static translator & toolchain setup
```

---

## 🛠 Build Guide

### 1. Prerequisites
Place portable toolchains under `_toolchain/` (kept out of Git):
- **`_toolchain/llvm-mingw/`** — `x86_64-w64-mingw32-clang` + `lld`
- **`_toolchain/jdk/`** — Temurin JDK 21
- **`_toolchain/dex2jar/`** — dex-tools (to convert your APK's `classes.dex` / `classes2.dex`)
- **`_toolchain/ffmpeg/`** *(optional)* — for compressing custom launcher background videos
- **Rust toolchain** with target `x86_64-pc-windows-gnullvm`
- **Your own SAOUB:FORGE APK** (`lib/arm64-v8a/libapp.so` extracted to `apk_lib/`)

### 2. Build the Game Runtime (`build/saoub.exe`)
```powershell
# Full disassemble + ARM64 -> C translation + compile + link
python build.py

# Fast incremental rebuild after editing runtime/*.c
python build.py --skip-translate
```

### 3. Build the Launcher (`SAOUB-Launcher.exe`)
```powershell
cd launcher
cargo +stable-x86_64-pc-windows-gnullvm build --release
copy target\release\saoub-launcher.exe ..\SAOUB-Launcher.exe
```

### 4. Compile `ForgeBridgeServer`
```powershell
$cp = "build\backend\bridge;build\backend\forge_backend.jar;build\backend\classes1.jar;build\backend\org-json.jar;build\backend\gson.jar"
_toolchain\jdk\jdk-21.0.13.1+2\bin\javac.exe -cp $cp -d build\backend\bridge backend\src\ForgeBridgeServer.java
```

*(Optional)* Place any custom looping MP4 file next to `SAOUB-Launcher.exe` as `bg.mp4`.

---

## ⌨ In-Game Hotkeys

| Hotkey | Action |
| :--- | :--- |
| **`W` `A` `S` `D`** or **Arrow Keys** | Move character (virtual analog stick on field maps) |
| **`1` / `2` / `3`** | Battle Skill 1 / Skill 2 / Skill 3 |
| **`4`** or **`R`** | Incarnate Skill / Character Switch |
| **`Space`** | Confirm / Action |
| **`Q` / `E`** | Switch Battle Target Left / Right |
| **`Alt + Enter`** or **`F11`** | Toggle Borderless Fullscreen |
| **`F10`** | Cycle Cardinal Performance OSD (`OFF` → `FULL` → `COMPACT`) |
| **`Shift + F10`** | Move Performance OSD between all 4 screen corners |
| **`Enter`** | Confirm in-game EditBox text input |
| **`Esc`** | Cancel active EditBox *(safe in gameplay — will not close the game)* |
| **`Alt + F4`** | Close game cleanly |

---

## 🙏 Credits

- **[REFORGE Collective](https://reforgeproject.online)** — for preserving and reviving *Sword Art Online: Unleash Blading* (`SAOUB:FORGE`), plus the public calendar and code preset tools.
- **[ANGLE](https://chromium.googlesource.com/angle/angle)** — OpenGL ES 2.0/3.0 over Direct3D 11 on Windows.
- **[eframe / egui](https://github.com/emilk/egui)** — powering the native Rust launcher UI.

---

## ⚖ Disclaimer

*Sword Art Online: Unleash Blading* (*Alicization Rising Steel*) and all related names, characters, and assets are the property of their respective copyright holders (BANDAI NAMCO Entertainment Inc. / Reki Kawahara / KADOKAWA). This is an unofficial fan preservation & recompilation tooling project with **no commercial purpose**. No game assets, APKs, or proprietary binaries are distributed in this repository.
