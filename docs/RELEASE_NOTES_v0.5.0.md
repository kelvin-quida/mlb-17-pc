# MLB The Show 17 for PC (`v0.5.0`) — Huge Speed Boost, Smoother Gameplay & Zero Texture-Swap Stutters

Welcome to **`v0.5.0`** of the native Windows compatibility layer for *MLB The Show 17* (`CUSA06387`, PS4)!

This is the biggest performance release so far. After a full multi-layer profiling campaign across CPU, GPU, memory, shaders, and threading, we rebuilt and streamlined the hottest paths of the graphics engine and memory manager. On our test PC (**Ryzen 5 5600G + RX 6650 XT**, `--unlock-fps`), **pitching jumped from ~70–91 FPS up to ~132–138 FPS**, **batting now stays smoothly above 60 FPS**, and thousands of mid-game texture-eviction freezes were eliminated completely.

> **Important:** This download **does not contain** any game files, keys, or Sony firmware. You must provide your own legal copy of *MLB The Show 17* (`CUSA06387`).

---

## Performance at a Glance (Test PC: Ryzen 5 5600G + RX 6650 XT)

| Scenario | Before (`v0.4.1`) | Now (`v0.5.0`) | What You Will Feel |
| --- | ---: | ---: | --- |
| **Pitching (`--unlock-fps`)** | 70.5–91.1 FPS | **132.5 avg / 138.2 peak FPS** | Dramatically smoother motion and lower input latency |
| **Batting (`--unlock-fps`)** | ~56–60 FPS (with dips) | **74.6 median FPS** (0 drops `<60`) | Consistent, stutter-free at-bats even with picture-in-picture |
| **Worst walk-up transition spikes** | up to 570.5 ms | **~233–281 ms** | Over 50% shorter hitches between plays |
| **VRAM texture evictions** | 2,956–3,031 | **0** | No more emergency texture unloading during games |
| **Graphics backend size (`bbgpu.dll`)** | 142.6 MiB | **126.8 MiB** *(before strip)* | Smaller, tighter, compiler-optimized engine |

*Results vary by CPU, GPU, stadium, and resolution settings, especially if you use FSR upscaling or Frame Generation.*

---

## What's New (Explained Simply)

### 1. Much Higher Frame Rates With Smarter Engine Compilation (ThinLTO + PGO)
Think of this like teaching the compiler which parts of the engine actually run during a baseball game, then letting it reorganize and tighten that exact code.
- Enabled **ThinLTO** (whole-program optimization) and **Profile-Guided Optimization (PGO)** trained on real *MLB The Show 17* gameplay when building `bbgpu.dll`.
- This alone lifted pitching into the **130+ FPS** range and kept batting steadily above 60 FPS, while also shrinking the graphics engine DLL by **11.1%**.

### 2. Zero Mid-Game Texture Freezes (Eliminated VRAM Eviction Storms)
Previously, graphics memory filled up too aggressively during games, forcing the engine to throw away and reload **nearly 3,000 textures** per session — causing sharp half-second hitches during walk-ups and camera cuts.
- **Now:** Texture tracking and memory accounting keep active textures resident without unnecessary evictions (**0 evictions / 0 emergency writebacks** in long gameplay tests).

### 3. Faster Texture, Buffer, and Shader Binding on the CPU
In `v0.4.1`, the CPU spent **72.7%** of its drawing time just checking and rebinding textures over and over.
- Added smarter per-region change tracking, faster sampler caching, contiguous descriptor fetching, and faster register hashing (`XXH3`).
- Texture binding dropped from **72.7% down to ~16.8%** of draw time, buffer binding is **~2.8× faster**, and range clamping is **44× faster**.

### 4. Fewer GPU "Traffic Stops" (82%+ Fewer Vulkan Barrier Flushes)
Before, the engine constantly paused GPU work with unnecessary synchronization barriers even when data did not overlap.
- Coalesced safe compute-to-compute writes, skipped temporary streaming buffers, and tracked compute reads down to exact byte ranges instead of broad 4 KiB blocks.
- GPU barrier flushes dropped by **82–84%**, letting the graphics card spend far more time actually drawing the stadium and players.

### 5. Dramatically Less Waiting Between CPU, Memory, and Graphics Card
- **Eliminated over 500 million unnecessary cross-DLL memory checks** per session with fast thread-local caches.
- **Lock-free fast page tracking & striped locks** replaced heavy Windows memory-protection queries — making memory writebacks **6.3× faster**, GPU page-protection updates **2.4× faster**, and slashing memory-fault handling time by **43%**.
- **Smarter thread waiting (`futex` drain & deferred fence signals)** cut OS kernel CPU overhead on the GPU command processor by **nearly 15×** (`58% → 10%`) and completely eliminated blocking host-copy waits (`host_copy_waits = 0`).

### 6. Built-In Performance Profiling Tools (For Contributors & Bug Reports)
- Added an in-process **CPU sampler** (`--cpu-sample-hz`), **JSON profiling export** inside `bbgpu.dll`, **lock-holder/wait tracking**, **VMem bridge telemetry**, **`tools/analyze_profile.py`**, and a one-click **`Profile_MLB17.bat`** script to help diagnose future bottlenecks accurately.

### 7. Includes Everything From `v0.4.1` and Earlier
- **Fixed pitch-black baseball lighting (`v0.4.1`)** via targeted 48-byte auto-exposure GPU-to-CPU sync.
- **Colored stadium crowds**, full built-in **ATRAC9 commentary/crowd/SFX**, **MP3 music**, and **Audio3d** stereo mixing via SDL3.
- **Real PNG & JPEG decoding** and safer Windows file saving/renaming.
- **Live in-game graphics menu (`Insert` / `L3 + R3`)** with **FSR 3.1**, **FSR 1**, **TAA**, **Frame Generation**, resolution scaling, and optional **`--unlock-fps`**.

---

## What Is Included in the Download (`dist`)

Download the assets attached to this release:

- **`mlb17-pc-v0.5.0-win64.zip`** — contains:
  - `mlb17-run.exe` — main executable to launch the game on PC.
  - `mlb17-inspect.exe` — read-only inspection tool for game files.
  - `SDL3.dll` — windowing, controller input, and audio library.
  - `bbgpu\` — default Vulkan graphics backend (optimized `v0.5.0` ThinLTO + PGO build) and its required runtime DLLs (**keep this folder next to `mlb17-run.exe`**).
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
1. Extract the **entire** `mlb17-pc-v0.5.0-win64.zip` archive to a folder (e.g., `C:\Games\mlb17-pc\`).
2. Open PowerShell inside that folder and run:

```powershell
.\mlb17-run.exe "C:\path\to\CUSA06387" --stage eboot --window --timeout-ms 0
```

### Launch With Unlocked FPS (Recommended to See the `v0.5.0` Speedup)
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

- **Detailed Report:** Full methodology, thread/function/basic-block tables, GPU timestamp breakdowns, and iteration logs are documented in [docs/PROFILING_REPORT_v0.4.1.md](PROFILING_REPORT_v0.4.1.md).
- **`bbgpu` Submodule (`third_party/bbgpu_src`, commit `4217842` on branch `mlb17`):**
  - **Build & PGO/ThinLTO:** Added Clang/LLVM PGO support (`__llvm_profile_set_filename`, cumulative `__llvm_profile_write_file`, `bb_pgo_dir.h`, `llvm-profdata merge`) and `-flto=thin` + `-fprofile-use` (`gpu/CMakeLists.txt`, `scripts/build_bbgpu.ps1`).
  - **Texture Cache & Binding:** Zero-aliasing `region_image_counts` (`131072 × 64 KiB`, `std::atomic<u16>`), cutting `TextureCache::mutex` acquires by 86% (`12.67M → 1.78M`) and contentions by 72.5%; `BindTextures` reduced from 72.7% → 16.8% of draw time (`1.497 µs/draw`).
  - **Barrier & Dispatch Coalescing:** `pm4_sync_epoch` WAW coalescing (`BB_COALESCE_CS_WAW`), hybrid exact-byte compute read tracking (`BB_COARSE_READ_TRACKING=hybrid`), stream buffer skips, and `WAR` execution-only barriers reduced `vk_barrier_flushes` from `812.5/f → 127.6–153.0/f`.
  - **Synchronization & Packet Processing:** Deferred `RunEventWriteEos` fences (`BB_DEFER_EOS_FENCES`), futex-backed `DrawPipe::Drain()` (`BB_DRAIN_FUTEX`), short pause spins in `vk_scheduler.cpp`, `XXH3_64bits_withSeed` packet hashing, and `std::array<u64, 26>` + `std::countr_zero` `RegDirty` iteration.
  - **Cross-DLL Caching & Profiling:** `g_gpu_map_gen` + 8-entry TLS caches reduced `mem_clamp_calls` (`438M → 5`) and `mem_region_calls` (`72M → 23`); added observational `bbport_prof_export.{h,cpp}`.
- **Main Repository (`mlb-17-pc`):**
  - **VMem Fast Paths (`src/hle/vmem.{h,c}`):** Atomic 4-bit-per-page shadow flag table + 16 MiB striped `SRWLOCK`s; `fault_gpu_wp_fast_skips` = 99.94%, `mem_write_backing` = `3.81 µs/call` (6.3×), `mem_gpu_protect` = `4.32 µs/call` (2.36×), `vmem->lock` removed from Top 40 locks.
  - **Lock & Profiling Tooling:** Enhanced `diag.{h,c}` and `sync.c` with rwlock/hold-time/owner tracking, added `cpu_sampler.{h,c}`, `bbgpu_bridge.{h,c}` telemetry & profile flush, `tools/analyze_profile.py`, `tools/pmc_cpu_profile.wprp`, and `Profile_MLB17.bat`.
  - **Tests & Packaging:** Expanded `tests/test_vmem.c` to cover TLS caching, fast `gpu_protect`, page-boundary `write_backing`, and lock-free demand-page faults; `ctest --preset windows-prod --output-on-failure` passes **17/17**.

---

## Legal Notice

This project **does not include** or distribute any copyrighted files from *MLB The Show 17*, Sony Interactive Entertainment, or third parties. You must supply your own legally obtained game dump.

Licensed under **GPL-2.0-or-later** — see `LICENSE` and `NOTICE.md`.