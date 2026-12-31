# MLB The Show 17 for PC (`v0.6.2`) — Persistent FSR 4 Shaders Across Updates & Clearer Launcher Upscaler State

Welcome to **`v0.6.2`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This focused update fixes two usability issues in **`MLB17Launcher.exe`** discovered right after `v0.6.1`:
1. **FSR 4 / FSR 4.1.2 Lite shaders downloaded through the launcher now persist across updates** (stored in `%APPDATA%\MLB17Launcher\`, so extracting a new release ZIP never wipes them).
2. **`FSR 4` and `FSR 4 Lite` buttons are now clearly disabled until their shaders are installed** — no more confusing state where an upscaler appears selectable while still showing `Not installed`.

> **Important:** This download **does not contain** any game files, keys, Sony firmware, or third-party AMD shader binaries. You must provide your own legally obtained copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. FSR 4 & FSR 4.1.2 Lite Shaders Now Survive Release Updates
Previously, clicking **Download** in `MLB17Launcher.exe` saved shaders inside the release folder's `bbgpu\` subfolder — which meant extracting a newer version forced you to download them again, and the launcher couldn't detect shaders already placed in another supported folder.
- **Now:** GUI downloads are saved permanently to **`%APPDATA%\MLB17Launcher\fsr4_shaders\`** and **`%APPDATA%\MLB17Launcher\fsr4_lite_shaders\`**, so every future release detects them automatically (even in read-only install folders).
- The launcher automatically searches, in order: `bbgpu\`, next to `mlb17-run.exe`, `mlb17_userdata\`, and `%APPDATA%\MLB17Launcher\`, and passes the resolved path via `BB_FSR4_DIR` / `BB_FSR4_LITE_DIR`.

### 2. Disabled FSR 4 / FSR 4 Lite Buttons Until Installed
Previously, you could still click (or keep selected from an older `launcher.ini`) **`FSR 4`** or **`FSR 4 Lite`** even when the card below said **`Not installed`**.
- **Now:** Uninstalled FSR 4 pills are visibly dimmed and non-clickable in **Settings → Graphics → Upscaler**.
- If an older `launcher.ini` had `fsr4` or `fsr4_lite` saved while shaders are missing, the launcher safely displays and uses **FSR 3.1** in memory without overwriting your saved preference — and unlocks the button automatically the moment the download finishes.

### 3. Includes Everything From `v0.6.1` and Earlier
- **One-click native C++ downloader** for FSR 4.1.2 Lite and FSR 4 (v07) inside `MLB17Launcher.exe` (`v1.1.1`) and **RecompLauncher Easy Setup** (`prepare` + `prepare.options` in `recomplauncher.json`) with zero Python or Vulkan SDK required.
- **PS4 Pro (Neo) 4K mode**, **black-screen fade fixes**, **ThinLTO + PGO `bbgpu.dll` speedups**, optional **`--unlock-fps`**, adaptive SDL3 audio pacing, Touchpad input, and live in-game graphics overlay (**`Insert` / `L3 + R3`**).

---

## What Is Included in the Download (`dist`)

- **`mlb17-pc-v0.6.2-win64.zip`** — contains:
  - `MLB17Launcher.exe` (`v1.1.1`) — standalone Windows launcher with persistent FSR 4 downloader and multi-path detection.
  - `mlb17-run.exe` — main runtime executable.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library (**keep next to the executables**).
  - `bbgpu\` — default Vulkan graphics backend and runtime DLLs (**keep next to `mlb17-run.exe`**).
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
1. Extract the **entire** `mlb17-pc-v0.6.2-win64.zip` archive to a writable folder.
2. Run **`MLB17Launcher.exe`** and pick your extracted **`CUSA06387`** folder.
3. *(Optional)* Open **Settings → FSR 4 Neural Upscalers** and click **Download** once — shaders are saved permanently in `%APPDATA%\MLB17Launcher\` and unlock the `FSR 4` / `FSR 4 Lite` buttons immediately.
4. Click **`PLAY`**.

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

- **Launcher (`launcher/main.cpp`, `v1.1.1`):**
  - Replaced single-folder lookup with ordered multi-path resolution (`ResolveFsr4Dir`, `ResolveFsr4LiteDir`): `<runtimeDir>\bbgpu\`, `<runtimeDir>\`, `<userDataDir>\`, `%APPDATA%\MLB17Launcher\`.
  - Switched GUI download target to persistent `%APPDATA%\MLB17Launcher\fsr4*_shaders` (`Fsr4InstallDir`, `Fsr4LiteInstallDir`) and default `--prepare` directory when `--out-dir` is omitted.
  - Added `UpscalerAvailable(idx)` and `RefreshFsr4Status()` to disable uninstalled `FSR 4` / `FSR 4 Lite` pills (and fall back in memory to `FSR 3.1` without clobbering `launcher.ini`), unlocking automatically on `WM_FSR4_DONE`.
- **Verification:** `cmake --build --preset windows-prod` OK (0 warnings), `ctest --preset windows-prod --output-on-failure` **17/17** passed, headless `--prepare` smoke test `EXIT=0`.

---

## Legal Notice

This project **does not include** or redistribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or vendor-extracted AMD shader/model binaries. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
