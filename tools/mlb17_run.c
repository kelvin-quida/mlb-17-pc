#include "core/log.h"
#include "gpu/vk_context.h"
#include "runtime/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse_stage(const char *s, RuntimeBootStage *out) {
    if (strcmp(s, "link") == 0)  { *out = RUNTIME_STAGE_LINK_ONLY; return true; }
    if (strcmp(s, "libc") == 0)  { *out = RUNTIME_STAGE_INIT_LIBC; return true; }
    if (strcmp(s, "prx") == 0)   { *out = RUNTIME_STAGE_INIT_PRXS; return true; }
    if (strcmp(s, "eboot") == 0) { *out = RUNTIME_STAGE_RUN_EBOOT; return true; }
    return false;
}

static bool parse_log_level(const char *s, LogLevel *out) {
    if (strcmp(s, "debug") == 0) { *out = LOG_DEBUG; return true; }
    if (strcmp(s, "info") == 0)  { *out = LOG_INFO;  return true; }
    if (strcmp(s, "warn") == 0)  { *out = LOG_WARN;  return true; }
    if (strcmp(s, "error") == 0) { *out = LOG_ERROR; return true; }
    return false;
}

static void on_video_out_flip(void *udata,
                              int32_t handle,
                              int32_t buffer_idx,
                              const VideoOutBufferSlot *slot,
                              int64_t flip_arg) {
    (void)handle; (void)buffer_idx; (void)flip_arg;
    VkContext *vk = (VkContext *)udata;
    if (!vk || !vk->initialized || vk->headless) return;
    if (!vk_ctx_poll_events(vk)) {
        _Exit(0);
    }
    if (slot) {
        (void)vk_ctx_present_rgba8(vk, slot->left_addr,
                                   slot->attr.width, slot->attr.height,
                                   slot->attr.pitch_in_pixel);
    } else {
        (void)vk_ctx_present_rgba8(vk, NULL, 0, 0, 0);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "Usage: %s <ps4_game_dir> [--user-dir <dir>] "
                "[--stage link|libc|prx|eboot] [--log debug|info|warn|error] "
                "[--timeout-ms <ms>] [--dump-pm4 <path>] [--window] [--no-fs-patch]\n",
                argc > 0 ? argv[0] : "mlb17-run");
        return 2;
    }

    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.game_dir = argv[1];
    cfg.user_data_dir = "mlb17_userdata";
    LogLevel log_level = LOG_INFO;
    bool use_window = false;

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--user-dir") == 0 && i + 1 < argc) {
            cfg.user_data_dir = argv[++i];
        } else if (strcmp(argv[i], "--stage") == 0 && i + 1 < argc) {
            if (!parse_stage(argv[++i], &cfg.max_stage)) {
                fprintf(stderr, "Invalid --stage value: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            if (!parse_log_level(argv[++i], &log_level)) {
                fprintf(stderr, "Invalid --log value: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            cfg.timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--dump-pm4") == 0 && i + 1 < argc) {
            cfg.pm4_dump_path = argv[++i];
        } else if (strcmp(argv[i], "--window") == 0) {
            use_window = true;
        } else if (strcmp(argv[i], "--no-fs-patch") == 0) {
            cfg.patch_fs_to_gs = false;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    log_init(log_level, false);

    VkContext vk;
    memset(&vk, 0, sizeof(vk));
    if (use_window) {
        if (!vk_ctx_init(&vk, false, "MLB The Show 17 (compat)", 1280, 720)) {
            fprintf(stderr, "vk_ctx_init (windowed) failed\n");
            return 1;
        }
    }

    RuntimeContext rt;
    if (!runtime_init(&rt, &cfg)) {
        fprintf(stderr, "runtime_init failed\n");
        if (use_window) vk_ctx_destroy(&vk);
        return 1;
    }

    if (use_window) {
        hle_video_out_set_flip_callback(&rt.video_out, on_video_out_flip, &vk);
        (void)vk_ctx_present_rgba8(&vk, NULL, 0, 0, 0);
    }

    printf("=== MLB17 RUNTIME RUNNER ===\n");
    printf("CPU        : %s sse4a=%d avx2=%d bmi1=%d movbe=%d popcnt=%d lzcnt=%d\n",
           rt.stats.cpu.vendor,
           rt.stats.cpu.sse4a ? 1 : 0,
           rt.stats.cpu.avx2 ? 1 : 0,
           rt.stats.cpu.bmi1 ? 1 : 0,
           rt.stats.cpu.movbe ? 1 : 0,
           rt.stats.cpu.popcnt ? 1 : 0,
           rt.stats.cpu.lzcnt ? 1 : 0);
    printf("GS TLS     : verified=%d tcb=gs:[0x%x] canary=gs:[0x%x] patch_fs=%d\n",
           rt.stats.gs_fast_path_verified ? 1 : 0,
           rt.stats.gs_tcb_off,
           rt.stats.gs_canary_off,
           cfg.patch_fs_to_gs ? 1 : 0);
    printf("VFS        : /app0=%s (RO), user_dir=%s (RW)\n",
           cfg.game_dir, cfg.user_data_dir);

    if (!runtime_prepare_modules(&rt)) {
        fprintf(stderr, "runtime_prepare_modules failed\n");
        runtime_destroy(&rt);
        if (use_window) vk_ctx_destroy(&vk);
        return 1;
    }

    printf("Modules    : linked=%zu/4 relocs=%zu/%zu unres=%zu\n",
           rt.stats.link.modules_linked,
           rt.stats.link.totals.applied,
           rt.stats.link.totals.total,
           rt.stats.link.totals.unresolved_count);
    printf("FS->GS     : tcb_sites=%zu canary_sites=%zu other_fs=%zu\n",
           rt.stats.fs_patch_total.tcb_sites_patched,
           rt.stats.fs_patch_total.canary_sites_patched,
           rt.stats.fs_patch_total.other_fs_sites);
    fflush(stdout);

    int rc = runtime_execute_stages(&rt, cfg.max_stage);

    printf("Stages     : libc=%d fios2=%d ffmpeg=%d eboot_entered=%d rc=%d\n",
           rt.stats.libc_initialized ? 1 : 0,
           rt.stats.fios2_initialized ? 1 : 0,
           rt.stats.ffmpeg_initialized ? 1 : 0,
           rt.stats.eboot_entered ? 1 : 0,
           rc);
    printf("VEH Stats  : fs_emulated=%llu sse4a_emulated=%llu vmem_faults=%llu "
           "bss_faults=%llu unhandled_faults=%llu\n",
           (unsigned long long)atomic_load(&rt.stats.veh_fs_emulated),
           (unsigned long long)atomic_load(&rt.stats.veh_sse4a_emulated),
           (unsigned long long)atomic_load(&rt.stats.veh_vmem_faults),
           (unsigned long long)atomic_load(&rt.stats.veh_bss_faults),
           (unsigned long long)atomic_load(&rt.stats.veh_unhandled_faults));
    printf("PM4 Stats  : pkts=%llu draws=%llu dispatches=%llu eop=%llu eos=%llu "
           "wdata=%llu ib=%llu acquire=%llu unknown=%llu\n",
           (unsigned long long)rt.pm4.stats.packets,
           (unsigned long long)rt.pm4.stats.draw_calls,
           (unsigned long long)rt.pm4.stats.compute_dispatches,
           (unsigned long long)rt.pm4.stats.eop_events,
           (unsigned long long)rt.pm4.stats.eos_events,
           (unsigned long long)rt.pm4.stats.write_data_ops,
           (unsigned long long)rt.pm4.stats.indirect_buffers,
           (unsigned long long)rt.pm4.stats.acquire_mem_ops,
           (unsigned long long)rt.pm4.stats.unknown_opcodes);
    printf("VideoOut   : flips=%llu\n",
           (unsigned long long)rt.video_out.ports[0].flip_count);

    runtime_destroy(&rt);
    if (use_window) vk_ctx_destroy(&vk);
    return (rc == 0) ? 0 : 1;
}
