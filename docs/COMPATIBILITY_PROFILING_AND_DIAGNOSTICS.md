# Infraestrutura de Compatibility Profiling & Diagnostics — MLB The Show 17 (PS4 → PC/Vulkan)

Este documento descreve a infraestrutura completa de profiling, telemetria e diagnóstico de compatibilidade implementada no port de **MLB The Show 17 (`CUSA06387`)**, bem como a análise de causa raiz baseada em evidências mensuráveis coletadas em execução real e nos dumps existentes (`last_exit_snapshot.txt` e `pm4_anomaly_dump.txt`).

> [!IMPORTANT]
> **Filosofia de implementação:** zero otimizações prematuras e zero alterações especulativas no comportamento de renderização, agendamento de threads ou semântica HLE. Toda a instrumentação é estritamente observacional.

---

## 1. Auditoria da Arquitetura Existente

| Camada | Arquivos Principais | Achados Estruturais Relevantes |
| --- | --- | --- |
| **Core / Platform** | [platform.h](file:///d:/mlb17%20pc/src/core/platform.h), [platform_win.c](file:///d:/mlb17%20pc/src/core/platform_win.c), [platform_posix.c](file:///d:/mlb17%20pc/src/core/platform_posix.c), [profiler.h](file:///d:/mlb17%20pc/src/core/profiler.h), [profiler.c](file:///d:/mlb17%20pc/src/core/profiler.c) | O profiler anterior possuía apenas ring buffers de tempo de frame e contadores globais básicos sem detalhamento por thread, sync, API, render target, I/O ou timing. Faltavam primitivas OS para `GetThreadTimes`, CPU core atual e afinidade. |
| **Loader / Linker** | [nid.h](file:///d:/mlb17%20pc/src/loader/nid.h), [nid.c](file:///d:/mlb17%20pc/src/loader/nid.c), [linker.c](file:///d:/mlb17%20pc/src/loader/linker.c) | Resolução estrita de NIDs (sem stubs automáticos) para `libc.prx`, `libSceFios2.prx`, `ffmpeg.prx` e `eboot.bin` (59.384 relocações aplicadas, 0 não resolvidas no boot). Não distinguia APIs `IMPLEMENTED`, `PARTIAL` e `STUB`. |
| **Runtime / VEH** | [runtime.h](file:///d:/mlb17%20pc/src/runtime/runtime.h), [runtime.c](file:///d:/mlb17%20pc/src/runtime/runtime.c) | Fast-path GS TLS verificado (`tcb=gs:[0x14d8]`, `canary=gs:[0x14e0]`), demand-paging via VEH (`vmem` e `bss`), snapshots de threads vivas e dump de anomalias PM4 (`pm4_anomaly_dump.txt`). |
| **HLE Kernel / Sync / I/O** | [thread.c](file:///d:/mlb17%20pc/src/hle/thread.c), [sync.c](file:///d:/mlb17%20pc/src/hle/sync.c), [libkernel_ext.c](file:///d:/mlb17%20pc/src/hle/libkernel_ext.c), [vmem.c](file:///d:/mlb17%20pc/src/hle/vmem.c), [vfs.c](file:///d:/mlb17%20pc/src/hle/vfs.c), [ajm.c](file:///d:/mlb17%20pc/src/hle/ajm.c), [imagedec.c](file:///d:/mlb17%20pc/src/hle/imagedec.c) | `Sleep()` no Windows sem `timeBeginPeriod(1)`. `scePthreadSetaffinity` retorna `ORBIS_OK` sem aplicar afinidade. `sceAjmBatchStartBuffer` é parcial (não decodifica áudio comprimido). `scePngDecDecode` / `sceJpegDecDecode` retornam `ENOSYS`. |
| **GNM / VideoOut / PM4** | [gnm_driver.c](file:///d:/mlb17%20pc/src/hle/gnm_driver.c), [video_out.c](file:///d:/mlb17%20pc/src/hle/video_out.c), [pm4.h](file:///d:/mlb17%20pc/src/gpu/pm4.h), [pm4.c](file:///d:/mlb17%20pc/src/gpu/pm4.c) | `Pm4DrawInfo` decodifica apenas `CB_COLOR0` e `CB_COLOR1` (MRT `CB2..CB7` invisível ao backend). `IT_DMA_DATA` ignora qualquer destino diferente de `0x3022c` (prefetch de shader). `sceGnmMapComputeQueue` / `DingDong` não disparam processamento de fila assíncrona. |
| **GPU / Vulkan / GCN** | [vk_context.c](file:///d:/mlb17%20pc/src/gpu/vk_context.c), [video_core.cpp](file:///d:/mlb17%20pc/src/gpu/video_core.cpp), [gcn_recompiler.cpp](file:///d:/mlb17%20pc/src/gpu/gcn_recompiler.cpp), [vma_allocator.cpp](file:///d:/mlb17%20pc/src/gpu/vma_allocator.cpp) | Sem Validation Layers, sem `VK_EXT_debug_utils`, sem RenderDoc bridge, e sem timestamps GPU no `frame_cmd`. Em `video_core.cpp`: `vc_on_dispatch` descarta todo compute dispatch exceto fast-clears (`gx=48` ou `gx=384`); `vc_on_draw` executa 1 `vkCmdBeginRendering`/`vkCmdEndRendering` + barrier de hazard + 24 descriptor updates por draw call; `upload_cpu_texture` apenas faz detile para `tiling == 0x0D`. |

---

## 2. Infraestrutura Implementada

### 2.1 Novos Arquivos e Pontes
- **Engine central de diagnóstico (10 subsistemas):** [diag.h](file:///d:/mlb17%20pc/src/core/diag.h), [diag.c](file:///d:/mlb17%20pc/src/core/diag.c)
  - Lock interno de SO não-instrumentado (`CRITICAL_SECTION` / `pthread_mutex_t`) para impedir recursão com `plat_mutex_*` / `sync.c`.
  - Slots `_Thread_local` para rastreamento O(1) de threads e eventos lock-free no VEH (apenas `atomic_fetch_add` relaxed).
  - Compatível com C11 e C++20 (zero `_Atomic` exposto em `diag.h`).
- **Tracy Profiler Bridge:** [tracy_bridge.h](file:///d:/mlb17%20pc/src/core/tracy_bridge.h), [tracy_bridge.cpp](file:///d:/mlb17%20pc/src/core/tracy_bridge.cpp)
  - Controlado por `-DMLB17_ENABLE_TRACY=ON` e `-DMLB17_TRACY_DIR=<path>` no [CMakeLists.txt](file:///d:/mlb17%20pc/CMakeLists.txt). Quando ausente, compila como stubs/no-ops inline de custo zero.
- **RenderDoc Bridge:** [renderdoc_bridge.h](file:///d:/mlb17%20pc/src/gpu/renderdoc_bridge.h), [renderdoc_bridge.c](file:///d:/mlb17%20pc/src/gpu/renderdoc_bridge.c)
  - Detecta `renderdoc.dll` / `librenderdoc.so` em runtime via `RENDERDOC_GetAPI` (`1.6.0` com fallback até `1.1.2`).
  - Header detectado automaticamente em `C:/Program Files/RenderDoc/renderdoc_app.h` (com fallback de structs ABI-compatíveis se ausente).
- **Vulkan Validation Layers & Debug Utils:** [vk_context.h](file:///d:/mlb17%20pc/src/gpu/vk_context.h), [vk_context.c](file:///d:/mlb17%20pc/src/gpu/vk_context.c)
  - `vk_ctx_init_ex()` com `VK_LAYER_KHRONOS_validation`, `VK_EXT_debug_utils`, `VkDebugUtilsMessengerEXT`, `vkCmdBeginDebugUtilsLabelEXT`, `vkCmdEndDebugUtilsLabelEXT`, `vkSetDebugUtilsObjectNameEXT` e `query_pool` expandido para 256 timestamps (guardado por `queue_timestamp_valid_bits > 0`).
  - Mensagens de validação são roteadas para `diag_gpu_record_vk_validation()` e capturadas automaticamente em `diag_anomalies.log`.
- **Teste automatizado dedicado:** [test_compat_diag.c](file:///d:/mlb17%20pc/tests/test_compat_diag.c) (`compat_diag`, 17º teste no CTest).

### 2.2 Os 10 Subsistemas Implementados
1. **Frame Profiler:** wall frame time, CPU active, CPU wait, GPU time (via Vulkan timestamp queries reais no `frame_cmd`), P50/P95/P99/P99.9/Max/Mean, stutter detection e histograma de estágio crítico (`pm4_parse`, `draw_encode`, `shader_compile`, `pipeline_create`, `tex_upload`, `buf_upload`, `desc_update`, `vk_submit_wait`, `vk_present`, `vfs_io`, `sync_wait`, `gpu_active`).
2. **Thread Profiler:** registro automático das threads guest e host com `os_tid`, nome real, `kind`, ponto de entrada (`eboot+0x...` / `libSceFios2+0x...`), core atual, prioridade, afinidade solicitada, tempo OS (`user`/`kernel` via `GetThreadTimes`), tempos de espera separados (`sync`, `gpu`, `io`, `sleep`), bloqueios, yields e paralelismo médio (`parallel_cpu_cores_avg`).
3. **Synchronization Tracker:** mutex, condvar, rwlock, semáforo, equeue, event flag, GPU fence e PM4 EOP — contagens de aquisições, contenção, waits, timeouts, sinais, espera total/máxima, detecção de espera longa (`> 2000 ms`) e detecção de ciclos de deadlock (até 16 saltos em modo `FULL`).
4. **API Compatibility Tracker:** registro automático de todas as APIs HLE via `nid_registry_register` com status (`IMPLEMENTED`, `PARTIAL`, `STUB`, `MISSING`), NID, módulo, biblioteca, callers reais (`__builtin_return_address(0)` formatado para módulo+offset), valor de retorno e contagem de erros.
5. **GPU Profiler:** render passes, draws executados vs pulados por motivo específico, compute dispatches (`total`, `fast_clear`, `IGNORED`), submits GNM/DCBs, submits/fence waits/waitIdles Vulkan, presents (`rt`/`fallback`/`swapchain_recreate`), barreiras por tipo, histograma completo de opcodes PM4 (`0x00..0xFF`), marcadores GNM e resumo de validação Vulkan.
6. **Shader / Pipeline Tracker:** compilações VS/PS/CS/GS (`ok`/`fail`/`fallback`), cache hit/miss, recompilações (múltiplos hashes para o mesmo `code_addr`), tempos de compilação e tabela única de instruções GCN não suportadas (`stage`, `fmt`, `opcode`, `count`, `first_shader_hash`).
7. **Render Target & State Inspector:** inventário de CB/DB (dimensões, pitch, `VkFormat`, `dfmt`/`nfmt`/`tile_mode`, layout, transições, draws/clears/resolves/sampled/presented), uso de MRT (`CB0..CB7` e `cb_target_mask`), anomalias de viewport/scissor (`invalid_vp`, `neg_vp_h`, `zero_sc`, `clamped_sc`), validação/rejeição de `T#` e histograma de tiling de texturas + tempo de detile.
8. **Memory / Resource Tracker:** VMem guest (`direct_alloc`, `flex`, `pool`, `unmap`, `mprotect`), eventos VEH lock-free (`vmem`, `bss`, `fs`, `sse4a`, `unhandled`, `invalid_range`), VMA host (`buf`/`img` live e peak, budget), buffer cache (`hit`/`miss`/`subslice`/`evict`), ring peak/flush e descritores (`sets_alloc`, `updates`, `resets`, `dummy_ssbo`, `dummy_tex`).
9. **Transfer / I/O Profiler:** uploads (`buf`/`ring`/`tex`), readbacks, PM4 `IT_DMA_DATA` (`shader_prefetch` vs `general_ignored`), VFS (`open`/`close`/`read`/`pread`/`write`/`stat` com hot files e erros), AJM e ImageDec.
10. **Timing Profiler:** consultas a clocks (`tsc`, `proc_time`, `clock_gettime`, `gettimeofday`, frequência TSC), medição de overshoot de `Sleep()` (`req` vs `actual`, `max_over`, `gt5ms`), `flip_rate`, `present_mode`, frames perdidos (>16 ms / >33 ms) e jitter médio.

---

## 3. Como Usar (Modos, Flags CLI, Env Vars e Integrações)

### 3.1 Modos de Operação
- `OFF`: flag inline `g_diag_mode_fast == 0`, custo mínimo.
- `LIGHT`: contadores atômicos, tempos de frame/GPU, threads, APIs e anomalias sem ring de trace completo.
- `FULL`: tudo do `LIGHT` + detecção ativa de deadlock em lock contendido + ring de até 65.536 eventos exportado para `diag_trace.json` (formato Chrome Trace / Perfetto).

### 3.2 Flags CLI adicionadas ao [mlb17_run.c](file:///d:/mlb17%20pc/tools/mlb17_run.c)
```text
--profile off|light|full      Define o modo de diagnóstico (env: MLB17_PROFILE_MODE)
--diag-dir <dir>              Diretório de saída (padrão: <user-dir>/diag)
--trace-out <path.json>       Caminho customizado para o trace Chrome/Perfetto
--diag-interval-ms <ms>       Flush periódico opcional dos relatórios
--vk-validation               Ativa VK_LAYER_KHRONOS_validation + VK_EXT_debug_utils (env: MLB17_VK_VALIDATION=1)
--no-vk-validation            Desativa explicitamente validation layers
--vk-gpu-validation           Ativa GPU-Assisted Validation + Best Practices
--rdoc-capture-frame <N>      Dispara captura RenderDoc automática no flip N
--rdoc-capture-count <K>      Número de frames consecutivos na captura RenderDoc
```
- **RenderDoc interativo:** inicie `mlb17-run.exe` pelo RenderDoc (`qrenderdoc.exe`) e pressione **F12** durante a execução para capturar o próximo frame.
- **Tracy Profiler:** coloque os fontes do Tracy em `third_party/tracy` e configure com `-DMLB17_ENABLE_TRACY=ON`.

### 3.3 Arquivos Gerados
Em `<diag-dir>` (ao encerrar, fechar janela, watchdog ou intervalo periódico):
- `diag_report.txt` — relatório legível com os 10 subsistemas + resumo de anomalias.
- `diag_report.json` — relatório estruturado JSON para automação/comparação.
- `diag_trace.json` — timeline exportável (Chrome `chrome://tracing` ou [ui.perfetto.dev](https://ui.perfetto.dev)), somente no modo `FULL`.
- `diag_anomalies.log` — log cronológico com rate-limiting por tipo de anomalia.

---

## 4. Verificação, Testes e Overhead Medido

- **Build `windows-diag` (Clang RelWithDebInfo, `MLB17_ENABLE_DIAGNOSTICS=ON`):** compilado sem erros e **0 warnings** no código do projeto. **17/17 testes CTest aprovados.**
- **Build `windows-prod` (Clang Release, `MLB17_ENABLE_DIAGNOSTICS=OFF`):** compilado sem erros. **17/17 testes CTest aprovados.**
- **Overhead medido no micro-benchmark de `test_compat_diag` (100.000 chamadas de `diag_gpu_record_pm4_opcode`):**
  - `OFF`: **0,156 ms** (~1,56 ns/chamada)
  - `LIGHT`: **0,172 ms** (~1,72 ns/chamada) — overhead incremental de apenas **~0,16 ns/chamada**.
- **Captura real executada (20s em `D:\mlb17\CUSA06387`, GPU AMD Radeon RX 6650 XT, `--profile full --vk-validation`):**
  - Gerou [diag_report.txt](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_report.txt), [diag_report.json](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_report.json) (JSON válido), [diag_trace.json](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_trace.json) (**12.740 eventos** válidos) e [diag_anomalies.log](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_anomalies.log).
  - **Zero** erros de validação Vulkan oriundos do nosso renderer nos 655 frames da captura (o único `ERROR` e os 3 `WARNING` foram mensagens do loader de overlays de terceiros: `EOSOverlayVkLayer-Win64.json` ausente e nomenclatura de `GalaxyOverlayVkLayer`).

> [!NOTE]
> No `diag_report.txt`, `sync_wait total=128724.677 ms` representa a **soma cumulativa entre todas as 42 threads em paralelo** (não tempo de parede de uma única thread). De forma análoga, `budget=0.0/0.0 MiB` em modo `--gpu` headless ocorre porque `diag_mem_update_vma_budget()` é atualizado dentro de `vc_present_guest_buffer()` (modo windowed).

---

## 5. Mapa Real de Threads do MLB The Show 17 (42 threads descobertas)

Medido na captura `FULL` de 21,535 s (`HostCPUs=12`, `parallel_cpu_cores_avg=0.22`):

| Grupo | Threads Reais | Entry Point | CPU Ativa | Espera Principal | Observação |
| --- | --- | --- | --- | --- | --- |
| **Principal** | `guest_main` (`T21112`) | `0x0` (eboot) | 2.578,1 ms | `sleep=17.803,2 ms`, `sync=1.011,3 ms` | Thread que processa submissões PM4 e lógica principal; `aff=0x3f`, `prio=697`. |
| **Display / GPU** | `Display Engine` (`T26300`) | `eboot+0x52a460` | 62,5 ms | `sleep=7.359,2 ms`, `sync=121,4 ms` | Ritmo de apresentação/display. |
| **Display / GPU** | `flipDisplay` (`T28016`) | `eboot+0x53ebf0` | 15,6 ms | `equeue=20.107,1 ms` (1.288 blocks) | Aguarda eventos `VideoOut` flip. |
| **Display / GPU** | `kickCompletion` (`T10824`) | `eboot+0x52e440` | 93,8 ms | `equeue=19.645,0 ms`, `gpu=396,3 ms` | Aguarda conclusão EOP do `GnmDriver` (1.929 blocks). |
| **Streaming I/O** | `SceFiosCallback` + 6× `SceFiosIO` | `libSceFios2+0x3a8e0` | 124,9 ms (soma) | `cond=4.420,6 ms` | Pool de I/O assíncrono do FIOS2. |
| **Streaming / Jobs** | 5× `MainMultiTask` | `eboot+0x1403c70` | 0,0 ms (FMV) | `WAIT_SEMA` | Workers de simulação/render (ativos na partida). |
| **Streaming / Jobs** | 4× `DataStream Process`, 2× `Big DataStream`, 1× `DataStream Callback` | `eboot+0x13fa100` / `0x13fa540` | 0,0 ms (FMV) | `WAIT_SEMA` | Streaming de assets de estádio/jogadores. |
| **Física / Animação** | `Kinematics PPU` + 5× `Kinematics Jobs` | `eboot+0xf728a0` / `0xf72c90` | 0,0 ms (FMV) | `WAIT_COND` / `WAIT_SEMA` | Workers de cinemática (6 threads). |
| **Vídeo (Bink)** | `BinkAsy4`, `BinkAsy2`, `Bink Snd`, `Bink IO` | `eboot+0xbfeb0` | 1.312,5 ms (soma) | `cond=63.595,0 ms` | Decodificação de FMV (`aff=0x10` / `0x4`). |
| **Áudio / BRB** | `brbDriver`, `brbClient`, `snd_stream_parsing`, `snd_stream_reader`, `mp3_ext_waveform`, `RADSS` | `eboot+0xf7290` / `0xf7be0` / `0x97a10` / `0x98040` / `0x83ad0` / `0x9e2b0` | 468,7 ms (soma) | `sleep=59.438,4 ms`, `equeue=19.822,9 ms` | Subsistema de áudio e streaming de som. |
| **Online (Offline)** | `olNetworkSync`, `olHardwareSync`, `olWebApiSync` | `eboot+0x10fcb50` | 0,0 ms | `sleep=59.897,0 ms` | Acordam periodicamente (~50 ms com overshoot para ~62 ms). |

*(No snapshot em partida [last_exit_snapshot.txt](file:///d:/mlb17%20pc/mlb17_userdata/last_exit_snapshot.txt), 45 threads estavam ativas.)*

---

## 6. Análise de Causa Raiz (Evidências Mensuráveis)

### 6.1 Tela 3D Preta (HUDs e Logos Visíveis)

1. **CRÍTICO — Compute dispatches descartados silenciosamente em partida:**
   - **Evidência ([last_exit_snapshot.txt](file:///d:/mlb17%20pc/mlb17_userdata/last_exit_snapshot.txt)):** `PM4 Stats: dispatches=1038889`, `VideoCore: clears=3317`, **`disp=0`**.
   - **Causa:** `vc_on_dispatch()` em [video_core.cpp](file:///d:/mlb17%20pc/src/gpu/video_core.cpp) só trata fast-clears 1D (`group_x == 48 || 384`, `group_y == 1`, `group_z == 1`). Mais de **1.035.572 compute dispatches** (99,7%) foram ignorados silenciosamente na partida — afetando culling, iluminação tiled/clustered, skinning, pós-processamento ou geração de buffers de cena 3D. HUDs e logos 2D não dependem desses dispatches.
2. **CRÍTICO — MRT (`CB_COLOR1..CB_COLOR7`) não renderizado:**
   - **Evidência ([diag_report.txt](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_report.txt)):** `MRT draws (CB1..7 enabled)=654` (já no boot/FMV por causa do `CB_RESOLVE`), e `pm4.c`/`video_core.cpp` apenas vinculam `CB_COLOR0` como único `colorAttachment` em `vkCmdBeginRendering`. Na cena 3D (deferred/G-buffer), saídas para `MRT1..7` são perdidas.
3. **ALTO — Anomalias / dessincronização no stream PM4 em partida:**
   - **Evidência ([pm4_anomaly_dump.txt](file:///d:/mlb17%20pc/mlb17_userdata/pm4_anomaly_dump.txt)):**
     - `ANOMALY #0`: `TYPE0_NONZERO pos=409/21283 hdr=0x00000010 submit=4186` — logo antes (`@00403`), há `c0042700` (`DRAW_INDEX_2`, 5 dwords) cujo corpo contém `c0047600` (`SET_SH_REG`), evidenciando corrupção/sobrescrita ou tamanho de pacote incorreto no DCB.
     - `ANOMALY #1/#2`: `ZERO_PAD` e `TYPE0_NONZERO` em `pos=227..228/22695`.
     - `ANOMALY #3..#7`: `UNKNOWN_OP` para `c0021102` / `c0021100` (`IT_SET_BASE`, `0x11`) e `c0004200` (`IT_CLEAR_STATE`, `0x42`) — registrados em dump anterior ao suporte atual.
4. **MÉDIO — `DRAW_INDEX_INDIRECT` e `sceGnmDingDong` (compute queues) incompletos:**
   - `gnm_driver.c` aceita `mapComputeQueue` e `dingDong`, mas nunca processa comandos da fila assíncrona (`CQ[0]` mapeada em [last_exit_snapshot.txt](file:///d:/mlb17%20pc/mlb17_userdata/last_exit_snapshot.txt) com `ding_dongs=0`).
   - `draws_skipped=33919` em partida (2,3% dos draws) — agora classificáveis individualmente por motivo via `DIAG_DRAW_SKIP_*` no próximo capture em partida.
5. **VERIFICADO (NÃO é causa no boot/FMV):**
   - `Unsupported GCN ops: none` e `sh_fb=0` tanto na captura de 20s quanto em partida (`sh_ok=273 sh_fb=0`).
   - `Tex tiling: mode0x08=1038 mode0x0d=2` na captura de 20s; `T# rejected=0` (nenhuma textura rejeitada no boot/FMV).
   - `VkValidation`: zero erros do renderer em 655 frames.

### 6.2 Baixo FPS (1–3 FPS / ~136 ms em partida, GPU 11%, CPU 32%)

1. **ALTO — 1 Render Pass + 1 barrier de self-hazard por draw call:**
   - **Evidência ([diag_report.txt](file:///d:/mlb17%20pc/mlb17_userdata/diag_capture/diag_report.txt)):** `RenderPasses=1529`, `DrawsExecuted=2183` (654 eram resolves), **`color_self_hazard=1525`**, exatamente **1 `vkCmdBeginRendering`/`vkCmdEndRendering` + 1 barrier completa por draw**! Em partida (`draws=1.435.352`), isso implica ~1,43 milhão de transições de render pass e barreiras de hazard acumuladas.
2. **ALTO — 24 descriptor updates por draw + alto uso de dummy bindings:**
   - **Evidência:** `sets_alloc=1529`, `updates=36696` (**24 updates por draw exatos**), `dummy_ssbo=20903` (**57%**), `dummy_tex=9895` (**81%**).
3. **ALTO — Overshoot severo de `Sleep()` no Windows (granularidade de ~15,6 ms):**
   - **Evidência:** `Sleeps: calls=5604 req=90249.55ms actual=144497.74ms overshoot=54248.19ms max_over=63.20ms gt5ms=5088` (**90,8% das chamadas de sleep ultrapassam em >5 ms o tempo pedido!**). Mesmo `req=14.88 ms` dormiu `24.64 ms` (+66%). `T21112 guest_main` dormiu 17,8 s de 21,5 s totais.
4. **MÉDIO — Sincronização CPU↔GPU síncrona e fila única:**
   - **Evidência:** `VkQueue: submits=654 fence_waits=654 (396.32ms)` mesmo com `GPU ms P50=0.205 ms`! Em partida: `flushes=5168` e `flips=3553` com `vkWaitForFences(..., UINT64_MAX)` em cada flush e em cada `vkQueuePresentKHR` (`VK_PRESENT_MODE_FIFO_KHR`).
5. **MÉDIO — Uploads de textura e hashing/sub-slice de CPU:**
   - **Evidência:** `tex_upload: count=1040 bytes=990.67MiB time=336.40ms` apenas em 21,5 s de boot/FMV. Em partida: `buf_hit=10266758`, `buf_sub=4803294`, `ind_tex=5392983`.
6. **BAIXO/MÉDIO — Faults VEH de demand-paging e I/O:**
   - `VEH: vmem=7138 bss=158` no boot (e `vmem=63580 bss=1417` até a partida).
   - `VFS: preads=2481 (228.8 MiB, 952.9 ms)` no boot (`preads=15471, 3.45 GiB` até a partida).

---

## 7. Próximos Passos Recomendados (Após Captura In-Match em Modo FULL)

1. Rodar `mlb17-run.exe --window --profile full --diag-dir mlb17_userdata/diag_match` até entrar na partida para capturar:
   - Motivo exato dos `33.919` `draws_skipped`.
   - Histograma real de `MRT` (`CB1..CB7`), `tex_tiling_hist` (confirmar se a partida usa macro-tiling 2D diferente de `0x08`/`0x0D`) e `unsupported_ops` GCN em partida.
   - Contagem real de `dma_general_ignored` e `pm4_dispatches_ignored` + captura RenderDoc (`F12`) do frame 3D preto.
2. Investigar a corrupção PM4 (`ANOMALY #0`) em `submit=4186` (`DRAW_INDEX_2` sobrescrito / race condition em command buffer).
3. Implementar suporte a compute dispatches reais no `VideoCore` e MRT (`CB0..CB7`) antes de otimizações de render pass/barrier batching e timer resolution (`timeBeginPeriod(1)`).
