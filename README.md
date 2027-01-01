# MLB 17 PC

<p align="center">
  <strong>Native Windows x64 compatibility layer for <em>MLB The Show 17</em> (PlayStation 4, <code>CUSA06387</code>).</strong>
</p>

<p align="center">
  <a href="https://github.com/kelvin-quida/mlb-17-pc/releases/tag/v0.6.4"><img src="https://img.shields.io/badge/Release-v0.6.4-blue" alt="Release v0.6.4" /></a>
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-0078D6" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Method-Native%20x86--64-informational" alt="Native x86-64 execution" />
  <img src="https://img.shields.io/badge/Graphics-Vulkan%201.3-blueviolet" alt="Vulkan 1.3" />
  <img src="https://img.shields.io/badge/Input%20%26%20Audio-SDL3-blue" alt="SDL3 input and audio" />
  <img src="https://img.shields.io/badge/Status-Offline%20Gameplay-orange" alt="Offline gameplay" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0--or--later-green" alt="GPL-2.0-or-later" /></a>
</p>

<p align="center">
  <a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

<p align="center">
  <a href="#overview">Overview</a> •
  <a href="#project-status">Status</a> •
  <a href="#game-mode-compatibility">Modes</a> •
  <a href="#system-requirements">Requirements</a> •
  <a href="#installation--quick-start">Quick Start</a> •
  <a href="#graphics--performance">Performance</a> •
  <a href="#controls">Controls</a> •
  <a href="#building-from-source">Build</a>
</p>

---

## Overview

**MLB 17 PC** runs the PS4 edition of *MLB The Show 17* (**CUSA06387**, PS4 SDK 4.00) on Windows x64. The loader runs the game's original x86-64 code directly on the host CPU and provides the system libraries and graphics translation it expects.

- **PS4 system libraries (HLE)** provide memory, threads, file I/O, controller input, audio, video output, and offline service behavior. The loader registers contracts for 619 imported system symbols.
- **GCN → Vulkan 1.3** translates the PS4's PM4 graphics commands and GCN shaders for PC GPUs. The runtime offers the default **bbgpu** renderer and the built-in **VideoCore** renderer.
- **SDL3** handles the window, keyboard and controller input, and adaptive audio output on Windows.

> [!IMPORTANT]
> You need your own legally obtained, extracted copy of *MLB The Show 17* (CUSA06387). The project distributes the compatibility layer only. See [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md).

---

## Project Status

**Current release · [v0.6.4](docs/RELEASE_NOTES_v0.6.4.md)**

| Area | Status | Summary |
| --- | --- | --- |
| Boot and system libraries | Working | Loads `eboot.bin` and bundled PS4 modules, with Windows guest red-zone protection, virtual filesystem, and stuck black-fade transition fixes. |
| Launchers and setup | Working | Bundles standalone `MLB17Launcher.exe` and `recomplauncher.json` for RecompLauncher with automatic `CUSA06387` validation. |
| Intro and menus | Working | Opening movie, setup screens, and main menu run with keyboard and SDL3 controller input (including Touchpad). |
| In-stadium gameplay | Verified in release tests | Pitching, batting, and broadcast transitions run on Base PS4 and PS4 Pro (Neo) modes with ThinLTO+PGO optimizations. |
| Graphics and performance | Active development | Supports 720p–4K, optional PS4 Pro (Neo) mode, FSR 3.1, FSR 4 / FSR 4.1.2 Lite, FSR 1, TAA, and Frame Generation. |
| Online services | Unsupported | The runtime operates offline. |

## Features

- **Standalone Windows Launcher (`MLB17Launcher.exe`).** Included directly in releases — validates your `CUSA06387` folder, lets you configure resolution, fullscreen, VSync, unlocked FPS, upscaling, and PS4 Pro mode, and captures `%APPDATA%\MLB17Launcher\last_run.log`. See [launcher documentation](launcher/README.md).
- **RecompLauncher Integration (`recomplauncher.json`).** Automatic `CUSA06387` detection, straight-to-game launch, built-in display/graphics/upscaler/PS4 Pro controls, persistent saves/backups, and one-click shader cache clearing.
- **PS4 Pro (Neo) Mode (`--ps4-pro` / `--neo`).** Unlocks 5.0 GiB direct memory and locks internal display mode to `1080p`, `1440p`, or `2160p` with `alt_tile` texture-cache overlap support.
- **Live Graphics Settings & Upscaling with `bbgpu`.** Open the in-game overlay (`Insert` / `L3 + R3`) to configure **FSR 3.1**, **FSR 4**, **FSR 4.1.2 Lite** (`usvk_fsr4`), **FSR 1 Spatial**, **TAA**, internal scaling, output resolution (`720p`–`4K`), sharpness, fullscreen, and **FSR 3.1 Frame Generation**.
- **Optional Unlocked Gameplay FPS.** `--unlock-fps` uses an 8192 Hz simulation timing grid and keeps menus, loading screens, and movies capped at 60 FPS.
- **Transition Fade & Stadium Rendering Fixes.** Recovers stuck black fades (Options On-Ramp, gameplay state transitions, and `GameApp::ProcessPendingFade`), keeps auto-exposure synced on the baseball, and loads home/away crowd apparel textures.
- **Audio & Input Polish.** LibAtrac9 commentary/SFX, minimp3 music, Audio3d stereo mixing (with Ambisonics support), adaptive SDL3 queue pacing/underrun padding, Touchpad input (`T` / `Back` / `View`), and automatic `sce_sys\icon0.png` window icon.
- **Diagnostics.** Runtime profiling, Vulkan validation, RenderDoc capture, opt-in `MLB17_AUDIO_DIAG=1` telemetry, and text/JSON/Perfetto exports. See the [diagnostics guide](docs/COMPATIBILITY_PROFILING_AND_DIAGNOSTICS.md).

---

## Game Mode Compatibility

| Mode or area | Status | Notes |
| --- | --- | --- |
| Main menu | Working | Play Now, Franchise, Road to the Show, Diamond Dynasty, My Locker, and Mini Modes are visible and navigable from the main hub. |
| Play Now | Gameplay verified | Release testing covers pitching, batting, and transitions between plays. |
| Franchise and Road to the Show | Menu verified | End-to-end progression and saves in each mode are unverified in the release notes. |
| My Locker and Mini Modes | Menu verified | Individual activities are unverified in the release notes. |
| Diamond Dynasty and PSN features | Online services unsupported | The Diamond Dynasty tile is visible in the menu. The runtime operates offline. |

---

## System Requirements

- Windows 10 or 11 (64-bit).
- Your own legally obtained, extracted copy of *MLB The Show 17* for PS4 (`CUSA06387`). Select the folder containing `eboot.bin`.
- A Vulkan 1.3-capable graphics card with up-to-date drivers.
- Microsoft Visual C++ Redistributable 2015–2022 (x64). [Download from Microsoft](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).

| | Minimum | Recommended |
| --- | --- | --- |
| Gameplay target | 720p output, 60 FPS, Base PS4 mode | 1080p–1440p output, 60 FPS |
| Processor | AMD Ryzen 3 3100 or Intel Core i3-10100 (4 cores, 8 threads) | AMD Ryzen 5 5600G or Intel Core i5-11400 (6 cores, 12 threads) |
| Graphics card | NVIDIA GeForce GTX 1650 (4 GB) or AMD Radeon RX 5500 XT (4 GB) | NVIDIA GeForce RTX 4060 (8 GB) or AMD Radeon RX 6650 XT (8 GB) |
| Memory | 8 GB RAM | 16 GB RAM |
| Free space | 75 GB, SSD recommended | 85 GB on an SSD |

The free-space estimates include the extracted game, runtime, saves, and shader cache. The reference `CUSA06387` folder takes up about 70 GB.

The hardware tiers are estimates. Actual performance varies by stadium, graphics settings, and driver. The Ryzen 5 5600G and Radeon RX 6650 XT were used for the project’s [performance measurements](#graphics--performance).

---

## Installation & Quick Start

1. Download **`mlb17-pc-v0.6.4-win64.zip`** from [GitHub Releases](https://github.com/kelvin-quida/mlb-17-pc/releases).
2. Extract the entire archive to a writable folder. Keep **`SDL3.dll`** and the **`bbgpu\`** subfolder next to **`mlb17-run.exe`** and **`MLB17Launcher.exe`**.
3. Locate your extracted **`CUSA06387`** folder. It should contain `eboot.bin`, `sce_sys\param.sfo`, `sce_module\libc.prx`, `sce_module\libSceFios2.prx`, and `PS4\ffmpeg.prx`.

### Option 1 — Standalone Windows Launcher (Recommended)

Open **`MLB17Launcher.exe`**, click **Game Folder…**, select the folder containing **`eboot.bin`**, adjust any options in **Settings** (Resolution, Fullscreen, VSync, Unlock FPS, Upscaler, Quality, PS4 Pro Mode), and click **`PLAY`**.

### Option 2 — RecompLauncher

The repository and release ZIP include **`recomplauncher.json`**. When launched through [RecompLauncher](https://recomplauncher.com), it automatically validates your `CUSA06387` folder, launches straight into the game, stores saves and `bbport.ini` in RecompLauncher's persistent `{data}` directory, and exposes Display, Graphics, Upscaler, Frame Generation, and PS4 Pro settings plus shader cache cleanup.

### Option 3 — PowerShell CLI

Open PowerShell in the extracted release folder and replace the example path with your game folder:

~~~powershell
.\mlb17-run.exe "C:\Games\CUSA06387" --stage eboot --window --timeout-ms 0
~~~

Useful flags:
- `--unlock-fps` — unlock gameplay FPS (menus/loading/FMV stay capped at 60 FPS)
- `--ps4-pro` / `--neo` — enable PS4 Pro (Neo) mode (5.0 GiB direct memory, up to 4K)
- `--resolution=1920x1080` — set output resolution (`720p`, `1080p`, `1440p`, `4k`, or `WxH`)
- `--fullscreen` / `--windowed` — force fullscreen or windowed mode
- `--upscaler=fsr3` — choose upscaler (`off`, `fsr3`, `fsr4`, `fsr4_lite`, `fsr1`, `taa`)
- `--upscale-preset=1` — set upscale quality (`0`–`4`)
- `--frame-gen=fsr3` — toggle FSR 3.1 Frame Generation (`off` or `fsr3`)
- `--vsync=off` — disable VSync (`on` or `off`)
- `--renderer native` — switch to the built-in VideoCore renderer
- `--profile light` — collect diagnostic profiling data

The runtime reads the game folder in read-only mode and stores saves and writable data in `mlb17_userdata\` by default (use `--user-dir` to choose another location). For ZIP contents and checksum verification, see the [installation guide](docs/INSTALL_README.md).

---

## Graphics & Performance

The default **bbgpu** renderer supports output resolutions from **720p to 4K**, optional **PS4 Pro (Neo) mode**, and live internal resolution scaling for the game's 4× MSAA scene. In its graphics overlay (`Insert` / `L3 + R3`), **Off** preserves the original 4× MSAA. **FSR 3.1**, **FSR 4**, **FSR 4.1.2 Lite** (`usvk_fsr4`), **FSR 1 Spatial**, and **TAA** offer additional scaling and anti-aliasing choices.

> [!NOTE]
> Per open-source non-redistribution terms, vendor-extracted FSR 4 / FSR 4.1.2 Lite shader packs are **not** bundled in release ZIPs. Instead, **`MLB17Launcher.exe`** (Settings → **FSR 4 Neural Upscalers**) and **RecompLauncher** (Easy Setup checkboxes) download and patch them directly on your PC with **no Python or Vulkan SDK required**. Built-in **FSR 3.1**, **FSR 1 Spatial**, **TAA**, and **FSR 3.1 Frame Generation** work out of the box, and selecting FSR 4 without shaders falls back cleanly to FSR 3.1.

| Metric | v0.4.1 | v0.5.0 / v0.6.0 baseline |
| --- | ---: | ---: |
| Pitching FPS with unlocked gameplay | 70.5–91.1 FPS | 132.5 FPS average, 138.2 FPS peak |
| Batting FPS with unlocked gameplay | ~56–60 FPS | 74.6 FPS median |
| Worst walk-up transition spikes | Up to 570.5 ms | ~233–281 ms |
| Texture cache evictions in measured runs | 2,956–3,031 | 0 |

These measurements use **bbgpu**, a Ryzen 5 5600G, and a Radeon RX 6650 XT. See the [v0.5.0 release notes](docs/RELEASE_NOTES_v0.5.0.md), [v0.6.0 release notes](docs/RELEASE_NOTES_v0.6.0.md), [v0.6.1 release notes](docs/RELEASE_NOTES_v0.6.1.md), [v0.6.2 release notes](docs/RELEASE_NOTES_v0.6.2.md), [v0.6.3 release notes](docs/RELEASE_NOTES_v0.6.3.md), and [profiling report](docs/PROFILING_REPORT_v0.4.1.md).

## Controls

| PS4 action | Keyboard | SDL3 controller |
| --- | --- | --- |
| D-pad | Arrow keys | D-pad |
| Left stick | W / A / S / D | Left stick |
| Cross (confirm / skip video) | Enter, Space, or Z | South button (A / ✕) |
| Circle (back) | Backspace or X | East button (B / ○) |
| Square / Triangle | C / V | West / North (X / Y) |
| Options | Tab or P | Start / Menu |
| Touchpad | T | Touchpad / Back / View |
| L1 / R1 | Q / E | LB / RB |
| L2 / R2 | 1 / 3 | LT / RT |
| Graphics overlay (bbgpu) | Insert | L3 + R3 |
| Toggle fullscreen | Alt + Enter | — |
| Close window | Esc | — |

---

## Building from Source

### Prerequisites

- CMake 3.24 or newer, Ninja, and Clang/LLVM with `lld-link`.
- Vulkan SDK with Vulkan headers, Vulkan Memory Allocator, SPIR-V tools, and SDL3.
- Git with recursive submodule support.

### Build and test

~~~powershell
git clone --recursive https://github.com/kelvin-quida/mlb-17-pc.git
cd mlb-17-pc
cmake --preset windows-prod
cmake --build --preset windows-prod
ctest --preset windows-prod --output-on-failure
~~~

Both `mlb17-run.exe` and `MLB17Launcher.exe` build into `build\windows-prod\`. Use the `windows-diag` preset to enable full diagnostics. For renderer build options (ThinLTO/PGO), see the [bbgpu build script](scripts/build_bbgpu.ps1).

To assemble a Windows ZIP and SHA-256 checksum in `dist\`, run:

~~~powershell
.\tools\package_dist.ps1 -Version 0.6.4 -Build
~~~

### Repository layout

| Path | Purpose |
| --- | --- |
| [src/loader](src/loader) | PS4 executable and module loader, imports, and linking |
| [src/runtime](src/runtime) and [src/hle](src/hle) | Runtime initialization, transition/Neo patches, and PS4 HLE contracts |
| [src/gpu](src/gpu) and [third_party/bbgpu_src](third_party/bbgpu_src) | Vulkan renderers, shader translation, and `usvk_fsr4` backend |
| [src/audio](src/audio) | Adaptive SDL3 audio output |
| [launcher](launcher) | Standalone Windows GUI launcher (`MLB17Launcher.exe`) |
| [recomplauncher.json](recomplauncher.json) | RecompLauncher manifest (Schema v1) |
| [tools](tools) and [scripts](scripts) | Runner, game file inspection, profiling, FSR 4 scripts, and packaging |
| [tests](tests) and [docs](docs) | Runtime tests, technical documentation, and release notes |

---

## Known Issues

- Rendering and performance can vary by stadium, game mode, resolution, and GPU driver.
- FSR 4 / FSR 4.1.2 Lite shader packs are downloaded on demand via `MLB17Launcher.exe` (or RecompLauncher's Easy Setup checkboxes) rather than bundled in the release ZIP; falls back to FSR 3.1 otherwise.
- Unlocked FPS is optional. The default gameplay cap is 60 FPS.
- Audio3d currently mixes objects to stereo. Full positional HRTF output is unsupported.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| `SDL3.dll` is missing | Extract the entire ZIP and keep the DLL next to `mlb17-run.exe`. |
| `bbgpu` is unavailable | Check for `bbgpu\bbgpu.dll` next to the runner. The runtime falls back to VideoCore when `bbgpu` is unavailable. |
| Vulkan initialization fails | Check Vulkan 1.3 support and update your GPU driver. |
| The game folder is rejected | Select the extracted `CUSA06387` folder containing `eboot.bin` and the required modules. |
| Audio is silent | Check the default Windows playback device and confirm `SDL3.dll` is next to the runner. |
| Where are launcher logs? | Inspect `%APPDATA%\MLB17Launcher\last_run.log`. |

## Contributing

Include the project version, renderer, CPU and GPU, driver version, game mode or stadium, and reproduction steps when reporting a problem. For a crash or performance issue, attach the relevant logs or a profiling summary. See [GitHub Issues](https://github.com/kelvin-quida/mlb-17-pc/issues) and the [diagnostics guide](docs/COMPATIBILITY_PROFILING_AND_DIAGNOSTICS.md).

- [Architecture and technical audit](docs/ARCHITECTURE_AND_AUDIT.md)
- [Release notes v0.6.4](docs/RELEASE_NOTES_v0.6.4.md) · [v0.6.3](docs/RELEASE_NOTES_v0.6.3.md) · [v0.6.2](docs/RELEASE_NOTES_v0.6.2.md) · [v0.6.1](docs/RELEASE_NOTES_v0.6.1.md) · [v0.6.0](docs/RELEASE_NOTES_v0.6.0.md) · [v0.5.0](docs/RELEASE_NOTES_v0.5.0.md) · [v0.4.1](docs/RELEASE_NOTES_v0.4.1.md) · [v0.4.0](docs/RELEASE_NOTES_v0.4.0.md) · [v0.3.0](docs/RELEASE_NOTES_v0.3.0.md) · [v0.2.0](docs/RELEASE_NOTES_v0.2.0.md) · [v0.1.0](docs/RELEASE_NOTES_v0.1.0.md)

## Credits & Acknowledgments

The runtime draws on work from **shadPS4**, **bbport**, and the MLB PC projects by **ChronoRixun** and **victorgbd**. It uses **SDL3**, **Vulkan**, **Sirit**, **Vulkan Memory Allocator**, **Zydis**, **LibAtrac9**, **minimp3**, **stb_image**, and **UniversalScalers-Vulkan (`usvk_fsr4`)**. Community launcher integration is provided via **[RecompLauncher](https://recomplauncher.com)**. See [NOTICE.md](NOTICE.md) for attributions.

## License

MLB 17 PC is an independent project licensed under **GPL-2.0-or-later**. *MLB The Show 17* and associated marks belong to their respective owners. See [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md).
