# MLB The Show 17 for PC (`v0.6.3`) — 4K Frame Generation Fix, Flicker-Free HUD & Lower 4K VRAM Usage

Welcome to **`v0.6.3`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This update makes **Frame Generation** work reliably at **4K** (and every other resolution), eliminates **HUD/scoreboard flickering** while generating extra frames, and lowers **GPU memory (VRAM) usage** in 4K:
1. **Frame Generation now works properly in 4K** (no longer stuck on *"Waiting for 3D scene"* when high-resolution Native UI composition activates).
2. **HUD, scoreboard, and strike zone no longer flicker** during Frame Generation thanks to automatic **HUD-less separation**.
3. **~265 MB less VRAM used in 4K with FSR 3 (2x)** by allocating only the frame buffers actually needed.

> **Important:** This download **does not contain** any game files, keys, Sony firmware, or third-party AMD shader binaries. You must provide your own legally obtained copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. Frame Generation Now Works Properly in 4K (and With High-Res Native UI)
Previously, Frame Generation worked at **2K (`2560x1440`)** in PS4 Pro mode, but stayed stuck on **`Status: Waiting for 3D scene`** at **4K (`3840x2160`)**. That happened because whenever the output resolution was higher than the game's native resolution, the renderer enabled high-resolution **Native UI** composition (`DisplayOverride`), and an old safety check skipped Frame Generation on that path.
- **Now:** That check has been removed — both **FSR 3.1** and **DLSS Frame Generation** work seamlessly across `720p`, `1080p`, `1440p`, and `4K`, with or without Native UI composition.

### 2. No More Flickering HUD, Scoreboard, or Strike Zone During Frame Generation
Previously, the scoreboard, pitch indicator, strike zone, and menus were already drawn onto the image before Frame Generation created the in-between frames. Because the 3D field moved behind them, the interpolated frames warped or blurred the UI while real frames drew it sharply — causing noticeable **flickering**.
- **Now:** `v0.6.3` automatically separates the **3D scene** from MLB 17's **UI layer** before Frame Generation runs. **FSR 3.1** interpolates only the clean 3D field and players, and then the sharp, untouched HUD is placed cleanly on top of every generated frame (and **DLSS Frame Generation** receives the clean HUD-less input natively).

### 3. Lower GPU Memory (VRAM) Usage in 4K (~265 MB Saved With FSR 3)
Previously, the renderer allocated **3** extra full-resolution generated-frame buffers per swapchain frame even when **FSR 3.1 (2x)** only needed **1**. At 4K, that wasted around **265 MB of VRAM**.
- **Now:** Only the buffers required by the selected Frame Generation mode are allocated (1 per swapchain frame for FSR 3 2x), giving 8 GB GPUs (such as the RX 6650 XT, RTX 3060, or RTX 4060) extra headroom in 4K.

### 4. Includes Everything From `v0.6.2` and Earlier
- **Persistent FSR 4 & FSR 4.1.2 Lite shaders** stored in `%APPDATA%\MLB17Launcher\` so they survive release updates, with uninstalled FSR 4 buttons cleanly disabled until downloaded.
- **One-click native C++ downloader** inside `MLB17Launcher.exe` and **RecompLauncher Easy Setup** (`prepare` + `prepare.options` in `recomplauncher.json`) with zero Python or Vulkan SDK required.
- **PS4 Pro (Neo) 4K mode**, **black-screen fade fixes**, **ThinLTO + PGO `bbgpu.dll` speedups**, optional **`--unlock-fps`**, adaptive SDL3 audio pacing, Touchpad input, and live in-game graphics overlay (**`Insert` / `L3 + R3`**).

---

## What Is Included in the Download (`dist`)

- **`mlb17-pc-v0.6.3-win64.zip`** — contains:
  - `MLB17Launcher.exe` (`v1.1.1`) — standalone Windows launcher with persistent FSR 4 downloader and multi-path detection.
  - `mlb17-run.exe` — main runtime executable.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library (**keep next to the executables**).
  - `bbgpu\` — default Vulkan graphics backend and runtime DLLs with the 4K Frame Generation & HUD-less fixes (**keep next to `mlb17-run.exe`**).
  - `recomplauncher.json` — RecompLauncher manifest with `prepare` + `prepare.options`.
  - `README.md`, `RELEASE_NOTES.md`, `LICENSE`, and `NOTICE.md`.
- **`SHA256SUMS.txt`** — SHA-256 checksum to verify your download is intact.

---

## How to Run (Step by Step)

### System Requirements
- **Windows 10 or Windows 11 (64-bit)**
- Graphics card with updated drivers and **Vulkan 1.3** support
- [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Your own legally obtained, extracted copy of *MLB The Show 17* (`CUSA06387`)

### Option 1 — Standalone Windows Launcher (Recommended)
1. Extract the **entire** `mlb17-pc-v0.6.3-win64.zip` archive to a writable folder.
2. Run **`MLB17Launcher.exe`** and pick your extracted **`CUSA06387`** folder.
3. *(Optional)* Open **Settings → FSR 4 Neural Upscalers** and click **Download** once — shaders are saved permanently in `%APPDATA%\MLB17Launcher\` and unlock the `FSR 4` / `FSR 4 Lite` buttons immediately.
4. Click **`PLAY`** and toggle **Frame generation: FSR 3 (any GPU)** in the in-game menu (**`Insert` / `L3 + R3`**).

### Option 2 — RecompLauncher
Open **MLB The Show 17** in **RecompLauncher**. During Easy Setup, pick your `CUSA06387` folder and optionally tick **FSR 4.1.2 Lite** and/or **FSR 4 (v07)** to install them persistently into `{data}`.

### Option 3 — Command Line
```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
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
- **FSR 4 / FSR 4.1.2 Lite:** Downloaded on demand (internet required for the first-time download). Built-in **FSR 3.1**, **FSR 1**, **TAA**, and **Frame Generation** work out of the box.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **`bbgpu` (`third_party/bbgpu_src`, branch `mlb17`):**
  - `vk_presenter.{h,cpp}`: removed the `!upscaled` guard gating `FrameGenerator::Generate(...)` so Frame Generation runs alongside `DisplayOverride` / `MlbOutputComposition`; changed `EnsureGenerated(frame, count)` to allocate only the outputs required by the active provider (`1` for FSR 3 2x, `multiplier - 1` for DLSS).
  - `vk_frame_generation.{h,cpp}`, `vk_temporal_upscaler.{h,cpp}`, `vk_rasterizer.{h,cpp}`: added automatic MLB 17 HUD-less separation — detects the UI texture sampled by the display pass (`IsDisplayUiSampled`), replays opaque composite display draws into `hudless_image` with a 1×1 transparent `{eZero}` dummy UI view (`BeginHudlessTarget` / `EndHudlessTarget`), and provides a pre-UI copy fallback (`CaptureMlbDisplayHudless`) for blended UI draws, feeding existing `ComposeUi` / `frame_gen_ui.comp` and DLSS native HUD-less inputs.
- **Verification:** `build_bbgpu.ps1 -Pgo use` OK, `cmake --build --preset windows-prod` OK, `ctest --preset windows-prod --output-on-failure` **17/17** passed.

---

## Legal Notice

This project **does not include** or redistribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or vendor-extracted AMD shader/model binaries. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
