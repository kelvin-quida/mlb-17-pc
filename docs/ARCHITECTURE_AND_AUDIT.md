# MLB The Show 17 (CUSA06387) — Technical Audit & Architecture Report

## 1. Executive Summary

This document records the technical audit of eight open-source PS4-to-PC reference repositories, a verified read-only inspection of the legally provided *MLB The Show 17* (`CUSA06387`, v01.13) dump, the selection of `show23-0.2.0` (`f27ab5fc7a0e8a1f8b6026a00ca6161cfba7f090`) as the reference architectural base, and the incremental architecture for this compatibility layer.

Every claim below is explicitly tagged as either **[VERIFIED]** (directly measured or inspected from repository files, APIs, or the local dump) or **[HYPOTHESIS]** (engineering inference to be confirmed during runtime bring-up).

---

## 2. Reference Repository Comparative Audit

| Repository | License | Branch / Tag Audited | Primary Target | Execution & Memory Model | GPU Backend / Notes | Key Reusable Strengths |
|---|---|---|---|---|---|---|
| `victorgbd/mlb_pc` | GPL-2.0 | `main` (`v0.4.7`, `fd386a7e`) | MLB The Show 24 (`CUSA43942`) | Direct x86-64 (`sysv_abi`), offline PRX link incl. `PS4/ffmpeg.prx`, SSE4a Zydis patching | Vendored shadPS4 (`b4e7ae77`) + 9 GCN backports + SDS fixes | `v0.4.6` Pascal centroid interp (`d985485e`), `v0.4.7` GPU-written mip retention (`4f8bedaf`) |
| `ChronoRixun/show24-pc` | GPL-2.0 | `show23-0.2.0` (`f27ab5fc`) & `show24-local` | MLB The Show 24 (`CUSA43942`) | Same engine as `mlb_pc` v0.4.5 at `f27ab5fc`; `show24-local` adds local DD server (24 commits ahead) | Identical GPU core to `mlb_pc` v0.4.5 at `f27ab5fc` | **Selected base**: proven shared baseline across Show 20, 21, 22, and 23 0.2.x |
| `ChronoRixun/show23-pc` | MIT (repo) / GPL-2.0 (`engine/`) | `main` (`engine/VERSION=0.4.5`) | MLB The Show 23 (`CUSA35521`) | Built on `show23-0.2.0` (`f27ab5fc`) | Adds Show 23-specific compute/surface/PvP features | Validation of shared runtime stability and shader fixes |
| `ChronoRixun/show20-pc` | MIT / GPL-2.0 patches | `main` (`set-v0.1.5`) | MLB The Show 20 (`CUSA17357`) | Patch series (0001–0020) over `f27ab5fc` | Adds 122 older PS4 imports, `IT_GET_LOD_STATS`, ambient cube-probe fold | Closest older-SDK reference: O(N log N) sweep allocator for `sceKernelMemoryPoolBatch`, per-entry locking, Windows epoll/socket fixes |
| `ChronoRixun/show21-pc` | MIT / GPL-2.0 patches | `main` (`set-v0.1.1`) | MLB The Show 21 (`CUSA25016`) | Patch series (0001–0029) over `f27ab5fc` | Expands pool backing, 64-bit texture size overflow guard, sweat CAS fix | Memory pool expansion classification, `image-limits-test`, Pascal interp test |
| `ChronoRixun/show22-pc` | MIT / GPL-2.0 patches | `main` (`set-v0.1.1`) | MLB The Show 22 (`CUSA29733`) | Patch series (0001–0030) over `f27ab5fc` | Pre-DCE constant buffer layout reservation, PersistentDF +128 MiB | Constant-buffer permutation consistency (`-flatbuf2`), 64-bit texture size guard |
| `deadinside28/bloodborne_pc` | GPL-2.0 | `master` (`0.7`/`0.8-pre1`) | Bloodborne (`CUSA03173`, v1.09) | Native x86-64, single PC in-place host memory + VRAM eviction model | Rewritten custom GPU layer (shadPS4 removed 2026-10-13) | Long-term optimization reference: GPU-executed `WRITE_DATA`/fences, ring dedup, occlusion query batching, shader recipe prewarming |
| `shadps4-emu/shadPS4` | GPL-2.0 | `main` | General PS4 emulator | Full HLE emulator (Windows/Linux/macOS/FreeBSD) | General Liverpool/Vulkan renderer + GCN→SPIR-V recompiler | Reference for SDK 4.00 HLE contracts, `aerolib` NID database, and upstream GCN recompiler fixes |

### Base Selection Rationale (`show23-0.2.0` / `f27ab5fc7a0e8a1f8b6026a00ca6161cfba7f090`)

- **[VERIFIED]** `f27ab5fc` is explicitly pinned in `engine/BASE` of `show20-pc`, `show21-pc`, and `show22-pc`, and matches `victorgbd/mlb_pc` v0.4.5 prior to Show 24-specific local server divergence.
- **[VERIFIED]** It keeps a clean separation between a small C11 modular HLE runtime (`src/runtime*.c`, explicit error contracts with *no* blind success stubs), a C interface to the GPU library (`gpu/bbgpu.h`), and the Vulkan/GCN recompiler (`gpu/shadps4/`).
- **[VERIFIED]** It includes San Diego Studio-specific graphics fixes proven across multiple titles: bindless `T#` table images (crowd rendering), `DB_ALPHA_TO_MASK` (nets), 2-read cube-map flattening, implausible `T#` rejection, and 9 GCN recompiler correctness backports from shadPS4.
- **Why not `show24-local` or `bloodborne_pc` HEAD directly?**
  - `show24-local` adds 24 commits of Show 24 Diamond Dynasty server/content logic irrelevant to MLB 17.
  - `bloodborne_pc` v0.7 removed `gpu/shadps4` and heavily specialized its custom renderer for Bloodborne; its memory/pacing optimizations should be selectively evaluated *after* MLB 17 boots and is profiled.
- **Selective Backport Policy**: Fixes from `mlb_pc` v0.4.6–0.4.7, `show20/21/22-pc`, and `bloodborne_pc` will only be adopted once verified necessary by real MLB 17 measurements or crash evidence.

---

## 3. Verified Target Dump Metadata (`D:\mlb17\CUSA06387`)

All values below are **[VERIFIED]** via read-only binary inspection:

- **Title**: `MLB® The Show™ 17`
- **TITLE_ID**: `CUSA06387`
- **CONTENT_ID**: `UP9000-CUSA06387_00-MLBTHESHOW17SHIP`
- **APP_VER / VERSION**: `01.00` / `01.13` (`CHANGELIST.TXT`: Change 294139, 2017/11/06)
- **SYSTEM_VER**: `0x02700000`
- **PUBTOOLINFO**: `c_date=20180821,sdk_ver=02508000`
- **ATTRIBUTE / ATTRIBUTE2**: `0x20800002` / `0x00000402`
- **USB_DIR_LIST**: `MUSIC`
- **SAVE_DATA_TRANSFER_TITLE_ID_LIST**: `CUSA03018`
- **PlayGo**: 3 chunks (`0-2`), 1 scenario (`sp`)

### Executables & Bundled PRXs **[VERIFIED]**

| File | Size (bytes) | Format | Encrypted? | SDK Version | Imports | Exports |
|---|---|---|---|---|---|---|
| `eboot.bin` | 27,788,692 | PS4 FSELF (`ELF 0xfe10`) | No | `0x04008061` | 730 (57 mods / 59 libs) | — |
| `PS4\ffmpeg.prx` | 9,150,749 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008061` | 127 | `ffmpeg` |
| `sce_module\libc.prx` | 1,073,730 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008131` | 82 | `libc`, `libc_setjmp` |
| `sce_module\libSceFios2.prx` | 451,057 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008131` | 81 | `libSceFios2` |
| `sce_module\libSceFace.prx` | 297,370 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008061` | 18 | `libSceFace` |
| `sce_module\libSceHand.prx` | 25,362 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008061` | 5 | `libSceHand` |
| `sce_module\libSceS3DConversion.prx` | 325,722 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008061` | 115 (94 `libSceGnmDriver`) | `libSceS3DConversion` |
| `sce_module\libSceSmart.prx` | 1,409,746 | PS4 FSELF (`ELF 0xfe18`) | No | `0x04008061` | 55 | `libSceSmart` |
| `sce_sys\about\right.sprx` | 16,025 | PS4 SELF (`ELF 0xfe18`) | **Yes** (unused metadata) | — | — | — |

`eboot.bin` layout **[VERIFIED]**:
- `entry = 0xa0`, `phnum = 11`
- `PT_LOAD[0]`: `vaddr=0x0`, `memsz=0x18ca28c`, `filesz=0x18ca28c`, `flags=5 (R-X)`
- `PT_LOAD[2]`: `vaddr=0x1948000`, `memsz=0xb8899c8`, `filesz=0x14378`, `flags=6 (RW-)`
- `PT_TLS`: `vaddr=0x1948060`, `filesz=0x2`, `memsz=0x970`
- `PT_DYNAMIC`: embedded inside `PT_SCE_DYNLIBDATA` (`phdr[8]`) at relative offset `0x117a10` (4,240 bytes)

---

## 4. Compatibility Gap Matrix (SDK 4.00 MLB 17 vs `show23-0.2.0`)

Across `eboot.bin`, `libc.prx`, `libSceFios2.prx`, and `PS4\ffmpeg.prx` (excluding self-provided `libc`, `libSceFios2`, `ffmpeg`):
- **[VERIFIED]** **619 unique system symbols** (604/619 = 97.6% resolved to names via `show24-pc` + `shadPS4` aerolib).
- **[VERIFIED]** ~351 matched directly in `show23-0.2.0` `src/runtime*.c` (+ `libSceGnmDriver`, `libSceVideoOut`, `libSceJson2`, `libSceLibcInternal`, `libSceSysmodule`, and pthread/sema/equeue across `gpu/shim`), and +48 additional symbols in `show20-pc` patch 0001.

### MLB 17 HLE Static Import Coverage **[VERIFIED — Phase 2.3]**

All **619 / 619 unique system symbols (100.0%)** imported by `eboot.bin`, `PS4/ffmpeg.prx`, `libc.prx`, and `libSceFios2.prx` are now identified by name and registered with explicit contracts (zero blind success stubs):

| Module / Library Group | Source | Symbols | Status |
|---|---|---|---|
| `libkernel` + `libScePosix` | `src/hle/libkernel_ext.c` | 166 | **100%** (incl. `Xjoosiw+XPI` = `sceKernelUuidCreate`) |
| `libSceLibcInternal(+Ext)` | `src/hle/libc_internal.c` | 17 | **100%** |
| `libSceJson2` | `src/hle/json2.c` | 26 | **100%** (incl. `gLzCc67aTbw` = `_ZN3sce4Json5Value10referValueEm`) |
| `libSceVideoOut` | `src/hle/video_out.c` | 14 | **100%** (incl. stereo buffers) |
| `libSceGnmDriver` (SDK 3.50/4.00) | `src/hle/gnm_driver.c` | 85 | **100%** (incl. `5q95ravnueg`, `URDgJcXhQOs`, `f5QQLp9rzGk`) |
| System Services / SaveData / PlayGo / RTC / Trophy | `src/hle/sys_services.c` | 54 | **100%** (incl. `fJgP+wqifno`, `tPfQU2pD4-M`) |
| `libScePad` / `libSceSystemGesture` | `src/hle/pad_input.c` | 18 | **100%** |
| `libScePngDec` / `libSceJpegDec` | `src/hle/imagedec.c` | 10 | **100%** (header parsing; full pixel decode pending `stb_image`) |
| `libSceAudioOut` / `libSceAudio3d` | `src/hle/audio.c` | 27 | **100%** (incl. `Im+jOoa5WAI` = `sceAudio3dGetDefaultOpenParameters`) |
| `libSceAjm` (incl. MP3 frame parser) | `src/hle/ajm.c` | 15 | **100%** |
| Offline Net / NetCtl / SSL / HTTP / NP | `src/hle/net_offline.c` | 136 | **100%** (incl. `a8R9-75u4iM`, `2edrkr0c-wg`, `PfQ+f6ws764`, `kJQJE0uKm5w`, `sIFx734+xys`) |
| Dialogs / USB / ContentExport / VideoRec / HMD | `src/hle/dialogs_aux.c` | 51 | **100%** (incl. `5TvttyRuU84`, `FzEWeYnAFlI`) |

Verified `mlb17-inspect.exe "D:\mlb17\CUSA06387"` results:
- `eboot.bin`: **730 / 730 (100.0%, `unresolved=0`)**
- `PS4/ffmpeg.prx`: **127 / 127 (100.0%, `unresolved=0`)**
- `sce_module/libc.prx`: **82 / 82 (100.0%, `unresolved=0`)**
- `sce_module/libSceFios2.prx`: **81 / 81 (100.0%, `unresolved=0`)**
- `sce_module/libSceHand.prx`: **5 / 5 (100.0%, `unresolved=0`)**

**[HYPOTHESIS]** Static import resolution reaching 100% is a prerequisite for offline linking and boot bring-up (Phase 3); runtime ABI nuances, optional `sce_module` PRXs (`libSceFace`, `libSceS3DConversion`, `libSceSmart`), full `stb_image` / `LibAtrac9` / SDL3 audio playback, and full graphics command translation will be validated incrementally during execution.

### Phase 3.1 — Offline Multi-Module Linker & Relocation Engine **[VERIFIED]**

Implemented in `src/loader/{self_elf,module_manager,linker}.{h,c}` with CLI support (`mlb17-inspect <game_dir> --link [--manifest <path>]`) and unit/integration tests in `tests/test_linker_reloc.c`:

- **1:1 raw symbol indexing (`SelfRawSym`)**: keeps exact ELF `r_sym` indices alongside NID-filtered `SelfImage::symbols`.
- **`DT_INIT=0x0` correctness**: tracks `has_init`/`has_fini` flags explicitly because `libc.prx`, `libSceFios2.prx`, and `ffmpeg.prx` place valid init code at offset `0x0`.
- **`PT_SCE_RELRO` (`0x61000010`) lifecycle**: mapped RW during Pass 1/Pass 2 relocations, then locked to `PLAT_PROT_READ` via `modmgr_protect_module`.
- **TLS module IDs & `.tdata` initialization**: handles `R_X86_64_DTPMOD64` against `sym_idx=1` (`STT_SECTION`, empty name, `shndx=0`) without overwriting adjacent static `ti_offset` qwords; aligns per-thread TLS blocks to `max(16, tls_align)` and resets thread-local blocks in `modmgr_destroy`.
- **Two-pass strict offline linking (`libc.prx`, `libSceFios2.prx`, `PS4/ffmpeg.prx`, `eboot.bin`)**:
  - `libc.prx` (0.96 MiB): `RELATIVE=527`, `R_X86_64_64=1064`, `JUMP_SLOT=80`, `DTPMOD64=13` (`total=1684`, `unresolved=0`)
  - `libSceFios2.prx` (1.53 MiB): `RELATIVE=240`, `R_X86_64_64=4`, `JUMP_SLOT=78`, `DTPMOD64=3` (`total=325`, `unresolved=0`, static `ti_offset` `8/0/56` preserved)
  - `PS4/ffmpeg.prx` (14.60 MiB): `RELATIVE=11032`, `R_X86_64_64=16`, `JUMP_SLOT=123`, `DTPMOD64=0` (`total=11171`, `unresolved=0`)
  - `eboot.bin` (209.82 MiB): `RELATIVE=45318`, `R_X86_64_64=172`, `JUMP_SLOT=714`, `DTPMOD64=0` (`total=46204`, `unresolved=0`)
  - **Grand total: `59,384` relocations applied, `0` unresolved, `0` unsupported, `0` OOB.**

### Phase 3.2 — Instrumented Boot Runner (`mlb17-run.exe`), Guest TCB/FS→GS & VEH **[VERIFIED]**

Implemented in `src/cpu/cpu_patch.{h,c}`, `src/hle/thread.{h,c}`, `src/runtime/runtime.{h,c}`, and `tools/mlb17_run.c`, verified by `tests/test_runtime_boot.c`:

- **Windows GS TEB TLS fast path**: `TlsAlloc()` slots `< 64` are dynamically verified against `NtCurrentTeb() + 0x1480 + slot * 8` (`gs:[0x1488]` for TCB, `gs:[0x1490]` for stack canary on the test run).
- **Zydis `%fs:`→`%gs:` in-place patcher**: handles both 9-byte `mov r64, fs:[0x0/0x28]` and 12-byte Clang/LLD GD→LE TLS-relaxed `66 66 66 64 48 8b 04 25 00 00 00 00` sequences (preserving `0x66` prefixes and rewriting only `0x64`→`0x65` and disp32):
  - `eboot.bin`: **3,499/3,499** `fs:[0x0]` TCB sites patched (100% of TLS-relaxed sites).
  - `PS4/ffmpeg.prx`: **134/134** `fs:[0x28]` stack canary sites patched.
  - `libc.prx` / `libSceFios2.prx`: `0` TCB/canary sites (`other_fs` reflects non-code bytes in `PH[0]` `.rodata`).
- **Variant II TCB & HLE thread lifecycle hooks**: allocates static TLS immediately before `%fs:0` (`tcb - static_sz`), stores self-pointer at `tcb+0x0` and canary `0x595E9FBD94FDA700` at `tcb+0x28`, automatically initialized/torn down for every guest thread via `hle_thread_set_lifecycle_hooks`.
- **VEH fallback & crash dumper**: emulates any unpatched `mov r64/r32, fs:[disp]` and SSE4a INT3 sites, and prints full register/stack/Zydis-disassembled diagnostics with `module+offset` resolution on fatal faults.
- **Live MLB 17 boot probe results (`D:\mlb17\CUSA06387`, `--stage libc`)**:
  - `libc.prx` `DT_PREINIT_ARRAY[0]` executed and returned cleanly.
  - `libc.prx` `DT_INIT` executed and called into `eboot`'s custom allocator (`user_malloc_init` export).
  - First real runtime fault captured cleanly by VEH: `EXCEPTION_ACCESS_VIOLATION` (`WRITE` at `0x6b0`) at **`eboot+0x535b07`** (`mov [rax+0x6B0], rdx`, `RAX=0`, `RDX="Persiste"`, `RBX=0xd3e00000`, `RDI=0x2795de00000`, stack canary `0x595e9fbd94fda700` intact).
  - **[HYPOTHESIS]** `eboot+0x535b07` dereferences `RAX=0` returned from an earlier allocation/init step inside `eboot`'s custom `"Persistent"` heap (`~0xd3e00000` requested — likely related to `sceKernelGetDirectMemorySize` / `allocate_direct_memory` exceeding our 4 GiB cap or a `malloc` pool contract). Must be investigated by disassembling `eboot+0x535b07` and tracing `libkernel` direct memory calls in Phase 3.3 (zero speculative patches applied).

### Phase 3.3 — Demand-Paged VMem/BSS (Overcommit Emulation) & First Live `eboot.bin` Boot **[VERIFIED]**

Root cause of `eboot+0x535b07` confirmed by disassembling `eboot+0x5358a0..0x535b5d` (`user_malloc_init`) and checking host `GlobalMemoryStatusEx` (`AvailPageFile = 389.1 MiB`):
- Eager `MEM_COMMIT` of `eboot.bin`'s 184.5 MiB `.bss` (`filesz=0x14378`, `memsz=0xb8899c8`, `bss_relocs=0`) plus `sceKernelMapDirectMemory(0x13a00000 = 314 MiB)` hit Windows' commit limit, causing `sceKernelMapFlexibleMemory(0x0b200000 = 178 MiB, prot=0x32)` at `eboot+0x535a06` to return `ORBIS_KERNEL_ERROR_ENOMEM`, leaving the `"Persistent1F"` heap pointer at `0x9790af8` as `NULL`.
- `eboot+0x5358c2` requests up to `0x120000000` (4.5 GiB base PS4 direct memory).

Changes implemented in `src/hle/vmem.{h,c}`, `src/loader/module_manager.{h,c}`, `src/hle/libkernel_ext.c`, `src/runtime/runtime.{h,c}`, `tools/mlb17_run.c`, and `tests/test_runtime_boot.c`:
- **Demand-paged `VmemManager` & module `.bss`**: reserves 8 GiB VA arena and 4.5 GiB (`0x120000000`) direct memory with zero upfront commit charge; commits 64 KiB pages on demand via VEH strictly when `!vi.committed && vi.reserved` and guest permissions allow. `orbis_prot_to_plat` treats write flags (`prot=0x32`) as read+write per PS4/x86-64 semantics.
- **`hle_mprotect` partial-commit support**: updates protection only on committed sub-ranges while updating `mapping->prot` for future demand commits.

Verified live boot probe results on `D:\mlb17\CUSA06387`:
- **`--stage libc`**: **`rc=0`**, `libc.prx` `DT_PREINIT_ARRAY[0]` + `DT_INIT` returned `0` (`vmem_faults=11`, `bss_faults=4`, `unhandled_faults=0`, `fs_emulated=0`).
- **`--stage prx`**: **`rc=0`**, `libc.prx`, `libSceFios2.prx`, and `PS4/ffmpeg.prx` all returned `0`, printing `"FFmpeg module_start called in sub-module"` (`vmem_faults=11`, `bss_faults=9`, `unhandled_faults=0`, `fs_emulated=0`).
- **`--stage eboot` (10s timeout)**: **entered `eboot.bin` `_start` and `main()` cleanly with ZERO crashes!** Printed:
  - `FFmpeg module_start called in sub-module`
  - `FIOS2: built with SDK version 0x08x` (minor `%08x` formatting gap in `src/hle/libc_internal.c`)
  - `AllocateDisplayFrameBuffers: sceVideoOutRegisterBuffers() error: 0x80290010` (`ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED` — next concrete HLE contract to inspect in Phase 3.4).

### Phase 3.4 — 40-Bit GPU VA Range, PM4 Fence/WriteData Execution, VideoOut Attr Sets & Multi-Threaded Flip Cycles **[VERIFIED]**

Root causes identified and fixed in `src/gpu/pm4.{h,c}`, `src/hle/{gnm_driver,video_out}.{h,c}`, `src/hle/libc_internal.c`, `src/hle/vmem.c`, `src/loader/module_manager.c`, `src/runtime/runtime.c`, and `tools/mlb17_run.c`:
1. **PM4 execution (`execute_memory_ops`)**: implemented `IT_EVENT_WRITE_EOP (0x47)` (32/64-bit/TSC/ns writeback + `0x40` EOP equeue wakeup), `IT_EVENT_WRITE_EOS (0x48)` (40-bit `addr_hi & 0xFF`, `cmd=2` writeback), `IT_WRITE_DATA (0x37)`, recursive `IT_INDIRECT_BUFFER (0x3F)` (depth limit 8), `IT_INDEX_TYPE (0x2A)`, `IT_NUM_INSTANCES (0x2F)`, and `IT_ACQUIRE_MEM (0x58)`.
2. **40-bit GPU VA guarantee (`< 1 TiB`)**: AMD Liverpool / PS4 GCN GPU packets encode 40-bit addresses (`< 0x100_0000_0000`). Windows previously allocated the VMem arena at `0x21a_05a0_0000`, truncating `IT_EVENT_WRITE_EOS` writes to `0x01b_30f2_9a68`. Fixed by probing module bases in `[8 GiB, 64 GiB)` (`libc@0x200000000`, `libSceFios2@0x210000000`, `ffmpeg@0x220000000`, `eboot@0x230000000`) and the VMem arena in `[64 GiB, 960 GiB)` (`0x1000000000`).
3. **VideoOut attribute-set lifecycle**: `sceVideoOutRegisterBuffers`/`StereoBuffers` now allocate and return `attr_set_id`, and `sceVideoOutUnregisterBuffers` clears every slot belonging to that set (resolving `0x80290010` completely).
4. **`libSceLibcInternal` SysV `vsnprintf`/`vprintf`**: upgraded to full C99 flag/width/precision/length/float formatting (`%08x`, `%X`, `%zu`, `%.1f`, etc.).

Verified live `--stage eboot --log debug` probe results on `D:\mlb17\CUSA06387`:
- **`FIOS2: built with SDK version 0x04008131`** (exact match).
- **`sceVideoOutRegisterBuffers` error `0x80290010` eliminated**:
  - `RegisterBuffers(start=0 num=3 1920x1080) -> set=0`
  - `RegisterBuffers(start=3 num=3 1280x720) -> set=1`
  - `UnregisterBuffers(set=0) cleared=3`
  - `RegisterBuffers(start=0 num=3 1280x720) -> set=0`
- **3 complete multi-threaded GPU submit + VideoOut flip cycles executed with ZERO crashes, ZERO unresolved imports, and ZERO unknown PM4 opcodes**:
  - `T22024`: `sceGnmSubmitCommandBuffers(count=1)` × 3
  - `T10528`: `sceVideoOutSubmitFlip(handle=1 buf=0 arg=0)`, `(buf=1 arg=1)`, `(buf=2 arg=2)`
- **[HYPOTHESIS]** After `buf=2 arg=2`, the process stays alive past 10 s without faulting — likely waiting on the next real boot dependency (e.g., flip/VSync pacing, `libSceFios2` async I/O, or first real shader/Vulkan present). Next step (Phase 4): connect live Vulkan+SDL3 window presentation and trace `T22024`/`T10528` wait points.

### Phase 4.1 — Live Watchdog Thread Sampler, PM4 Stream Capture & SDL3+Vulkan Swapchain **[VERIFIED]**

Implemented in `src/gpu/pm4.{h,c}`, `src/gpu/vk_context.{h,c}`, `src/hle/{video_out,libkernel_ext}.{h,c}`, `src/runtime/runtime.{h,c}`, `tools/mlb17_run.c`, `CMakeLists.txt`, and `tests/test_runtime_boot.c`:
- **Live watchdog thread sampler (`--timeout-ms`)**: tracks all guest threads via TCB lifecycle hooks, snapshots handles lock-free before `SuspendThread`/`GetThreadContext`, formats disassembly via Zydis into a stack buffer before `ResumeThread` (preventing CRT/stdio lock deadlocks).
- **PM4 binary capture (`--dump-pm4`)**: records top-level `MPM4` packets emitted by `sceGnmSubmitCommandBuffers`.
- **Decoupled SDL3 + Vulkan swapchain presentation (`--window`)**: `hle_video_out_set_flip_callback` keeps `mlb17_hle` free of Vulkan/SDL3; `vk_ctx_present_rgba8` uploads or clears swapchain images (`VK_PRESENT_MODE_FIFO_KHR`) and pumps SDL3 quit/Escape events.

Verified 4-second live diagnostic run on `D:\mlb17\CUSA06387` (`--stage eboot --timeout-ms 4000 --dump-pm4 ... --log debug`):
- **11 concurrent guest threads active**:
  - Main thread (`T10264`), 7 `libSceFios2` workers (`SceFiosCallback`, `SceFiosIO`), `Display Engine`, `flipDisplay`, and `kickCompletion`.
- **Real VFS file opens & stats succeeded through `libSceFios2.prx`**:
  - `/app0/BOOT/CONFIG_MAIN.TXT` (`size=1718`)
  - `/app0/PS4/LOADINGSCREENBACKGROUNDS/LOADINGBALL.TX4` (`size=19598032`)
- **Captured `probe_pm4.bin` (3 submits, 8,124 bytes, 477 packets, 0 unknown opcodes)**:
  - `IT_SET_CONTEXT_REG (0x69)`: 288 | `IT_NOP (0x10)`: 57 | `TYPE0`: 42 | `IT_SET_SH_REG (0x76)`: 21
  - `IT_EVENT_WRITE (0x46)`: 15 | `IT_DMA_DATA (0x50)`: 15 | `IT_WAIT_REG_MEM (0x3C)`: 12
  - `IT_EVENT_WRITE_EOS (0x48)`: 6 (`cmd=2`, 40-bit VA `0x11_2b52_9a68`) | `IT_EVENT_WRITE_EOP (0x47)`: 6 (`data_sel=1/2` to `0x10_1ec0_0040`) | `IT_ACQUIRE_MEM (0x58)`: 6
  - `IT_SET_UCONFIG_REG (0x79)`: 3 | `IT_INDEX_TYPE (0x2A)`: 3 | `IT_NUM_INSTANCES (0x2F)`: 3
  - `draws=0`, `dispatches=0`, `VideoOut flips=3 (cur_buf=2, last_arg=2)`.
- **Exact stall site captured by watchdog**:
  - All 10 worker threads parked cleanly in OS wait (`ret` in `ntdll`), while `T10264` was executing **`libSceFios2+0x28f12` (`inc rax`)** — part of a string/path canonicalization loop (`mov bl, [rax]; inc rax; test bl, bl; jne 0x28fc0`, `RAX=0x112b27a50d`, `RDI=0x112b1883cd`, `RSI=0x41`).
  - **[HYPOTHESIS]** `T10264` either stalled in a `libSceFios2` path loop (possibly triggered by `k_stat` missing `st_mode` / `st_nlink` / `st_mtime` or `0x400`-byte buffer handling) or spun waiting on a condition; must be verified by disassembling `libSceFios2+0x28fc0..0x29040` and logging `k_read`/`k_pread` in Phase 4.2.

---

## 5. Proposed Modular Architecture

```
src/
  core/       # Orbis/FreeBSD error codes, platform abstraction (Win/POSIX),
              # structured logger, granular profiler & GPU breadcrumb ring
  loader/     # param.sfo reader, SHA-1 PS4 NID codec & registry,
              # FSELF/ELF64 parser, PRX module manager & TLS slots
  hle/        # Modular HLE runtime: vmem (sorted O(N) sweep), sync (mutex/cond/
              # rwlock/sema/equeue), threads (PS4_ABI + MXCSR), VFS, HLE registry
  gpu/        # PM4 packet decoder, GCN (GFX7) decoder & SPIR-V testbed,
              # Vulkan 1.3/1.4 + SDL3 context & diagnostics
tools/
  mlb17_inspect.c  # Read-only CLI audit tool for user-provided PS4 dumps
tests/
  test_core_profiler.c
  test_loader_nid.c
  test_vmem.c
  test_sync_thread.c
  test_vfs.c
  test_pm4_gpu.c
```

### Reusable Open-Source Dependencies

| Component | Role | License | Status |
|---|---|---|---|
| Vulkan SDK 1.4 (`vulkan-1`, `vma`, `glslang`, `spirv-val`) | Graphics/compute backend & SPIR-V validation | Apache-2.0 / MIT | Integrated |
| SDL3 | Windowing, surface creation, input, audio | zlib | Integrated |
| `sirit` (`third_party/sirit`, `ea1c8221`) | Structured SPIR-V 1.3 emitter for GCN→SPIR-V | BSD-3-Clause | **Integrated (Phase 2.1)** |
| `VulkanMemoryAllocator` (via Vulkan SDK) | Buffer/image VRAM allocation & budget tracking | MIT | **Integrated (Phase 2.1)** |
| `Zydis` (`third_party/zydis`, `v4.1.1`) | x86-64 disassembly for SSE4a detection/patching | MIT | **Integrated (Phase 2.1)** |
| `LibAtrac9` | ATRAC9 audio decoding | MIT | Planned (Phase 2.3) |
| `stb_image` | `libScePngDec` / `libSceJpegDec` | Public Domain / MIT | Planned (Phase 2.3) |
| `miniz` / `xxHash` | Compression & fast shader/resource hashing | MIT / BSD-2 | Planned (Phase 2.3) |

### Verified Host CPU & MLB 17 Zydis Instruction Scan **[VERIFIED — Phase 2.1]**
- Host CPU: `AuthenticAMD` (`sse4a=1`, `avx2=1`, `bmi1=1`, `movbe=1`, `popcnt=1`, `lzcnt=1`).
- `eboot.bin` `PT_LOAD[0]` (first 2 MiB scanned via Zydis `v4.1.1`): `536,276` decoded instructions, `5` invalid bytes, `extrq=0/0`, `insertq=0/0`, `bextr=1,048`, `movbe=63`.
- Raw byte scan of entire `PT_LOAD[0]` (25.99 MiB) also found `0` candidates for `66 0F 78/79` and `F2 0F 78/79` (`EXTRQ`/`INSERTQ`). Older Intel CPUs lacking BMI1/MOVBE would need `BEXTR`/`MOVBE` handling.

---

## 6. Profiling & Diagnostics Design

Controlled via CMake option `MLB17_ENABLE_DIAGNOSTICS` (`ON` in `windows-diag`, `OFF` in `windows-prod`):

1. **Frame Timing & Stutters**: 4096-frame circular buffers for CPU and GPU frame times with exact sorted `P50`, `P95`, `P99`, `P99.9` percentiles and stutter detection (configurable threshold or `> 2.5×` rolling median).
2. **GPU/CPU Counters & Durations**: PM4 packets, draw calls, compute dispatches, shader compilations, pipeline creations, pipeline cache hits/misses, texture/buffer cache hits/misses/evictions, memory allocations & bytes, mutex acquires/contentions/wait time, CPU–GPU syncs, GPU readbacks, descriptor updates, and memory transfers.
3. **Device-Lost Diagnostics**: Lock-free/ring breadcrumb buffer recording sequence ID, stage/opcode, shader hash, and GPU address, dumped immediately on `VK_ERROR_DEVICE_LOST`.
4. **Low-Overhead Production Mode**: When `MLB17_ENABLE_DIAGNOSTICS=OFF`, `TRACE`/`DEBUG` logs and fine-grained hot-path timings compile out.

---

## 7. Technical Risks & Mitigations

| Risk | Severity | Mitigation |
|---|---|---|
| SDK 4.00 `libSceGnmDriver` / `libSceNpManager` ABI differences vs SDK 8–11 | High | Validate exact struct layouts from `shadPS4` & game disassembly; enforce strict error contracts |
| AMD vs NVIDIA Vulkan behavior differences (subgroups, workgroup > 1024, Pascal centroid) | High | Host GPU is AMD Radeon RX 6650 XT (Vulkan 1.4.315); keep vendor checks explicit, never assume one vendor's limits |
| SSE4a instructions (`EXTRQ`/`INSERTQ`) & SysV ABI / 128-byte red zone on Windows | Medium–High | Verify `PS4_ABI` (`__attribute__((sysv_abi))`) in unit tests; add Zydis SSE4a patching in Phase 2 |
| `sceKernelMemoryPoolBatch` lock contention & texture LOD churn (observed in Show 20/21) | Medium–High | Design `vmem` with sorted intervals (O(N) sweep) from day one; profile mutex contention |
| `VK_ERROR_DEVICE_LOST` from implausible `T#` / 32-bit texture size overflow | Medium | Validate ranges and sizes in 64 bits; maintain GPU breadcrumb ring & query timestamps |
| `eboot.bin` relocations / TLS / dynamic `PS4/ffmpeg.prx` initialization order | Medium | Build strict loader tests against synthetic ELF/FSELF + opt-in live `MLB17_GAME_DIR` test |

---

## 8. Phased Implementation Roadmap

1. **Phase 0 — Audit & Architecture (Complete)**: Repo comparison, `show23-0.2.0` selection, MLB 17 static dump audit.
2. **Phase 1 — Generic Infrastructure & Automated Validation (This Iteration)**: Core platform/logger/profiler, FSELF/ELF/PRX loader + NID resolver, modular HLE (`vmem`, `sync`, `thread`, `vfs`), PM4/GCN decoders + minimal SPIR-V testbed, Vulkan + SDL3 context, `mlb17-inspect` CLI, and full `diag`/`prod` CTest suites.
3. **Phase 2 — Full Recompiler Integration & Boot Bring-up**: Integrate `shadPS4` GCN→SPIR-V recompiler + `sirit` + `VMA` + `Zydis` SSE4a patcher, implement missing SDK 4.00 `GnmDriver`/`kernel` contracts, link `libc.prx`/`libSceFios2.prx`/`PS4/ffmpeg.prx`, and boot `eboot.bin` incrementally to title screen.
4. **Phase 3 — Gameplay Stabilization & Measurement-Driven Optimization**: Fix root causes from diagnostic logs/breadcrumbs, implement `IT_GET_LOD_STATS` if triggered, batching/descriptor caching/pipeline prewarming, optimize hot paths proven by profiler percentiles.
5. **Phase 4 — Future Enhancements (Post-Stabilization Only)**: Internal resolution scale, unlocked FPS with correct timestep, FSR, ultrawide, custom graphics settings, persistent shader cache, cross-vendor GPU validation, native Linux CI/build, and launcher integration.

---

## 9. Phase 4.2 — Live Boot Bring-Up Root Causes & Verified Metrics **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Symptom | Verified Root Cause | Fix |
|---|---|---|
| Stall at `LOADINGBALL.TX4` (`eboot+0x542818` infinite loop) | 1 MiB read buffer in demand-paged `MEM_RESERVE` heap caused Win32 `NtReadFile` (`_read`) to fail without triggering user-mode VEH | `hle_vmem_ensure_committed` + `modmgr_ensure_committed` before VFS read/pread/write/pwrite + `VfsStats` tracking |
| Silent `0xC0000005` at `eboot+0x1155624` (`RBP - RSP = 0x101B0`) | PS4 ELF omits Windows `__chkstk`; 66 KiB stack frame jumped past Windows's 4 KiB stack guard page | Pre-committed 4 MiB main stack (`/STACK:4194304,4194304`) and 1 MiB worker thread stacks (`CreateThread`) |
| `PM4 submit[0] failed: -2` (`PM4_ERR_TRUNCATED`) on Submit #3 | `sceGnmInsertPopMarker` wrote 2 dwords into an 18-dword DCB slot, leaving uninitialized tail garbage | Pad remaining reserved DCB dwords in `emit_type3` with `PM4_TYPE_2` NOPs (`0x80000000`) |
| `scePthreadExit` returning into `ud2` (`eboot+0x10fcb85`) | Thread exit wrapper returned to guest instead of terminating host thread | Real `hle_thread_exit` calling key destructors + `ExitThread(0)` / `pthread_exit(ret)` |
| `libSceFios2` `S_IFMT` (`0xF000`) stat checks failing | `OrbisKernelStat.st_mode` (`+0x08`) was zeroed | Exact 120-byte FreeBSD/PS4 `OrbisKernelStat` with `_Static_assert` and `fill_orbis_stat()` |
| Sync handle pool exhaustion (`g_mutexes[256]`, etc.) | Fixed static arrays capped concurrent sync objects | Dynamic `calloc`/`free` handles + FreeBSD lazy init (`NULL` handle) |
| SCREAM/BRB init crash at `eboot+0x82119` (`int 0x41`) | `sceKernelVirtualQuery` did not populate the 72-byte `OrbisKernelVirtualQueryInfo` (`flags`, `memory_type`, `name`, `FIND_NEXT`); `OrbisAudioOutSystemState.channels` was 0; `AUDIO_MAX_PORTS=8` (BRB opens up to 15) and `AUDIO3D_MAX_OBJS=64` (BRB supports 512) | Implemented 72-byte `OrbisKernelVirtualQueryInfo` + `hle_virtual_query_ex`, `AUDIO_MAX_PORTS=32`, `AUDIO3D_MAX_OBJS=512`, `OrbisAudioOutSystemState` (`channels=2`, `loudness=-70.0f`) |
| Access violation inside `ajm_batch_start` (`WRITE` at `0x28`) | `libSceAjm` batch job & start/wait wrappers used wrong SysV ABI parameter order vs `eboot+0xf0b9d..0xf0dbc` | Exact signatures for `sceAjmBatchJobInlineBuffer`, `ControlBufferRa`, `RunSplitBufferRa`, `BatchStartBuffer` (6 args), and `BatchWait` (4 args) with atomic IDs |

### Verified Live Boot Telemetry (`mlb17-run.exe "D:\mlb17\CUSA06387" --stage eboot`)

- **6 s headless watchdog run (`--timeout-ms 6000`)**:
  - Exit code `0` (zero fatal exceptions, zero unhandled faults).
  - **42** tracked live threads (including `SceFios*`, `Display Engine`, `flipDisplay`, `kickCompletion`, `MainMultiTask`, `DataStream`, `BinkAsy2/4`, `Kinematics`, `brbDriver`, `brbClient`).
  - **321** VideoOut flips (`cur_buf=2`, `last_arg=320`) — steady ~60 Hz pacing.
  - **55,266** PM4 packets processed (`eop=331`, `eos=11`, `acquire=11`, `unknown=0`), **972,848 B** captured across **342** submits (`SET_CONTEXT_REG=39,303`, `SET_SH_REG=3,003`, `NOP=6,080`, `TYPE_2=5,496`, `IT_OP 0x2F=342`, `0x2A=341`).
  - **VFS**: `opens=26 closes=25 reads=14 (1,441,792 B) preads=2,481 (239,892,650 B) read_err=0 pread_err=0 stats=74`.
  - **VEH**: `fs=0 sse4a=0 vmem=7,134 bss=158 unhandled=0`.
- **3 s windowed run (`--window --timeout-ms 3000`, AMD Radeon RX 6650 XT, Vulkan 1.4.315, SDL3 swapchain)**:
  - Exit code `0`, **180** flips (~60 FPS), **30,780** PM4 packets, **39** tracked threads, `unhandled=0`.

---

## 10. Phase 4.3 — `libSceGnmDriver` Emitter ABI Fix, PM4 Draw/Context Decoding, Sirit Graphics Recompiler (`.FXBPS4`) & First Live Vulkan Render **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Symptom | Verified Root Cause | Fix |
|---|---|---|
| `draws=0` and `dispatches=0` across all live submits | Disassembly of `eboot.bin` proved every fixed-size `sceGnm*` emitter (`SetVs/Ps/Cs/Es/Gs/Hs/Ls/Embedded`, `DrawIndex*`, `Dispatch*`, `SetVgtControl`, `ResetVgtControl`, `Insert*Marker`, `InsertWaitFlipDone`) checks `test eax, eax; jne skip; add [rbx+0x10], fixed_bytes` and requires **`0` (`ORBIS_OK`)** on success — only `DrawInit*`/`DispatchInit*` return dword counts. Additionally `SetVs/Ps/Cs` take `StageRegisters` struct pointers and `SetWaveLimitMultipliers` takes `(pipe_id, &multipliers)` | Split `emit_type3_nopad` (init emitters) vs `emit_type3_status` (returns `ORBIS_OK` + `PM4_TYPE_2` tail padding); implemented real `VsStageRegisters` (7 dw), `PsStageRegisters` (12 dw), `CsStageRegisters` (9 dw) emission in `src/hle/gnm_driver.c` |
| `COMPUTE_*` SH registers silently dropped | `Pm4Processor::sh_regs` was sized `512`, below `PM4_SH_COMPUTE_USER_DATA_0 (0x0240)` | Expanded `sh_regs` to `1024` dwords in `src/gpu/pm4.{h,c}` and added named constants, granular stats (`0x2A`, `0x2F`, `sh_0c/14/4c`, `vs/ps/cs` binds, `dma_shader_prefetches`), and `Pm4Callbacks` |
| Real `.FXBPS4` shader decoding gaps | `V_MADMK_F32 (0x20)` / `V_MADAK_F32 (0x21)` always carry a 32-bit literal; `VINTRP`, `DS`, `MIMG` formats missing | Completed GFX7 decoder + `gcn_measure_shader_dwords` + `fxbps4_extract_shaders` (`OrbShdr` scanner) in `src/gpu/gcn_decoder.{h,c}` |
| Compute-only Sirit recompiler & Vulkan context | Needed VS/PS/embedded shaders, `DI_PT_RECTLIST` (`0x11`) GS, and Vulkan 1.3 dynamic rendering | Added `gcn_recompile_graphics_sirit` and `gcn_emit_rectlist_gs_sirit` (deduplicated Sirit struct IDs for `Block` decorations) in `src/gpu/gcn_recompiler.{h,cpp}`; enabled `dynamicRendering` + `geometryShader` + `queue_lock` + `vk_ctx_present_vk_image` in `src/gpu/vk_context.{h,c}`; implemented GPU-resident RT cache, 1D Thin detiling, Set 0 descriptor layout (`0..3` SSBO, `4..7` sampler), and PPM readback in `src/gpu/video_core.{h,cpp}` |

### Verified Tests & Live Metrics

- **Real `.FXBPS4` shader verification (`test_video_core_sirit_vma` + `spirv-val --target-env vulkan1.3`)**:
  - `BANK_ISOLATE/SIMPLE.FXBPS4`: **2/2** shaders compiled + validated.
  - `BANK_STANDARD/SPRITE.FXBPS4`: **32/32** shaders compiled + validated.
  - Synthetic embedded VS/PS, RectList GS (`Triangles` -> 4-vertex `TriangleStrip`), and textured PS (`VINTRP` + `MIMG image_sample_lz` + `EXP mrt0`): all validated cleanly.
  - End-to-end 2-pass **PM4 → `VideoCore` → Sirit VS/PS → VMA Render Target** test: **`nonblack=4096/4096, rt_reuses=1`**.
- **Test suites**:
  - `windows-diag`: **16/16 passed (100%)**, 0 warnings.
  - `windows-prod`: verified below.
- **Live MLB 17 boot (`--stage eboot --gpu --timeout-ms 6000 --dump-frame phase43_frame.ppm`)**:
  - Exit code `0`, **`draws=1226`**, **`dispatches=6`**, **`pkts=110584`**, **`eop=316`**, **`eos=6`**, **`acquire=6`**, **`unknown=0`**, **`unhandled=0`**, **`flips=313`**, **39** tracked threads.
  - Captured frame **`phase43_frame.ppm` (`1280×720`)**: **`nonblack=921600` (100% pixels rendered by compiled GCN shader on AMD RX 6650 XT)**, currently solid `(128, 128, 128)` matching `dummy_img` fallback because the HDR buffer `0x11159e0000` sampled by PS `0x111ddb7e00` is written by GPU (`CB_COLOR1` / CS `0x111dff8500`) rather than CPU-committed memory.
- **Live windowed run (`--stage eboot --window --timeout-ms 4000`)**:
  - Exit code `0`, **`draws=852`**, **`dispatches=6`**, **`pkts=77260`**, **`flips=220` (~60 Hz)**, **`unknown=0`**, **`unhandled=0`**.

---

## 11. Phase 4.4 — `CB_RESOLVE`, BC1..BC7 1D-Thin Detiling, Indirect Descriptor Tables & First Real Game Frame **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Symptom | Verified Root Cause | Fix |
|---|---|---|
| Solid gray `(128,128,128)` output (`dummy_img` fallback) | Final blit PS `0x111ddb7e00` samples `0x11159e0000`, which is populated by a `CB_RESOLVE` draw (`CB_COLOR_CONTROL = 0x00CC0030`, mode `3`) copying `CB_COLOR0` (`0x11169e0000`) → `CB_COLOR1` (`0x11159e0000`) | Implemented `vc_execute_cb_resolve` (`vkCmdBlitImage`) on `cb_mode == 3` in `src/gpu/video_core.cpp` |
| `SCE_PRESENTS_HD.TX4` skipped | `upload_cpu_texture` returned `nullptr` for BC formats, checked `nfmt == 6` instead of GCN `T#` `nfmt == 9` for sRGB, and ignored `tsharp[4]` pitch + `tsharp[3]` swizzle | Added BC1..BC7 `1D Thin` (`0x0D`) & linear pitch detiling, `nfmt==9` sRGB mapping, `VkComponentMapping` swizzle, and live content-hash refresh in `src/gpu/video_core.cpp` |
| Per-draw shader recompilation & VS/PS SSBO collision | `gcn_hash_graphics_shader` hashed raw dynamic `user_data` ring addresses; both VS and PS bound SSBOs starting at slot `0` | Backed `s0..s15` by push constants (`ud[0..15]` VS, `ud[16..31]` PS), split SSBO bindings (`VS: 0..1`, `PS: 2..3`), and hashed only bytecode + fetch shader + `V#` strides in `src/gpu/gcn_recompiler.{h,cpp}` |
| HDR RT never cleared between frames | Boot compute dispatch (`0x111dff8500`) clears CMASK of `0x11169e0000` | Added `vc_on_dispatch` marking HDR `R16G16B16A16_SFLOAT` RTs for `VK_ATTACHMENT_LOAD_OP_CLEAR` on the next frame |
| Indirect resource tables (Bink FMV & `SPRITE.FXBPS4`) | PS `0x111dd73f00` loads `T#`/`S#` descriptors via `SMRD s_load_dwordx8`/`x4` from a 64-bit table pointer in `user_data`; VS `0x1955979` uses SI/CI `MUBUF 0x0C/0x0F` | Tracked `SgprOrigin` across `SMRD` loads in `gcn_recompiler.cpp`, added `MUBUF 0x0C..0x0F`, and resolved indirect `T#`/`V#`/`C#` descriptors in `video_core.cpp` |

### Verified Tests & Live Metrics

- **Build & CTest**: `windows-diag` **16/16 (100%)** and `windows-prod` **16/16 (100%)**, 0 warnings (incl. 3-pass `CB_RESOLVE` + real `SCE_PRESENTS_HD.TX4` BC1 1D-Thin + push-constant shader cache hit test).
- **First real rendered game frame (`--stage eboot --gpu --timeout-ms 4500 --dump-frame phase44_presents.ppm --dump-frame-index 40`)**:
  - Visually verified **`phase44_presents.png` (`1280×720`)**: crisp **"Sony Interactive Entertainment presents"** logo (`nonblack=20121`, 362 unique anti-aliased shades, RGB `0..118`).
  - `VideoCore`: `draws=812 skipped=0 resolves=209 clears=8 pipes=2 sh_ok=2 sh_fb=0 sh_hit=1204 sh_miss=2 rts=5 tex=2 bc=1 ind_tex=0 rt_reuse=209`.
- **8.5 s live boot reaching FMV intro (`--stage eboot --gpu --timeout-ms 8500`)**:
  - Printed `ATT_SCREEN: FMV player init.`
  - `VideoCore`: `draws=1039 skipped=0 resolves=278 clears=102 pipes=4 sh_ok=5 sh_fb=0 sh_hit=1517 sh_miss=5 rts=5 tex=8 bc=1 ind_tex=88 rt_reuse=280` (**99.7% shader cache hit rate, `sh_fb=0`**).
  - `VEH`: `unhandled=0`, `PM4`: `unknown=0`.
- **4.5 s live windowed run (`--stage eboot --window --timeout-ms 4500`)**:
  - Exit code `0`, **`pres_rt=156 pres_fb=0`** (100% of swapchain presents blitted from live GPU render targets), `draws=596 skipped=0 resolves=155 sh_fb=0`.

---

## 12. Phase 4.5 — Bink FMV Video Bring-Up (`BinkOpaque`/`BinkAlpha`, Multi-SSBO Fetch Shaders & Indirect `V#` Unpacking) **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Symptom | Verified Root Cause | Fix |
|---|---|---|
| Bink FMV intro draws (`Submit 307+`, `VS 0x111dd74100`, `PS 0x111dd73f00`) output `nonblack=0` | `BinkOpaque VS` (`SPRITE.FXBPS4` `OrbShdr[130]`) invokes fetch shader `0x1112a00740` (`s_swappc_b64`) reading indirect `V#`s from `s[2:3]` and loads a 4×4 matrix via `s_buffer_load_dwordx16` from `C#` (`s[4:7]`). With `GCN_STAGE_MAX_SSBOS == 2`, slot 2+ collided onto `ssbo_vars[0]` (the `V#` table), collapsing vertex transforms off-screen | Expanded bindings to `GCN_STAGE_MAX_SSBOS = 8`, `GCN_VS_SSBO_BASE = 0`, `GCN_PS_SSBO_BASE = 8`, `GCN_MAX_SSBO_BINDINGS = 16`, `GCN_MAX_TEX_BINDINGS = 8` in `src/gpu/gcn_recompiler.h` and replaced hardcoded texture binding base `4u` with `GCN_MAX_SSBO_BINDINGS` in `src/gpu/gcn_recompiler.cpp` |
| Indirect `V#` vertex attributes misread (wrong stride & packed formats) | `MUBUF`/`MTBUF` read `stride_bytes` only from `user_data[srsrc + 1]` (zero for indirect `V#`s loaded via `s_load_dwordx4`) and read raw dwords instead of unpacking packed PS4 formats (`8_8_8_8_UNORM`, `16_16_FLOAT`, `32_32_32_FLOAT`, etc.) and `dst_sel` | Added shared `read_vsharp_from_input` helper (used by both `gcn_hash_graphics_shader` and `GcnGfxCtx`), safe `src_sbase` capture before `SMRD` origin overwrites, unaligned byte-offset loading, and full `dfmt`/`nfmt`/`dst_sel` unpacking for `MUBUF`/`MTBUF` (`dfmt` 1/2/3/4/5/10/11/12/13/14, `nfmt` 0..7) in `src/gpu/gcn_recompiler.cpp` |
| Potential SPIR-V UB/NaN in Bink gamma 2.2 curve | `BinkFragmentMainOpaque` (`OrbShdr[131]`) computes `v_max_f32(0, c)` → `v_log_f32` → `* 2.2` → `v_exp_f32`; `OpLog2(0.0)` is undefined in SPIR-V `GLSL.std.450` | Clamped `v_log_f32` (`VOP1 0x27`) input to `max(x, 1.17549435e-38f)` in `src/gpu/gcn_recompiler.cpp` |
| Missed live texture updates, small SSBO alignment & `BGRA_SRGB` readback swap | `hash_guest_tex_sample` only checked 3 windows across a 2 MB 1920×1088 Y-plane; `vc_readback_render_target_rgba8` swapped R↔B for `B8G8R8A8_UNORM` only (missing `B8G8R8A8_SRGB`); `buf_is_ptr` upload capped at 256 B | Sampled 8 evenly-spaced 64 B windows, padded SSBO uploads to 16 B, expanded `buf_is_ptr` upload to 4096 B when mapped (fallback 256 B), fixed `stride`/`num_rec` sizing, and added `VK_FORMAT_B8G8R8A8_SRGB` R↔B swap in `src/gpu/video_core.cpp` |

### Verified Tests & Live Metrics

- **Build & CTest**: `windows-diag` **16/16 (100%)** and `windows-prod` **16/16 (100%)**, 0 warnings.
- **Shader & GPU unit tests (`test_video_core_sirit_vma`)**:
  - `BANK_STANDARD/SPRITE.FXBPS4`: **35/35** shaders compiled + `spirv-val --target-env vulkan1.3` validated (explicitly including `OrbShdr[81]` `BinkAlpha PS`, `[130]` `BinkOpaque VS`, and `[131]` `BinkOpaque PS`).
  - Synthetic Bink multi-SSBO fetch-shader (`s_swappc_b64`, 3 indirect `V#`s incl. `8_8_8_8_UNORM`, 4th SSBO `C#` matrix) + 3-plane YUV PS (direct `Y` + indirect `Cr`/`Cb` `R8_UNORM`, `log2(max(0,c))*2.2`, `exp2`, `B8G8R8A8_SRGB` readback): **PASSED (`center RGBA=255,92,0,255, ind_tex=2`)**.
- **Non-regression (`SCE_PRESENTS_HD`, flip 40)**: `phase45_presents.png` (`1280×720`) visually verified crisp **"Sony Interactive Entertainment presents"** logo (`nonblack=20121`, `unique_colors=411`, `sh_ok=2`, `sh_fb=0`, `skipped=0`).
- **Live Bink FMV intro video (visually inspected with `read_file`)**:
  - **Flip 380 (`14 s`, `phase45_bink.png`)**: 3D **San Diego Studio** ribbon logo cleanly rendered (`nonblack=51625`, `unique_colors=2142`, `maxRGB=(0, 42, 109)`, `draws=1602`, `skipped=0`, `resolves=465`, `sh_ok=5`, `sh_fb=0`, `ind_tex=458`).
  - **Flip 440 (`16 s`, `phase45_bink_440.png`)**: Smooth live animation (`nonblack=72857`, `unique_colors=2132`, `maxRGB=(0, 38, 110)`, `draws=1908`, `skipped=0`, `ind_tex=662`).
  - **Flip 550 (`22 s`, `phase45_bink_550.png`)**: Continued animation (`nonblack=82392`, `unique_colors=2222`, `maxRGB=(0, 41, 110)`, `flips=1075`, `draws=3490`, `skipped=0`, `ind_tex=1566`).
  - **Flip 930 / watchdog (`23 s`, `phase45_bink_950.png`)**: Light flare sweeping diagonally across the 3D San Diego Studio ribbon logo (`nonblack=97508`, `unique_colors=14566`, `maxRGB=(137, 194, 254)`, `draws=3026`, `skipped=0`, `resolves=929`, `ind_tex=1322`, `sh_ok=5`, `sh_fb=0`).

---

## 13. Phase 4.6 — `libScePad` ABI Fix, Live SDL3 Input & Vulkan Per-Frame Command Batching **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Area | Verified Root Cause | Fix |
|---|---|---|
| `libScePad` struct ABI & stack smash | Disassembly of `eboot.bin` proved `sizeof(ScePadData) == 0x78` (`0xf207b9`: `imul rax, rax, 0x78`) with `connected` at **`+0x4C`** (`0xf20836`), and `scePadGetControllerInformation` passes a **`0x20`-byte** stack buffer (`0x1cafe9..0x1cb048`). Previously `OrbisPadData` was `0x90` bytes (`connected` at `+0x60`) and `pad_get_info` called `memset(info, 0, 128)`, overflowing 96 bytes of caller stack | Corrected `OrbisPadData` (`0x78` bytes, `connected` `+0x4C`) and `OrbisPadControllerInfo` (`0x20` bytes) with `_Static_assert`s and `ORBIS_PAD_BUTTON_*` macros in `src/hle/pad_input.h`; switched pad state to lock-free C11 `<stdatomic.h>` in `src/hle/pad_input.c`; added trailing stack-canary regression test in `tests/test_hle_sys_pad_img.c` |
| Live controller / keyboard input | `vk_ctx_poll_events` only checked `QUIT`/`ESCAPE` and never updated `libScePad` | Added `SDL_Gamepad` hot-plug/polling + keyboard-to-DualShock mapping (`vk_ctx_poll_pad_state`) in `src/gpu/vk_context.{h,c}`, wired into `on_video_out_flip` and added `--auto-press-flip <N>` in `tools/mlb17_run.c` |
| Per-draw Vulkan submit/wait bottleneck | Every draw, `CB_RESOLVE`, and texture upload created a temp command buffer/pool/staging buffer and called `vkQueueSubmit` + `vkQueueWaitIdle` | Added persistent per-frame `frame_cmd`, `frame_dpool` (512 sets), `frame_fence`, and **16 MiB host-visible ring buffer** (`frame_upload_buf`) with `mlb_vma_flush_buffer`, color-attachment hazard barriers, texture-before-SSBO ring ordering, and `vc_flush` in `src/gpu/vma_allocator.{h,cpp}` and `src/gpu/video_core.{h,cpp}` |

### Verified Tests & Live Metrics

- **Build & CTest**: `windows-diag` **16/16 (100%)** and `windows-prod` **16/16 (100%)**, 0 warnings (incl. `OrbisPadData`/`OrbisPadControllerInfo` ABI + stack-canary test and 3-pass `CB_RESOLVE` batch test asserting **`frame_flushes == 1`**).
- **Batched FMV throughput (`--stage eboot --gpu --timeout-ms 14000 --dump-frame-index 380`)**:
  - Improved from `flips=465` / `draws=1599` (Phase 4.5) → **`flips=662` (+42.4%) / `draws=2253` / `flushes=661` (1.00 flush/frame)**, `skipped=0`, `resolves=661`, `sh_ok=5`, `sh_fb=0`, `ind_tex=720`, `unhandled=0`.
  - Pixel-exact parity at flip 380 (`phase46_bink_batched.png`: `nonblack=51625`, `unique=2142`, `maxRGB=(0, 42, 109)`).
- **Live windowed mode (`--stage eboot --window --timeout-ms 5000`)**:
  - Exit code `0`, **`pres_rt=264 pres_fb=0`** (up from `156` in 4.5 s in Phase 4.4 — near full 60 Hz after 1.7 s boot/link!), `draws=1026`, `resolves=263`, `flushes=263`, `skipped=0`, `sh_fb=0`, `unhandled=0`, `unknown=0`.
- **25 s FMV progression (`--auto-press-flip 600 --timeout-ms 25000 --dump-frame-index 800`)**:
  - Exit code `0`, `flips=988`, `draws=3168`, `resolves=988`, `flushes=988`, `skipped=0`, `sh_ok=5`, `sh_fb=0`, `ind_tex=1506`, `unhandled=0`.
  - Visually verified **`phase46_post_fmv_800.png` (`1280×720`)**: full-brightness, razor-sharp **San Diego Studio ™** 3D logo (`nonblack=140603`, **`24,618` unique colors**, **`maxRGB=(255, 255, 255)`**), confirming exact YUV→RGB + gamma 2.2 + `B8G8R8A8_SRGB` output fidelity. The studio splash remains active through flip 800 (unskippable at flips 350/600); advancing past the full FMV into the title screen / Frontend menu is the next target (Phase 4.7).

---

## 14. Phase 4.7 — User Service Login Event, Coherent Wall-Clock Timing, AudioOut Pacing & Post-FMV Bring-Up **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Symptom | Verified Root Cause | Fix |
|---|---|---|
| `--auto-press-flip` never skipped `MLB_INTRO.BIK` | In `eboot.bin`, `0xf1f236` polls `sceUserServiceGetEvent` (`yH17Q6NWtVg`), and the listener (`0xf1fa0e`) calls `scePadOpen` (`xk0AcarP3V4`) only after receiving `SCE_USER_SERVICE_EVENT_TYPE_LOGIN`. Previously `us_get_event` always returned `ORBIS_USER_SERVICE_ERROR_NO_EVENT (0x80960007)`, so `scePadOpen`/`scePadRead` were never called and the skip check (`0x10a9a52`: `test ax, 0x4008`) never fired | Added atomic one-shot `g_us_login_sent` flag in `src/hle/sys_services.c` (reset in `us_init`), returning `OrbisUserServiceEvent { event_type = 0, user_id = 0x10000001 }` once on the first `us_get_event` call and `0x80960007` thereafter (returning `ORBIS_KERNEL_ERROR_EINVAL` if `ev == NULL`). Added regression test in `tests/test_hle_sys_pad_img.c` |
| `MLB_INTRO.BIK` stalled near the San Diego Studio logo | `RADTimerRead @ 0xc58d0` calls `sceKernelGettimeofday` (`ejekcaNQNq0`). Previously `k_gettimeofday` and `k_clock_gettime(CLOCK_REALTIME)` stitched `time(NULL)` with `plat_time_ns() % 1e9`, whose sub-second boundaries were out of phase — causing ~1000 ms backward jumps once per second and stalling `BinkWait` (`0xa3e70`) | Added `host_realtime_ns()` using a single coherent wall-clock sample (`GetSystemTimePreciseAsFileTime` minus `116444736000000000ULL` × 100 on Windows; `clock_gettime(CLOCK_REALTIME)` on POSIX) in `src/hle/libkernel_ext.c` and used it in both `k_clock_gettime(0\|13)` and `k_gettimeofday`. Added 500-iteration monotonicity test in `tests/test_hle_kernel_libc.c` |
| Unpaced Bink audio thread (`0x9e339` / `0x9e394`) | `ao_output` returned immediately, causing Bink's audio pump to spin at 100% CPU | When `ptr != NULL && freq > 0`, `ao_output` in `src/hle/audio.c` now sleeps `min((len * 1e9) / freq, 50 ms)` via `plat_sleep_ns` while keeping `ptr == NULL` drain calls instantaneous |

### Verified Tests & Live Metrics

- **Build & CTest**: `windows-diag` **16/16 (100%)** and `windows-prod` **16/16 (100%)**, 0 warnings.
- **Real-time FMV playback (no `--auto-press-flip`, visually inspected)**:
  - **Flip 450 (`16 s`, `phase47_fmv_realtime.png`)**: Full-brightness **San Diego Studio ™** 3D logo (`nonblack=152364`, `unique=25935`, `maxRGB=(255, 255, 255)`, `flips=772`, `draws=2613`, `skipped=0`, `sh_ok=5`, `sh_fb=0`, `unhandled=0`).
  - **Flip 900 (`25 s`, `phase47_fmv_900.png`)**: Smoothly advances past the SDS logo into the actual **MLB The Show 17** Bink cinematic (jersey `#17` facing the stadium scoreboard `THE SHOW 17` / `4 5 6 7 8 9 R H E`; `nonblack=427831`, **`unique=48305`**, `maxRGB=(232, 229, 217)`, `flips=1204`, `draws=3882`, `dispatches=909`, `ind_tex=1802`, `skipped=0`, `sh_ok=5`, `sh_fb=0`, `unhandled=0`, `unknown=0`).
- **FMV skip & post-FMV screens (`--auto-press-flip 350`, visually inspected)**:
  - **Flip 450 (`20 s`, `phase47_frontend.png`)**: Clean **Legal / Trademarks Splash Screen** with blurred stadium backdrop and all 7 crisp full-color BC-compressed licensed logos (`MLB`, `MLB.com`, `Minor League Baseball`, `National Baseball Hall of Fame`, `Cooperstown Collection`, `MLB Players Choice`, `Major League Baseball Players Alumni`; `nonblack=921585`, `unique=13552`, `maxRGB=(255, 255, 255)`, `flips=1081`, `draws=1974`, `tex=159`, `bc=152`, `ind_tex=152`, `skipped=0`, `sh_ok=5`, `sh_fb=0`, `unhandled=0`, `unknown=0`, `VFS preads=1.32 GB`).
  - **Flip 1000 (`25 s`, `phase47_post_legal.png`)**: Clean **Auto-Save / Loading Splash Screen** featuring **Anthony Rizzo #44** (Chicago Cubs), skyline double-exposure, signature, crisp logo, auto-save text, and baseball loading spinner (`nonblack=908138`, **`unique=129200`**, `maxRGB=(255, 255, 255)`, `flips=1337`, `draws=2202`, `dispatches=104`, `tex=159`, `bc=152`, `ind_tex=182`, `skipped=0`, `sh_ok=5`, `sh_fb=0`, `unhandled=0`, `unknown=0`, `VFS preads=1.83 GB`).
  - **UI Engine entry confirmed in log**: Immediately after flip 1000, the game entered the live Frontend UI engine screens: `[Miscellaneous\Topbar->Topbar (0)]`, `[Miscellaneous\Background->Background (0)]`, and `[Online\OnLine_icons and Ticker->Online Icons (0)]`.

---

## 15. Phase 4.8 — Fast VMem Check, Persistent Buffer Cache, Dynamic Depth Rendering, Structured GCN CFG & Live Frontend Menu **[VERIFIED]**

### Root Causes Diagnosed & Fixed

| Bottleneck / Symptom | Verified Root Cause | Fix |
|---|---|---|
| Frontend stalled at `flips=1062` / `~92 ms/draw` (`2510` draws in `65 s`) | `runtime_is_guest_mapped` looped over Windows `VirtualQuery` across fragmented 64 KB demand-paged direct-memory pages on every draw (caught in 3 of 4 snapshots: `T17416`, `T6296`, `T27636`) | Upgraded `hle_vmem_is_mapped` in `src/hle/vmem.c` to walk contiguous sorted readable `VmemMapping`s; added zero-syscall VMem + loaded-module fast paths to `runtime_is_guest_mapped` in `src/runtime/runtime.c` (with regression checks in `tests/test_vmem.c`) |
| `157` full Vulkan queue stalls in `324` 3D draws | Every mesh draw blindly re-uploaded large shared vertex/index buffers into a 16 MiB ring buffer, forcing constant `vkQueueSubmit` + `vkWaitForFences` flushes | Expanded batching to `2048` descriptor sets + `64 MiB` ring buffer, added a persistent content-hashed VMA large-buffer cache (`>= 4 KiB`, `512 MiB` cap) with per-frame ring deduplication (`< 4 KiB`) and hazard-free two-phase upload in `src/gpu/video_core.cpp` |
| `360` skipped depth-only draws (`Submit #1042`) & missing Z-buffering | PM4 did not decode `DB_Z_INFO`/`DB_Z_WRITE_BASE`/`DB_HTILE_DATA_BASE`, and `VideoCore` only supported color attachments | Decoded `DB_Z_INFO (0x10)`, `DB_Z_READ_BASE (0x12)`, `DB_Z_WRITE_BASE (0x14)`, `DB_HTILE_DATA_BASE (0x05)`, `DB_DEPTH_CONTROL (0x200)`, and `CB_COLORx_CMASK` in `src/gpu/pm4.{h,c}`; added `VK_FORMAT_D16_UNORM` / `VK_FORMAT_D32_SFLOAT` dynamic depth targets, depth-only/color+depth pipelines, and depth-as-texture sampling in `src/gpu/video_core.cpp` |
| Black Frontend menu (`nonblack=0` on flips `1350..1910`) | Frontend composite/UI/DOF shaders (`DOF.FXBPS4` `OrbShdr[3]`, `SPRITE.FXBPS4` `OrbShdr[5]/[77]`, composite PS `0x111dd5a900`) use `SOPP` branches, `SOPC`/`SOPK` compares, 64-bit `s_*_saveexec_b64` / `SOP2` mask ops, `EXEC` predication, and `MIMG 0x25` explicit LOD; `gcn_measure_shader_dwords` also truncated multi-exit shaders at the first `S_ENDPGM` | Updated `gcn_measure_shader_dwords` in `src/gpu/gcn_decoder.c` to track forward branch targets past early `S_ENDPGM`; added structured SPIR-V 1.3 CFG dispatcher (`OpLoopMerge` + `OpSelectionMerge` + `OpSwitch`), `SOPC`/`SOPK`/`SOP2` 64-bit mask ops, `s_*_saveexec_b64`, `EXEC`-predicated VGPR writes, and `MIMG 0x25` (`image_sample_l`) in `src/gpu/gcn_recompiler.cpp` |
| Indiscriminate HDR wipes (`clears=45026`), depth-clear clobbering UI RT, & hardcoded blend | `vc_on_dispatch` cleared all `R16G16B16A16_SFLOAT` RTs on every `gx=48\|384` dispatch; depth-clear draws used `cb_target_mask=0x0` while `CB0` pointed to UI RT; UI draws used premultiplied alpha (`CB_BLEND0_CONTROL = 0x65010501`) | Matched exact `CMASK`/`HTILE` addresses from `cs.user_data[0..1]` in `vc_on_dispatch` (with targeted fallback), honored `CB_TARGET_MASK`, decoded full GCN `CB_BLEND0_CONTROL` factors/ops/separate-alpha into `GfxPipelineKey` in `src/gpu/video_core.cpp`, and fixed the watchdog/flip PPM truncation race in `tools/mlb17_run.c` |

### Verified Tests & Live Metrics

- **Build & CTest**: `windows-diag` **16/16 (100%)** and `windows-prod` **16/16 (100%)**, 0 warnings.
- **Shader & GPU tests (`test_video_core_sirit_vma`)**:
  - `SIMPLE.FXBPS4`: **2/2** compiled + `spirv-val --target-env vulkan1.3` validated.
  - `SPRITE.FXBPS4`: **36/36** compiled + `spirv-val` validated (including branched multi-exit `OrbShdr[5]` and `exec`-masked `OrbShdr[77]` + `MIMG 0x25`, plus `BinkAlpha`/`BinkOpaque`).
  - `DOF.FXBPS4`: **6/6** compiled + `spirv-val` validated (including 7-branch `OrbShdr[3]`).
  - Synthetic Step 8 (8 KiB IB persistent cache reuse + depth-only / color+depth rendering): **PASSED (`draws=2, buf_hits=1, flushes=1`)**.
- **Live Frontend Menu (`windows-prod`, `45 s`, `--auto-press-flip 450`, visually inspected)**:
  - **`phase48_menu_cfg.png` (`flip=1450`, `rt=0x1112a08000`)**: First live rendered **MLB The Show 17** Frontend interactive screen — **"CHOOSE YOUR EXPERIENCE LEVEL"** (`VETERAN PLAYER` highlighted in gold with **`⊗ SELECT`**, `NOVICE PLAYER`, `<-- CHOOSE -->`, **THE SHOW 17** logo, **Seattle Space Needle**, and **Ken Griffey Jr.** backdrop).
  - Metrics: `nonblack=571199`, `unique=8172`, `maxRGB=(255, 243, 243)`, **`flips=1931`**, **`draws=68376` (~27× more than pre-Phase 4.8)**, **`flushes=1704`** (~40 draws/flush), **`clears=1484`** (down **30×** from `45026`!), `resolves=1198`, `pipes=75`, **`sh_ok=73`**, **`sh_fb=0`**, `sh_hit=134283`, `sh_miss=73`, `rts=89`, **`tex=761`** (**`bc=737`**), `ind_tex=268553`, `rt_reuse=121672`, **`unhandled=0`**, **`unknown=0`**.
- **Non-regression (`windows-prod`, visually inspected)**:
  - **Loading/Auto-Save (`phase48_nonreg_cfg_1000.png`, `flip=1000`, `28 s`)**: Crisp **Toronto Blue Jays** loading screen (`nonblack=921588/921600`, `unique=128228`, `maxRGB=(255, 255, 255)`, `flips=1463`, `draws=49299`, `clears=1012`, `sh_fb=0`, `unhandled=0`, `unknown=0`).
  - **Live FMV (`phase48_frontend_menu.png`, `flip=1450`, `45 s`)**: Crisp close-up scoreboard cinematic frame (`nonblack=690864`, `unique=54581`, `maxRGB=(231, 233, 215)`, `flips=2243`, **`flushes=2242` (1.00 flush/frame)**, `clears=1881`, `skipped=0`, `sh_fb=0`, `unhandled=0`).




