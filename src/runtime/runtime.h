#ifndef MLB17_RUNTIME_H
#define MLB17_RUNTIME_H

#include "cpu/cpu_patch.h"
#include "cpu/red_zone.h"
#include "gpu/bbgpu_bridge.h"
#include "gpu/pm4.h"
#include "hle/gnm_driver.h"
#include "hle/vfs.h"
#include "hle/video_out.h"
#include "hle/vmem.h"
#include "loader/linker.h"
#include "loader/module_manager.h"
#include "loader/nid.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT_MAX_TRACKED_THREADS 64u

typedef struct RuntimeThreadSlot {
    uint64_t tid;
    void *os_handle;
    bool active;
} RuntimeThreadSlot;

typedef enum RuntimeBootStage {
    RUNTIME_STAGE_LINK_ONLY = 0,
    RUNTIME_STAGE_INIT_LIBC = 1,
    RUNTIME_STAGE_INIT_PRXS = 2,
    RUNTIME_STAGE_RUN_EBOOT = 3
} RuntimeBootStage;

typedef struct RuntimeConfig {
    const char *game_dir;
    const char *user_data_dir;
    const char *pm4_dump_path;
    size_t vmem_arena_bytes;
    uint64_t vmem_direct_bytes;
    uint32_t timeout_ms;
    bool patch_fs_to_gs;
    bool patch_sse4a;
    bool patch_red_zone;
    bool enable_veh;
    bool unlock_fps;
    RuntimeBootStage max_stage;
} RuntimeConfig;

typedef struct RuntimeStats {
    CpuFeatures cpu;
    LinkPlanResult link;
    CpuFsPatchStats fs_patch_total;
    CpuRedZoneStats red_zone_total;
    uint32_t gs_tcb_off;
    uint32_t gs_canary_off;
    bool gs_fast_path_verified;
    _Atomic uint64_t veh_fs_emulated;
    _Atomic uint64_t veh_sse4a_emulated;
    _Atomic uint64_t veh_vmem_faults;
    _Atomic uint64_t veh_gpu_faults;
    _Atomic uint64_t veh_bss_faults;
    _Atomic uint64_t veh_unhandled_faults;
    bool libc_initialized;
    bool fios2_initialized;
    bool ffmpeg_initialized;
    bool eboot_entered;
    bool eboot_fps_unlocked;
    bool eboot_onramp_fade_patched;
    uint32_t eboot_fade_hooks_patched;
    bool eboot_game_app_fade_gate_patched;
    uint32_t eboot_neo_display_height;
} RuntimeStats;

typedef void (*RuntimeWatchdogCallback)(void *udata, FILE *fp);

typedef struct RuntimeContext {
    RuntimeConfig config;
    RuntimeStats stats;

    NidRegistry registry;
    ModuleManager modmgr;
    VmemManager vmem;
    VfsContext vfs;
    VideoOutState video_out;
    Pm4Processor pm4;
    GnmDriverState gnm;

    CpuPatchStats sse4a_patches[MLB17_MAX_MODULES];
    CpuRedZone red_zone;

    uint64_t main_tls_filesz;
    uint64_t main_tls_memsz;
    uint64_t main_tls_align;
    const uint8_t *main_tls_init_data;

    uint32_t tls_tcb_slot;
    uint32_t tls_canary_slot;
    bool tls_slots_valid;
    void *veh_handle;

    PlatMutex threads_lock;
    RuntimeThreadSlot threads[RT_MAX_TRACKED_THREADS];
    bool threads_lock_init;

    FILE *pm4_dump_fp;
    PlatMutex pm4_dump_lock;
    bool pm4_dump_lock_init;
    _Atomic uint32_t pm4_anomaly_count;

    RuntimeWatchdogCallback watchdog_cb;
    void *watchdog_cb_udata;

    BbGpuBridge *bbgpu;

    bool modules_prepared;
    bool initialized;
} RuntimeContext;

void runtime_config_default(RuntimeConfig *cfg);

bool runtime_init(RuntimeContext *ctx, const RuntimeConfig *cfg);
bool runtime_prepare_modules(RuntimeContext *ctx);
int runtime_execute_stages(RuntimeContext *ctx, RuntimeBootStage max_stage);
void runtime_destroy(RuntimeContext *ctx);

void runtime_init_current_thread_tcb(void);
void runtime_teardown_current_thread_tcb(void);
void *runtime_current_tcb(void);
uint64_t runtime_current_canary(void);

void runtime_format_addr(const RuntimeContext *ctx, uint64_t addr, char *out, size_t cap);
void runtime_dump_live_threads(RuntimeContext *ctx, FILE *fp);
void runtime_set_watchdog_callback(RuntimeContext *ctx, RuntimeWatchdogCallback fn, void *udata);
void runtime_attach_bbgpu(RuntimeContext *ctx, BbGpuBridge *br);
bool runtime_is_guest_mapped(void *ctx, uintptr_t guest_addr, uint64_t size);
bool runtime_fps_pacer_caller_is_gameplay(uint64_t caller_rva);
bool runtime_patch_eboot_fps_pacer(uint8_t *seg_data, uint64_t seg_vaddr,
                                   uint64_t seg_filesz, uint64_t eboot_base);
bool runtime_patch_eboot_neo_display_height(uint8_t *seg_data, uint64_t seg_vaddr,
                                            uint64_t seg_filesz, uint32_t target_height);
bool runtime_clear_stuck_black_fade(uint8_t *fade_struct);
bool runtime_sanitize_gameplay_black_fade(uint8_t *fade_struct, const char *phase, bool should_log);
bool runtime_gameplay_fade_should_rescue(size_t gs_idx, uint64_t *stuck_since_ns, uint64_t now_ns);
bool runtime_patch_eboot_options_on_ramp_fade(uint8_t *relro_data, uint64_t seg_vaddr,
                                              uint64_t seg_filesz, uint64_t eboot_base);
uint32_t runtime_patch_eboot_global_fade_fixes(uint8_t *relro_data, uint64_t seg_vaddr,
                                               uint64_t seg_filesz, uint64_t eboot_base);
uint8_t runtime_eval_game_app_fade_gate(uint32_t *pending_req_ptr, uint8_t is_busy,
                                        uint8_t *fade_struct, uint64_t eboot_base,
                                        const void *game_app);
bool runtime_patch_eboot_game_app_fade_gate(uint8_t *seg_data, uint64_t seg_vaddr,
                                            uint64_t seg_filesz, uint64_t eboot_base);
PS4_ABI void runtime_unresolved_import_trap(void);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_RUNTIME_H */
