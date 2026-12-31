# MLB The Show 17 for PC (`v0.6.1`) — One-Click FSR 4 & FSR 4.1.2 Lite Downloader (Launcher & RecompLauncher)

Welcome to **`v0.6.1`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This release adds a **built-in, one-click downloader for AMD FSR 4 (v07) and FSR 4.1.2 Lite** directly inside **`MLB17Launcher.exe`** and **RecompLauncher Easy Setup** — with **no Python and no Vulkan SDK required**. Instead of manually running scripts or bundling third-party vendor binaries inside the ZIP, your PC downloads, verifies, and optimizes the official shaders automatically on demand.

> **Important:** This download **does not contain** any game files, keys, Sony firmware, or third-party AMD shader binaries. You must provide your own legally obtained copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. Download FSR 4 & FSR 4.1.2 Lite in One Click Inside `MLB17Launcher.exe`
Setting up neural upscaling now takes a single click:
- Open **`MLB17Launcher.exe` → Settings → FSR 4 Neural Upscalers**.
- Click **Download** next to **FSR 4.1.2 Lite** (~35 MB, compact 12-pass INT8 model ideal for RDNA 2/3 & Vulkan 1.3 GPUs) or **FSR 4 (v07)** (~29 MB, full INT8 model).
- Live progress bar, installed status badge, **Cancel**, and **Reinstall** buttons are built right in.
- If you select **FSR 4** or **FSR 4 Lite** and press **`PLAY`** before installing the shaders, the launcher automatically asks if you want to download them first and starts the game as soon as setup finishes.

### 2. Automatic Checkboxes in RecompLauncher Easy Setup
When setting up **MLB The Show 17** through **RecompLauncher**, two optional checkboxes now appear automatically during setup (via `prepare` + `prepare.options` in `recomplauncher.json`):
- **Download AMD FSR 4.1.2 Lite shaders (~35 MB)** — links to the AMD FidelityFX SDK v2.4.0 license.
- **Download AMD FSR 4 (v07) shaders (~29 MB)** — links to the MIT License (FSR 4 v07).
- RecompLauncher runs `MLB17Launcher.exe --prepare` silently with **native progress bar reporting** — no extra windows, no Python, no Vulkan SDK.
- Shaders are stored inside RecompLauncher's persistent **`{data}`** folder (`fsr4_lite_shaders\` and `fsr4_shaders\`) so they **survive future game updates**! If you leave both unchecked, setup finishes immediately and the game runs with built-in **FSR 3.1 / FSR 1 / TAA**.

### 3. Built-In Verification & AMD Windows Driver Optimization
- **FSR 4.1.2 Lite:** Downloads `amd_fidelityfx_upscaler_vk.dll` directly from AMD's official FidelityFX SDK v2.4.0 repository over HTTPS (WinHTTP), verifies its exact **SHA-256 checksum** with Windows CNG (`bcrypt.lib`), decompresses `FXZF` blobs in C++ (`miniz_tinfl`), patches bindings/types, and applies the AMD Windows scratch-spill fix to every `post` shader.
- **FSR 4 (v07):** Downloads all 189 shader/weight files concurrently (8 parallel WinHTTP threads) from `FireBurn/Q2RTX` and applies the same binary scratch-spill fix to every `*_pass11.spv` shader.
- **100% validated:** Every extracted FSR 4.1.2 Lite shader (**122/122 `.spv`**) and all key FSR 4 v07 shaders (**26/26 `.spv`**) were validated with `spirv-val --target-env vulkan1.3`.

### 4. Includes Everything From `v0.6.0` and Earlier
- **Standalone Windows launcher (`MLB17Launcher.exe`)**, **RecompLauncher integration (`recomplauncher.json`)**, **PS4 Pro (Neo) 4K mode**, **stuck black-screen fade fixes**, **adaptive SDL3 audio pacing**, **Touchpad input**, and **game window icon**.
- **ThinLTO + PGO `bbgpu.dll` speedups (`v0.5.0`)**, zero VRAM texture-eviction storms, optional `--unlock-fps`, fixed baseball lighting, colored crowds, full ATRAC9/MP3 audio, and live in-game graphics overlay (**`Insert` / `L3 + R3`**).

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.6.1-win64.zip`** — contains:
  - `MLB17Launcher.exe` (`v1.1.0`) — Windows GUI launcher + native C++ FSR 4 / FSR 4.1.2 Lite downloader & RecompLauncher `--prepare` runner.
  - `mlb17-run.exe` — main runtime executable.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library (**keep next to the executables**).
  - `bbgpu\` — default Vulkan graphics backend and runtime DLLs (**keep next to `mlb17-run.exe`**).
  - `recomplauncher.json` — RecompLauncher manifest with `prepare` + `prepare.options`.
  - `README.md` — step-by-step installation and setup guide.
  - `RELEASE_NOTES.md`, `LICENSE`, and `NOTICE.md`.
- **`SHA256SUMS.txt`** — SHA-256 checksum to verify your download is intact.

---

## How to Run (Step by Step)

### System Requirements
- **Windows 10 or Windows 11 (64-bit)**
- Graphics card with updated drivers and **Vulkan 1.3** support
- [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Your own legally obtained, extracted copy of *MLB The Show 17* (`CUSA06387`)

### Option 1 — Standalone Windows Launcher (Recommended)
1. Extract the **entire** `mlb17-pc-v0.6.1-win64.zip` archive to a writable folder (e.g., `C:\Games\mlb17-pc\`).
2. Run **`MLB17Launcher.exe`**.
3. Click **Game Folder…** and select your extracted **`CUSA06387`** folder.
4. *(Optional)* Go to **Settings → FSR 4 Neural Upscalers** and click **Download** for **FSR 4.1.2 Lite** or **FSR 4 (v07)**.
5. Click **`PLAY`**.

### Option 2 — RecompLauncher
Open **MLB The Show 17** in **RecompLauncher**. During Easy Setup, pick your `CUSA06387` folder and optionally tick **FSR 4.1.2 Lite** and/or **FSR 4 (v07)**. RecompLauncher downloads them into `{data}` with a native progress bar and keeps them across updates.

### Option 3 — Command Line
```powershell
# Launch the game
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0

# Optionally install FSR 4 / FSR 4.1.2 Lite shaders via CLI (no Python needed)
.\MLB17Launcher.exe --prepare --out-dir ".\bbgpu" --install-fsr4-lite --install-fsr4
```

---

## Quick Controls

| PS4 Action | Keyboard | Controller (SDL3) |
| --- | --- | --- |
| Navigate menus | Arrow keys `↑ ↓ ← →` / `W A S D` | D-Pad / Left Stick |
| Confirm / skip video (`✕`) | `Enter`, `Space`, or `Z` | South button (A / `✕`) |
| Back (`○`) | `Backspace` or `X` | East button (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | X / Y |
| Options | `Tab` or `P` | Start / Menu |
| Touchpad | `T` | Touchpad / Back / View |
| L1 / R1 and L2 / R2 | `Q` / `E` and `1` / `3` | LB / RB and LT / RT |
| Open graphics menu | `Insert` | `L3 + R3` |
| Toggle fullscreen | `Alt + Enter` | — |
| Close window | `Esc` | — |

---

## Known Limitations

- **Active development:** Visual glitches or performance variations can still occur depending on the stadium, game mode, resolution, and GPU driver.
- **FSR 4 / FSR 4.1.2 Lite:** Downloaded on demand from their upstream sources (internet required for first-time download). Selecting FSR 4 without shaders installed falls back cleanly to built-in FSR 3.1.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **Native C++ FSR 4 Installer (`launcher/fsr4_installer.{h,cpp}`, `launcher/CMakeLists.txt`):**
  - Self-contained WinHTTP + Windows CNG SHA-256 + `miniz_tinfl` decompressor + pure-binary SPIR-V transforms (`WidenHalfImages`, `WriteFourComponents`, `RenameEntryPointToMain`, `MovedBinding`, `Rgba32f→Rgba8`, and `PromoteConstFuncArrays` with `OpLoopMerge Unroll`).
  - Zero runtime dependency on Python or Vulkan SDK tools; zero warnings under `-Wall -Wextra -Wshadow -Wformat=2`.
- **Launcher UI & Headless CLI (`launcher/main.cpp`, `v1.1.0`):**
  - Added `--prepare`, `--install-fsr4-lite`, `--install-fsr4`, `--out-dir`, `--force` emitting UTF-8 `progress <0..1> <status>` lines via `WriteFile(STD_OUTPUT_HANDLE)` and writing `fsr4_setup.done`.
  - Added **FSR 4 Neural Upscalers** card in Settings with async download thread, progress bar, Cancel/Reinstall, auto-prompt on `PLAY`, and `BB_FSR4_DIR` / `BB_FSR4_LITE_DIR` propagation.
- **RecompLauncher Manifest (`recomplauncher.json`):**
  - Added `prepare` + `prepare.options` (`fsr4_lite`, `fsr4_v07`) with official license URLs and persistent `{data}` paths in `start.env`.
- **Verification:**
  - `ctest --preset windows-prod --output-on-failure`: **17/17** passed.
  - `recomplauncher.json` schema validation: **0 errors**.
  - Live E2E `--prepare` test: FSR 4.1.2 Lite (**128 files**, `spirv-val` **122/122** passed) & FSR 4 v07 (**189 files**, `spirv-val` **26/26** key shaders passed).

---

## Legal Notice

This project **does not include** or redistribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or vendor-extracted AMD shader/model binaries. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
