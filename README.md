# MLB The Show 17 — PS4 to PC Compatibility Layer (Windows x64)

An open-source, native compatibility layer that runs *MLB The Show 17* (`CUSA06387`, PS4 SDK 4.00) directly on Windows x64 using original game files legally supplied by the user.

> **Legal notice:** This repository **does not contain** any proprietary game files, Sony executables, decryption keys, assets, or firmware. See [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md).

## What Is This Project?

Instead of slowly interpreting the PS4's x86-64 CPU, `mlb-17-pc` loads and executes the game's x86-64 code **natively on Windows**, translating:

- **PS4 Operating System (HLE):** 619 implemented symbols covering virtual memory, threads, virtual filesystem, controller input, video output, audio, and offline services.
- **Graphics (GCN → Vulkan 1.3):** PM4 command processor, GCN → SPIR-V shader recompiler (via `sirit`), Vulkan Memory Allocator (VMA), persistent buffer caching, and dynamic depth rendering.
- **Input & Audio (SDL3):** Keyboard and USB/Bluetooth gamepad support, plus real-time PCM audio output with 7.1-to-stereo downmixing.

## What Works in `v0.1.0`

- Clean boot of `eboot.bin` and bundled modules (`libc.prx`, `libSceFios2.prx`, `ffmpeg.prx`) with zero unhandled faults.
- **Opening FMV video** played in real time on the Vulkan swapchain.
- **Real-time PCM audio** via SDL3 routed to your default Windows playback device.
- Legal notices, auto-save/loading screens, and the experience level selector (`VETERAN PLAYER` / `NOVICE PLAYER`).
- **Full interactive Main Menu** (*Road to the Show*, *Diamond Dynasty*, *Franchise*, *Play Now*, *My Locker*, *Mini Modes*).
- **Responsive, resizable window** (clicking, dragging, maximizing, and resizing no longer trigger Windows `(Not Responding)` freezes).
- Support for **keyboards** and **SDL3-compatible gamepads** (tested with Xbox 360 Controller).

> **Current limitations:** 3D in-stadium gameplay has not been validated yet; PS4 hardware-compressed audio (`libSceAjm` ATRAC9/MP3) is not decoded yet; online features are strictly disabled (offline mode only).

## Requirements

- **OS:** Windows 10 or Windows 11 (64-bit)
- **GPU:** Graphics card with up-to-date drivers and **Vulkan 1.3** support
- **Runtime:** [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- **Game files:** Your own legal copy of *MLB The Show 17* (`CUSA06387`) extracted to a local folder

## Quick Start (Prebuilt Release)

1. Download and extract `mlb17-pc-v0.1.0-win64.zip` from the **Releases** tab.
2. Open PowerShell or Command Prompt inside the extracted folder (see the included `README.md` inside the zip for detailed installation instructions).
3. Run the executable pointing to your extracted game folder (the folder containing `eboot.bin`):

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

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

To build the Windows distribution archive (`dist\mlb17-pc-v0.1.0-win64.zip` + `SHA256SUMS.txt`):

```powershell
.\tools\package_dist.ps1 -Version 0.1.0 -Build
```

## Documentation & License

- Architecture & technical audit: [docs/ARCHITECTURE_AND_AUDIT.md](docs/ARCHITECTURE_AND_AUDIT.md)
- Release notes (`v0.1.0`): [docs/RELEASE_NOTES_v0.1.0.md](docs/RELEASE_NOTES_v0.1.0.md)
- Zip installation guide: [docs/INSTALL_README.md](docs/INSTALL_README.md)
- License: **GPL-2.0-or-later** ([LICENSE](LICENSE)) — credits and reference projects in [NOTICE.md](NOTICE.md).
