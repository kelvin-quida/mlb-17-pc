# MLB The Show 17 for PC (`v0.4.0`) — Colored Stadium Crowds, Full In-Game Audio (Commentary, Crowd & Music) & Image Decoding

Welcome to **`v0.4.0`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This release fixes the **all-white stadium crowds** so spectators now wear real team colors and outfits, adds **full built-in audio decoding** (commentary, crowd roars, stadium effects, and music), enables **real PNG & JPEG image decoding**, and improves **save-file and storage reliability** on Windows.

> **Important:** This download **does not contain** any game files, keys, or Sony firmware. You must provide your own legal copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. Fixed All-White Stadium Crowds (Real Team Jerseys, Shirts & Caps)
Previously, stadium spectators appeared dressed entirely in white even though their faces, skin, and hair rendered normally. The cause was **not** a graphics card bug — the game scans its `Crowd/Textures` folders at match load to discover clothing and cap colors, and our file layer did not yet support listing directories on Windows, so every shirt fell back to white.
- **Now fixed:** *MLB The Show 17* can list folders properly and load home team, away team, and generic crowd clothing and cap textures (along with any other game assets discovered by folder scan).

### 2. Full In-Game Audio: Commentary, Crowd Roars, Stadium Effects & Music
Previously, only uncompressed PCM audio (like the opening video) played, leaving compressed PS4 audio silent.
- **Now built in (no extra DLLs needed):**
  - **ATRAC9 decoding** for play-by-play commentary, crowd reactions, organ tracks, and stadium sound effects.
  - **MP3 decoding** for music and encoded audio streams.
  - **3D audio mixing (`Audio3d`)** so game audio objects are mixed into real-time stereo output through your default Windows speakers or headphones via SDL3.

### 3. Proper PNG & JPEG Image Decoding
In-game PNG and JPEG assets (such as UI artwork and decoded image buffers) previously returned "not implemented."
- **Now fixed:** Real PNG and JPEG decoding is built directly into the runtime, matching the PS4 SDK formats and supporting RGBA, BGRA, grayscale, custom row pitch, and downscale ratios.

### 4. Safer File Saving & Storage Reliability
Several quiet file-system differences between Windows and PS4 have been resolved to keep saving and streaming reliable:
- **Overwrite-safe file renaming on Windows:** replacing an existing save or temporary file now succeeds just like on PS4 instead of failing when the destination already exists.
- **File resizing (`ftruncate` / `truncate`) implemented:** games can shrink or extend writable files properly.
- **4x higher open-file limit (`512` concurrent files, up from `128`):** plenty of headroom for stadiums, crowds, and audio banks streaming together.
- **PS4-accurate read-only `O_CREAT` handling:** opening an existing file read-only on `/app0` with `O_CREAT` now succeeds instead of returning a read-only error.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.4.0-win64.zip`** — contains:
  - `mlb17-run.exe` — main executable to launch the game on PC (now with built-in ATRAC9, MP3, and PNG/JPEG decoders).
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
1. Extract the **entire** `mlb17-pc-v0.4.0-win64.zip` archive to a folder (e.g., `C:\Games\mlb17-pc\`).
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
- **Audio mixing:** `Audio3d` mixes objects into stereo output without full positional/HRTF spatialization yet.
- **Offline only:** PSN and online services are strictly disabled.

---

## Technical Summary (For Developers & Contributors)

- **VFS & `libkernel` (`src/hle/vfs.{h,c}`, `src/hle/libkernel_ext.c`):** Added `ORBIS_O_EXCL`, `ORBIS_O_DIRECTORY`, `ORBIS_DT_*` types, `VfsDirListing` (`FindFirstFileA`/`FindNextFileA` on Windows, `opendir`/`readdir` on POSIX), `VFS_MAX_FDS` raised from `128` to `512`, directory handling across `open`/`close`/`fstat`/`lseek`/`read`/`pread`/`write`, `hle_vfs_getdirentries()` + `sceKernelGetdirentries` / `sceKernelGetdents` (removing `NID_SYM_STUB`), FreeBSD read-only `O_CREAT` behavior, `MoveFileExA(..., MOVEFILE_REPLACE_EXISTING)` overwrite-safe rename on Windows, and real `hle_vfs_ftruncate()` / `hle_vfs_truncate()` (`_chsize_s` / `ftruncate`).
- **Audio Decoding (`src/hle/ajm.{h,c}`, `CMakeLists.txt`):** Vendored pure-C `LibAtrac9` (`third_party/LibAtrac9`, MIT) as static `lib_atrac9` and `minimp3` (`third_party/minimp3`, CC0). Fixed AJM batch builders (`Inline`, `Control`, `Run`, `RunSplit`) to return `void *`, implemented synchronous `sceAjmBatchStartBuffer` execution (`RIFF`, `CONTROL_RESET`, `CONTROL_INITIALIZE`, `SIDEBAND_GAPLESS` + loop, S16/S32/FLOAT interleaved & non-interleaved, full sideband order), real `0x8093xxxx` error codes, real `OrbisAjmMp3FrameInfo` + Sony FGH OFL parser, and added `sceAjmDecAt9ParseConfigData`, `sceAjmBatchJobRunBufferRa`, `sceAjmBatchCancel`, and `sceAjmInstanceCodecType` (19/19 symbols, zero `NID_SYM_PARTIAL`).
- **3D Audio Mixing (`src/hle/audio.c`):** Implemented per-port `Audio3d` object state (gain, passthrough L/R/stereo -3 dB, reset), S16/FLOAT PCM accumulation in `sceAudio3dObjectSetAttributes`, granule queue in `sceAudio3dPortAdvance`, and lazy internal stereo f32 `AudioOut` playback/pacing in `sceAudio3dPortPush` (closed cleanly on `sceAudio3dPortClose`, with lock-order safety and `BB_AUDIO3D_OBJECTS=0` toggle).
- **Image Decoding (`src/hle/imagedec.{h,c}`):** Vendored `stb_image.h` (`third_party/stb/stb_image.h`, Public Domain / MIT). Updated PNG/JPEG structs to real PS4 SDK ABI (`_Static_assert` verified), implemented real `scePngDecDecode` and `sceJpegDecDecode` (RGBA, BGRA, Y8, pitch, alpha fill, downscale ratio 1/2/4/8), and removed `NID_SYM_STUB`.
- **Verification:** Expanded unit tests in `tests/test_vfs.c`, `tests/test_hle_audio_ajm.c`, `tests/test_hle_sys_pad_img.c`, and `tests/test_hle_kernel_libc.c` (`167` kernel/POSIX symbols). Rebuilt cleanly on `windows-prod` with **17/17 CTest suites passing** and smoke-tested `dist\mlb17-pc-v0.4.0-win64.zip`.
- **Credits:** Architecture and ABI contracts cross-referenced with `ChronoRixun/show24-pc` (`runtime_file.c`, `runtime_ajm.c`, `runtime_mlb.c`, `runtime_imagedec.c`, GPL-2.0-or-later) and `shadPS4`.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
