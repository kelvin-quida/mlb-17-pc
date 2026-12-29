# Relatório Completo de Profiling e Otimização — MLB The Show 17 PC (`v0.4.1`)

Este relatório consolida um profiling completo e **estritamente observacional** (zero otimizações especulativas aplicadas) cobrindo **CPU, GPU, shaders, funções, frame-level, thread-level, basic blocks (x86-64 e GCN/IR), memória da GPU (VRAM), tradução de shaders em runtime, DMA e sincronização CPU ↔ GPU ↔ RAM**.

---

## 1. Ambiente, Builds e Fontes de Evidência

- **Hardware:** AMD Ryzen 5 5600G (6C/12T), AMD Radeon RX 6650 XT (8 GiB VRAM, driver `2.0.353`, `timestampPeriod = 10.00 ns`), 15.9 GiB RAM, Windows 10/11 (build `26100`).
- **Build Instrumentado:**
  - `mlb17-run.exe` (`windows-diag`, Clang RelWithDebInfo + PDB, `MLB17_ENABLE_DIAGNOSTICS=ON`, **17/17 testes CTest aprovados**, 0 warnings).
  - `bbgpu.dll` (`RelWithDebInfo` com DWARF via MSYS2 CLANG64, `-DBB_LTO=OFF -DBB_PGO=off` em [scripts/build_bbgpu.ps1](file:///d:/mlb17%20pc/scripts/build_bbgpu.ps1)).
- **Ferramental Criado Nesta Sessão:**
  - Sampler in-process de CPU com frame-pointer walk (`500 Hz`, seguro contra deadlock): [cpu_sampler.h](file:///d:/mlb17%20pc/src/core/cpu_sampler.h), [cpu_sampler.c](file:///d:/mlb17%20pc/src/core/cpu_sampler.c).
  - Exportador JSON observacional dentro de `bbgpu.dll` (`BB_PROFILE_DIR`, `BB_SHADER_PROFILE=1`, `BB_GPU_PROFILE=1`, `BB_DRAW_PHASES=1`, `BB_WAIT_STATS=1`): [bbport_prof_export.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shim/bbport_prof_export.h), [bbport_prof_export.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shim/bbport_prof_export.cpp).
  - Telemetria da bridge `bbgpu ↔ VMem` (`VirtualProtect`, `clamp`, `region`, `write_backing`, `fault`): [bbgpu_bridge.h](file:///d:/mlb17%20pc/src/gpu/bbgpu_bridge.h), [bbgpu_bridge.c](file:///d:/mlb17%20pc/src/gpu/bbgpu_bridge.c), [vmem.c](file:///d:/mlb17%20pc/src/hle/vmem.c).
  - Analisador offline com symbolizer (`llvm-symbolizer`) e extrator de CFG/basic blocks (`llvm-objdump`): [analyze_profile.py](file:///d:/mlb17%20pc/tools/analyze_profile.py).
  - Launcher 1-clique para futuras capturas de partida completa: [Profile_MLB17.bat](file:///d:/mlb17%20pc/Profile_MLB17.bat).
- **Conjuntos de Dados Analisados:**
  1. **Captura ao vivo `profile_live_bbgpu`** (45.2 s sampler / 49.1 s wall, `bbgpu`, cache quente + transição para menu/cena 3D): [profile_analysis.md](file:///d:/mlb17%20pc/mlb17_userdata/profile_live_bbgpu/profile_analysis.md), [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_live_bbgpu/bbgpu_profile.json), [bbgpu_bridge_stats.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_live_bbgpu/bbgpu_bridge_stats.json).
  2. **Captura isolada de shaders a frio `profile_cold_shaders`** (28.7 s, `BB_GPU_USER_DIR` isolado): [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_cold_shaders/bbgpu_profile.json), [bbgpu_bridge_stats.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_cold_shaders/bbgpu_bridge_stats.json).
  3. **Logs reais em partida (gameplay em estádio):** [bbgpu_match.log](file:///d:/mlb17%20pc/mlb17_userdata/bbgpu_match.log) (3.054 linhas, 39 janelas de `Frame stats`, 35 de `Draw pipe`, 30 de pressão VRAM) e [last_unlock_fps.log](file:///d:/mlb17%20pc/mlb17_userdata/last_unlock_fps.log) (1.805 linhas, `--unlock-fps`).
  4. **Baseline comparativo `native` (`VideoCore`):** [diag_report.txt](file:///d:/mlb17%20pc/mlb17_userdata/diag_match/diag_report.txt) / [diag_report.json](file:///d:/mlb17%20pc/mlb17_userdata/diag_match/diag_report.json).

> [!NOTE]
> Na captura `bbgpu_profile.json` do build atual, `HwStageName()` em `bbport_prof_export.cpp` inverteu os nomes de enum `0` (`Fragment`) e `6` (`Compute`) — o enum real em [runtime_info.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/shader_recompiler/runtime_info.h#L16-L24) é `0=Fragment, 1=Vertex, 6=Compute`. Todas as tabelas deste relatório já apresentam os **estágios corrigidos**. Também `BbStats::submissions` e `BbStats::t_*` em `bbgpu` só são incrementados quando `BB_FRAME_STATS=1` na inicialização; como `BbStats::enabled` é avaliado em static-init (antes de `mlb17_run.c` chamar `set_env_if_unset` para `BB_FRAME_STATS` se a DLL já tivesse sido carregada), `gpu_thread_user_ms` veio zerado no `bbgpu_profile.json`, mas o tempo real OS de todas as threads foi capturado com precisão pelo `cpu_sampler.c` via `GetThreadTimes`.

---

## 2. Resumo Executivo — Os Maiores Gargalos Reais

1. **P0 — `BindTextures` domina a thread de gravação de draws (`bb:DrawRec` / Stage B):**
   - Em `profile_live_bbgpu`: **`direct: BindTextures` = 2.159,4 ms (72,7% de todo o tempo de `draw`!)**.
   - Em partida (`bbgpu_match.log`): **`stage B busy` atinge 94,8%** e **`stage A waited` sobe para 32,2% em média (até 41,7% em gameplay)** — sendo o limitador primário de FPS (~47–54 FPS travado / ~70–91 FPS destravado com 1.530–2.211 draws/frame).
   - Em `bbgpu_match.log`: **701.936 misses** no cache de texture sets (`generation=303.509`, `image_check=204.511`, `other_key=193.916`; taxa de acerto apenas **90,31%**).
2. **P0 — Tempestade de `VirtualProtect` / `mem_gpu_protect` e Page Faults na coerência de memória:**
   - Em `profile_live_bbgpu` (45 s, apenas menus/cena inicial): `mem_gpu_protect` consumiu **1.195,5 ms** em 6.486 chamadas (**741.013 páginas**, **512.448 revogações de escrita** → TLB shootdowns globais!), `mem_write_backing` consumiu **306,8 ms** (8.328 toggles de `VirtualProtect` para apenas 789 KiB escritos!), e `fault_calls` somou **6.596,0 ms** (máx. **2.967 ms**).
   - Em partida (`bbgpu_match.log`): **417.747 faults** somados (`1.299–1.726 write faults/s`), pico de **346,8 ms** num único fault, e **1.032 fault resolves/s** bloqueando a thread escritora em média **5,24%** do tempo.
3. **P0 — Pressão severa de VRAM (2,08× amplificação sobre memória guest) e eviction storms:**
   - Em partida (`bbgpu_match.log` e `last_unlock_fps.log`): VRAM atinge **4.729 MiB** (acima da marca de pressão **3.873 MiB** na RX 6650 XT), com **~2.278–2.388 MiB** de tamanho guest registrado → **~2,08× amplificação**!
   - Causa **2.956–3.031 evictions e 67–100 writebacks síncronos**, gerando spikes de **303–570 ms** durante *batter walkup* e transições de câmera.
4. **P1 — Compilação de pipelines Vulkan (`amdvlk64.dll`) domina a CPU real de user-space:**
   - `amdvlk64.dll` representa **51,59%** de todas as amostras user-space ativas.
   - Em `profile_live_bbgpu`: `vk_gfx_pipeline` = **1.070,6 ms** (21 pipelines) e `vk_cs_pipeline` = **1.611,9 ms** (6 pipelines) — **2,7×–3,5× mais lento** que toda a tradução GCN→IR→SPIR-V combinada (`802,6 ms`).
   - Build atual de `bbgpu.dll` está **sem LTO e sem PGO** (`-DBB_LTO=OFF -DBB_PGO=off`).
5. **P1 — Overhead de bridge (`mem_clamp`, `mem_region`) e `RunEventWriteEos` host copy waits:**
   - `cb_mem_clamp`: **775.222 chamadas / 441,3 ms**; `cb_mem_region`: **187.122 chamadas / 183,0 ms** (lock em `vmem->lock` sem cache TLS, ao contrário de `hle_vmem_is_mapped` que tem **99,90%** TLS hit!).
   - Em partida (`bbgpu_match.log`): `RunEventWriteEos:552` espera cópias host em **5,3%–7,2%** do tempo (**1.544–1.801 waits/s**).
6. **P2 — Busy-spin excessivo (200 µs) + spam de `SanitizeCopyLayers`:**
   - `Scheduler::RecorderThread` (`93,9%` em `pause`) e `DrawPipe::Run` (`87,2%` em `pause`) respondem por **45,6%** de todas as amostras user-space dentro de `bbgpu.dll`.
   - `SanitizeCopyLayers` emitiu **827** avisos (`bbgpu_match.log`), **1.143** (`last_unlock_fps.log`) e **237** (`profile_live_bbgpu`).

---

## 3. Profiling Frame-Level

| Cenário / Backend | Avg FPS | Draws/Frame | P50 (ms) | P95 (ms) | P99 (ms) | P99.9 (ms) | Max (ms) | Stutters >33 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `native` (`diag_match`, 192 s) | 15.07 | 74.8 | 23.50 | 395.39 | 504.41 | 1077.58 | 1463.94 | 522 / 3.900 |
| `bbgpu` warm (`profile_live_bbgpu`, 49 s) | 41.30* | 19.1 | **16.65** | 19.04 | 21.75 | 113.72 | 7485.94* | 13 / 2.028 |
| `bbgpu` cold (`profile_cold_shaders`, 29 s) | 48.03 | 7.8 | **16.66** | 17.83 | 18.43 | 31.86 | 45.74 | 1 / 1.377 |
| `bbgpu` partida 60 Hz (`bbgpu_match.log`) | **47.0–54.0** | **1.530–2.211** | 16.66–17.06 | — | 33.98–34.39 | — | 50.50 | 29–64 / janela 5 s |
| `bbgpu` partida unlock (`last_unlock_fps.log`) | **62.91 avg** (70.5–91.1 pitch) | — | — | — | — | — | **570.50** | walkup/evictions |

*\*`profile_live_bbgpu` inclui um stall inicial de 7,49 s na transição para a cena 3D (compilação/upload inicial).*

### DrawPipe & DrawPhases (Stage A vs Stage B — `bbgpu`)

- **In-match (`bbgpu_match.log`, 35 janelas):**
  - `stage A waited`: **32,23% média** (pico gameplay: **Process:265 20,5% + OnSubmit:2922 18,9% = 39,4%**).
  - `stage B busy`: **68,61% média** (pico gameplay: **94,8%**).
  - `draws/s` pipelined pico: **255.570 draws/s**; `Render state memo`: **95,66% hit**; `Draw preparation`: **99,17% hit** (14.777.239 / 14.901.248).
  - `Texture set memo`: **90,31% hit** — **701.936 misses**: `generation = 303.509` (43,2%), `image_check = 204.511` (29,1%), `other_key = 193.916` (27,6%).
- **Breakdown por fase (`profile_live_bbgpu`, Stage B, 63.068 pacotes):**

| Tipo / Fase | Pacotes ou Calls | Total (ms) | Média (µs/pkt) | % do Draw |
| --- | ---: | ---: | ---: | ---: |
| Pacote `draw` | 37.536 | 2.972,0 | 79,18 | — |
| Pacote `dispatch` | 8.857 | 592,8 | 66,93 | — |
| Pacote `task` | 15.533 | 511,9 | 32,96 | — |
| Pacote `special` | 1.142 | 300,4 | 263,06 | — |
| ↳ `direct: BindTextures` | — | **2.159,4** | — | **72,7%** |
| ↳ `bind resources` | — | 1.974,0 | — | 66,4% |
| ↳ `DISPATCH BindResources` | — | 566,3 | — | — |
| ↳ `rest` | — | 436,6 | — | 14,7% |
| ↳ `direct: BindBuffers` | — | 364,7 | — | 12,3% |
| ↳ `DISPATCH buf ObtainBuffer` | — | 261,8 | — | — |
| ↳ `render state` | — | 255,3 | — | 8,6% |
| ↳ `vertex/index/barriers` | — | 139,8 | — | 4,7% |
| ↳ `begin rendering` | — | 136,7 | — | 4,6% |
| `ObtainBuffer: synchronize` | 42.392 | **282,0** | 6,65 | — |
| `ObtainBuffer: resident` | 42.392 | 25,4 | 0,60 | — |
| `ObtainBuffer: stream copy` | 113.382 | 10,7 | 0,09 | — |
| `ObtainBuffer: gpu use` | 155.774 | 5,1 | 0,03 | — |
| `ObtainBuffer: written ranges` | 3.738 | 4,1 | 1,09 | — |

---

## 4. Profiling Thread-Level (`profile_live_bbgpu`, 45,15 s, `GetThreadTimes`)

| TID | Thread | User (ms) | Kernel (ms) | Total CPU (ms) | Papel / Gargalo Principal |
| ---: | --- | ---: | ---: | ---: | --- |
| 5896 | `shadPS4:GpuCommandProcessor` | 3.265,6 | **3.109,4** | **6.375,0** | Stage A: PM4 decode, `ApplyGraphicsRegisterPacket`, `DrawPipe::Drain`, `mem_clamp`/`mem_gpu_protect` |
| 2996 | `guest_main` | 2.765,6 | 2.156,2 | **4.921,9** | Loop principal do jogo, `libc` memcpy/alloc, sleeps/waits |
| 22636 | `bb:DrawRec` | 1.500,0 | **2.312,5** | **3.812,5** | Stage B: `BindTextures`, barriers, busy-spin `pause` |
| 23700 | `bb:DrawPrep5` | **3.000,0** | 750,0 | **3.750,0** | Preparação paralela / compilação Vulkan (`amdvlk64.dll`) |
| 11480 | `bb:DrawPrep4` | 2.515,6 | 750,0 | **3.265,6** | Preparação paralela / compilação Vulkan (`amdvlk64.dll`) |
| 12352 | `shadPS4:PresentThread` | 1.453,1 | 921,9 | **2.375,0** | Apresentação / VSync / `cb_process_time_us` |
| 6752 | `bb:VkRecorder` | 1.328,1 | 796,9 | **2.125,0** | Gravação de command buffer + busy-spin `pause` |
| 22600 | `brbDriver` | 1.640,6 | 421,9 | **2.062,5** | Áudio BRB/SCREAM (`eboot+0x137ca6..0x138796`, `clamp_sample`) |
| 5700 | `bb:FsrContext` | 1.265,6 | 375,0 | **1.640,6** | Init/compilação FSR 3.1 (`amdvlk64.dll`) |
| 12188 | `bb:DrawPrep0` | 1.078,1 | 234,4 | 1.312,5 | Shader opt (`ReadVariable`) + `amdvlk64.dll` |
| 23428 | `bb:DrawPrep1` | 812,5 | 218,8 | 1.031,2 | Worker draw prep |
| 24364 | `bb:window` | 281,2 | 609,4 | 890,6 | Loop SDL3 (`win32u.dll`) |
| 22304 | `bb:Present` | 343,8 | 359,4 | 703,1 | Queue present |
| 5576 | `shadPS4:PipelineCacheIO` | 62,5 | 546,9 | 609,4 | Persistência de cache em disco |
| 7680 / 10580 / 9072 | 3× `SceFiosIO /` | 171,9 | 1.156,3 | 1.328,2 | I/O assíncrono de assets |
| 8208 | `flipDisplay` | 265,6 | 156,2 | 421,9 | Ritmo de flip VideoOut |
| 4676 / 6792 | `BinkAsy4` / `BinkAsy2` | 296,9 | 312,5 | 609,4 | Decodificação FMV Bink |

> Observação crítica: **~3,1 s de Kernel CPU** em `GpuCommandProcessor` e **~2,3 s de Kernel CPU** em `bb:DrawRec` refletem diretamente `VirtualProtect` (`mem_gpu_protect` / `write_backing`), VEH page faults e `vkQueueSubmit`/timeline waits no driver AMD.

---

## 5. Profiling de Funções CPU (User-Space Ativo, Excluindo Syscalls `ntdll`/`win32u`)

- **Total de amostras coletadas:** `1.342.941` (`1.317.453` em `ntdll.dll`, `16.773` em `win32u.dll`, **`8.635` em user-space ativo**).

### Distribuição por Módulo (User-Space Ativo)

| Módulo | Amostras | % User-Space |
| --- | ---: | ---: |
| `amdvlk64.dll` | 4.455 | **51.59%** |
| `bbgpu.dll` | 1.211 | **14.02%** |
| `eboot` (guest) | 1.128 | **13.06%** |
| `libc` (guest) | 940 | **10.89%** |
| `ucrtbase.dll` | 305 | 3.53% |
| `mlb17-run.exe` | 143 | 1.66% |
| `SDL3.dll` | 113 | 1.31% |
| `RTSSHooks64.dll` | 56 | 0.65% |
| `amdxc64.dll` | 54 | 0.63% |
| `libc++.dll` | 49 | 0.57% |
| `libxxhash.dll` | 27 | 0.31% |
| `KERNELBASE.dll` | 25 | 0.29% |

### Top Funções em `bbgpu.dll` (1.211 amostras)

| Amostras | % User | Função | Local |
| ---: | ---: | --- | --- |
| 427 | 4.94% | `Vulkan::Scheduler::RecorderThread` *(spin `pause`)* | `vk_scheduler.cpp:379` |
| 125 | 1.45% | `Vulkan::DrawPipe::Run` *(spin `pause`)* | `vk_draw_pipe.h:210` |
| 30 | 0.35% | `std::__cxx_atomic_load<uint64_t>` | `c11.h:81` |
| 16 | 0.19% | `AmdGpu::Liverpool::ApplyGraphicsRegisterPacket` | `liverpool.cpp:776` |
| 13 | 0.15% | `Vulkan::DrawPipe::Drain` | `vk_draw_pipe.h:120` |
| 10 | 0.12% | `boost::intrusive::circular_list_algorithms::...` | `circular_list_algorithms.hpp:490` |
| 10 | 0.12% | `Vulkan::Rasterizer::BindTextures` | `vk_rasterizer.cpp:4505` |
| 10 | 0.12% | `AmdGpu::Liverpool::HashRegisterPacket` | `liverpool.cpp:741` |
| 8 | 0.09% | `Shader::Optimization::Pass::ReadVariable` | `ssa_rewrite_pass.cpp:130` |
| 8 | 0.09% | `Vulkan::Rasterizer::PostDraw` | `vk_rasterizer.cpp:786` |
| 7 | 0.08% | `Shader::Optimization::Pass::ResolveTrivialPhis` | `ssa_rewrite_pass.cpp:214` |
| 6 | 0.07% | `Shader::SharpFetch<AmdGpu::Image>::Fetch<8u>` | `resource.h:46` |
| 5 | 0.06% | `VideoCore::TextureCache::TouchImage` | `texture_cache.cpp:1710` |
| 4 | 0.05% | `Vulkan::Rasterizer::CachedImageDescEntry` | `vk_rasterizer.cpp:4018` |
| 4 | 0.05% | `Vulkan::Runtime::CopyImage` | `vk_runtime.cpp:292` |
| 4 | 0.05% | `Vulkan::Runtime::AccessBuffer` | `vk_runtime.cpp:815` |

### Top Funções em `mlb17-run.exe` (143 amostras)

| Amostras | Função | Local | Observação |
| ---: | --- | --- | --- |
| 14 | `prof_add_mutex_acquire` | `profiler.c:185` | Overhead do profiler `windows-diag` |
| 12 | `clamp_sample` | `audio.c:108` | Clamping escalar em `brbDriver` |
| 10 | `plat_time_ns` | `platform_win.c:103` | QPC overhead em modo diag |
| 8 | `hle_thread_self` | `thread.c:122` | Lookup TLS / thread slot |
| 7 | `k_thread_self` | `libkernel_ext.c:1004` | Wrapper HLE `scePthreadSelf` |
| 6 | `hle_audio_convert_to_stereo_f32` | `audio.c:240` | Downmix 7.1 → stereo escalar |
| 6 | `find_or_alloc_sync_locked` | `diag.c:1254` | Overhead de tracking `diag` |
| 5 | `cb_process_time_us` | `bbgpu_bridge.c:195` | 22.579 chamadas QPC via bridge |
| 5 | `hle_mutex_lock` | `sync.c:28` | Contenção/wrapping mutex |
| 3 | `cb_mem_region` / 2 `cb_mem_clamp` | `bbgpu_bridge.c:106–109` | **962.344** chamadas totais |

### Top Clusters Guest (`eboot` / `libc`)
- **`eboot+0x137ca6..0x138796`** (principal cluster em `brbDriver` — mixagem/DSP de áudio).
- **`eboot+0x536eba..0x536ef8`** (rotina de runtime/alocação/sincronização em `guest_main`).
- **`libc+0x582de..0x58924`** (`359+` amostras) e **`libc+0x7578f..0x757b2`** (`253+` amostras) — loops quentes de `guest_main`.

---

## 6. Profiling em Nível de Basic Block (x86-64 Real)

### 6.1 `bbgpu.dll` :: `AmdGpu::Liverpool::HashRegisterPacket` (`liverpool.cpp:741–742`)
Loop serial com dependência de dados em `imul` hashing **cada dword** de cada pacote PM4:
```asm
180004250: mov    r11d, dword ptr [rdx + 4*r10]
180004254: xor    r9, r11
180004257: imul   r9, rax
18000425b: mov    r11, r9
18000425e: shr    r11, 0x1d
180004262: xor    r9, r11       ; <== 4x (latência crítica!)
180004265: inc    r10           ; <== 1x
180004268: cmp    rcx, r10
18000426b: jne    0x180004250
```
*Oportunidade:* substituir por `XXH3_64bits` ou hash unrolled/vetorizado (elimina cadeia serial de `imul` de 3 ciclos por dword).

### 6.2 `bbgpu.dll` :: `AmdGpu::Liverpool::ApplyGraphicsRegisterPacket` (`liverpool.cpp:776`)
Despacho via jump-table indireta por pacote PM4 (branch prediction miss):
```asm
180003cf8: movsxd r11, dword ptr [r10 + 4*rsi]
180003cfc: add    r11, r10      ; <== 4x
180003cff: jmp    r11
```

### 6.3 `bbgpu.dll` :: `Shader::Optimization::Pass::ReadVariable` (`ssa_rewrite_pass.cpp:130`)
Lookup branch-heavy dentro do passo **`opt_unstructured`** (que sozinho é **49,9%** do tempo de tradução de shaders):
```asm
1802b36c7: shl    rax, 0x4
1802b36cb: add    rax, r15
1802b36ce: cmp    dword ptr [rax], 0x0
1802b36d1: je     0x1802b3820   ; <== 7x (branch miss em CFGs grandes!)
1802b36d7: jmp    0x1802b3926
```

### 6.4 `bbgpu.dll` :: `Vulkan::Rasterizer::PostDraw` (`vk_rasterizer.cpp:785–786`)
Scan de bitset escalar após cada draw:
```asm
18012826f: shr    rcx, 0x6
180128273: mov    rcx, qword ptr [r14 + 8*rcx]
180128277: mov    edx, eax
180128279: and    edx, 0x3e
18012827c: bt     rcx, rdx
180128280: jae    0x18012828d   ; <== 2x
```

### 6.5 `bbgpu.dll` :: Busy-Spin Loops (`RecorderThread` & `DrawPipe::Run`)
- **`Scheduler::RecorderThread` (`vk_scheduler.cpp:379`) — BB `0x180186ff1..0x180186ff6` (93,9% da função, 401/427 amostras):** `pause; test r15b, r15b; jne`.
- **`DrawPipe::Run` (`vk_draw_pipe.h:210`) — BB `0x18015d637..0x18015d63c` (87,2% da função, 109/125 amostras):** `pause; test r15b, r15b; jne`.
- **`DrawPipe::Drain` (`vk_draw_pipe.h:118–120`) — `0x18015aef2..0x18015af03`:** busy-poll de `consumed` vs `head` (4.096 spins antes de `yield()`).

---

## 7. Profiling GPU (Vulkan Timestamps — `BB_GPU_PROFILE=1`)

Medido sobre **1.725 frames** (`473` labels únicos) em `profile_live_bbgpu`:
- **Tempo médio GPU total entre frames:** `26.02 ms/frame`, dos quais **`22.945 ms/frame` (88,2%)** é `(between submissions: GPU idle)` e apenas **`3.076 ms/frame` (11,8%)** é trabalho real na GPU!

| ms/frame | calls/frame | total (ms) | Pass / Dispatch / Upload |
| ---: | ---: | ---: | --- |
| 22.945 | 3.26 | 39.580,6 | `(between submissions: GPU idle)` |
| **0.936** | 0.26 | 1.614,1 | `upscaler Run (FSR)` *(~3,6 ms por chamada ativa!)* |
| **0.451** | 0.74 | 777,6 | `pass 1920x1080 [R8G8B8A8Srgb] vs 6312a2dd ps 88546bc9` |
| **0.321** | 0.27 | 553,0 | `dispatch cs e61640c4 (1x512x1 groups)` |
| **0.223** | 0.62 | 384,4 | `pass 1920x1080 [R16G16B16A16Sfloat] D32SfloatS8Uint vs f7311456 ps 07f1143e` |
| **0.215** | 0.24 | 371,6 | `pass 1920x1080 [R16G16B16A16Sfloat] vs 6312a2dd ps 88546bc9` |
| **0.121** | 0.26 | 209,1 | `pass 4096x12288 [-] D16Unorm vs b82dd83a ps 577695a7` *(shadow atlas!)* |
| **0.097** | 0.14 | 166,5 | `pass 1920x1080 [R16G16B16A16Sfloat] vs 8fac1bec ps d84b1857` |
| **0.086** | 0.26 | 148,9 | `pass 1920x1080 [R8G8B8A8Srgb] vs e62b8ae4 ps fd22a66c` |
| **0.065** | 0.54 | 111,5 | `pass 2104x1184 [R16G16B16A16Sfloat] vs b82dd83a ps 577695a7` |
| **0.044** | 0.27 | 76,7 | `pass 1920x1080 [R16G16B16A16Sfloat] D32SfloatS8Uint vs 629d6b09 ps 12a7fb4c` |
| **0.042** | 0.03 | 73,1 | `dispatch cs 166b3c5f (256x256x1 groups)` |
| **0.040** | 0.85 | 69,6 | `dispatch cs 4191dd35 (1x1x1 groups)` |
| **0.039** | 0.53 | 67,0 | `pass 16384x16384 [] vs f93eed1d ps 0` |
| 0.032 / 0.028 / 0.026 | — | 149,2 | `image upload` (`R16G16B16A16Sfloat 1024x1024`, `R8Unorm 1920x1088`, `512x512`) |

> **Conclusão GPU:** A RX 6650 XT está **massivamente subutilizada** (mesmo na partida, a gargalo dominante é **CPU/GPU-thread `bb:DrawRec` + driver Vulkan + pressão VRAM**, não compute/ALU da GPU!).

---

## 8. Profiling de Shaders & Tradução em Runtime (`BB_SHADER_PROFILE=1`)

### Breakdown por Passo da Pipeline de Tradução (ms)

| Passo | Warm (`profile_live_bbgpu`, 117 sh / 27 pipes) | % Tradução | Cold (`profile_cold_shaders`, 88 sh / 21 pipes) | % Tradução |
| --- | ---: | ---: | ---: | ---: |
| `decode` | 21.17 | 2.6% | 5.93 | 2.5% |
| `cfg` | 62.91 | 7.6% | 24.52 | 10.4% |
| `ir_translate` | 103.41 | 12.5% | 36.74 | 15.6% |
| **`opt_unstructured`** | **381.14** | **46.0%** | **80.94** | **34.4%** |
| `structurize` | 13.38 | 1.6% | 2.29 | 1.0% |
| **`opt_structured`** | **182.22** | **22.0%** | **54.94** | **23.3%** |
| `spirv_emit` | 38.35 | 4.6% | 12.98 | 5.5% |
| `vk_shader_module` | 25.90 | 3.1% | 16.94 | 7.2% |
| **Total Tradução + Module** | **828.48 ms** | 100% | **235.28 ms** | 100% |
| **`vk_gfx_pipeline`** | **1.070,63 ms** | *(21 pipes = 51.0 ms/pipe)* | **842,27 ms** | *(16 pipes = 52.6 ms/pipe)* |
| **`vk_cs_pipeline`** | **1.611,88 ms** | *(6 pipes = **268.6 ms/pipe**!)* | **13,78 ms** | *(5 pipes = 2.8 ms/pipe)* |

### Complexidade por Estágio (GCN BBs → IR BBs → SPIR-V Words)

| Estágio (corrigido) | Qtd (warm) | GCN insns | GCN BBs | IR BBs (post) | IR insns | SPIR-V words | Total ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Compute** | 17 | 19.357 | **2.440** | **3.003** | 48.804 | 321.500 | **409.19** |
| **Fragment** | 64 | 35.765 | 1.337 | 1.604 | 62.752 | 537.374 | **368.50** |
| **Vertex** | 36 | 2.330 | 52 | 88 | 6.666 | 84.290 | 51.30 |

### Top Shaders Mais Lentos & Permutações (`profile_live_bbgpu`)

| Hash | Estágio | Perm | GCN (BBs) | IR (BBs) | SPIR-V (w) | Res (B/I) | Shared | Tradução | SPIR-V | Total |
| --- | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: |
| `0x6002e2cf` | Compute | p0 | 5.072 (**950**) | 17.868 (**1.156**) | **106.443** | 1 / 2 | 1 | **183.85 ms** | 2.36 ms | **186.53 ms** |
| `0xf986ccfe` | Compute | p0 | 5.103 (**883**) | 16.692 (**1.088**) | **100.599** | 2 / 2 | 1 | **111.22 ms** | 1.84 ms | **113.33 ms** |
| `0x166b3c5f` | Compute | p0 | 5.632 (**395**) | 8.180 (**486**) | 59.008 | 1 / 2 | 1 | **62.87 ms** | 1.54 ms | **64.63 ms** |
| `0x07f1143e` | Fragment | p0..p5 (**6×**) | 2.152 (75) | 3.896 (86) | 31.201 | 12 / 17 | 0 | 11.6–38.0 ms | 0.4–9.1 ms | **~145 ms soma** |
| `0x84294b2f` | Fragment | p0..p3 (**4×**) | 2.196 (77) | 3.976 (88) | 31.902 | 12 / 21 | 0 | 10.9–21.9 ms | 0.5–1.1 ms | **~72 ms soma** |
| `0x12a7fb4c` | Fragment | p0 | 1.632 (46) | 3.113 (52) | 25.230 | 13 / 9 | 0 | 19.04 ms | 0.84 ms | 20.22 ms |
| `0xa1a25e96` | Fragment | p0..p1 (**2×**) | 2.212 (77) | 3.982 (88) | 31.981 | 12 / 22 | 0 | 17.2–17.9 ms | 0.6–0.7 ms | ~37 ms soma |

- **Cache hits (warm):** Shaders `14.230/14.255` (**99,82%**), GFX pipelines `2.662/2.710` (**98,23%**), CS pipelines `8.847/8.857` (**99,89%**).
- **Observação crítica:** Os 3 megacompute shaders (`0x6002e2cf`, `0xf986ccfe`, `0x166b3c5f`) concentram **~90% de todo o custo de tradução compute e ~1,6 s em `vk_cs_pipeline`**. Além disso, `0x07f1143e` e `0x84294b2f` geram **4–6 permutações cada** (mesmos `2.152–2.196` GCN insns), multiplicando tanto o tempo de tradução quanto o de compilação de pipelines no driver AMD.

---

## 9. Profiling de Memória da GPU (VRAM)

| Métrica | `profile_live_bbgpu` (Menu/Cena) | `profile_cold_shaders` | `bbgpu_match.log` (Partida) | `last_unlock_fps.log` (Partida) |
| --- | ---: | ---: | ---: | ---: |
| Device Local Total | 8.176,0 MiB | 8.176,0 MiB | 8.176,0 MiB | 8.176,0 MiB |
| Driver Budget | 7.378,2 MiB | 7.378,2 MiB | 6.455 MiB* | 6.455 MiB* |
| Pressure / Critical Marks | 3.873 / 5.164 MiB | 3.873 / 5.164 MiB | **3.873 / 5.164 MiB** | **3.873 / 5.164 MiB** |
| **Process VRAM Usage** | 2.181,2 MiB | 2.275,2 MiB | **4.729 MiB (OVER!)** | **4.030 MiB (OVER!)** |
| Guest Registered Images | 1.099,1 MiB | 726,7 MiB | 2.278 MiB | 2.388 MiB |
| **Amplificação (VRAM / Guest)** | **1,98×** | **3,13×** | **2,08×** | **1,69×** |
| VMA Blocks / Allocs | 27 (`1.620,8 MiB`) / 934 (`1.587,3 MiB`) | 30 / 529 | — | — |
| Fragmentação VMA | **33,5 MiB (2,1%)** | 11,4 MiB (0,7%) | — | — |
| Split: Images / Buffers / Arenas | 1.257,5 / 306,1 / 128,0 MiB | 1.023,7 / 658,1 / 128,0 MiB | — | — |
| Host Heap (`index 0`) Usage | 532,8 MiB / 7.463,7 MiB | — | — | — |
| **Evictions / Writebacks** | 310 / 0 | 272 / 0 | **2.956 / 67** | **3.031 / 100** |
| Failed Allocs / Host Fallbacks | 0 / 0 | 0 / 0 | — | — |

*\*Orçamento reportado na inicialização da `TextureCache` em partida.*

**Diagnóstico VRAM:** Fragmentação VMA é saudável (**2,1%**). O problema real é a **amplificação de ~2,1× entre `registered_guest_mib` (~2,3 GiB) e `total_used_mib` (~4,7 GiB)** (formatos expandidos + shadow atlas `4096×12288` + `16384×16384` + FSR 3.1 targets + mipmaps + buffers + staging + imagens pendentes de destruição), empurrando constantemente a `TextureCache` acima de `pressure_gc_memory = 3.873 MiB` e forçando **~3.000 evictions e até 100 writebacks síncronos**!

---

## 10. Profiling de DMA e Sincronização CPU ↔ GPU ↔ RAM

### Transferências, PM4 e Barreiras Vulkan (`profile_live_bbgpu`)
- **Uploads:** `image_upload = 3.658,14 MiB` (1.489 imagens registradas), `buffer_upload = 118,07 MiB`.
- **PM4 DMA & Sync:** `dma_prefetch (0x3022C) = 30.925`, `dma_fill = 1.006` (4.048 B), `dma_copy = 0`, `eop = 4.721`, `eos = 9.806`.
- **Vulkan Sync & Barreiras:** `vk_queue_submits = 9.013` (4,4 submits/frame!), `vk_timeline_waits = 3.232` (`262,25 ms`), `vk_barrier_flushes = 22.685` (`mem = 16.584`, `img = 46.780`, ou seja, **~11,2 barrier flushes/frame**!).
- **Host Copy Waits em Partida (`bbgpu_match.log`):** `RunEventWriteEos:552` domina **5,3%–7,2%** (**1.544–1.801 waits/s**).

### Bridge `bbgpu ↔ VMem` & `VirtualProtect` TLB Shootdowns

| Callback / Contador | `profile_live_bbgpu` | Tempo Total (ms) | Média (µs/call) | `profile_cold_shaders` |
| --- | ---: | ---: | ---: | ---: |
| **`mem_gpu_protect`** | 6.486 calls (`741.013` pgs, `3.703` revokes = `512.448` pgs) | **1.195,47** | **184,3 µs** | 2.608 calls (`558,13 ms`) |
| **`fault_calls` (VEH → bbgpu)** | 2.529 calls (100% handled) | **6.595,97** | 2.608 µs (max 2,97 s) | 758 calls (`300,95 ms`) |
| **`mem_clamp`** | **775.222** calls | **441,30** | 0,57 µs | 214.149 calls (`70,67 ms`) |
| **`mem_write_backing`** | 16.755 calls (`789.680` B, **`8.328` `VirtualProtect` toggles!**) | **306,79** | **18,3 µs** | 2.446 calls (`23,25 ms`) |
| **`mem_region`** | 187.122 calls | **183,04** | 0,98 µs | 85.902 calls (`153,39 ms`) |
| `process_time_us` | 22.579 calls | — | — | 13.317 calls |
| `vmem.is_mapped_tls_hits` | **16.739** vs `16` lock misses (**99,90% hit**) | — | — | 2.436 vs `10` |
| `vmem.demand_faults` | 60.175 (`3.927,48 MiB` committed) | — | — | 60.110 (`3.916,79 MiB`) |

### Histograma de Latência de Page Faults (VEH / Page Tracking)

| Bucket | `profile_live_bbgpu` (Menu/Cena) | `bbgpu_match.log` (Partida Completa) |
| --- | ---: | ---: |
| `< 10 µs` | 240 (9,5%) | 124.889 (29,9%) |
| `< 100 µs` | 896 (35,7%) | 203.932 (48,8%) |
| `< 1 ms` | 1.358 (54,1%) | 87.733 (21,0%) |
| `< 5 ms` | 17 (0,7%) | 933 (0,22%) |
| `< 20 ms` | 12 (0,5%) | 163 (0,04%) |
| `≥ 20 ms` | 6 (0,2%) | **31 (0,007%)** |
| **Máximo** | 2.967,8 ms | **346,8 ms** |

---

## 11. Hardware Counters da CPU (IPC, Branch Misses, L1/L2/L3 Misses, Memory Stalls)

- **Status na captura base `v0.4.1`:** Não coletados ainda (o `cpu_sampler.c` anterior registrava apenas `GetThreadTimes` e RIP/stack sampling).
- **Resultados reais — Iteração 8 pós-P1 #9 + P1 #7 Híbrido (`profile_session`, 418,2 s / 411,3 s sampler, partida real: 20.515 frames, 31,85M draws, 16,97M dispatches):**

| TID | Thread | User (ms) | Kernel (ms) | Total (ms) | Ciclos HW (`QueryThreadCycleTime`) | GHz Efetivo |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 25156 | `bb:DrawRec` | **306.234,4** | **24.078,1** *(7,3%, era 14,6% → 21,4%!)* | **330.312,5** | **1.291.374.314.916** | 3,91 |
| 16048 | `bb:VkRecorder` | 194.468,8 | **31.000,0** *(13,7%, era 14,8% → 17,4%!)* | 225.468,8 | **870.527.139.279** | 3,86 |
| 16420 | `shadPS4:GpuCommandProcessor` | 102.062,5 | **11.281,2** *(10,0%, era 58,0%!)* | 113.343,8 | **440.614.490.986** | 3,89 |
| 20412 | `guest_main` | 84.265,6 | **22.546,9** *(21,1%, era 31,1%!)* | 106.812,5 | **409.137.955.639** | 3,83 |
| 24008 | `bb:DrawPrep5` | 27.390,6 | 4.906,2 *(15,2%)* | 32.296,9 | 125.455.804.398 | 3,88 |
| 23808 | `brbDriver` | 23.656,2 | **3.140,6** *(11,7%, era 20,5%!)* | 26.796,9 | 103.482.212.007 | 3,86 |

- **Validação de hotspots pós-P1 #9 ([cpu_stacks.folded](file:///d:/mlb17%20pc/mlb17_userdata/profile_session/cpu_stacks.folded)):**
  - `shadPS4:GpuCommandProcessor` caiu de **1º para 3º** em CPU total: kernel **`58,0%` (`404,4 ms/s`) → `10,0%` (`27,4 ms/s`, `14,8×` menos kernel CPU!)** e `ntdll.dll+0x166a74` (`NtDelayExecution`) **sumiu do Top 8** (antes `52,1%`!). Agora `82,2%` das amostras da thread estão em `ntdll.dll+0x16a064` (espera ociosa).
  - `bb:DrawRec` kernel caiu de `21,4%` → `14,6%` → **`7,3%`** (**`2,0×` menos vs Iter. 7**); `NtDelayExecution` e `NtQueryVirtualMemory` **sumiram do Top 8**.
  - `guest_main` kernel caiu de `31,1%` → **`21,1%`** (`NtQueryVirtualMemory` sumiu do Top 8); `bb:VkRecorder` kernel caiu de `17,4%` → `14,8%` → **`13,7%`**.
  - **Novo gargalo dominante em `bb:DrawRec`:** `amdvlk64.dll` soma **`31,4%`** das amostras (`0x24e9c9` `10,6%`, `0x24e9f1` `10,4%`, `0x24ea00` `10,3%`), além do código user-space de `bbgpu.dll` ainda **sem LTO e sem PGO** (`P1 #6`).

- **Resultados reais — Iteração 9 pós-P1 #6 Etapa A (`ThinLTO -O2 -g`, `profile_session`, `267,7 s` / `262,2 s` sampler, `12.408` frames, `19,20M` draws, `11,46M` dispatches, `BB_GPU_PROFILE=1` ON; [profile_analysis.md](file:///d:/mlb17%20pc/mlb17_userdata/profile_session/profile_analysis.md) atualizado):**

| TID | Thread | User (ms) | Kernel (ms) | Total (ms) | Ciclos HW (`QueryThreadCycleTime`) | GHz Efetivo |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 16952 | `bb:DrawRec` | 188.593,8 | 18.015,6 *(8,7%)* | 206.609,4 | 805.922.884.685 | 3,90 |
| 19084 | `bb:VkRecorder` | 117.109,4 | **11.921,9** *(9,2%, era 13,7%!)* | 129.031,2 | 507.834.440.224 | 3,94 |
| 24956 | `shadPS4:GpuCommandProcessor` | 59.765,6 | 7.500,0 *(11,1%, `28,6 ms/s`)* | 67.265,6 | 259.157.814.196 | 3,85 |
| 25176 | `guest_main` | 47.765,6 | 15.781,2 *(24,8%)* | 63.546,9 | 247.965.665.004 | 3,90 |
| 2384 | `bb:DrawPrep4` | 14.984,4 | 4.328,1 *(22,4%)* | 19.312,5 | 73.952.769.634 | 3,83 |
| 20580 | `brbDriver` | 12.765,6 | 2.921,9 *(18,6%)* | 15.687,5 | 60.908.924.025 | 3,88 |

  - **Distribuição de módulos em `bb:DrawRec` (`94.849` amostras):** `bbgpu.dll = 40,9%` (`38.800`), `amdvlk64.dll = 31,0%` (`29.405`: `0x24e9c9` `10,1%`, `0x24e9f1` `9,9%`, `0x24ea00` `9,8%`), `ntdll.dll = 23,5%` (`22.278`: `16,9%` idle `0x16a064`), `ucrtbase.dll = 3,0%`.
  - **Perfil achatado (*flat profile*) pós-ThinLTO em `bbgpu.dll`:** nenhum RIP único em `bb:DrawRec` passa de **`0,9%`** (`Image::GetBarriers` `0,9%`, `SmallGuestCopy` `0,7%`, `DrawPipe::Run` `0,7%`, `NoteGpuUse` `0,6%`, `FindPreparedStage` `0,6%`). Por função simbolizada: `BindBuffers` `2,6%`, `BindTextures` `1,6%`, `__cxx_atomic_fetch_add` `1,5%`. Em `bb:VkRecorder`: `Scheduler::RecorderThread` `28,9%` (`92,2%` em `pause`). Em `GpuCommandProcessor`: `77,2%` em `ntdll.dll+0x16a064` (idle). Esse perfil achatado torna **PGO + ThinLTO (Etapa B)** ideal para ordenação de blocos quentes/frios e inlining guiado por perfil.
  - **Host Memory & Heaps (`cpu_samples.json`):** `page_faults_delta = 11.093.830`, Working Set = `5.165,6 MiB` (pico `5.682,4 MiB`), Private = `9.764,4 MiB`, Pagefile peak = `10.430,1 MiB`; **13 heaps:** `69.141` blocos vivos, `818,62 MiB`, overhead `1,70 MiB`.

- **PMU via WPR (`cpu_pmc_events.csv`):** Ainda não coletado nesta sessão (execute `Profile_MLB17.bat` como **Administrador** para habilitar `wpr -start`).
- **Instrumentação disponível:**
  1. **Ciclos reais de hardware por thread (sem Admin):** [cpu_sampler.c](file:///d:/mlb17%20pc/src/core/cpu_sampler.c) (`QueryThreadCycleTime` → `cycles` e `effective_ghz` em `cpu_samples.json`).
  2. **Contadores PMU de hardware via Windows Performance Recorder (`WPR`):** perfil [pmc_cpu_profile.wprp](file:///d:/mlb17%20pc/tools/pmc_cpu_profile.wprp) com os 6 contadores confirmados no Ryzen 5 5600G (`TotalCycles`, `InstructionRetired` → IPC; `BranchInstructions`, `BranchMispredictions` → Branch Miss %; `DcacheMisses` → L1D MPKI; `CacheMisses` → LLC MPKI e stall proxy).
  3. **Limitação de hardware/SO:** No Windows, `wpr -pmcsources` não expõe eventos separados de L2 vs L3 nem contadores nativos `MemoryStalls`. Para decomposição exata L1/L2/L3 e *backend memory bound*, recomenda-se **AMD uProf** (`AMDuProfCLI`, não instalado neste ambiente).

---

## 12. Hardware Counters da GPU (CU Occupancy, VGPR/SGPR, Bandwidth, Cache Misses, Wavefront Stalls)

- **Status na captura base `v0.4.1`:** Apenas timestamps por pass (`BB_GPU_PROFILE=1`) foram coletados (`3,08 ms/frame` GPU ativa vs `22,95 ms/frame` idle em menu/cena).
- **Resultados reais — Iteração 8 pós-P1 #9 + P1 #7 Híbrido (`profile_session`, partida real, `418,2 s`):**
  1. **Telemetria ao vivo (`Windows PDH`, `821` amostras):**
     - Engine `3D`: **`55,10%` média / `81,88%` pico** *(subiu de `39,26%` na Iter. 7 — CPU finalmente alimentando a GPU!)*
     - Engine `Compute`: `0,0%` média / `0,0%` pico *(workloads compute rodam na queue gráfica AMD)*
     - Engine `Copy`: `1,07%` média / **`20,54%` pico**
     - Engine `Video`: `0,0%` média / `0,0%` pico
     - **VRAM Dedicada:** **`3.557,6 MiB` média / `4.093,2 MiB` pico** (taxa máx. de variação: **`1.148,2 MiB/s`**)
     - **VRAM Compartilhada:** `423,3 MiB` média / `744,9 MiB` pico (taxa máx.: `750,5 MiB/s`)
  2. **Barreiras Vulkan na partida (`barrier_stats`, P1 #7 Híbrido + P1 #9):**
     - **`vk_barrier_flushes = 2.617.656` (`127,6/frame`, queda de `−84,3%` / `6,37×` vs `812,5/frame` na Iter. 5!)**
     - `mem = 1.708.699` write + `139.331` war_only, `img_only = 769.626`
     - **`war_hits = 266.219` (`13,0/frame`, `24,5×` menos vs `318,7/frame` na Iter. 6!)**
     - **`waw_coalesced = 15.327.602`**, **`waw_hits = 626.392`**, `raw_hits = 1.458.026`
     - `stream_buf_skips = 295.292.794`, `pm4_acquire_mem = 833.521`, `pm4_cs_flushes = 84.457`
     - **Sites:** `dispatch = 1.415.952`, `draw = 802.988`, `copy_buf = 209.444`, `img_xfer = 110.048`, `other = 48.606`, `submit = 26.552`, `indirect = 4.066`
  3. **Estatísticas por Pipeline/Shader (`VK_KHR_pipeline_executable_properties`, `128` pipelines, parser de LDS *[VALIDADO]*):**

| Tipo | Estágio | Hash | Wave | VGPR | SGPR | LDS (B) | Scratch (spill) | Theo CU Occ % |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| CS | `Compute` | `0xf986ccfe` / `0x6002e2cf` | 64 | **128** | 70 | 512 | **0** | **50,0%** |
| CS | `Compute` | `0xb359539e` | 64 | **128** | 102 | 0 | **0** | **50,0%** |
| CS | `Compute` | `0x166b3c5f` | 64 | **123** | 50 | 1.536 | **0** | **50,0%** |
| CS | `Compute` | `0x64f5df91` / `0xe61640c4` | 512 | 18 | 24–28 | **8.192** | **0** | **25,0%** |
| GFX | `Fragment` | `0x1a8701fe` | — | **108** | 24 | 0 | **0** | **56,2%** |
| GFX | `Fragment` | `0x84294b2f` / `0xa1a25e96` | — | **80** | **98** | 0 | **0** | **75,0%** |
| GFX | `Fragment` | `0x07f1143e` | — | 79 | **94** | 0 | **0** | **75,0%** |
| GFX | `Vertex` (`ShaderProperties.gs`) | vários | — | 48–108 | 24–38 | 0–4.608 | **0** | **43,8%–62,5%** |
| GFX | `TessControl` (`ShaderProperties.hs`) | vários | — | 29–31 | 20–24 | **22.276–31.624** | **0** | **6,2%** *(LDS-bound real!)* |

  - **Zero register spill (`scratch_bytes = 0`)** em todos os 128 pipelines capturados.
  - **Limitação transparente do driver AMD Windows:** O driver `amdvlk64.dll` (`2.0.353`) **não** expõe `VK_KHR_performance_query` nesta máquina (`vulkaninfo`). Cache misses L0/L1/L2 live por draw, bandwidth real de DRAM/Infinity Cache e wavefront stalls exatos exigem captura pontual no **AMD Radeon GPU Profiler (RGP)** (não instalado no ambiente atual).

---

## 13. Critical Path por Frame

- **Resultados reais — Iteração 8 pós-P1 #9 + P1 #7 Híbrido (`profile_session`, `20.515` frames; `31,85M` draws, `16,97M` dispatches em `418,2 s`):**
  - **`avg_fps = 49,06 FPS` (NOVO RECORDE ABSOLUTO — +5,07 FPS acima do recorde anterior de `43,99 FPS`!)**, `mean = 20,766 ms`, `stddev = 12,121 ms`, `p50 = 17,292 ms`, **`p95 = 38,481 ms`**, **`p99 = 52,986 ms`**, **`p99.9 = 81,181 ms`**, **`max = 447,841 ms`** *(todos recordes históricos de tail latency!)*
  - `stutters_gt33ms = 1.561`, `stutters_gt50ms = 290`.
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #7 F1):**
    - Arremesso (pitching): **`84,4–105,7 FPS` (média `98,0 FPS`, slowest frame `12,4–15,5 ms`)** *(era `70,5–91,1 FPS`)*
    - Rebatida (batting + `BrWindows`/PiP): **`52,1–70,8 FPS` (mediana `59,7 FPS`)**
    - Média geral (incl. intros/walkups): **`64,96 FPS`** *(era `62,91 FPS`)*, pior spike **`570,5 → 393,5 ms` (−31,0%)**, **`0` evictions VRAM**.
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `P1 #7 F1+F2+F3 Híbrido` — mantido como padrão em [vk_runtime.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/renderer_vulkan/vk_runtime.cpp)):**
    - Rebatida (sem walkup): mediana **`59,6 FPS`** *(era `56,3 FPS` no F3 exato; +3,3 FPS)*, slowest mediano **`23,0 ms`** *(era `28,3 ms`; −18,7%)*.
    - Arremesso (sem PiP `BrWindows` / sem walkup): **`81,2–104,6 FPS` (média `93,5 FPS`)**, janelas limpas mediana `97,3 FPS` (`12,7–15,5 ms`) *(era `79,7–102,6 FPS`, média `91,2 FPS` no F3 exato)*.
    - Gameplay geral (sem intro): média **`74,09 FPS`** / mediana **`70,85 FPS`** *(era `71,43 / 62,00 FPS`)*.
    - `draw_pipe` no mesmo volume de `35,12M` draws: `bb:DrawRec` `busy_cycles/pkt` caiu **`16.075 → 15.277` (−5,0%)** e `Stage A` `drain_cycles/pkt` caiu **`9.986 → 9.289` (−7,0%)**; `0` evictions VRAM.
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #9 + Híbrido — `521,6 s` / `97` janelas de gameplay em [last_unlock_fps.log](file:///d:/mlb17%20pc/mlb17_userdata/last_unlock_fps.log) + [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/diag/bbgpu_profile.json)):**
    - Rebatida (sem walkup, 67 janelas — mesmo com `BrWindows` PiP): mediana **`67,6 FPS`** *(+8,0 FPS / +13,4% vs Híbrido)*, média `66,7 FPS` (todas 73 janelas: `67,2 FPS`, faixa `58–72 FPS`, pico `88,0 FPS`).
    - Arremesso (sem walkup, 12 janelas): média **`109,5 FPS`** / mediana **`109,8 FPS`** *(+16,0 FPS / +17,1% vs Híbrido; +11,5 FPS vs F1)*, **pico `122,6 FPS`** (janelas limpas `<20 ms`: média `110,2 FPS`, slowest `10,4–17,5 ms`).
    - Spikes de walkup: **`248,7–268,5 ms`** *(−32% vs `393,5 ms` no F1; pior spike global `364,2 ms` na migração de arena do intro)*; `0` evictions VRAM (`vma_frag_mib = 93,7 MiB` / `3,1%`).
    - `draw_pipe` (`78,25M` draws, `62,14M` dispatches): `bb:DrawRec` `busy_cycles/pkt` caiu **`15.277 → 11.768` (−23,0% vs Híbrido / −26,8% vs F1+F2+F3)**, Stage A `drain_cycles/pkt` caiu **`9.289 → 6.496` (−30,1%)**, `host_copy_waits = 0` (`host_copies_wait_ms/s`: `44,2 → 0,55 ms/s`, **`80×` menor**).
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #6 Etapa A: ThinLTO `-O2 -g` — `291,5 s` / `46` janelas de gameplay em [last_unlock_fps.log](file:///d:/mlb17%20pc/mlb17_userdata/last_unlock_fps.log) + [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/diag/bbgpu_profile.json)):**
    - **Arremesso (janelas limpas `<20 ms`, 6 janelas):** média **`123,9 FPS`** / mediana **`124,4 FPS`** *(**+13,7 FPS / +12,4%** vs `110,2 FPS` na Iter. 8!)*, **pico `128,8 FPS`** (`slowest 10,6–13,4 ms`). Sem PiP/walkup (`>=100 FPS`, 11 janelas): média **`117,4 FPS`** / mediana **`119,7 FPS`** *(+7,9 / +9,9 FPS vs Iter. 8; incl. 2 janelas bola-em-jogo `71,9`/`73,9`: média `110,6` / mediana `114,0 FPS`)*.
    - **Rebatida (sem walkup, 18 janelas):** média **`68,1 FPS`** / mediana **`67,7 FPS`** *(+1,4 FPS na média vs Iter. 8)*, faixa **`64,4–72,1 FPS`** *(piso subiu **`+6,4 FPS`** vs `58 FPS` na Iter. 8 — 0 quedas abaixo de 60 FPS na rebatida!)*; todas 21 janelas: média **`69,0 FPS`** / mediana **`68,1 FPS`** (pico `88,0 FPS`).
    - **Walkups, VRAM e `draw_pipe`:** spikes de walkup `233,6–281,6 ms` (mediana `255,6 ms`; pior spike global `361,0 ms` na migração de arena do intro); **`0` evictions VRAM**, **`vma_frag_mib = 23,49 MiB` (`0,79%` — novo recorde!)**, `host_copy_waits = 0`, `draw_pipe` (`71,33M` pkts / `43,02M` draws / `27,20M` dispatches): `bb:DrawRec 12.225` / `Stage A 6.857` ciclos/pkt.
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #6 Etapa C1: PGO isolado `-O2 -g`, `LTO=OFF`, `merged.profdata` com `43,94T` execuções — `277,1 s` em [last_unlock_fps.log](file:///d:/mlb17%20pc/mlb17_userdata/last_unlock_fps.log) + [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/diag/bbgpu_profile.json)):**
    - **Arremesso (janelas limpas `<20 ms`, 9 janelas):** média **`131,5 FPS`** / mediana **`134,9 FPS`** *(**+21,3 FPS / +19,3%** vs Iter. 8; **+7,6 FPS** vs ThinLTO isolado; nas 7 janelas `<15 ms`: média **`135,5 FPS`**, slowest **`9,4–13,2 ms`**!)*, **pico `138,0 FPS`** (`+15,4 FPS` vs Iter. 8). Sem walkup (`>=100 FPS`, 12 janelas): média **`126,5 FPS`** / mediana **`132,1 FPS`** (`slowest med 12,0 ms`; todas 17 janelas sem walkup: média `115,6` / mediana `116,2 FPS`).
    - **Rebatida (sem walkup, 18 janelas):** média **`74,3 FPS`** / mediana **`74,2 FPS`** *(**+7,6 FPS / +11,4%** vs Iter. 8; **+6,2 FPS** vs ThinLTO isolado!)*, faixa **`68,0–79,6 FPS`** *(17 de 18 janelas acima de `70 FPS`, média `74,6 FPS`, slowest mediano `27,1 ms`)*.
    - **Walkups, VRAM e `draw_pipe`:** walkups normais `212,8–225,3 ms` (1º pós-replay `370,5 ms`, intro `360,2 ms`); **`0` evictions VRAM**, `vma_frag_mib = 92,78 MiB` (`3,03%`), `host_copy_waits = 0`, **`draw_pipe` (`70,76M` pkts / `41,62M` draws / `27,66M` dispatches): `bb:DrawRec 11.050` / `Stage A 6.308` ciclos/pkt (NOVOS RECORDES ABSOLUTOS!)**.
  - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #6 Etapa C2: ThinLTO + PGO juntos `-O2 -g`, `merged.profdata` com `43,94T` execuções — `256,0 s` em [last_unlock_fps.log](file:///d:/mlb17%20pc/mlb17_userdata/last_unlock_fps.log) + [bbgpu_profile.json](file:///d:/mlb17%20pc/mlb17_userdata/diag/bbgpu_profile.json)):**
    - **Arremesso (`>=100 FPS`, sem walkup/PiP, 7 janelas):** média **`132,5 FPS`** / mediana **`136,6 FPS`** *(**+23,0 / +26,8 FPS / +21,0%–24,4%** vs Iter. 8; **+6,0 FPS** média / **+4,5 FPS** mediana sobre PGO isolado! Todas 10 janelas sem walkup: média **`120,7 FPS`** / mediana **`127,0 FPS`**)*. Janelas ultra-limpas `<15 ms` (4 janelas): média **`135,8 FPS`** / mediana **`137,7 FPS`**, **pico `138,2 FPS`** (`slowest 9,2–12,6 ms` — novo recorde absoluto!).
    - **Rebatida (sem walkup, 26 janelas — incluindo `BrWindows` PiP):** mediana **`74,6 FPS`** / média **`73,6 FPS`** *(**+7,0 FPS / +10,4%** na mediana vs Iter. 8)*, faixa **`61,6–85,6 FPS`** (`0` quedas `<60 FPS`; todas 27 janelas: mediana `74,7 FPS`).
    - **`draw_pipe` (`67,38M` pkts / `39,89M` draws / `26,63M` dispatches), Walkups e VRAM:** **`bb:DrawRec 10.526` ciclos/pkt (−10,6% vs Iter. 8 / −4,7% sobre PGO isolado — RECORDE ABSOLUTO!)**, **`Stage A 5.838` ciclos/pkt (−10,1% vs Iter. 8 / −7,5% sobre PGO isolado — RECORDE ABSOLUTO, 1ª vez `<6.000`!)**, walkups `217,8–266,6 ms` (intro `362,4 ms`), **`0` evictions VRAM**, `vma_frag_mib = 58,52 MiB` (`1,85%`), `host_copy_waits = 0`.

| Matriz P1 #6 (`Play_MLB17_UnlockFPS.bat`, `-O2 -g`) | Sem LTO/PGO (Iter. 8) | ThinLTO isolado (A) | PGO isolado (C1) | **ThinLTO + PGO (C2)** |
| --- | ---: | ---: | ---: | ---: |
| `bbgpu.dll` | `142,59 MiB` | `122,12 MiB` | `146,14 MiB` | **`126,78 MiB` (−11,1%)** |
| Rebatida (mediana, sem walkup) | `67,6 FPS` | `67,7 FPS` | `74,2 FPS` | **`74,6 FPS` (+10,4%)** |
| Arremesso `>=100 FPS` (média / med) | `109,5 / 109,8 FPS` | `117,4 / 119,7 FPS` | `126,5 / 132,1 FPS` | **`132,5 / 136,6 FPS`** |
| Arremesso pico absoluto | `122,6 FPS` | `128,8 FPS` | `138,0 FPS` | **`138,2 FPS` (`9,2 ms`)** |
| **`bb:DrawRec` (`busy_cyc/pkt`)** | `11.768` | `12.225` | `11.050` | **`10.526` (−10,6%)** |
| **`Stage A` (`drain_cyc/pkt`)** | `6.496` | `6.857` | `6.308` | **`5.838` (−10,1%)** |

| Estágio do Frame | Média (ms/f) | Critical Hits | % Frames Dominados |
| --- | ---: | ---: | ---: |
| **`stage_b_record`** (`bb:DrawRec`) | **16,364** | **15.387** | **75,0%** *(gargalo user-space dominante → P1 #6)* |
| `guest_or_present` | **3,431** | 3.314 | 16,2% |
| **`gpu_exec`** (RX 6650 XT ativa) | **10,586** | **1.757** | **8,6%** |
| `stage_a_drain` (`GpuCommandProcessor`) | 11,914 | 1 | 0,0% |
| `fault_wait` (`fault_resolve_wait`) | 0,585 | 24 | 0,1% |
| **`host_copy_wait` (`RunEventWriteEos`)** | **0,030** | **0** | **0,0%** *(`0` waits em `597.283` EOS!)* |
| **`vk_wait` (`vk_timeline_wait`)** | **0,140** | 31 | 0,2% *(−45,1% vs Iter. 7!)* |
| `shader_compile` (`amdvlk64.dll`) | 0,000 | 0 | 0,0% |

- **Breakdown de `DrawPhases` pós-P1 #9 + Híbrido (`profile_session`, `31,83M` draws / `16,97M` dispatches):**

| Fase / Pacote | Total (ms) | Custo unitário / % de `draw` |
| --- | ---: | --- |
| **Pacote `draw` (`31.834.220`)** | 269.656,1 | **`8,471 µs/pkt`** *(NOVO RECORDE, −21,1% vs Iter. 7!)* |
| **Pacote `dispatch` (`16.965.851`)** | 58.710,4 | **`3,461 µs/pkt`** *(NOVO RECORDE!)* |
| Pacote `indirect` (`76.059`) | 110,2 | `1,449 µs/pkt` |
| **Pacote `task` (`767.878`, EOP/EOS)** | 2.822,8 | **`3,676 µs/pkt`** *(**10,0×** mais rápido vs `36,90 µs` na Iter. 7!)* |
| ↳ `vertex/index/barriers` | 29.975,8 | 11,1% |
| ↳ **`direct: BindBuffers`** | 65.160,1 | **`2,047 µs/draw` / `24,2%`** *(NOVO RECORDE, −21,6% vs Iter. 7!)* |
| ↳ **`direct: BindTextures`** | 48.530,0 | **`18,0%`** *(era 72,7% na base)* |
| ↳ `DISPATCH buf ObtainBuffer` | 24.294,2 | — |
| ↳ `DISPATCH buf IsBufferAccessed` | 2.383,1 | — |
| ↳ **`DISPATCH buf InvalidateFromGPU`** | 1.586,0 | **`0,093 µs/disp`** |
| ↳ **`DISPATCH buf ClampRangeSize`** | 1.342,3 | **`0,079 µs/disp`** *(NOVO RECORDE!)* |

- **`t_refresh`:** `3.850,2 ms` (`418,2 s`).
- **Bridge `bbgpu ↔ VMem` pós-P1 #9 ([bbgpu_bridge_stats.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_session/bbgpu_bridge_stats.json)):**
  - **`mem_clamp_calls`:** **`5`**, **`mem_region_calls`:** **`22`**.
  - **`fault_gpu_wp_fast_skips` = `719.944 / 720.387` (`99,94%`)**, `fault_calls` = **`22.332,4 ms` (`31,0 µs/fault`, −43,1% vs `54,5 µs`!)**
  - **`write_backing_fast_hits` = `558.535 / 777.000` (`71,9%`)**, `mem_write_backing` = **`2.961,5 ms` (`3,81 µs/call`, `6,3×` mais rápido vs `23,9 µs`!)**, `write_backing_noop_skips` = `4.236`
  - `gpu_protect_fast_hits` = **`1.852.144 / 1.852.428` (`99,98%`, `292` `VirtualQuery`)**, `mem_gpu_protect` = **`7.993,8 ms` (`4,32 µs/call`, `2,36×` mais rápido vs `10,20 µs`!)**
  - `write_faults_ms` = `21.802,5 ms` (`52,1 ms/s`, −19,1% vs `64,4 ms/s`!)

- **Resultados reais — Iteração 9 pós-P1 #6 Etapa A (`ThinLTO -O2 -g`, `profile_session`, `267,7 s`, `12.408` frames, `19,20M` draws, `11,46M` dispatches, `BB_GPU_PROFILE=1` ON):**
  - **`p50 = 16,776 ms` (novo recorde absoluto, `<17 ms`!)**, `avg_fps = 46,35 FPS`, `mean = 21,123 ms`, `stddev = 25,792 ms`, `p95 = 42,446 ms`, `p99 = 60,260 ms`, `p99.9 = 96,789 ms`, `max = 2.079,898 ms` *(frame `2437`, loading inicial; `stutters_gt33ms = 1.166`, `gt50ms = 371`)*. No `run.log`, arremesso atingiu **`58,9–73,9 FPS`** mesmo com `--profile full` + GPU timestamps ativos.
  - **Contexto da comparação 1:1 com a Iteração 8:** esta sessão manteve **`BB_GPU_PROFILE=1` ON** (`12.108` frames emitindo `vkCmdWriteTimestamp`, inflando apenas o bucket `rest` de `draw`), capturou **`+11,7%` mais dispatches/frame (`923,7/f` vs `827,2/f`)** e teve duração mais curta (`267,7 s` vs `418,2 s`, diluindo menos o load inicial).
  - **Critical path (`12.407` frames):** `stage_b_record = 17,008 ms/f` (**`8.715` hits / `70,2%`**), `guest_or_present = 3,789 ms/f` (`2.271` / `18,3%`), `gpu_exec = 10,858 ms/f` (`1.368` / `11,0%`), `stage_a_drain = 12,792 ms/f` (`1`), `fault_wait = 0,709 ms/f` (`33`), `vk_wait = 0,303 ms/f` (`19`), `host_copy_wait = 0,037 ms/f` (`0`, **`host_copy_waits = 0`**).
  - **Recordes unitários de CPU sob ThinLTO (`DrawPhases`):** `dispatch =` **`3,061 µs/pkt` (−11,6% vs Iter. 8!)**, `indirect =` **`1,318 µs/pkt` (−9,0%!)**, `direct: BindBuffers =` **`1,998 µs/draw` (`22,4%`, `<2,0 µs`!)**, `direct: BindTextures =` **`1,497 µs/draw` (`16,8%`!)**, `vertex/index/barriers = 0,888 µs/draw` (`9,9%`), `DISPATCH InvalidateFromGPU =` **`0,088 µs/disp` (−5,5%!)**, `DISPATCH ClampRangeSize =` **`0,0785 µs/disp`**, `task = 3,682 µs/pkt`, `draw` total `8,928 µs/pkt` *(puxado pelo bucket `rest` com timestamps GPU ON)*.
  - **GPU passes / PDH / barreiras (`BB_GPU_PROFILE=1`):** `GPU 3D = 53,34%` avg / `79,96%` max (`523` amostras), `cs 0xf1cb5d6b = 0,718 ms/f` (`69,04/f`), `cs 0xf029ad32 =` **`0,207 ms/f`** (`600,44/f`), `vk_barrier_flushes = 153,0/f` (`1,90M`), `war_hits = 16,0/f` (`198K`), `waw_coalesced = 10,64M`, `stream_buf_skips = 184,4M`.
  - **Bridge / locks / VRAM / anomalias:** `mem_clamp_calls = 5`, `mem_region_calls = 24`, `mem_gpu_protect =` **`3,80 µs/call`** (`99,98%` fast hit), `mem_write_backing = 4,27 µs/call` (`71,0%` fast hit), `fault_calls = 34,07 µs/fault` (`99,95%` fast skip), `tex_evictions = 0`, `vma_frag_mib = 96,27 MiB` (`3,13%`), `TextureCache::mutex = 10,3K` cont / `2,97 s` (`11,1 ms/s`), `Scheduler::submit_mutex = 118` cont / `0,08 ms/s`, `HLE mutex = 9,2K` cont / `0,85 s` (`3,16 ms/s`), `diag_anomalies.log` = `1 SLEEP_OVERSHOOT` (`5,39 ms`).

---

## 14. Lock Profiling (Tempo de Espera, Contenção e Thread Proprietária)

- **Resumo HLE/Host — Iteração 8 pós-P1 #9 + Híbrido ([diag_report.json](file:///d:/mlb17%20pc/mlb17_userdata/profile_session/diag_report.json), `47,4 KB`; `diag_anomalies.log` = `0 bytes`, `0` deadlocks/crashes):**

| Primitiva HLE (`mlb17-run.exe`) | Acquires | Contenções | Wait (ms) | Máx (ms) | Observação |
| --- | ---: | ---: | ---: | ---: | --- |
| **`mutex` (inclui `vmem->lock`)** | 13.997.041 | **`12.776`** | `720,07` (`1,72 ms/s`) | 304,94 | `0` mutexes no top 40 |
| `rwlock` | 11.117 | **0** | **0,00** | 0,00 | Sem contenção |

- **`vmem->lock`:** continua **fora do top 40** objetos de sincronização (`0` mutexes no top 40 — era `107.841` contenções / **`9.389,04 ms`**).

- **Resultados reais `bbgpu.dll` — Iteração 8 pós-P1 #9 + Híbrido (`profile_session`, `418,2 s`):**

| Lock (`bbgpu.dll`) | Acquires | Contenções | Cont % | Wait (ms) | Wait/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| **`TextureCache::mutex`** | `2.763.090` | `12.559` | 0,45% | `2.370,16` | **`5,67 ms/s`** |
| **`Scheduler::submit_mutex`** | `76.466` | **`277`** | **0,36%** | **`70,87`** | **`0,17 ms/s`** |
| `TextureCache::samplers_mutex` | `599.486` | **0** | **0,00%** | **0,00** | `0,00 ms/s` |
| `VideoOut::swap_mutex` | `22.978` | **0** | **0,00%** | **0,00** | `0,00 ms/s` |

- **Zero-aliasing validado em `region_image_counts`:** expandir a tabela de `4096 × 256 KiB` (`1 GiB` com aliasing) para `131072 × 64 KiB` (`8 GiB` zero-aliasing, `std::atomic<u16>`) derrubou `TextureCache::mutex` em **`−86,0%` acquires (`7,1×` menos locks!)**, **`−72,5%` contenções vs Iter. 4 (`−92,3%` vs Iter. 2!)** e **`−34,4%` wait/s (`−77,7%` vs Iter. 1!)**.

---

## 15. Allocation Profiling

- **Baseline `v0.4.1` (`profile_live_bbgpu`, menu/cena):**
  - **Guest VMem:** `60.175` demand faults (`3.927,48 MiB` comitados).
  - **GPU VMA:** `27` blocos (`1.620,84 MiB`), `934` alocações (`1.587,31 MiB`), frag `33,53 MiB` (`2,1%`).
- **Resultados reais — Iteração 8 pós-P1 #9 + Híbrido (`profile_session`, `418,2 s`):**
  1. **GPU VMA & Staging (`bbgpu_profile.json`):**
     - **`tex_evictions = 0`**, **`tex_eviction_writebacks = 0`**, **`vma_frag_mib = 101,01 MiB` (`3,32%` de `3.042,85 MiB`)**, `process_usage_mib = 3.929,21 MiB` (`4.714` imagens / `2.625,23 MiB`, `failed_allocs = 0`).
     - **StagingPool:** `613.001` requests = **`67,82 GiB`**.
     - **Uploads acumulados:** `image_upload =` **`392,91 GiB`**, `buffer_upload = 47,17 GiB`.
     - **Host Memory & Heaps (`cpu_samples.json`):** `page_faults_delta = 15.567.964`, Working Set = **`3.032,05 MiB`** (pico `5.683,52 MiB`), Private = `9.755,64 MiB`, Pagefile peak = `10.368,6 MiB`. **13 heaps:** `77.077` blocos vivos, **`822,68 MiB`**, overhead **`1,81 MiB`**.
  2. **Mistério dos `209–261 GiB` diagnosticado (`RefreshImage top offenders` Iter. 4 + `gpu_dirty` Iter. 5 no `run.log`):**
     - Na Iteração 4, **`69,9%` (`150.009,8 MiB` / `146,5 GiB`!) de TODOS os uploads vieram de APENAS 3 texturas `R16G16B16A16Sfloat` (`fmt=97`) marcadas `gpu_dirty=1` por `InvalidateMemoryFromGPU`:**

| Dimensão | Formato | `gpu_mod` | `gpu_dirty` | Calls | Uploaded | Média/call |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **`16×16`** | `97` (`RGBA16F`) | 0 | **1** | 5.764 | **`91.672,6 MiB`** | **`~15,9 MiB/call`!** |
| **`512×512`** | `97` (`RGBA16F`) | 0 | **1** | 17.307 | **`35.419,1 MiB`** | `~2,05 MiB/call` |
| **`8×8`** | `97` (`RGBA16F`) | 0 | **1** | 5.764 | **`22.918,1 MiB`** | `~3,98 MiB/call` |
| `1024×1024` | `97` | 0 | 1 | 24 | 864,0 MiB | 36,0 MiB |
| `8192×8192` | `124` (`D16Unorm`) | 0 | 1 | 2 | 256,0 MiB | 128,0 MiB |
| `4096×12288` | `124` (`D16Unorm`) | 0 | 1 | 2 | 192,0 MiB | 96,0 MiB |
| `1920×1088` | `9` | 0 | **0** | 93 | **185,3 MiB** | 2,0 MiB *(maior CPU real!)* |

     - **Confirmação `gpu_dirty` na Iteração 5 (`run.log`):**
       - `512×512×1 L=1 M=1 tiled=0 fmt=97` (`RGBA16F`, **linear `tiled=0`**): `21.863` calls = **`43.726,0 MiB` (`2,0 MiB/call`)** — cópia exata *buffer-to-image* ping-pong (`img=0x102e700900(2097152 B) <- buf=0x102e700900(2097152 B)` e `0x102e900a00`), custando apenas **`0,022 ms/f`** na GPU (`gpu_passes`).
       - `512×512×1 L=8 M=7 tiled=0 fmt=97`: `22.368.256 B` (`0x10b9c54e00`); `1920×1080`/`1280×720` `tiled=1 fmt=43` (`0x1112a08000`).
       - No `gpu_passes`, `16×16` custa **`0,231 ms/f`** e `8×8` custa **`0,023 ms/f`** *(não apareceram no log `RefreshImage` da Iter. 5 porque a tabela estática de 64 buckets saturou mais cedo após adicionar `d/L/M/tiled` à chave)*.
     - Os re-uploads reais da CPU (`gpu_dirty=0`) seguem minúsculos (`1920×1088`: `135,5 MiB`, `960×544`: `67,7 MiB`).
  3. **Host Process Memory & C/C++ Heaps (`cpu_samples.json`):**
     - `page_faults_delta = 13.284.162`, Working Set = `5.127,3 MiB` (pico `5.708,9 MiB`), Private = `9.788,7 MiB`, Pagefile peak = `10.427,8 MiB`.
     - **Host Heaps (`13` heaps):** `85.522` blocos vivos, **`827,75 MiB`**, overhead **`1,94 MiB`**.

---

## 16. Log de Iterações & Roadmap Priorizado de Otimização

### Comparativo de Iterações (Dados Reais)

| Métrica | Baseline `v0.4.1` | Iteração 1 (pós-P0 #1) | Iteração 2 (pós-P0 #2) | Iteração 3 (pós-P0 #3) | Iteração 4 (pós-P0 #4) | Iteração 5 (pós-P0 #5 + P1 #10) | Iteração 6 (pós-P1 #7 F1+F2) | Iteração 7 (pós-P1 #7 F3) | Iteração 8 (pós-P1 #9 + Híbrido) | **Iteração 9 (pós-P1 #6 Etapa A: ThinLTO)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`avg_fps` (`--profile full`)** | — | 29,3 FPS | 41,6 FPS | 40,5 FPS | `43,99 FPS` (P50 `17,25 ms`) | `42,10 FPS`* (P50 `17,34 ms`) | `37,31 FPS`** (P50 `19,49 ms`) | `36,58 FPS`*** (P50 `17,07 ms`) | **`49,06 FPS` (recorde! P50 `17,29 ms`)** | `46,35 FPS`**** (**P50 `16,78 ms`, recorde!**) |
| **`p95 / p99 / p99.9` frame time** | — | — | `45,1 / 80,5 / 137,8 ms` | `50,9 / 73,6 / 122,2 ms` | `42,1 / 65,7 / 100,9 ms` | `47,8 / 71,7 / 118,1 ms`* | `54,5 / 68,8 / 193,1 ms`** | `57,9 / 79,4 / 109,9 ms` | **`38,5 / 53,0 / 81,2 ms` (recordes!)** | `42,4 / 60,3 / 96,8 ms`**** |
| **`draw` (µs/pkt)** | — | `13,58` | `9,71` | `9,80` | `9,20` | `9,72` | `9,86` | `10,74` | **`8,47` (−21,1% vs Iter. 7, recorde!)** | `8,93`**** *(subfases recordes!)* |
| **`dispatch` (µs/pkt)** | — | — | — | — | `4,552` | `4,033` | `3,584` | `3,470` | `3,461` | **`3,061` (−11,6%, recorde!)** |
| **`indirect` / `task` (µs/pkt)** | — | — | — | — | — | `1,643 / 42,863` | `1,687 / 39,142` | `1,434 / 36,900` | `1,449 / 3,676` | **`1,318` (recorde!) / `3,682`** |
| **`direct: BindTextures` (% de `draw`)** | **72,7%** | `15,0%` | `18,6%` | `17,7%` | `19,0%` | `19,5%` | `19,0%` | `19,2%` | `18,0%` | **`16,8%` (`1,497 µs/draw`, recorde!)** |
| **`direct: BindBuffers`** | — | `6,64 µs/draw` | `2,71 µs/draw` | `2,76 µs/draw` | `2,57 µs/draw` | `2,40 µs/draw` | `2,47 µs/draw` | `2,61 µs/draw` | `2,05 µs/draw` | **`1,998 µs/draw` (recorde!)** |
| **`vk_barrier_flushes` / frame** | — | — | — | — | — | `812,5/f` (`10,84M`) | `242,9/f` (`2,61M`) | `143,6/f` (`724K`) | **`127,6/f` (`2,62M`, −84,3% / `6,37×`!)** | `153,0/f` (`1,90M`)**** |
| **`war_hits` / frame** | — | — | — | — | — | — | `318,7/f` (`3,42M`) | **`10,4/f` (`52,4K`)** | `13,0/f` (`266K`, `24,5×` menos!) | `16,0/f` (`198K`) |
| **`cs 0xf1cb5d6b` / `0xf029ad32` (GPU)** | — | — | — | — | — | `4,011 / 1,794 ms/f` | `0,757 / 0,274 ms/f` | `0,718 / 0,581 ms/f` | *(GPU timestamps off na Iter. 8)* | **`0,718 / 0,207 ms/f` (recorde `0xf029`!)** |
| **`gpu_exec` critical frames (%)** | — | — | — | — | — | `19,6%` | `5,7%` | `2,3%` | `8,6%` *(CPU alimentando GPU!)* | **`11,0%`** |
| **`host_copy_waits` (`EOS`)** | — | — | — | — | — | — | — | `2.485` (`0,55 ms/f`) | **`0` (`0,03 ms/f`, 100% eliminado!)** | **`0` (`0,037 ms/f`)** |
| **`vk_wait` (ms/frame)** | — | — | — | — | — | `0,419 ms/f` | `0,289 ms/f` | `0,255 ms/f` | **`0,140 ms/f` (−66,6% vs Iter. 5!)** | `0,304 ms/f` |
| **`GpuCommandProcessor` kernel %** | — | — | — | — | — | — | — | `58,0%` (`404,4 ms/s`) | **`10,0%` (`27,4 ms/s`, `14,8×` menos!)** | `11,1%` (`28,6 ms/s`) |
| **`bridge mem_clamp / mem_region`** | — | — | — | — | `438M / 72M` (`21,9 s`) | **`5 / 23` (`0,13 ms`!)** | `5 / 22` (`0,17 ms`) | `5 / 22` | **`5 / 22` (`0,13 ms`)** | **`5 / 24` (`0,11 ms`)** |
| **`DISPATCH buf ClampRangeSize`** | — | `3,48 µs/disp` | `0,165 µs/disp` | `0,168 µs/disp` | `0,174 µs/disp` | `0,085 µs/disp` | `0,087 µs/disp` | `0,085 µs/disp` | `0,079 µs/disp` | **`0,0785 µs/disp` (44×, recorde!)** |
| **`DISPATCH buf InvalidateFromGPU`** | — | — | `4.748,7 ms` | `3.245,7 ms` | `2.255,2 ms` (`0,269 µs/d`) | `1.043,5 ms` (`0,093 µs/d`) | `1.098,8 ms` (`0,098 µs/d`) | `0,091 µs/d` | `0,093 µs/d` | **`0,088 µs/d` (recorde!)** |
| **`tex_evictions` / `writebacks`** | `2.956–3.031 / 67–100` | `3.069 / 96` | `3.211 / 93` | **`0 / 0`** | **`0 / 0`** | **`0 / 0`** | **`0 / 0`** | **`0 / 0`** | **`0 / 0`** | **`0 / 0`** |
| **`vma_frag_mib` (`%`)** | `33,5 MiB` (`2,1%`) | `108,6` (`3,7%`) | `440,6` (`14,3%`) | `32,6` (`1,08%`) | `72,4` (`2,33%`) | **`27,8` (`0,90%`, recorde!)** | `77,9` (`2,41%`) | `66,9` (`2,20%`) | `101,0` (`3,32%`) | `96,3` (`3,13%`) |
| **`HLE mutex` cont / wait** | — | — | `162,1K / 12,82 s` | `116,9K / 10,48 s` | `9,2K / 1,31 s` | `10,3K / 0,90 s` | `8,8K / 0,94 s` | `5,0K / 1,17 s` | **`12,8K / 0,72 s` (`1,72 ms/s`, `0` top 40)** | `9,2K / 0,85 s` (`3,16 ms/s`) |
| **`TextureCache::mutex` acq / cont / wait/s** | — | `21,6 ms/s` | `133K / 17,48 ms/s` | `90,6K / 14,56 ms/s` | `12,67M / 37,4K / 7,33 ms/s` | **`1,78M / 10,3K / 4,81 ms/s`!** | `1,56M / 8,7K / 5,90 ms/s` | `686K / 2,9K / 7,16 ms/s` | `2,76M / 12,6K / 5,67 ms/s` | `1,99M / 10,3K / 11,1 ms/s` |
| **`Scheduler::submit_mutex` cont / wait/s** | — | — | — | — | — | `298 / 0,27 ms/s` | **`119 / 0,09 ms/s` (−67%!)** | `79 / 0,10 ms/s` | `277 / 0,17 ms/s` | **`118 / 0,08 ms/s` (recorde!)** |
| **`GPU 3D` avg (PDH)** | — | `50,4%` | `52,2%` | `55,7%` | `56,9%` | **`58,35%`** | `47,78%` | `39,26%` | `55,10%` (pico `81,88%`) | `53,34%` (pico `79,96%`) |
| **`diag_anomalies.log`** | — | — | — | — | `0` deadlocks / crashes | `0 B` | `0 B` | `1 SLEEP_OVERSHOOT` (`5,9 ms`) | **`0 B` (0 anomalias!)** | `1 SLEEP_OVERSHOOT` (`5,4 ms`) |
| **Gargalo dominante atual** | `BindTextures` | `BindBuffers` + `VirtualProtect` | Evictions VRAM | `vmem->lock` + `TextureCache::mutex` | `510M` cross-DLL + aliasing | `vk_barrier_flushes` + `VirtualProtect` | `WAR` 4 KiB + `VirtualProtect` | `GpuCommandProcessor` kernel (`P1 #9`) | `bb:DrawRec` user-space (`75%` frames) + `amdvlk64.dll` (`31,4%`) → ThinLTO (`P1 #6` A) | **`bb:DrawRec` user-space (`70,2%` frames; `bbgpu.dll 40,9%` flat + `amdvlk64.dll 31,0%`) → PGO Clang/Windows (`P1 #6` Etapa B)** |

*\*Iteração 5 capturou trecho mais pesado que Iter. 4.*
*\*\*Iteração 6 capturou majoritariamente rebatida (`1.043 disp/f`); em `windows-prod` (`Play_MLB17_UnlockFPS.bat`, pós-P1 #7 F1), o arremesso saltou de `70,5–91,1` → **`84,4–105,7 FPS` (média `98,0 FPS`, slowest `12,4–15,5 ms`)** e o pior spike caiu `570,5 → 393,5 ms` (**−31%**).*
*\*\*\*Iteração 7 foi captura curta (`132 s` incl. boot/menus); `p50` caiu para **`17,07 ms` (novo recorde)** e `GPU 3D` caiu para **`39,26%` (`2,3%` frames GPU-bound)**.*
*\*\*\*\*Iteração 9 (`267,7 s`, `12.408` frames) manteve **`BB_GPU_PROFILE=1` ON** (`vkCmdWriteTimestamp` em `12.108` frames inflando o bucket `rest` de `draw`) e capturou **`+11,7%` mais dispatches/frame (`923,7/f` vs `827,2/f`)**; mesmo assim, `p50`, `dispatch`, `indirect`, `BindBuffers`, `BindTextures`, `InvalidateFromGPU` e `ClampRangeSize` bateram recordes. Em `windows-prod` (`Play_MLB17_UnlockFPS.bat`), o arremesso limpo saltou de `110,2` → **`123,9 FPS` média / pico `128,8 FPS` (+12,4%)**, e a rebatida manteve **`64,4–72,1 FPS`** (média `68,1 FPS`, 0 quedas `<60 FPS`).*

### **P0 — Crítico (Maior Ganho de FPS e Eliminação de Stutters) — *[100% CONCLUÍDO & VALIDADO]***

1. **Reduzir misses e custo de `Rasterizer::BindTextures` (`72,7%` → `15,0%`–`19,5%` de `draw`) — *[CONCLUÍDO & VALIDADO]*:**
   - Gerações por região (`256 KiB` stripes), `TextureSet::MaxImages = 32` (2-way LRU), refresh in-place, cache local 2-way de 512 samplers, `TouchImage` inline, `GetImageNoTouch` e fast-path contíguo em `SharpFetch::Fetch`.
2. **Eliminar `VirtualProtect` em cascata + gargalo `BindBuffers` / `ClampRangeSize` — *[CONCLUÍDO & VALIDADO]*:**
   - `ClampRangeSize` **41×** mais rápido (`0,085 µs/disp`), `BindBuffers` **2,8×** mais rápido (`2,40 µs/draw`), `t_protect` **2,1×** mais rápido (`11,58 µs/call`), `gpu_protect_fast_hits = 99,98%`.
3. **Aliviar pressão de VRAM e eliminar eviction storms (`3.211` → `0` evictions, frag `14,3%` → `0,90%`) — *[CONCLUÍDO & VALIDADO]*:**
   - `tex_evictions = 0`, `tex_eviction_writebacks = 0`, headroom real de `~3,5 GiB`.
4. **Reduzir contenção de locks (`vmem->lock` + `TextureCache::mutex`) e instrumentar `RefreshImage` — *[CONCLUÍDO & VALIDADO]*:**
   - `HLE mutex` **`−92,1%` contenções / `−87,5%` wait (`10,48 → 1,31 s` → `0,90 s`)**, `vmem->lock` **fora do top 40**, `TextureCache::mutex` **`14,56 → 7,33 ms/s`**.
5. **Cortar `510M` chamadas cross-DLL + aliasing em `region_image_counts` + telemetria `gpu_dirty=1` — *[CONCLUÍDO & VALIDADO]*:**
   - **[bbgpu.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shim/bbgpu.cpp):** `g_gpu_map_gen` + caches TLS inline de 8 entradas reduziram `mem_clamp_calls` de **`438.112.513` → `5`** (`0,013 ms`) e `mem_region_calls` de **`71.987.322` → `23`** (`0,115 ms`). `cb_mem_region`/`cb_mem_clamp` **desapareceram** do sampling (`CopySparseSerial` caiu para **`0,7%`** de `bb:VkRecorder`).
   - **[texture_cache.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/texture_cache/texture_cache.h) / [texture_cache.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/texture_cache/texture_cache.cpp):** `region_image_counts` (`131072 × 64 KiB`, `8 GiB` zero-aliasing) derrubou `TextureCache::mutex` de **`12,67M` → `1,78M` acq (−86,0%)**, **`37,4K` → `10,3K` cont (−72,5%)**, **`7,33 → 4,81 ms/s` (−34,4%)**, e `DISPATCH buf InvalidateFromGPU` **`2.255 → 1.044 ms` (`0,269 → 0,093 µs/disp`, 2,9×!)**.
   - Telemetria `gpu_dirty` confirmou cópia linear *buffer-to-image* legítima (`512×512×1 L=1 M=1 tiled=0`, `0,022 ms/f` na GPU).

### **P1 — Alto (Compilação, Barreiras Vulkan, CPU Overhead e Pacing)**

6. **Reabilitar LTO + PGO no build de produção de `bbgpu.dll` — *[100% CONCLUÍDO & VALIDADO (Etapas A + B + C1 + C2)]*:**
   - **Etapa A — ThinLTO isolado (`RelWithDebInfo`, `-O2 -g`, `BB_PGO=off`):** [scripts/build_bbgpu.ps1](file:///d:/mlb17%20pc/scripts/build_bbgpu.ps1) parametrizado com `-Lto`, `-Pgo` e `-PgoDir`. Confirmado `-flto=thin` em **254** regras de compilação (`build/bbgpu/build.ninja`), build completo `121,66 s`, **`bbgpu.dll` `142,59 → 122,12 MiB` (−14,4%)**, **15/15** exports C-ABI e DWARF preservados, `LoadLibrary` OK e **`17/17` CTest**.
   - **Resultados Iteração 9 (`profile_session`, `267,7 s`, `12.408` frames, `BB_GPU_PROFILE=1` ON):** **`p50 = 16,776 ms` (novo recorde, `<17 ms`)**, **`dispatch = 3,061 µs/pkt` (−11,6%)**, **`indirect = 1,318 µs/pkt` (−9,0%)**, **`BindBuffers = 1,998 µs/draw`**, **`BindTextures = 1,497 µs/draw` (`16,8%`)**, **`InvalidateFromGPU = 0,088 µs/disp` (−5,5%)**, **`ClampRangeSize = 0,0785 µs/disp`**, **`cs 0xf029ad32 = 0,207 ms/f`**, **`Scheduler::submit_mutex` `0,08 ms/s`**, **`bb:VkRecorder` kernel `13,7% → 9,2%`**, `bbgpu.dll` em `bb:DrawRec` achatado (`<= 0,9%` por RIP), `0` evictions, `host_copy_waits = 0`.
   - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #6 Etapa A: ThinLTO `-O2 -g`, `291,5 s`):** arremesso limpo **`123,9 FPS` média / `124,4 FPS` mediana / pico `128,8 FPS`** (`+13,7 FPS` / `+12,4%` vs `110,2 FPS` na Iter. 8; sem PiP `>=100 FPS`: **`117,4 FPS` média**), rebatida **`68,1 FPS` média / `67,7 FPS` mediana** (`64,4–72,1 FPS`, piso `+6,4 FPS`, `0` quedas `<60 FPS`), walkups **`233,6–281,6 ms`** (mediana `255,6 ms`), **`vma_frag_mib = 23,49 MiB` (`0,79%` — recorde!)**, `0` evictions, `host_copy_waits = 0`.
   - **Etapa B + C1 — PGO Clang/Windows isolado (`RelWithDebInfo`, `-O2 -g`, `LTO=OFF`, `PGO=use`):** [CMakeLists.txt](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/CMakeLists.txt) e [bbgpu.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shim/bbgpu.cpp) adaptados para LLVM (`__llvm_profile_set_filename`, `__llvm_profile_write_file` cumulativo, `bb_pgo_dir.h`, `llvm-profdata merge`). Perfil **`merged.profdata` (`2,74 MiB`, `9.432` funções, `43,94T` execuções)**. Benchmark `Play_MLB17_UnlockFPS.bat` (`277,1 s`): rebatida **`74,3 FPS` média / `74,2 FPS` med** (`68,0–79,6 FPS`, **`+11,4%` vs Iter. 8**), arremesso limpo `<20 ms` **`131,5 FPS` média / `<15 ms` `135,5 FPS` / pico `138,0 FPS`** (`+19,3%` vs Iter. 8), **`bb:DrawRec 11.050` / `Stage A 6.308` cyc/pkt (recordes!)**, `0` evictions, `host_copy_waits = 0`.
   - **Etapa C2 — ThinLTO + PGO juntos (`RelWithDebInfo`, `-O2 -g`, `LTO=ON`, `PGO=use`):** build `112,51 s`, **`bbgpu.dll` `126,78 MiB` (−11,1% vs base)**, `-flto=thin` (**254**) + `-fprofile-use` (**236**), `15/15` exports + DWARF preservados, `LoadLibrary` OK, **`17/17` CTest**. Benchmark `Play_MLB17_UnlockFPS.bat` (`256,0 s`): arremesso `>=100 FPS` **`132,5 FPS` média / `136,6 FPS` med / pico `138,2 FPS` (`slowest 9,2 ms`)**, rebatida mediana **`74,6 FPS`** (`61,6–85,6 FPS`, `0` quedas `<60 FPS` mesmo com `BrWindows` PiP), **`bb:DrawRec 10.526` cyc/pkt (−10,6% vs Iter. 8 / −4,7% sobre PGO)** e **`Stage A 5.838` cyc/pkt (−10,1% vs Iter. 8 / −7,5% sobre PGO, 1ª vez `<6.000`!)**, `vma_frag_mib = 58,52 MiB` (`1,85%`), `0` evictions, `host_copy_waits = 0`.
7. **Reduzir `vk_barrier_flushes` e otimizar compute dispatches (`0xf029ad32`, `0xf1cb5d6b`, `0x56d56244`) — *[100% CONCLUÍDO & VALIDADO (Fases 1+2+3)]*:**
   - **Fase 1:** skip de `stream_buffer` (**`66M–269M` skips**), desacoplamento `img_only`, máscaras sem CB/DB + `WAR` execution-only, estágio exato em `BoundBuffer`, `AccessBuffer` sem `Read` redundante em `Write`, telemetria `"barrier_stats"` e `CS diag`.
   - **Fase 2:** `pm4_sync_epoch` em `Liverpool` + `DrawPacket` + coalescência `WAW` Compute→Compute no mesmo epoch (`BB_COALESCE_CS_WAW`, padrão ON) → `waw_hits` **`13,97M → 183K`**, **`cs 0xf1cb5d6b` `4,011 → 0,718 ms/f` (`5,59×`)**, **`cs 0xf029ad32` `1,794 → 0,274–0,581 ms/f` (`4,4×–9,7×`/call)**.
   - **Fase 3 (Híbrido — padrão atual):** rastreamento exato em bytes em `Runtime::AccessBuffer` apenas para leituras de `Compute`, preservando arredondamento coarse de 4 KiB para leituras gráficas/não-compute (overrides via `BB_COARSE_READ_TRACKING=0/exact|1/all|hybrid`). No F3 exato: **`war_hits` `318,7/f → 10,4/f` (`30,7×` menos!)**, **`0x56d56244`/`0x2db78a93`/`0x7f8bb82b` com `0` WAR hits** (`0x56d56244` saiu do Top 12 GPU passes). No **Híbrido** (`Play_MLB17_UnlockFPS.bat`, `last_unlock_fps.log`): rebatida (sem walkup) **`56,3 → 59,6 FPS` (+3,3 FPS)**, slowest mediano **`28,3 → 23,0 ms` (−18,7%)**; arremesso (sem PiP/walkup) **`91,2 → 93,5 FPS`** (limpas mediana `97,3 FPS`, `12,7–15,5 ms`); gameplay geral (sem intro) **`71,43 / 62,00 → 74,09 / 70,85 FPS`**; `draw_pipe` (`35,12M` draws): `bb:DrawRec` **`16.075 → 15.277 ciclos/pkt` (−5,0%)** e `Stage A` **`9.986 → 9.289 ciclos/pkt` (−7,0%)**.
   - **Resultado consolidado P1 #7:** `vk_barrier_flushes` **`812,5/f → 143,6/f` (−82,3% / `5,66×`!)**, `dispatch` **`4,552 → 3,470 µs/pkt`**, `indirect` **`1,434 µs/pkt`**, `task` **`36,900 µs/pkt`**, `GPU 3D` **`58,35% → 39,26%`**, `gpu_exec` critical **`19,6% → 2,3%`**, `p50` **`17,07 ms`**, `vk_wait` **`0,419 → 0,255 ms/f` (−39,1%)**, `bb:DrawRec` kernel **`21,4% → 14,6%`**, `NtDelayExecution` (`ntdll.dll+0x166a74`) em `GpuCommandProcessor` **`63,6% → 52,1%`**.
8. **Acelerar `opt_unstructured` (`46%` da tradução) e reduzir permutações de shaders** (`ssa_rewrite_pass.cpp`, `vk_pipeline_cache.cpp`).
9. **Reduzir `RunEventWriteEos` host copy waits e tempo de kernel em `GpuCommandProcessor`/`bb:DrawRec` (`NtDelayExecution` + `VirtualQuery`/`VirtualProtect`) — *[100% CONCLUÍDO & VALIDADO (Iteração 8)]*:**
   - **Deferimento de `RunEventWriteEos` (`BB_DEFER_EOS_FENCES`, padrão ON; [liverpool.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/amdgpu/liverpool.cpp)):** espelha `RunEventWriteEop`, enfileirando a escrita do label via `SignalAfterHostCopies` sem bloquear `bb:DrawRec` (exceto `GdsStore`) → **`host_copy_waits = 0` em `597.283` EOS (`0,030 ms/f`, `0` hits críticos)**, pacote `task` **`36,90 → 3,676 µs/pkt` (`10,0×`!)**.
   - **Futex wait em `DrawPipe::Drain()` (`BB_DRAIN_FUTEX`, padrão ON; [vk_draw_pipe.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/renderer_vulkan/vk_draw_pipe.h), [vk_fault_service.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/renderer_vulkan/vk_fault_service.h), [liverpool.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/amdgpu/liverpool.h)):** substitui `std::this_thread::yield()` (`NtDelayExecution`) por `std::atomic<u32>::wait` com barreira Dekker e wakeup de Stage B / `RunPriority` / `SendFaultResolve` → **`GpuCommandProcessor` kernel `58,0% → 10,0%` (`404,4 → 27,4 ms/s`, `14,8×` menos!)**, **`NtDelayExecution` eliminado do Top 8**.
   - **Spin curto antes de `yield()` em [vk_scheduler.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp):** `128 × __builtin_ia32_pause()` em `WaitDeferredSignals()` e `WaitHostCopies()`.
   - **Tabela atômica `page_flags` (4 bits/página) + `SRWLOCK` striped (16 MiB) em [vmem.h](file:///d:/mlb17%20pc/src/hle/vmem.h) / [vmem.c](file:///d:/mlb17%20pc/src/hle/vmem.c):** `fault_gpu_wp_fast_skips = 719.944 / 720.387 (99,94%)`, `write_backing_fast_hits = 558.535 / 777.000 (71,9%)` → **`mem_write_backing` `23,9 → 3,81 µs/call` (`6,3×`!)**, **`mem_gpu_protect` `10,20 → 4,32 µs/call` (`2,36×`!)**, **`fault_calls` `54,5 → 31,0 µs/fault` (−43,1%)**, **`NtQueryVirtualMemory` eliminado do Top 8 de `bb:DrawRec` e `guest_main`**.
   - **Resultado consolidado Iteração 8 (`profile_session`, `418,2 s`, `20.515` frames):** **`avg_fps = 49,06 FPS` (recorde histórico!)**, `p95/p99/p99.9/max = 38,5 / 53,0 / 81,2 / 447,8 ms` (todos recordes!), `draw = 8,471 µs/pkt`, `BindBuffers = 2,047 µs/draw`, `dispatch = 3,461 µs/pkt`, `ClampRangeSize = 0,079 µs/disp`, `vk_wait = 0,140 ms/f`, `bb:DrawRec` kernel `7,3%`, `GPU 3D = 55,10%` (pico `81,88%`), `0` evictions, `0` anomalias.
   - **Benchmark real sem profiler (`Play_MLB17_UnlockFPS.bat`, `windows-prod` pós-P1 #9 + Híbrido, `521,6 s`):** rebatida **`67,6 FPS` mediana** (`+8,0 FPS` / `+13,4%` vs Híbrido), arremesso **`109,5 FPS` média / pico `122,6 FPS`** (`+16,0 FPS` / `+17,1%` vs Híbrido), walkups **`248,7–268,5 ms`** (`−32%` vs F1), `bb:DrawRec` **`−23,0%` ciclos/pkt**, `Stage A` **`−30,1%` ciclos/pkt**, `host_copy_waits = 0` (`80×` menos ms/s), `0` evictions.
10. **Substituir `HashRegisterPacket` serial por `XXH3_64bits` e otimizar `PostDraw` via `std::countr_zero` — *[CONCLUÍDO & VALIDADO]*:**
    - **[regs.h](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/amdgpu/regs.h) / [vk_rasterizer.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp):** `RegDirty` convertido para `std::array<u64, 26>` + `ForEachSet` (`std::countr_zero`) — `PostDraw` caiu de `9,0%` → **`0,6%`** (`628` amostras) em `shadPS4:GpuCommandProcessor`.
    - **[liverpool.cpp](file:///d:/mlb17%20pc/third_party/bbgpu_src/gpu/shadps4/video_core/amdgpu/liverpool.cpp):** `HashRegisterPacket` (`XXH3_64bits_withSeed` + inline 64-bit fold) **desapareceu** dos top hotspots em [profile_analysis.md](file:///d:/mlb17%20pc/mlb17_userdata/profile_session/profile_analysis.md).

### **P2 — Médio (Polimento, Limpeza e Telemetria)**

11. **Correções nos profilers e shutdown — *[CONCLUÍDO & VALIDADO]*:** `vk_pipeline_common.cpp` (`LDS`), `vk_swapchain.cpp` (`Destroy`), `mlb17_run.c` (`diag_flush_outputs`), `vmem.c` (`g_vmem_lock_contended`).
12. **Ajustar política de spin-wait (`BB_PIPE_SPIN_US`) em CPUs 6C/12T.**
13. **Eliminar spam de `SanitizeCopyLayers` em `vk_runtime.cpp:60`.**
14. **Vetorizar / simplificar `clamp_sample` e `hle_audio_convert_to_stereo_f32` (`src/hle/audio.c`).**
15. **Corrigir `HwStageName()` em `bbport_prof_export.cpp` — *[CONCLUÍDO]*.**
16. **Refatoração do backend `native` (`src/gpu/video_core.cpp`, se mantido como fallback).**
