# MLB The Show 17 for PC (`v0.4.1`) — Fixed Pitch-Black Baseball Lighting & Safe Auto-Exposure Sync

Welcome to **`v0.4.1`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This maintenance release fixes a major visual bug where the **baseball rendered as a solid black circle** during pitches and in-game action, while keeping performance smooth and avoiding GPU crashes.

> **Important:** This download **does not contain** any game files, keys, or Sony firmware. You must provide your own legal copy of *MLB The Show 17* (`CUSA06387`).

---

## What's Fixed (Explained Simply)

### 1. Fixed the Solid Black Baseball During Pitches and Gameplay
Previously, even though stadiums, players, lighting, and textures rendered normally, the baseball itself appeared completely pitch-black (`RGB = 0, 0, 0`) against the field and batter's eye.

**Why it happened (in plain words):**
- Every frame, *MLB The Show 17* calculates the stadium's **auto-exposure (brightness)** on the graphics card (`GPU`) and expects the `CPU` to read that tiny brightness result back from memory before sending lighting settings to the baseball shader.
- Because GPU-to-CPU buffer readbacks are off by default for performance reasons, the CPU always read `0.0` for that exposure value and passed `0.0` into the baseball lighting buffer.
- The baseball shader divided by that `0.0` exposure value, producing invalid infinity (`+inf`) brightness that the final tone-mapper turned into pure black (`0.0`), while the rest of the stadium read exposure directly on the GPU and looked normal.

**What `v0.4.1` changes:**
- The renderer now sends **that single brightness value** (`48` bytes, once per frame) back from the GPU to the CPU automatically for *MLB The Show 17* (`CUSA06387`).
- As a result, the baseball now shows its **real white leather, seams, shadows, and stadium lighting** properly.

### 2. Crash-Free & Full Speed (No Global Buffer Readback Overhead)
Turning on global GPU buffer readbacks (`BB_READBACK_SMALL_BUFFERS=1`) caused severe slowdowns (`~16 FPS`) and `VK_ERROR_DEVICE_LOST` GPU crashes because it also copied dozens of short-lived scratch buffers inside the game's recycled per-frame memory pool.
- **Targeted fix:** `v0.4.1` only reads back the **one fixed-address auto-exposure buffer (`48` bytes)** and skips temporary scratch buffers — fixing the baseball without tanking FPS or causing GPU crashes.

### 3. Includes All Improvements From `v0.4.0`
- **Colored stadium crowds** (real home, away, and generic jerseys, shirts, and caps).
- **Full built-in audio** (ATRAC9 commentary/crowd/SFX, MP3 music, and Audio3d stereo mixing via SDL3).
- **Real PNG & JPEG image decoding** and safer Windows file saving/renaming.
- **Live in-game graphics menu (`Insert` / `L3 + R3`)** with FSR 3.1, FSR 1, TAA, Frame Generation, resolution scaling, and optional `--unlock-fps`.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.4.1-win64.zip`** — contains:
  - `mlb17-run.exe` — main executable to launch the game on PC.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library.
  - `bbgpu\` — default Vulkan graphics backend (updated with the `v0.4.1` baseball auto-exposure fix) and its required runtime DLLs (**keep this folder next to `mlb17-run.exe`**).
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
1. Extract the **entire** `mlb17-pc-v0.4.1-win64.zip` archive to a folder (e.g., `C:\Games\mlb17-pc\`).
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

Your original game folder is accessed **read-only**. Save data, settings (`bbport.ini`), and caches are stored safely in `mlb17_userdata\` next to `mlb17-run.exe`.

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
- **Audio mixing:** `Audio3d` mixes objects into stereo output without full positional/HRTF spatialization yet.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **Root Cause (`FragmentMainGameBallLighting`, PS `0x9cae7554`):** All `GAMEBALL.PS4` geometry (`559` vertices, clean UVs) and `BALLTEXTURES.TX4` VRAM uploads (`ball-color` BC1 SRGB, `ball-normal` BC7 UNORM) were intact. GPU frame capture confirmed compute shader `0xfb6421ce` (`Compute8x8Average`) writes scene auto-exposure to persistent slot 2 (`48` bytes at `0x107fbb41d0`). The CPU copied `0x107fbb41d0[0]` (`0.0` without readback) into `UFP_ParameterBuffer_Lighting[40]` (`UFP_ExposureControls.x`). `0x9cae7554` computes `1.0 / UFP_ExposureControls.x` -> `+inf`, which passes `BbNanGuard` (`isnan` only) and yields `NaN` -> `[0, 0, 0]` black in tonemapping (`0xfd22a66c`).
- **Targeted `bbgpu` Fix (`third_party/bbgpu_src`, commit `2af7f9f` on branch `mlb17`):** Updated `Rasterizer::NoteSmallWrittenBuffers` in `gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp` to automatically enqueue only the `48`-byte written buffer output (slot 2) of compute shader `0xfb6421ce` when `GameSerial() == "CUSA06387"` (opt-out via `BB_READBACK_SMALL_BUFFERS=0` or `BB_MLB17_EXPOSURE_READBACK=0`). Slot 1 (`32`-byte transient scratch in `PMP`) and unrelated compute shaders remain excluded, preventing async `bb:Landing` `TryWriteBacking` collisions with recycled ring memory and preserving full performance.
- **Packaging & Verification:** Built `windows-prod` (`CMakeLists.txt` bumped to `0.4.1`), verified unit tests with `ctest --preset windows-prod --output-on-failure`, and packaged `dist\mlb17-pc-v0.4.1-win64.zip` + `dist\SHA256SUMS.txt` via `tools\package_dist.ps1`.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
