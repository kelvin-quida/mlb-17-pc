# MLB The Show 17 for PC (`v0.2.0`) — New Default Graphics Engine, Optional Unlocked FPS & Better Stability

Welcome to **`v0.2.0`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This update brings a **major upgrade to graphics rendering**, a new **optional Unlocked Frame Rate mode** designed to keep menus safe while freeing gameplay FPS, **better crash protection on Windows**, and **built-in diagnostic tools** to make tracking down future bugs much easier.

> **Important:** Just like `v0.1.0`, this download **does not contain** any game files, keys, or Sony firmware. You must provide your own legal copy of *MLB The Show 17* (`CUSA06387`).

---

## What's New (Explained Simply)

### 1. New Default Graphics Engine (`bbgpu`) for Better Compatibility
Until now, the project only used its early built-in renderer. In `v0.2.0`, the game now uses the **`bbgpu` Vulkan renderer** (based on the shadPS4 / ChronoRixun renderer architecture) **by default**, bundled right inside the zip (`bbgpu\`).
- You don't need to configure anything extra — just launch the game as usual.
- Prefer to compare or use the built-in renderer instead? Add `--renderer native` to your launch command.

### 2. New Optional "Unlock FPS" Mode (Smooth Gameplay, Safe Menus)
Want to run above 60 FPS on a high-refresh-rate monitor? Pass `--unlock-fps` (or set `MLB17_UNLOCK_FPS=1`) to turn off the VSync/60 Hz cap:
- **During gameplay:** Unlocks frame rate while upgrading the game's internal timing step to a much finer **8192 Hz** grid so motion and timing behave smoothly.
- **In menus, loading screens, and intro videos:** Automatically stays **capped at 60 FPS** so UI animations and cinematics don't speed up or break.
- **Live FPS counter:** Shows your real-time FPS (in the window title on `native`, or as an overlay on `bbgpu`) plus a summary in the console every 5 seconds with your slowest frame time.
- **Lower latency presentation:** Switches to `Immediate` present mode (falls back to `Mailbox` / `FIFO Relaxed` / `FIFO` if your GPU driver doesn't support it).

### 3. Better Stability on Windows (Red-Zone Stack Protection)
PS4 games expect a small scratch area on the CPU stack called the **red zone** that Windows does not protect by default. In `v0.2.0`, `mlb-17-pc` automatically detects and protects affected instructions during loading, preventing subtle memory corruption and random crashes on Windows.

### 4. Big Graphics Accuracy Upgrades in the Built-In Renderer (`native`)
Even if you run with `--renderer native`, this release includes a full wave of visual and shader fixes:
- Better rendering of shadows, depth, transparency/blending, stencil masks, and screen clipping.
- Proper handling of **indirect draws** (used heavily in 3D scenes) with GPU-side safety guards.
- Improved texture loading, mipmap chains (BC1–BC7 and macro-2D layouts), and fuller sampler settings.
- **Faster repeat launches:** Saves a Vulkan pipeline cache (`vk_pipeline_cache.bin`) in `mlb17_userdata\` so shaders don't have to recompile from scratch every time.

### 5. Easier Troubleshooting & Bug Reporting Tools
If something goes wrong, `v0.2.0` makes it much easier to see why:
- Clear console notice showing where the game asked to exit if it shuts down unexpectedly.
- Optional profiling (`--profile light` or `--profile full`), Vulkan validation checks (`--vk-validation`), and **RenderDoc** capture (`--rdoc-capture-frame`) that write readable reports into `mlb17_userdata\diag\`.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.2.0-win64.zip`** — contains:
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
1. Extract the **entire** `mlb17-pc-v0.2.0-win64.zip` archive to a folder (e.g., `C:\Games\mlb17-pc\`).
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

Your original game folder is accessed **read-only**. Save data and caches are stored safely in `mlb17_userdata\` next to `mlb17-run.exe`.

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
| Close window | `Esc` | — |

---

## Known Limitations

- **Active development:** This is an early `0.x` milestone; visual glitches, performance drops, or crashes can still occur depending on the game mode and GPU driver.
- **Audio:** Real-time PCM audio (like intro videos) works through SDL3, while some PS4 hardware-compressed audio streams (`libSceAjm` ATRAC9/MP3) do not yet have a full decoder.
- **Offline only:** PSN and online services are strictly disabled.
- **FPS unlock scope:** The guest frame-pacer patch targets the retail `CUSA06387` `eboot.bin` signature; if signatures don't match, it safely skips the patch and only unlocks swapchain presentation.

---

## Technical Summary (For Developers & Contributors)

- **bbgpu DLL Bridge:** Added C-ABI GPU-only backend (`src/gpu/bbgpu_abi.h`, `bbgpu_bridge.{h,c}`, `scripts/bbgpu_dll_bridge.patch`, `scripts/build_bbgpu.ps1`) loaded from `<exe>\bbgpu\bbgpu.dll` by default, with automatic fallback to `native` if absent.
- **Windows Red-Zone Protection:** Added Zydis-assisted red-zone patching (`src/cpu/red_zone.{h,c}`) and VMem/linker hooks with dedicated unit coverage (`test_cpu_patch_zydis`).
- **Unlock FPS Engine Patch:** Added signature-verified Display Engine frame pacer hook (`runtime_patch_eboot_fps_pacer` in `src/runtime/runtime.c`) that unlocks gameplay callers (`0x9d696d`, `0x9d687f`, `0x961443`) on an `8192 Hz` delta-time grid while pacing non-gameplay callers at `60 FPS` via high-resolution waitable timers; sets `BB_UNLOCK_FPS`, `BB_PRESENT_MODE=Immediate`, `BB_VBLANK_HZ=0`, `BB_FPS_LIMIT=0`, `BB_SHOW_FPS=1`, and `BB_FPS_LOG=1` for `bbgpu`; adds `Immediate -> Mailbox -> FIFO Relaxed -> FIFO` swapchain selection and throttled live FPS title/console reporting for `native`.
- **Sprint P0 Native GPU & PM4 Fixes:** Separated graphics/compute `IT_SET_BASE`, expanded stencil/alpha-to-mask/poly-offset/window-scissor decoding, added GPU-side indirect clamp CS and indirect draw/dispatch paths, improved GCN decoder/recompiler (`fetch` sizing, `SCC`, PCF `Dref`, `ds_swizzle_b32`, `MIMG` offsets, safe ALU helpers), macro-2D & BC1–BC7 mip chains, full sampler state, and Vulkan pipeline cache persistence.
- **Diagnostics Suite (`src/core/diag.{h,c}`):** 10 observational subsystems (Frame, Thread, Sync/Deadlock, API Compat, GPU, Shader/Pipeline, Render Target, Memory/VMA, Transfer/I/O, Timing), RenderDoc & Tracy bridges, Vulkan validation routing, and CLI flags (`--profile`, `--diag-dir`, `--trace-out`, `--diag-interval-ms`, `--vk-validation`, `--no-vk-validation`, `--vk-gpu-validation`, `--rdoc-capture-frame`, `--rdoc-capture-count`).
- **Build & Test Verification:** **17/17 CTest suites passing** on both `windows-prod` and `windows-diag`, including `runtime_boot` (with new FPS pacer allowlist and signature-corruption guards), `cpu_patch_zydis`, `video_core_sirit_vma`, `gpu_pm4_vulkan`, and `compat_diag`.
- **Distribution Note:** `bbgpu.dll` in the release archive has DWARF debug sections stripped (`llvm-strip --strip-debug`) to keep the download compact while preserving full runtime functionality.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.
