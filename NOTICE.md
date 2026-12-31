# Notice and Third-Party Attributions

This repository implements an independent, clean-room, modular PS4-to-PC
compatibility layer targeting *MLB The Show 17* (`CUSA06387`) using legally
provided original game files supplied by the user.

No proprietary files, decryption keys, assets, firmware, or executables are
included in this repository.

## Reference Projects & Design Origins

Architectural decisions, HLE contract references, and compatibility findings
were audited from the following open-source projects:

- **shadPS4** (`https://github.com/shadps4-emu/shadPS4`) — GPL-2.0-or-later.
  Reference for PS4 HLE library contracts, `aerolib` NID database, GCN shader
  recompiler architecture, and Liverpool/Vulkan video core.
- **bloodborne_pc / bbport** (`https://github.com/deadinside28/bloodborne_pc`)
  — GPL-2.0-or-later.
  Reference for native x86-64 direct execution, PC in-place host memory model,
  VRAM eviction, GPU-executed `WRITE_DATA`/fences, ring dedup, occlusion query
  batching, and shader recipe prewarming.
- **victorgbd/mlb_pc** (`https://github.com/victorgbd/mlb_pc`) —
  GPL-2.0-or-later.
  Reference for native Windows port of *MLB The Show 24*, offline linking of
  `PS4/ffmpeg.prx`, `libSceJson2` HLE, SSE4a patching, bindless `T#` table
  images, `DB_ALPHA_TO_MASK`, and implausible `T#` guards.
- **ChronoRixun/show24-pc** (`https://github.com/ChronoRixun/show24-pc`),
  tag `show23-0.2.0`, commit `f27ab5fc7a0e8a1f8b6026a00ca6161cfba7f090` —
  GPL-2.0-or-later (engine base).
  Selected reference architectural base shared by Show 20, 21, 22, and 23 0.2.x.
- **ChronoRixun/show20-pc**, **show21-pc**, **show22-pc**, **show23-pc** —
  MIT (scripts/patches metadata) and GPL-2.0-or-later (engine patches).
  Reference for San Diego Studio engine-specific diagnostics and patches:
  `sceKernelMemoryPoolBatch` O(N log N) sweep allocator, 64-bit texture size
  overflow guards, pre-DCE constant buffer layout preservation, `IT_GET_LOD_STATS`
  reporting, and Windows epoll/socket handle fixes.

## Integrated Open-Source Dependencies

- **Vulkan SDK & Headers** (Khronos Group) — Apache-2.0 / MIT.
- **SDL3** (Simple DirectMedia Layer) — zlib License.
- **Zydis** (`third_party/zydis`, `v4.1.1`) — MIT License.
- **Sirit** (`third_party/sirit`, `ea1c8221`) — BSD-3-Clause License.
- **VulkanMemoryAllocator** (AMD GPUOpen, via Vulkan SDK) — MIT License.
- **LibAtrac9** (`third_party/LibAtrac9`, ATRAC9 audio decoder) — MIT License.
- **minimp3** (`third_party/minimp3`, MP3 audio decoder) — CC0 / Public Domain.
- **stb_image** (`third_party/stb/stb_image.h`, PNG/JPEG decoding) — Public Domain / MIT License.
- **UniversalScalers-Vulkan (`usvk_fsr4`)** (`FireBurn/UniversalScalers-Vulkan`, included in `third_party/bbgpu_src/gpu/third_party/usvk_fsr4`) — MIT License. Source-only FSR 4.1.2 Lite Vulkan backend; no proprietary vendor DLLs or converted model weights are redistributed.
- **RecompLauncher** (`https://recomplauncher.com`) — community launcher manifest (`recomplauncher.json`) integration.

## Planned Future Integrations

- **miniz** (compression) — MIT
- **xxHash** (fast hashing) — BSD-2-Clause
- **gcn** headers / full `shadPS4` shader recompiler passes — GPL-2.0-or-later
