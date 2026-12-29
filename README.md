# MLB The Show 17 — PS4 to PC Compatibility Layer (Windows x64)

An open-source, native compatibility layer that runs *MLB The Show 17* (`CUSA06387`, PS4 SDK 4.00) directly on Windows x64 using original game files legally supplied by the user.

> **Legal notice:** This repository **does not contain** any proprietary game files, Sony executables, decryption keys, assets, or firmware. See [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md).

## What Is This Project?

Instead of slowly interpreting the PS4's x86-64 CPU, `mlb-17-pc` loads and executes the game's x86-64 code **natively on Windows**, translating:

- **PS4 Operating System (HLE):** 619 implemented symbols covering virtual memory, threads, virtual filesystem, controller input, video output, audio, and offline services.
- **Graphics (GCN → Vulkan 1.3):** PM4 command processor, GCN → SPIR-V shader recompiler (via `sirit`), Vulkan Memory Allocator (VMA), persistent buffer caching, and dynamic depth rendering.
- **Input & Audio (SDL3):** Keyboard and USB/Bluetooth gamepad support, plus real-time PCM audio output with 7.1-to-stereo downmixing.

## What Works in `v0.5.0`

- **Major performance & smoothness overhaul (`v0.5.0`):** compiled the default `bbgpu` graphics engine with **ThinLTO + PGO**, cut Vulkan barrier flushes by over 80%, eliminated **3,000+ texture eviction stutters** down to **0**, and slashed CPU/memory lock overhead. On a Ryzen 5 5600G + RX 6650 XT with `--unlock-fps`, pitching reaches **132–138 FPS** (up from 70–91 FPS) and batting stays locked above 60 FPS (**~74.6 FPS median**).
- **Fixed pitch-black baseball lighting (`v0.4.1`):** the baseball now receives proper scene auto-exposure data from the GPU instead of reading zero exposure and clipping to solid black during pitches and gameplay.
- **Colored stadium crowds:** implemented Windows/POSIX directory listing (`sceKernelGetdirentries` / `sceKernelGetdents`) so the game discovers and loads real home, away, and generic crowd jersey, shirt, and cap textures instead of rendering all-white spectators.
- **Full real-time audio:** built-in pure-C decoding for PS4 hardware-compressed **ATRAC9** (play-by-play commentary, crowd reactions, stadium effects via `LibAtrac9`) and **MP3** (music via `minimp3`), plus **3D audio object mixing (`libSceAudio3d`)** and **PCM audio** routed to your default Windows playback device via SDL3.
- **Real PNG & JPEG decoding:** `libScePngDec` and `libSceJpegDec` backed by `stb_image` matching the PS4 SDK ABI.
- **Safer file saving & streaming:** overwrite-safe file renaming on Windows, `ftruncate`/`truncate` support, and a 4x larger open-file limit (`512` FDs).
- Clean boot of `eboot.bin` and bundled modules (`libc.prx`, `libSceFios2.prx`, `ffmpeg.prx`) with **Windows red-zone stack protection**.
- **Two Vulkan 1.3 renderers:** the default **`bbgpu`** backend (based on shadPS4/ChronoRixun) and the built-in **`native`** (`VideoCore`) renderer (`--renderer native`).
- **Live In-Game Graphics Menu (`Insert` / `L3+R3`):** switch between **FSR 3.1**, **FSR 1 (Spatial)**, **TAA**, and **Off** (original 4x MSAA), with **real internal resolution scaling on MLB 17's 4x MSAA scene**, **FSR 3.1 Frame Generation**, live **Sharpness**, **Output resolution** (`720p`–`4K`), and **Fullscreen (`Alt+Enter`)**.
- **Optional Unlocked FPS (`--unlock-fps`):** unlocks gameplay frame rate on an 8192 Hz delta-time grid with `Immediate` present and a live FPS counter, while keeping menus, loading screens, and FMVs safely capped at 60 FPS.
- **Opening FMV video** played in real time on the Vulkan swapchain.
- Legal notices, auto-save/loading screens, experience level selector, and **interactive Main Menu** (*Road to the Show*, *Diamond Dynasty*, *Franchise*, *Play Now*, *My Locker*, *Mini Modes*).
- **Responsive, resizable window** and **keyboard / SDL3 gamepad** support.
- **Built-in diagnostics suite:** `--profile light|full`, `--vk-validation`, RenderDoc capture (`--rdoc-capture-frame`), and JSON/text/Perfetto trace exports.

> **Current limitations:** Project is in early active development (`0.x`); visual glitches or performance variations can still occur depending on the stadium and GPU driver; online features are strictly disabled (offline mode only).

## Requirements

- **OS:** Windows 10 or Windows 11 (64-bit)
- **GPU:** Graphics card with up-to-date drivers and **Vulkan 1.3** support
- **Runtime:** [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- **Game files:** Your own legal copy of *MLB The Show 17* (`CUSA06387`) extracted to a local folder

## Quick Start (Prebuilt Release)

1. Download and extract `mlb17-pc-v0.5.0-win64.zip` from the **Releases** tab.
2. Open PowerShell or Command Prompt inside the extracted folder (keep the `bbgpu\` folder and `SDL3.dll` next to `mlb17-run.exe`).
3. Run the executable pointing to your extracted game folder (the folder containing `eboot.bin`):

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

Optional flags: `--unlock-fps` (unlock gameplay FPS, keep menus/loading/FMV at 60 FPS), `--renderer bbgpu|native` (switch graphics backend), and `--profile light|full` (write diagnostic reports).

Save data and temporary files are automatically stored in `mlb17_userdata\` next to the executable. Your original game folder is only ever accessed **read-only**.

### Controls (Keyboard & Gamepad)

| PS4 Action | Keyboard | Gamepad (SDL3) |
| --- | --- | --- |
| D-Pad (menu navigation) | Arrow keys `↑ ↓ ← →` | D-Pad |
| Left Analog Stick | `W A S D` | Left Stick |
| Cross (`✕` — confirm / skip FMV) | `Enter`, `Space`, or `Z` | South button (A / `✕`) |
| Circle (`○` — back) | `Backspace` or `X` | East button (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | West / North (X / Y) |
| Options | `Tab` or `P` | Start / Menu |
| L1 / R1 | `Q` / `E` | LB / RB |
| L2 / R2 | `1` / `3` | LT / RT |
| In-game graphics menu | `Insert` | `L3 + R3` |
| Toggle fullscreen | `Alt + Enter` | — |
| Close window | `Esc` | — |

## Building from Source

### Prerequisites
- CMake 3.24+, Ninja, and Clang/LLVM (see `CMakePresets.json`)
- **Vulkan SDK** (bundles Vulkan headers, VMA, `spirv-val`, and SDL3 on Windows)

### Build Steps

```powershell
git clone --recursive https://github.com/kelvin-quida/mlb-17-pc.git
cd mlb-17-pc

cmake --preset windows-prod
cmake --build --preset windows-prod
ctest --preset windows-prod --output-on-failure
```

To build the Windows distribution archive (`dist\mlb17-pc-v0.5.0-win64.zip` + `SHA256SUMS.txt`):

```powershell
.\tools\package_dist.ps1 -Version 0.5.0 -Build
```

## Documentation & License

- Architecture & technical audit: [docs/ARCHITECTURE_AND_AUDIT.md](docs/ARCHITECTURE_AND_AUDIT.md)
- Diagnostics & profiling guide: [docs/COMPATIBILITY_PROFILING_AND_DIAGNOSTICS.md](docs/COMPATIBILITY_PROFILING_AND_DIAGNOSTICS.md)
- Release notes (`v0.5.0`): [docs/RELEASE_NOTES_v0.5.0.md](docs/RELEASE_NOTES_v0.5.0.md)
- Full profiling & optimization report: [docs/PROFILING_REPORT_v0.4.1.md](docs/PROFILING_REPORT_v0.4.1.md)
- Previous release notes: [v0.4.1](docs/RELEASE_NOTES_v0.4.1.md) · [v0.4.0](docs/RELEASE_NOTES_v0.4.0.md) · [v0.3.0](docs/RELEASE_NOTES_v0.3.0.md) · [v0.2.0](docs/RELEASE_NOTES_v0.2.0.md) · [v0.1.0](docs/RELEASE_NOTES_v0.1.0.md)
- Zip installation guide: [docs/INSTALL_README.md](docs/INSTALL_README.md)
- License: **GPL-2.0-or-later** ([LICENSE](LICENSE)) — credits and reference projects in [NOTICE.md](NOTICE.md).
