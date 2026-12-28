# MLB The Show 17 for PC (`v0.3.0`) — Live In-Game Graphics Menu (FSR 3.1, Frame Generation & Real Scaling) & Stability Fixes

Welcome to **`v0.3.0`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This release brings a **fully working in-game graphics menu** where you can switch **FSR 3.1**, **FSR 1**, **TAA**, **Frame Generation**, **Sharpness**, **Output Resolution**, and **Fullscreen** while playing — plus **real internal resolution scaling** on MLB 17's 4x MSAA 3D scene and **major crash fixes** for AMD Radeon and 8 GB graphics cards.

> **Important:** This download **does not contain** any game files, keys, or Sony firmware. You must provide your own legal copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. Live In-Game Graphics Menu (`Insert` on Keyboard or `L3 + R3` on Controller)
Press **`Insert`** (keyboard) or **`L3 + R3`** (click both analog sticks on your controller) during gameplay to open the updated **`MLB The Show 17 — settings`** menu:
- Adjust graphics settings **live** without closing the game.
- See real-time status lines showing which upscaler, internal render size, output size, and Frame Generation mode are actually active (plus updated corner FPS counter tags like `FSR 3.1`, `FSR 1`, and `+ FG`).
- Every setting is **saved automatically** to `bbport.ini`, and the in-menu **Restart** button now cleanly relaunches the game on Windows.

### 2. Real Resolution Scaling & Upscaling (FSR 3.1, FSR 1 Spatial & TAA)
*MLB The Show 17* originally renders its 3D scene at **1080p with 4x MSAA** on PS4. Previously, changing resolution presets had no visible effect on the 3D scene because multisampled targets were skipped. In `v0.3.0`, **internal scaling truly works**:
- **`Off` (Original Game Look):** Keeps the exact native PS4 rendering (`1920x1080`, 4x MSAA) with no extra upscaler or temporal filter.
- **`FSR 3.1` & `FSR 1 (Spatial)` Presets:** **`Quality` (`1280x720`), `Balanced` (`1130x636`), `Performance` (`960x540`), and `Ultra Performance` (`640x360`)** genuinely render the 3D stadium and players below 1080p and reconstruct them back to `1920x1080` while keeping menus and UI sharp — lowering GPU load and VRAM usage.
- **`TAA (native anti-aliasing)`:** Optional extra temporal anti-aliasing layered on top of the game's 4x MSAA at native resolution.
- **Live Sharpness Control:** Adjust RCAS sharpening (`0.0–2.0`) instantly to dial in image crispness.

### 3. FSR 3.1 Frame Generation (Double Your Smoothness)
Frame Generation is now automatically wired for *MLB The Show 17* (no extra environment flags required), complete with MSAA depth resolving:
- Turn on **Frame generation → FSR 3.1** in the menu to generate intermediate frames between real game frames (for example, turning ~60 FPS into ~120 FPS presented).
- Works with both native and reduced-resolution presets.

### 4. Live Output Resolution & Fullscreen Controls
- Switch **Output resolution** (`1280x720`, `1920x1080`, `2560x1440`, `3840x2160`) on the fly — the window automatically resizes to fit your screen and the final image scales with FSR 1 (EASU/RCAS) without double-sharpening.
- Press **`Alt + Enter`** or check **Fullscreen (Alt+Enter)** in the menu to toggle fullscreen live; your preference is remembered on the next launch.

### 5. Major Crash Fixes for 8 GB Graphics Cards & AMD Radeon GPUs
- **Fixed `Device lost` crash on startup/title screen (AMD RDNA2, e.g., RX 6650 XT):** Resolved a sample-count mismatch in render targets and disabled experimental `ObjectMotion` shaders by default for `CUSA06387` (they can still be opted in manually with `BB_OBJECT_MOTION=1`).
- **Fixed out-of-VRAM crashes (`ErrorOutOfDeviceMemory`) mid-match:** Switching FSR presets or loading heavy stadiums on 8 GB GPUs no longer aborts the game. Textures and buffers now fall back gracefully to system RAM when device-local VRAM is tight, urgent texture-cache cleanup now runs on all GPU sizes (including 8 GB cards), VMA uses smaller 64 MiB blocks on 8 GB GPUs to reduce fragmentation, and preset switches immediately drain deferred frees and release unused FSR 1 buffers.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.3.0-win64.zip`** — contains:
  - `mlb17-run.exe` — main executable to launch the game on PC.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library.
  - `bbgpu\` — default Vulkan graphics backend and its required runtime DLLs (**keep this folder next to `mlb17-run.exe`**).
  - `README.md` — step-by-step installation and launch instructions.
  - `RELEASE_NOTES.md`, `LICENSE`, and `NOTICE.md`.
- **`SHA256SUMS.txt`** — SHA-256 checksum to verify your download is intact.

---

## How to Run (Step by Step)

### System Requirements
- **Windows 10 or Windows 11 (64-bit)**
- Graphics card with updated drivers and **Vulkan 1.3** support
- [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Your own legally obtained, extracted copy of *MLB The Show 17* (`CUSA06387`)

### Standard Launch (Default `bbgpu` Renderer)
1. Extract the **entire** `mlb17-pc-v0.3.0-win64.zip` archive to a folder (e.g., `C:\Games\mlb17-pc\`).
2. Open PowerShell inside that folder and run:

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

### Launch With Unlocked FPS
```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --unlock-fps --timeout-ms 0
```

### Launch With the Built-In Renderer (`native`)
```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --renderer native --timeout-ms 0
```

Your original game folder is accessed **read-only**. Save data, settings (`bbport.ini`), and caches are stored safely in `mlb17_userdata\` or next to `mlb17-run.exe`.

---

## Quick Controls

| PS4 Action | Keyboard | Controller (SDL3) |
| --- | --- | --- |
| Navigate menus | Arrow keys `↑ ↓ ← →` / `W A S D` | D-Pad / Left Stick |
| Confirm / skip video (`✕`) | `Enter`, `Space`, or `Z` | South button (A / `✕`) |
| Back (`○`) | `Backspace` or `X` | East button (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | X / Y |
| Options | `Tab` or `P` | Start / Menu |
| L1 / R1 and L2 / R2 | `Q` / `E` and `1` / `3` | LB / RB and LT / RT |
| Open graphics menu | `Insert` | `L3 + R3` |
| Toggle fullscreen | `Alt + Enter` | — |
| Close window | `Esc` | — |

---

## Known Limitations

- **Active development:** This is an early `0.x` milestone; visual glitches or performance variations can still occur depending on the stadium, game mode, and GPU driver.
- **CPU-bound frame rates:** On mid-range and high-end GPUs (such as an RX 6650 XT), MLB 17 is often limited by CPU/emulation work, so lowering internal resolution saves VRAM and GPU usage even when raw game FPS stays similar (use **FSR 3.1 Frame Generation** to boost smoothness further).
- **Audio:** Real-time PCM audio (such as intro videos) works through SDL3; some PS4 hardware-compressed audio streams (`libSceAjm` ATRAC9/MP3) do not yet have a full decoder.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **Host Integration:** `tools/mlb17_run.c` enables `BB_MLB_TEMPORAL=1` by default when unset; `src/gpu/bbgpu_bridge.c` implements Windows process restart (`CreateProcessA`) for the overlay Restart button.
- **Overlay & Live Settings (`scripts/bbgpu_dll_bridge.patch`):** Added `UpscalerFsr1 = 7` (`"fsr1"`), `fullscreen` persistence (`bbport.ini` / `BB_FULLSCREEN`), `output_res_generation`, `RcasAttenuation(sharpness)`, live telemetry atomics, 1:1 RCAS-only `FsrPass`, live SDL window resize + fullscreen toggle, presenter-side output scaling without double sharpening, dynamic `MLB The Show 17` overlay branding, and real active tags on the FPS HUD.
- **Real 4x MSAA Internal Resolution Scaling:** Added `color_resample_msaa.frag` and `SRC_MSAA=1` variants of `depth_resample.frag`, `SceneTargets::SetAllowMsaa`, `ResolveProxy`, `HasDirtyProxy`, `ResampleColorMsaa`, `skip_fill` on cleared attachments, and MSAA-safe `TemporalUpscaler::Run()` / `CaptureFrameGen()` / `UpscaleColors()` handling. Live verification confirmed real FSR 3.1 contexts at `1130x636 -> 1920x1080` (57.1 MB), `640x360 -> 1920x1080` (42.2 MB), `1280x720 -> 1920x1080` (63.0 MB), and `1920x1080 -> 1920x1080` (97.7 MB), with zero new Vulkan validation errors under `VK_LAYER_KHRONOS_validation`.
- **Stability & 8 GB VRAM Resilience:** Added `col_buf.NumSamples() != regs.depth_buffer.NumSamples()` guard in `vk_pipeline_cache.cpp`; defaulted `ObjectMotion` off for `CUSA06387` in `vk_object_motion.cpp` (override with `BB_OBJECT_MOTION=1`); added `UniqueImage` `vram_bytes` tracking, `Vram::urgent` signaling, non-budget retry, and `VMA_MEMORY_USAGE_AUTO_PREFER_HOST` fallback in `image.h`/`image.cpp`; enabled unconditional host fallback + urgent GC signaling in `buffer.cpp`; honored `Vram::urgent` and `pending_free_bytes` across non-`Legacy()` GPUs in `texture_cache.cpp`; extended 64 MiB VMA blocks to `local_heap <= 8_GB` in `vk_instance.cpp`; drained `PopPendingOperations()` and released unused `FsrPass` in `SceneTargets::SetSize()`.
- **Credits:** Upscaling algorithms originate from AMD FidelityFX SDK (FSR 1/3.1/4), native Vulkan FSR 3.1 port by FireBurn (`FSR-Vulkan`, MIT), `FsrPass` from shadPS4, and temporal/overlay architecture adapted from `bbport` / `bloodborne_pc` and `show24-pc` / `mlb_pc`.
- **Verification:** `libbbgpu.dll` rebuilt cleanly with all 4 new MSAA host shaders and bundled with debug symbols stripped; **17/17 CTest suites passing** on `windows-prod`; live stress test under `BB_TEST_VRAM_MB=2048` with automated preset cycling passed with zero fatal OOM or device-lost errors.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
