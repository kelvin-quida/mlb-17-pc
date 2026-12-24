# MLB The Show 17 for PC (`v0.1.0`) — First Interactive Main Menu, Vulkan Renderer & Real-Time Audio

This is the **first public release (`v0.1.0`)** of the native compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4) on **Windows 64-bit**.

The goal of this release is to showcase the game booting cleanly on PC, playing video and audio in real time, and reaching the **interactive Main Menu** with keyboard and controller support — running directly on **Vulkan 1.3** without interpreted CPU emulation.

---

## What Works Today

- **Real-time intro video (FMV):** Opening cinematics and studio logos decode and display directly in the Vulkan window at the proper pace.
- **Real-time Windows audio:** Live PCM audio output powered by SDL3 routed to your default playback device, including automatic 7.1-to-stereo downmixing and per-channel volume control.
- **Complete startup flow:** Moves cleanly through legal/trademark screens, auto-save/loading screens, and the experience level selector (`VETERAN PLAYER` / `NOVICE PLAYER`).
- **Interactive Main Menu:** Renders and lets you navigate all main hub sections (*Road to the Show*, *Diamond Dynasty*, *Franchise*, *Play Now*, *My Locker*, and *Mini Modes*) at ~40+ FPS.
- **Responsive, resizable window:** Clicking, dragging, maximizing, or resizing the window no longer freezes the app or triggers Windows `(Not Responding)`.
- **Plug-and-play controls:** Works with keyboard and SDL3-compatible USB/Bluetooth controllers (tested with Xbox 360 Controller).
- **Safe read-only game access:** Your original game dump is never modified; saves and temporary files live separately in `mlb17_userdata\`.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.1.0-win64.zip`** — contains:
  - `mlb17-run.exe` — main executable to launch the game on PC.
  - `mlb17-inspect.exe` — read-only inspection utility for game files.
  - `SDL3.dll` — windowing, controller input, and audio library.
  - `README.md` — step-by-step installation and usage instructions.
  - `RELEASE_NOTES.md`, `LICENSE`, and `NOTICE.md`.
- **`SHA256SUMS.txt`** — SHA-256 checksum to verify download integrity.

---

## How to Download and Run (Step by Step)

### Requirements
- Windows 10 or Windows 11 (64-bit)
- Graphics card with updated drivers and **Vulkan 1.3** support
- [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Your own legal copy of *MLB The Show 17* (`CUSA06387`) extracted to a local folder

### Installation & Launch
1. Download `mlb17-pc-v0.1.0-win64.zip` and extract it to a folder (for example, `C:\mlb17-pc`).
2. Open **PowerShell** inside the extracted folder (or check the included `README.md` for full setup and troubleshooting steps).
3. Run the command below, replacing the path with your actual game folder:

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

### Quick Controls

| PS4 Action | Keyboard | Controller |
| --- | --- | --- |
| Navigate menus | Arrow keys `↑ ↓ ← →` / `W A S D` | D-Pad / Left Stick |
| Confirm / skip video (`✕`) | `Enter`, `Space`, or `Z` | South button (A / `✕`) |
| Back (`○`) | `Backspace` or `X` | East button (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | X / Y |
| Options | `Tab` or `P` | Start / Menu |
| L1 / R1 and L2 / R2 | `Q` / `E` and `1` / `3` | LB / RB and LT / RT |
| Exit | `Esc` | — |

---

## Known Limitations in This Early Release

Because this is the first public milestone (`v0.1.0`), several areas are still under active development:

- **3D in-stadium gameplay:** Entering live 3D game modes (*Play Now*, *Home Run Derby*, etc.) has not been validated yet and may crash or show graphical glitches.
- **Hardware-compressed audio (ATRAC9/MP3):** Real-time PCM audio (such as the opening FMV) plays on Windows, but music or sound effects that rely on PS4 hardware decoding (`libSceAjm`) do not yet have a full decoder and may be silent in menus.
- **Offline only:** PSN and online game services are disabled.
- **Minor skipped draws:** Roughly `1.9%` of Frontend draw calls are still skipped as GCN shader and compute support continues to grow.

---

## Technical Summary (for Developers & Enthusiasts)

- **Native x86-64 execution:** Loads and relocates `libc.prx`, `libSceFios2.prx`, `ffmpeg.prx`, and `eboot.bin` (`59,384/59,384` relocations resolved), applies `FS → GS` TLS patching, and uses VEH demand paging with zero-syscall `hle_vmem_is_mapped` checks.
- **HLE layer:** **619 registered symbols** (kernel, VFS, sync/threads, `VideoOut`, `GnmDriver`, ABI-verified `Pad`, `UserService`, `AudioOut`/`Audio3d`, `Ajm`, `Imagedec`, `Json2`, and offline stubs).
- **Vulkan 1.3 Graphics (`VideoCore`):** PM4 stream decoding, GCN → SPIR-V recompiler (`sirit`) with structured CFG (`OpLoopMerge` / `OpSelectionMerge` / `OpSwitch`), `EXEC`-predication, `MIMG 0x25`, dynamic depth attachments (`D16_UNORM` / `D32_SFLOAT`), `CB_RESOLVE`, `BC 1D-Thin` detiling, full `CB_BLEND0_CONTROL` blending, and a persistent `512 MiB` VMA large-buffer cache.
- **Windowing & Audio (SDL3):** Dedicated Win32/SDL3 main-thread event loop, deadlock-free swapchain recreation on resize/maximize, and a decoupled `mlb17_audio` backend with per-port `SDL_AudioStream`, 7.1-to-stereo downmixing, NaN/Inf guarding + clamping, and queue-based pacing.
- **Verification:** **0 compiler warnings** and **16/16 CTest suites passing** on both `windows-diag` and `windows-prod`, plus `spirv-val` (Vulkan 1.3) validation for `SIMPLE.FXBPS4`, `SPRITE.FXBPS4`, and `DOF.FXBPS4`.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
