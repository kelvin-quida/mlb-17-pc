# Installation & Setup Guide — MLB The Show 17 for PC (`v0.6.2`)

Thank you for downloading `mlb17-pc-v0.6.2-win64`! Follow the steps below to install and run *MLB The Show 17* (`CUSA06387`) on Windows 64-bit.

---

## 1. System Requirements

- **Operating System:** Windows 10 or Windows 11 (64-bit)
- **Graphics Card:** GPU with updated drivers and **Vulkan 1.3** support (AMD, NVIDIA, or Intel)
- **Required Runtime:** [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- **Game Files:** Your own legally obtained, extracted copy of *MLB The Show 17* (`CUSA06387`)

> **Important:** This package does **not** include the game itself, decryption keys, or PS4 firmware.

---

## 2. Files in This Folder

Keep all files and subfolders together in the same directory:

- `MLB17Launcher.exe` — standalone one-click Windows GUI launcher (**recommended**)
- `mlb17-run.exe` — main runtime executable that launches the game
- `mlb17-inspect.exe` — optional read-only inspection tool for game files
- `SDL3.dll` — required library for windowing, gamepads, and audio (**do not delete or move**)
- `bbgpu\` — default Vulkan graphics renderer and its runtime DLLs (**keep next to `mlb17-run.exe`**)
- `recomplauncher.json` — manifest for integration with **RecompLauncher**
- `README.md` — this installation guide
- `RELEASE_NOTES.md` — what is new and known limitations in `v0.6.2`
- `LICENSE` & `NOTICE.md` — open-source license and credits

---

## 3. Installation Steps

1. **Extract the entire `.zip` archive** to a simple folder without special permissions (for example, `C:\Games\mlb17-pc\`). Do **not** run executables directly from inside the `.zip` viewer.
2. **Verify your game folder:** Make sure your extracted *MLB The Show 17* folder contains at least:
   - `eboot.bin`
   - `sce_sys\param.sfo` (`CUSA06387`)
   - `sce_module\libc.prx`
   - `sce_module\libSceFios2.prx`
   - `PS4\ffmpeg.prx`
3. **Install the VC++ Redistributable** (if not already installed on your PC) using the link in Section 1.
4. **Update your GPU driver** so Vulkan 1.3 is properly supported.

---

## 4. How to Run

### Option 1 — Windows Launcher (`MLB17Launcher.exe`, Recommended)
1. Open **`MLB17Launcher.exe`**.
2. Click **Game Folder…** and select your extracted **`CUSA06387`** folder (containing `eboot.bin`).
3. *(Optional)* Open **Settings** to configure Resolution (`720p`–`4K`), Fullscreen, VSync, Unlock FPS, Upscaler, Quality, and PS4 Pro Mode.
4. Click **`PLAY`**.

### Option 2 — RecompLauncher
This package includes `recomplauncher.json`. When launched through **RecompLauncher**, it automatically validates your `CUSA06387` folder, stores saves and `bbport.ini` inside RecompLauncher's `{data}` directory, and exposes Display, Graphics, Upscaler, Frame Generation, and PS4 Pro (Neo) Mode settings.

### Option 3 — PowerShell Command Line
1. Open the folder where you extracted `mlb17-pc-v0.6.2-win64`.
2. Click the File Explorer address bar, type `powershell`, and press **Enter**.
3. Run the command below, replacing `C:\path\to\CUSA06387` with the full path to your game folder:

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

> **Tip:** If your folder path contains spaces, keep the double quotes `"..."` around it.

### Useful Launch Options

- **Unlock FPS (gameplay unlocked, menus/loading/FMV capped at 60 FPS):**
  ```powershell
  .\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --unlock-fps --timeout-ms 0
  ```
- **PS4 Pro (Neo) mode at 1440p or 4K:**
  ```powershell
  .\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --ps4-pro --resolution=3840x2160 --timeout-ms 0
  ```
- **Set display and upscaler options directly:**
  ```powershell
  .\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --fullscreen --resolution=1920x1080 --upscaler=fsr3 --upscale-preset=1 --timeout-ms 0
  ```
- **Use the built-in renderer (`native`) instead of `bbgpu`:**
  ```powershell
  .\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --renderer native --timeout-ms 0
  ```
- **Save diagnostic logs for a bug report:**
  ```powershell
  .\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --profile full --timeout-ms 0
  ```

### In-Game Graphics Menu (`Insert` or `L3 + R3`)
While playing with the default `bbgpu` renderer, press **`Insert`** on your keyboard (or **`L3 + R3`** on your controller) to open the live settings overlay:
- Switch upscalers (**Off** = original 4x MSAA, **FSR 3.1**, **FSR 4**, **FSR 4.1.2 Lite**, **FSR 1 Spatial**, or **TAA**) and resolution presets (**Native AA**, **Quality**, **Balanced**, **Performance**, **Ultra Performance**) live.
- *Note:* Optional FSR 4 / FSR 4.1.2 Lite shader packs are not bundled in the release ZIP. You can download them directly in **`MLB17Launcher.exe`** (Settings → **FSR 4 Neural Upscalers**) or check the optional boxes during **RecompLauncher** setup — no Python or Vulkan SDK needed. Otherwise, selecting FSR 4 automatically falls back to built-in **FSR 3.1**.
- Adjust **Sharpness**, **Output resolution** (`720p`–`4K`), **Frame Generation (FSR 3.1)**, and **Fullscreen** (`Alt + Enter`).
- Changes save automatically to `bbport.ini`.

### Where Save Data Is Stored
Your original game folder is accessed strictly **read-only**. Local save files, pipeline caches, and optional diagnostic reports are created automatically inside `mlb17_userdata\` next to `mlb17-run.exe` (or inside RecompLauncher's `{data}` directory).

---

## 5. Controls

You can use either a **keyboard** or any **SDL3-compatible USB/Bluetooth controller** (Xbox, PlayStation, etc.):

| PS4 Button | Keyboard | Controller |
| --- | --- | --- |
| D-Pad (navigate menus) | Arrow keys `↑ ↓ ← →` | D-Pad |
| Left Analog Stick | `W A S D` | Left Stick |
| Cross (`✕` — confirm / skip video) | `Enter`, `Space`, or `Z` | South (A / `✕`) |
| Circle (`○` — back) | `Backspace` or `X` | East (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | West / North (X / Y) |
| Options | `Tab` or `P` | Start / Menu |
| Touchpad | `T` | Touchpad / Back / View |
| L1 / R1 | `Q` / `E` | LB / RB |
| L2 / R2 | `1` / `3` | LT / RT |
| In-game graphics menu | `Insert` | `L3 + R3` |
| Toggle fullscreen | `Alt + Enter` | — |
| Close game window | `Esc` | — |

---

## 6. Troubleshooting

- **`SDL3.dll was not found`:** Make sure you extracted the **entire** `.zip` archive and kept `SDL3.dll` in the same folder as `mlb17-run.exe`.
- **`bbgpu unavailable` warning:** Make sure the `bbgpu\` subfolder sits next to `mlb17-run.exe`. Without it, the runner automatically falls back to `--renderer native`.
- **`VCRUNTIME140.dll` or `MSVCP140.dll` missing:** Install the [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).
- **Window fails to open / Vulkan error:** Update your GPU driver and confirm your graphics card supports **Vulkan 1.3**.
- **No music or sound effects:** Full PCM, **ATRAC9** (commentary/crowd/SFX), **MP3** (music), and **Audio3d** object mixing are built in via SDL3. If you hear no audio, check that a default playback device is active in Windows sound settings and that `SDL3.dll` sits next to `mlb17-run.exe`.
- **Where are launcher logs?** Check `%APPDATA%\MLB17Launcher\last_run.log`.

---

## 7. Verify Download Integrity (Optional)

To verify your download matches the official release, compare the output of:

```powershell
Get-FileHash -Algorithm SHA256 "mlb17-pc-v0.6.2-win64.zip"
```

with the hash listed in `SHA256SUMS.txt` on the GitHub Release page.

---

## License

Licensed under **GPL-2.0-or-later**. See `LICENSE` and `NOTICE.md` for details.
