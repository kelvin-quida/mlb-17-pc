# Installation & Setup Guide — MLB The Show 17 for PC (`v0.1.0`)

Thank you for downloading `mlb17-pc-v0.1.0-win64`! Follow the steps below to install and run *MLB The Show 17* (`CUSA06387`) on Windows 64-bit.

---

## 1. System Requirements

- **Operating System:** Windows 10 or Windows 11 (64-bit)
- **Graphics Card:** GPU with updated drivers and **Vulkan 1.3** support (AMD, NVIDIA, or Intel)
- **Required Runtime:** [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- **Game Files:** Your own legally obtained, extracted copy of *MLB The Show 17* (`CUSA06387`)

> **Important:** This package does **not** include the game itself, decryption keys, or PS4 firmware.

---

## 2. Files in This Folder

Keep all files together in the same folder:

- `mlb17-run.exe` — launches the game
- `mlb17-inspect.exe` — optional read-only inspection tool for game files
- `SDL3.dll` — required library for windowing, gamepads, and audio (**do not delete or move**)
- `README.md` — this installation guide
- `RELEASE_NOTES.md` — what works and known limitations in `v0.1.0`
- `LICENSE` & `NOTICE.md` — open-source license and credits

---

## 3. Installation Steps

1. **Extract the entire `.zip` archive** to a simple folder without special permissions (for example, `C:\Games\mlb17-pc\`). Do **not** run `mlb17-run.exe` directly from inside the `.zip` viewer.
2. **Verify your game folder:** Make sure your extracted *MLB The Show 17* folder contains at least:
   - `eboot.bin`
   - `sce_module\libc.prx`
   - `sce_module\libSceFios2.prx`
   - `PS4\ffmpeg.prx`
3. **Install the VC++ Redistributable** (if not already installed on your PC) using the link in Section 1.
4. **Update your GPU driver** so Vulkan 1.3 is properly supported.

---

## 4. How to Run

1. Open the folder where you extracted `mlb17-pc-v0.1.0-win64`.
2. Click the File Explorer address bar, type `powershell`, and press **Enter**.
3. Run the command below, replacing `C:\path\to\CUSA06387` with the full path to your game folder:

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

> **Tip:** If your folder path contains spaces, keep the double quotes `"..."` around it.

### Optional: Create a One-Click Launcher (`.bat`)
If you prefer double-clicking to start the game, create a file named `Play_MLB17.bat` in this same folder with the following content (adjusting the path to your game):

```bat
@echo off
"%~dp0mlb17-run.exe" "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
pause
```

### Where Save Data Is Stored
Your original game folder is accessed strictly **read-only**. Local save files and temporary runtime data are created automatically inside a `mlb17_userdata\` subfolder next to `mlb17-run.exe`.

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
| L1 / R1 | `Q` / `E` | LB / RB |
| L2 / R2 | `1` / `3` | LT / RT |
| Close game window | `Esc` | — |

---

## 6. Troubleshooting

- **`SDL3.dll was not found`:** Make sure you extracted the **entire** `.zip` archive and kept `SDL3.dll` in the same folder as `mlb17-run.exe`.
- **`VCRUNTIME140.dll` or `MSVCP140.dll` missing:** Install the [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).
- **Window fails to open / Vulkan error:** Update your GPU driver and confirm your graphics card supports **Vulkan 1.3**.
- **No music or sound effects in menus:** PCM audio (such as the opening video) plays in real time, while some PS4 hardware-compressed audio streams (`libSceAjm` ATRAC9/MP3) are not yet decoded in `v0.1.0`.
- **Crashes when entering a 3D stadium match:** In `v0.1.0`, live gameplay is confirmed through the opening video and the **Main Menu**. In-stadium 3D gameplay is planned for future updates.

---

## 7. Verify Download Integrity (Optional)

To verify your download matches the official release, compare the output of:

```powershell
Get-FileHash -Algorithm SHA256 "mlb17-pc-v0.1.0-win64.zip"
```

with the hash listed in `SHA256SUMS.txt` on the GitHub Release page.

---

## License

Licensed under **GPL-2.0-or-later**. See `LICENSE` and `NOTICE.md` for details.
