# MLB The Show 17 for PC (`v0.6.0`) — Standalone Windows Launcher, RecompLauncher Support, PS4 Pro (4K) Mode, FSR 4 Lite & Black-Screen Fade Fixes

Welcome to **`v0.6.0`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This release makes playing *MLB The Show 17* on PC **dramatically easier and more reliable**. You no longer need to type PowerShell commands — the download now includes a **standalone Windows launcher (`MLB17Launcher.exe`)** and full **RecompLauncher support (`recomplauncher.json`)**. Under the hood, `v0.6.0` adds **PS4 Pro (Neo) mode** for crisp native 1440p/4K, **AMD FSR 4.1.2 Lite** neural upscaling support (much lighter on RDNA 2/3 GPUs), fixes for **stuck black-screen transitions**, **smoother audio playback**, **Touchpad input**, and an automatic **game window icon**.

> **Important:** This download **does not contain** any game files, keys, or Sony firmware. You must provide your own legally obtained copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. New One-Click Windows Launcher (`MLB17Launcher.exe`) — No Command Line Required
Starting the game is now as simple as opening **`MLB17Launcher.exe`**, selecting your extracted `CUSA06387` folder, and clicking **`PLAY`**.
- Automatically checks that your game folder contains `eboot.bin`, `sce_sys\param.sfo` (`CUSA06387`), `sce_module\libc.prx`, `sce_module\libSceFios2.prx`, and `PS4\ffmpeg.prx`.
- Built-in **Settings** screen to pick **Resolution (`720p`–`4K`)**, **Fullscreen**, **VSync**, **Unlock FPS**, **Upscaler** (`Auto`, `Off`, `FSR 3.1`, `FSR 4`, `FSR 4 Lite`, `FSR 1`, `TAA`), **Upscale Quality**, and **PS4 Pro Mode** (`Auto`, `Off`, `On`).
- Captures the last run's output to `%APPDATA%\MLB17Launcher\last_run.log` so troubleshooting and bug reports are easy.

### 2. Full RecompLauncher Integration (`recomplauncher.json`)
Just like *MLB 15 Recomp*, **MLB 17 PC** now ships with a complete **`recomplauncher.json`** manifest (included both in the repository and inside the release ZIP).
- Automatically recognizes your extracted **`CUSA06387`** PS4 folder and launches straight into the game (`mlb17-run.exe`).
- Exposes **Window Mode**, **Output Resolution**, **VSync**, **Unlock Gameplay FPS**, **Upscaler / Anti-Aliasing**, **Upscale Quality**, **Frame Generation**, and advanced **PS4 Pro (Neo) Mode** / **Renderer** controls directly inside RecompLauncher.
- Manages persistent saves (`savedata0` and `bbport.ini`), logs, and includes one-click **Open Saves Folder** and **Clear Shader Cache** actions.

### 3. PS4 Pro (Neo) Mode for Native 1440p & 4K
You can now run the game in **PS4 Pro (Neo) mode** (`--ps4-pro` / `--neo`, or via the launcher and RecompLauncher) for sharper high-resolution play.
- Enables **5.0 GiB of PS4 Pro direct memory** and locks `eboot.bin`'s internal display mode to `1080p`, `1440p`, or `2160p` (`BB_NEO_DISPLAY_HEIGHT`).
- Fixes a PS4 Pro texture-cache overlap quirk where `alt_tile` display buffers and render targets differed only in row padding — preventing unnecessary texture recreation and glitches at 1440p/4K.
- In `MLB17Launcher.exe`, **PS4 Pro = Auto** turns on PS4 Pro automatically when you pick native `1440p` or `4K` with Upscaler `Off`, while keeping Base PS4 `1080p` for upscaled modes so the UI stays crisp at native output resolution.

### 4. AMD FSR 4 & FSR 4.1.2 Lite Support + Cleaner High-Res Scaling
- Integrated **UniversalScalers-Vulkan (`usvk_fsr4`)** to add **FSR 4.1.2 Lite** (compact 12-pass / 8 model-pass INT8 neural upscaler), designed to be much lighter on AMD RDNA 2/3 GPUs than full FSR 4.
- Improved live scene-resolution switching, supersampling/downsampling blits, and native high-res UI composition in `bbgpu`.
- Fixed restarts triggered from the in-game overlay so startup environment overrides are cleared and your newly saved `bbport.ini` settings always take effect cleanly.
- *Note:* Per open-source non-redistribution rules, vendor-extracted FSR 4 / FSR 4.1.2 Lite shader packs are **not** bundled in the ZIP. Built-in **FSR 3.1**, **FSR 1 Spatial**, **TAA**, and **FSR 3.1 Frame Generation** work out of the box, and selecting FSR 4 without local shaders falls back automatically to FSR 3.1. Developers/users who want FSR 4.1.2 Lite locally can run `scripts/fetch_fsr4_lite_assets.py` (uses `spirv-val` and `optimize_fsr4_pass11.py` to remove AMD Windows scratch spills).

### 5. Fixed Black-Screen Hangs During Menu & Gameplay Transitions
Previously, certain transitions (such as entering/leaving Options On-Ramp or rapid play-state changes) could drop a fade-out request or leave the screen stuck on a solid black overlay.
- Added targeted runtime guards for **Options On-Ramp** fades, **gameplay state fade recovery**, and the **`GameApp::ProcessPendingFade`** gate so dropped fade-out transitions recover automatically instead of staying black.

### 6. Smoother Audio Playback, Touchpad Support & Game Window Icon
- **Adaptive SDL3 audio pacing:** Added per-port queue pacing and automatic underrun silence padding in `sdl_audio.c` to reduce audio crackles and dropouts.
- **Audio3d & diagnostics:** Added Ambisonics object handling in `Audio3d` and opt-in **`MLB17_AUDIO_DIAG=1`** telemetry across `audio.c`, `ajm.c`, and `vfs.c`.
- **Touchpad mapping:** Added keyboard **`T`** and controller **Touchpad / Back / View** button support.
- **Game window icon:** Automatically loads your game dump's `sce_sys\icon0.png` as the SDL3 window icon (plus Windows resource icon support when building locally).

### 7. Includes Everything From `v0.5.0` and Earlier
- **Massive `v0.5.0` speedups:** ThinLTO + PGO `bbgpu.dll`, zero VRAM texture-eviction storms, 82%+ fewer Vulkan barrier flushes, and fast striped VMem tracking (`~132–138 FPS` pitching / `74.6 FPS` median batting on Ryzen 5 5600G + RX 6650 XT with `--unlock-fps`).
- **Fixed pitch-black baseball lighting**, **colored stadium crowds**, full **ATRAC9 commentary/crowd/SFX**, **MP3 music**, **PNG/JPEG decoding**, and live in-game graphics menu (**`Insert` / `L3 + R3`**).

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.6.0-win64.zip`** — contains:
  - `MLB17Launcher.exe` — standalone one-click Windows GUI launcher (recommended).
  - `mlb17-run.exe` — main runtime executable (also launched automatically by `MLB17Launcher.exe` and RecompLauncher).
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library (**keep next to the executables**).
  - `bbgpu\` — default Vulkan graphics backend (ThinLTO + PGO `v0.6.0` build) and its runtime DLLs (**keep next to `mlb17-run.exe`**).
  - `recomplauncher.json` — manifest for automatic integration with RecompLauncher.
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
1. Extract the **entire** `mlb17-pc-v0.6.0-win64.zip` archive to a writable folder (e.g., `C:\Games\mlb17-pc\`).
2. Run **`MLB17Launcher.exe`**.
3. Click **Game Folder…** and select your extracted **`CUSA06387`** folder (containing `eboot.bin`).
4. *(Optional)* Open **Settings** to configure Resolution, Fullscreen, VSync, Unlock FPS, Upscaler, and PS4 Pro Mode.
5. Click **`PLAY`**.

### Option 2 — RecompLauncher
Add **MLB The Show 17** in **RecompLauncher** (powered by the bundled `recomplauncher.json`). Select your extracted `CUSA06387` folder once, adjust any display/graphics options directly on the game page, and press **Play**. Saves and `bbport.ini` are stored in RecompLauncher's persistent `{data}` directory.

### Option 3 — PowerShell Command Line
```powershell
# Standard launch (default bbgpu renderer)
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0

# Unlocked gameplay FPS
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --unlock-fps --timeout-ms 0

# PS4 Pro (Neo) mode at 1440p or 4K
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --ps4-pro --resolution=3840x2160 --timeout-ms 0

# Built-in VideoCore fallback renderer
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --renderer native --timeout-ms 0
```

Additional new CLI flags in `v0.6.0`: `--fullscreen`, `--windowed`, `--resolution <720p|1080p|1440p|4k|WxH>`, `--vsync <on|off>`, `--upscaler <off|fsr3|fsr4|fsr4_lite|fsr1|taa>`, `--upscale-preset <0..4>`, `--frame-gen <off|fsr3>`, `--ps4-pro` / `--neo`, `--ps4-base` / `--no-neo`.

Your original game folder is accessed strictly **read-only**. Saves, settings (`bbport.ini`), and caches are kept in `mlb17_userdata\` (or RecompLauncher's `{data}` directory).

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
- **FSR 4 / FSR 4.1.2 Lite shaders:** Not bundled inside the release ZIP due to vendor asset redistribution terms. Without local shaders, selecting FSR 4 falls back cleanly to built-in FSR 3.1.
- **Audio mixing:** `Audio3d` mixes objects into stereo output without full positional/HRTF spatialization yet.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **`bbgpu` Submodule (`third_party/bbgpu_src`, commit `3d7dfa6` on branch `mlb17`):**
  - Added MIT-licensed `gpu/third_party/usvk_fsr4/` backend (`FireBurn/UniversalScalers-Vulkan`) wired into `gpu/CMakeLists.txt` and `vk_fsr4.cpp` for **FSR 4.1.2 Lite** (INT8, 12-pass).
  - Added `neo_mode` (`sceKernelIsNeoMode()` + `BB_NEO_MODE` + `BB_INTERNAL_WIDTH`/`BB_INTERNAL_HEIGHT`), `alt_tile_padding_only` overlap reuse in `texture_cache.cpp`, live native UI & supersampling improvements across `scene_resolution.h`, `vk_scene_resolution.{h,cpp}`, `vk_temporal_upscaler.{h,cpp}`, `vk_rasterizer.{h,cpp}`, and `upscale_merge.comp`.
  - Added `MLB17_WINDOW_ICON` PNG loading in `gpu/shim/window.cpp` and `fsr4_lite_shaders/` in `.gitignore`.
- **Main Repository (`mlb-17-pc`):**
  - **Launcher & RecompLauncher:** Added `launcher/` (`MLB17Launcher.exe`), `recomplauncher.json` (Schema v1), and RecompLauncher CLI flags in `tools/mlb17_run.c` (`--fullscreen`, `--windowed`, `--resolution`, `--vsync`, `--upscaler`, `--upscale-preset`, `--frame-gen`, `--ps4-pro`/`--neo`, `--ps4-base`/`--no-neo`). Bundled both in `tools/package_dist.ps1`.
  - **PS4 Pro & Fade Fixes (`src/runtime/runtime.{h,c}`, `src/hle/libkernel_ext.c`, `src/gpu/bbgpu_bridge.c`):** Implemented `runtime_patch_eboot_neo_display_height`, `runtime_patch_eboot_options_on_ramp_fade`, `runtime_patch_eboot_global_fade_fixes`, `runtime_patch_eboot_game_app_fade_gate`, Neo `5.0 GiB` direct memory (`0x140000000`), `psf_attributes` Neo flag, and env override clearing on overlay restart.
  - **Audio, Input & Window Icon (`src/audio/sdl_audio.c`, `src/hle/audio.c`, `src/hle/ajm.c`, `src/hle/vfs.c`, `src/gpu/vk_context.c`):** Per-port adaptive audio pacing & underrun padding, Ambisonics state in `Audio3d`, opt-in `MLB17_AUDIO_DIAG=1` telemetry, Touchpad (`T` / `Back`) mapping, and `SDL_LoadPNG` window icon loading.
  - **FSR 4 Asset Scripts (`scripts/fetch_fsr4_lite_assets.py`, `scripts/optimize_fsr4_pass11.py`, `scripts/build_bbgpu.ps1`):** Reproducible local extraction, SPIR-V validation, and Private-storage promotion/unroll optimization for AMD Windows Vulkan drivers.
  - **Tests:** Expanded `tests/test_hle_audio_ajm.c` and `tests/test_runtime_boot.c`; `ctest --preset windows-prod --output-on-failure` passes **17/17**.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or vendor-extracted shader/model binaries. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
