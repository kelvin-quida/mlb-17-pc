#include "audio/sdl_audio.h"
#include "core/cpu_sampler.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/tracy_bridge.h"
#include "gpu/bbgpu_bridge.h"
#include "gpu/renderdoc_bridge.h"
#include "gpu/video_core.h"
#include "gpu/vk_context.h"
#include "hle/audio.h"
#include "hle/pad_input.h"
#include "runtime/runtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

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

static bool parse_renderer(const char *s, RuntimeRendererBackend *out) {
    if (strcmp(s, "bbgpu") == 0)  { *out = RUNTIME_RENDERER_BBGPU; return true; }
    if (strcmp(s, "native") == 0) { *out = RUNTIME_RENDERER_NATIVE; return true; }
    return false;
}

static bool parse_resolution(const char *s, const char **out_wxh, uint32_t *out_height) {
    if (strcmp(s, "720p") == 0 || strcmp(s, "1280x720") == 0) {
        *out_wxh = "1280x720";
        *out_height = 720u;
        return true;
    }
    if (strcmp(s, "1080p") == 0 || strcmp(s, "1920x1080") == 0) {
        *out_wxh = "1920x1080";
        *out_height = 1080u;
        return true;
    }
    if (strcmp(s, "1440p") == 0 || strcmp(s, "2560x1440") == 0) {
        *out_wxh = "2560x1440";
        *out_height = 1440u;
        return true;
    }
    if (strcmp(s, "4k") == 0 || strcmp(s, "4K") == 0 ||
        strcmp(s, "2160p") == 0 || strcmp(s, "3840x2160") == 0) {
        *out_wxh = "3840x2160";
        *out_height = 2160u;
        return true;
    }
    return false;
}

static bool parse_vsync(const char *s, int *out_on) {
    if (strcmp(s, "on") == 0 || strcmp(s, "1") == 0)  { *out_on = 1; return true; }
    if (strcmp(s, "off") == 0 || strcmp(s, "0") == 0) { *out_on = 0; return true; }
    return false;
}

static bool parse_upscaler(const char *s, const char **out_val) {
    if (strcmp(s, "off") == 0)       { *out_val = "off"; return true; }
    if (strcmp(s, "fsr3") == 0)      { *out_val = "fsr3"; return true; }
    if (strcmp(s, "fsr4") == 0)      { *out_val = "fsr4"; return true; }
    if (strcmp(s, "fsr4_lite") == 0) { *out_val = "fsr4_lite"; return true; }
    if (strcmp(s, "fsr1") == 0)      { *out_val = "fsr1"; return true; }
    if (strcmp(s, "taa") == 0)       { *out_val = "taa"; return true; }
    return false;
}

static bool parse_upscale_preset(const char *s, const char **out_val) {
    if (strcmp(s, "0") == 0 || strcmp(s, "native") == 0)      { *out_val = "0"; return true; }
    if (strcmp(s, "1") == 0 || strcmp(s, "quality") == 0)     { *out_val = "1"; return true; }
    if (strcmp(s, "2") == 0 || strcmp(s, "balanced") == 0)    { *out_val = "2"; return true; }
    if (strcmp(s, "3") == 0 || strcmp(s, "performance") == 0) { *out_val = "3"; return true; }
    if (strcmp(s, "4") == 0 || strcmp(s, "ultraperf") == 0)   { *out_val = "4"; return true; }
    return false;
}

static bool parse_frame_gen(const char *s, const char **out_val) {
    if (strcmp(s, "off") == 0)  { *out_val = "off"; return true; }
    if (strcmp(s, "fsr3") == 0) { *out_val = "fsr3"; return true; }
    return false;
}

static const char *match_opt_value(int argc, char **argv, int *idx, const char *opt_name, bool *out_matched) {
    size_t n = strlen(opt_name);
    const char *arg = argv[*idx];
    if (strcmp(arg, opt_name) == 0) {
        *out_matched = true;
        if (*idx + 1 < argc) {
            return argv[++(*idx)];
        }
        return NULL;
    }
    if (strncmp(arg, opt_name, n) == 0 && arg[n] == '=') {
        *out_matched = true;
        return arg + n + 1;
    }
    *out_matched = false;
    return NULL;
}

static void set_env_if_unset(const char *name, const char *val) {
    if (!name || !val || getenv(name) != NULL) return;
#ifdef _WIN32
    (void)_putenv_s(name, val);
    (void)SetEnvironmentVariableA(name, val);
#else
    (void)setenv(name, val, 0);
#endif
}

static void set_env_force(const char *name, const char *val) {
    if (!name || !val) return;
#ifdef _WIN32
    (void)_putenv_s(name, val);
    (void)SetEnvironmentVariableA(name, val);
#else
    (void)setenv(name, val, 1);
#endif
}

static bool env_flag_on(const char *v) {
    return v && (v[0] == '1' || v[0] == 'y' || v[0] == 't');
}

static bool detect_neo_mode_from_ini(void) {
    const char *path = getenv("BB_CONFIG");
    if (!path || !path[0]) path = "bbport.ini";
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    bool on = false;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "neo_mode=", 9) == 0) {
            on = env_flag_on(line + 9);
        }
    }
    fclose(fp);
    return on;
}

typedef struct FlipCtx {
    RuntimeContext *rt;
    VkContext *vk;
    VideoCore *vc;
    const char *dump_frame_path;
    uint64_t dump_frame_index;
    uint64_t auto_press_flip;
    uint64_t rdoc_capture_frame;
    uint32_t rdoc_capture_count;
    bool rdoc_capturing;
    uint32_t rdoc_captured_frames;
    uint64_t flip_seen;
    bool dumped_once;
    bool use_window;
    bool unlock_fps;
    uint64_t fps_last_ns;
    uint64_t fps_title_ns;
    uint64_t fps_title_frames;
    uint64_t fps_log_ns;
    uint64_t fps_log_frames;
    double fps_log_worst_ms;
} FlipCtx;

static void print_gpu_stats(FILE *fp, const RuntimeContext *rt, const VideoCore *vc) {
    fprintf(fp, "PM4 DrawCtx: idx_type=%llu num_inst=%llu sh_0c=%llu sh_14=%llu sh_4c=%llu "
            "vs=%llu ps=%llu cs=%llu dma_sh=%llu\n",
            (unsigned long long)rt->pm4.stats.index_type_ops,
            (unsigned long long)rt->pm4.stats.num_instances_ops,
            (unsigned long long)rt->pm4.stats.sh_ps_0c_writes,
            (unsigned long long)rt->pm4.stats.sh_ps_14_writes,
            (unsigned long long)rt->pm4.stats.sh_vs_4c_writes,
            (unsigned long long)rt->pm4.stats.vs_binds,
            (unsigned long long)rt->pm4.stats.ps_binds,
            (unsigned long long)rt->pm4.stats.cs_binds,
            (unsigned long long)rt->pm4.stats.dma_shader_prefetches);
    if (vc) {
        VideoCoreStats vcs;
        vc_get_stats(vc, &vcs);
        fprintf(fp, "VideoCore  : draws=%llu skipped=%llu resolves=%llu clears=%llu flushes=%llu pipes=%llu "
                "sh_ok=%llu sh_fb=%llu sh_hit=%llu sh_miss=%llu rts=%llu tex=%llu bc=%llu "
                "ind_tex=%llu rt_reuse=%llu pres_rt=%llu pres_fb=%llu "
                "buf_hit=%llu buf_miss=%llu buf_sub=%llu buf_ev=%llu disp=%llu ind_clamp=%llu dev_lost=%u\n",
                (unsigned long long)vcs.draws_executed,
                (unsigned long long)vcs.draws_skipped,
                (unsigned long long)vcs.cb_resolves,
                (unsigned long long)vcs.rt_clears,
                (unsigned long long)vcs.frame_flushes,
                (unsigned long long)vcs.graphics_pipelines_created,
                (unsigned long long)vcs.shader_compile_ok,
                (unsigned long long)vcs.shader_compile_fallbacks,
                (unsigned long long)vcs.shader_cache_hits,
                (unsigned long long)vcs.shader_cache_misses,
                (unsigned long long)vcs.render_targets_created,
                (unsigned long long)vcs.textures_uploaded,
                (unsigned long long)vcs.bc_textures_uploaded,
                (unsigned long long)vcs.indirect_textures_bound,
                (unsigned long long)vcs.rt_texture_reuses,
                (unsigned long long)vcs.vk_presents_from_rt,
                (unsigned long long)vcs.vk_presents_fallback,
                (unsigned long long)vcs.buffer_cache_hits,
                (unsigned long long)vcs.buffer_cache_misses,
                (unsigned long long)vcs.buffer_subslice_hits,
                (unsigned long long)vcs.buffer_cache_evictions,
                (unsigned long long)vcs.dispatches,
                (unsigned long long)vcs.indirect_clamps,
                (unsigned)vcs.device_lost);
        bool has_cmp = false;
        for (int i = 0; i < 8; ++i) {
            if (vcs.cmp_func_counts[i] != 0u) { has_cmp = true; break; }
        }
        if (has_cmp) {
            fprintf(fp, "ShadowCmp  : f0=%llu f1=%llu f2=%llu f3=%llu f4=%llu f5=%llu f6=%llu f7=%llu\n",
                    (unsigned long long)vcs.cmp_func_counts[0],
                    (unsigned long long)vcs.cmp_func_counts[1],
                    (unsigned long long)vcs.cmp_func_counts[2],
                    (unsigned long long)vcs.cmp_func_counts[3],
                    (unsigned long long)vcs.cmp_func_counts[4],
                    (unsigned long long)vcs.cmp_func_counts[5],
                    (unsigned long long)vcs.cmp_func_counts[6],
                    (unsigned long long)vcs.cmp_func_counts[7]);
        }
        bool has_col_fmt = false;
        for (int i = 0; i < 10; ++i) {
            if (vcs.col_fmt_counts[i] != 0u) { has_col_fmt = true; break; }
        }
        if (has_col_fmt) {
            fprintf(fp, "ColFmt     : c0=%llu c1=%llu c2=%llu c3=%llu c4=%llu c5=%llu c6=%llu c7=%llu c8=%llu c9=%llu\n",
                    (unsigned long long)vcs.col_fmt_counts[0],
                    (unsigned long long)vcs.col_fmt_counts[1],
                    (unsigned long long)vcs.col_fmt_counts[2],
                    (unsigned long long)vcs.col_fmt_counts[3],
                    (unsigned long long)vcs.col_fmt_counts[4],
                    (unsigned long long)vcs.col_fmt_counts[5],
                    (unsigned long long)vcs.col_fmt_counts[6],
                    (unsigned long long)vcs.col_fmt_counts[7],
                    (unsigned long long)vcs.col_fmt_counts[8],
                    (unsigned long long)vcs.col_fmt_counts[9]);
        }
        fprintf(fp, "CbClear    : valid=%llu default=%llu\n",
                (unsigned long long)vcs.cb_clear_valid_count,
                (unsigned long long)vcs.cb_clear_default_count);
        fprintf(fp, "GpuAlias   : rt_alias=%llu ssbo_tex=%llu ssbo_tiled=%llu unalign_buf=%llu dma_gpu=%llu t3d=%llu mips=%llu gds_disp=%llu gds_dma=%llu\n",
                (unsigned long long)vcs.rt_alias_copies,
                (unsigned long long)vcs.ssbo_tex_copies,
                (unsigned long long)vcs.ssbo_tex_tiled_copies,
                (unsigned long long)vcs.unaligned_dirty_copies,
                (unsigned long long)vcs.dma_gpu_ops,
                (unsigned long long)vcs.tex_3d_binds,
                (unsigned long long)vcs.mip_gen_count,
                (unsigned long long)vcs.gds_dispatches,
                (unsigned long long)vcs.gds_dma_ops);
        fprintf(fp, "DescBind   : dtex=%llu (rf=%llu al=%llu) dssbo=%llu cb_sl=%llu db_sl=%llu cull(n=%llu f=%llu b=%llu)\n",
                (unsigned long long)vcs.dummy_tex_binds,
                (unsigned long long)vcs.dummy_tex_read_fail,
                (unsigned long long)vcs.dummy_tex_addr_low,
                (unsigned long long)vcs.dummy_ssbo_binds,
                (unsigned long long)vcs.cb_slice_nonzero,
                (unsigned long long)vcs.db_slice_nonzero,
                (unsigned long long)vcs.cull_none_draws,
                (unsigned long long)vcs.cull_front_draws,
                (unsigned long long)vcs.cull_back_draws);
        char dl_buf[512];
        if (vc_get_device_lost_info(vc, dl_buf, sizeof(dl_buf))) {
            fprintf(fp, "DeviceLost : %s\n", dl_buf);
        }
        char cl_buf[384];
        if (vc_get_last_clamp_info(vc, cl_buf, sizeof(cl_buf))) {
            fprintf(fp, "LastClamp  : %s\n", cl_buf);
        }
    }
    HleAudioStats aus;
    hle_audio_get_stats(&aus);
    fprintf(fp, "AudioOut   : out=%llu outs=%llu frames=%llu nonzero=%llu\n",
            (unsigned long long)aus.output_calls,
            (unsigned long long)aus.outputs_calls,
            (unsigned long long)aus.frames_submitted,
            (unsigned long long)aus.nonzero_buffers);
    fflush(fp);
}

static void on_watchdog(void *udata, FILE *fp) {
    FlipCtx *fc = (FlipCtx *)udata;
    if (!fc || !fc->rt) return;
    print_gpu_stats(fp, fc->rt, fc->vc);
    if (fc->dump_frame_path && !fc->dumped_once && fc->vc) {
        uint64_t last_rt = vc_get_last_render_target_addr(fc->vc);
        uint64_t nonblack = 0;
        if (last_rt != 0u && vc_dump_render_target_ppm(fc->vc, last_rt, fc->dump_frame_path, &nonblack)) {
            fc->dumped_once = true;
            fprintf(fp, "FrameDump  : %s (watchdog rt=0x%llx nonblack=%llu)\n",
                    fc->dump_frame_path, (unsigned long long)last_rt, (unsigned long long)nonblack);
            fflush(fp);
        }
    }
}

static void on_video_out_flip(void *udata,
                              int32_t handle,
                              int32_t buffer_idx,
                              const VideoOutBufferSlot *slot,
                              int64_t flip_arg) {
    (void)handle; (void)buffer_idx; (void)flip_arg;
    FlipCtx *fc = (FlipCtx *)udata;
    if (!fc) return;
    fc->flip_seen++;
    if (fc->unlock_fps && fc->use_window && fc->vk && fc->vk->initialized) {
        uint64_t now = plat_time_ns();
        if (fc->fps_last_ns > 0 && now > fc->fps_last_ns) {
            double ms = (double)(now - fc->fps_last_ns) / 1e6;
            if (ms < 1000.0 && ms > fc->fps_log_worst_ms) fc->fps_log_worst_ms = ms;
        }
        fc->fps_last_ns = now;
        if (fc->fps_title_ns == 0) {
            fc->fps_title_ns = now;
            fc->fps_log_ns = now;
        }
        fc->fps_title_frames++;
        fc->fps_log_frames++;
        if (now - fc->fps_title_ns >= 500000000ULL) {
            double elapsed_s = (double)(now - fc->fps_title_ns) / 1e9;
            double fps = elapsed_s > 0.0 ? (double)fc->fps_title_frames / elapsed_s : 0.0;
            char title_buf[160];
            snprintf(title_buf, sizeof(title_buf),
                     "MLB The Show 17 (native - UNLOCKED) | %.1f FPS", fps);
            vk_ctx_set_window_title(fc->vk, title_buf);
            fc->fps_title_ns = now;
            fc->fps_title_frames = 0;
        }
        if (now - fc->fps_log_ns >= 5000000000ULL) {
            double elapsed_s = (double)(now - fc->fps_log_ns) / 1e9;
            double fps = elapsed_s > 0.0 ? (double)fc->fps_log_frames / elapsed_s : 0.0;
            printf("Frame rate: %.1f FPS, slowest frame %.1f ms\n", fps, fc->fps_log_worst_ms);
            fflush(stdout);
            fc->fps_log_ns = now;
            fc->fps_log_frames = 0;
            fc->fps_log_worst_ms = 0.0;
        }
    }
    if (fc->vk && fc->vk->initialized && rdoc_is_available()) {
        if (fc->rdoc_capturing) {
            fc->rdoc_captured_frames++;
            if (fc->rdoc_captured_frames >= (fc->rdoc_capture_count ? fc->rdoc_capture_count : 1u)) {
                bool saved = rdoc_end_frame_capture(fc->vk->instance, NULL);
                fc->rdoc_capturing = false;
                LOG_INFO_MSG(LOG_CAT_VK, "RenderDoc capture ended (saved=%d, total=%u)",
                             saved ? 1 : 0, rdoc_get_num_captures());
            }
        }
        bool trigger_now = (fc->vk->rdoc_capture_requested != 0) ||
                           (fc->rdoc_capture_frame > 0u && fc->flip_seen == fc->rdoc_capture_frame);
        if (trigger_now && !fc->rdoc_capturing) {
            fc->vk->rdoc_capture_requested = 0;
            fc->rdoc_captured_frames = 0u;
            fc->rdoc_capturing = true;
            char title[64];
            snprintf(title, sizeof(title), "MLB17 flip=%llu", (unsigned long long)fc->flip_seen);
            rdoc_set_capture_title(title);
            rdoc_start_frame_capture(fc->vk->instance, NULL);
            LOG_INFO_MSG(LOG_CAT_VK, "RenderDoc capture started at flip=%llu", (unsigned long long)fc->flip_seen);
        }
    }
    if (fc->use_window && fc->vk && fc->vk->initialized) {
        if (fc->vc) {
            if (slot) {
                (void)vc_present_guest_buffer(fc->vc, slot->left_addr,
                                              slot->attr.width, slot->attr.height,
                                              slot->attr.pitch_in_pixel);
            } else {
                (void)vc_present_guest_buffer(fc->vc, NULL, 0, 0, 0);
            }
        } else if (slot) {
            (void)vk_ctx_present_rgba8(fc->vk, slot->left_addr,
                                       slot->attr.width, slot->attr.height,
                                       slot->attr.pitch_in_pixel);
        }
    } else {
        if (fc->auto_press_flip > 0u) {
            if (fc->flip_seen >= fc->auto_press_flip && fc->flip_seen < fc->auto_press_flip + 15u) {
                hle_pad_set_state(ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_OPTIONS,
                                  128u, 128u, 128u, 128u, 0u, 0u);
            } else if (fc->flip_seen == fc->auto_press_flip + 15u) {
                hle_pad_set_state(0u, 128u, 128u, 128u, 128u, 0u, 0u);
            }
        }
        if (fc->vc) {
            vc_flush(fc->vc);
        }
    }
    if (fc->dump_frame_path && !fc->dumped_once && fc->vc &&
        fc->flip_seen >= fc->dump_frame_index) {
        uint64_t rt_addr = slot ? (uint64_t)(uintptr_t)slot->left_addr : 0u;
        uint64_t nonblack = 0;
        if (vc_dump_render_target_ppm(fc->vc, rt_addr, fc->dump_frame_path, &nonblack)) {
            if (nonblack > 0u || fc->flip_seen >= fc->dump_frame_index + 30u) {
                fc->dumped_once = true;
                printf("FrameDump  : %s (flip=%llu rt=0x%llx nonblack=%llu)\n",
                       fc->dump_frame_path,
                       (unsigned long long)fc->flip_seen,
                       (unsigned long long)rt_addr,
                       (unsigned long long)nonblack);
                fflush(stdout);
            }
        }
    }
}

typedef struct GuestMainArgs {
    RuntimeContext *rt;
    RuntimeBootStage max_stage;
    int rc;
    _Atomic bool done;
} GuestMainArgs;

static void *guest_main_thread_fn(void *arg) {
    GuestMainArgs *ga = (GuestMainArgs *)arg;
    plat_thread_set_name("guest_main");
    diag_thread_register(DIAG_THREAD_GUEST, "guest_main", 0u);
    MLB17_TRACY_THREAD_NAME("guest_main");
    runtime_init_current_thread_tcb();
    ga->rc = runtime_execute_stages(ga->rt, ga->max_stage);
    runtime_teardown_current_thread_tcb();
    diag_thread_unregister();
    atomic_store_explicit(&ga->done, true, memory_order_release);
    return NULL;
}

static void on_diag_rdoc_anomaly(void *udata, const char *reason) {
    (void)udata;
    if (rdoc_is_available()) {
        rdoc_set_capture_title(reason ? reason : "anomaly");
        rdoc_trigger_capture();
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "Usage: %s <ps4_game_dir> [--user-dir <dir>] "
                "[--stage link|libc|prx|eboot] [--log debug|info|warn|error] "
                "[--timeout-ms <ms>] [--dump-pm4 <path>] [--dump-frame <path.ppm>] "
                "[--dump-frame-index <N>] [--auto-press-flip <N>] [--gpu] [--window] [--unlock-fps] "
                "[--fullscreen|--windowed] [--resolution <720p|1080p|1440p|4k|WxH>] [--vsync on|off] "
                "[--upscaler off|fsr3|fsr4|fsr4_lite|fsr1|taa] [--upscale-preset 0..4] "
                "[--frame-gen off|fsr3] [--neo|--ps4-pro|--no-neo|--ps4-base] "
                "[--no-fs-patch] [--no-red-zone-patch]\n"
                "Renderer   : [--renderer bbgpu|native] [--bbgpu-dll <path>] (default: bbgpu; env MLB17_RENDERER)\n"
                "             (env MLB17_UNLOCK_FPS=1 enables --unlock-fps: Immediate present, no VBlank/FPS cap)\n"
                "Diagnostics: [--profile off|light|full] [--diag-dir <dir>] [--trace-out <path.json>] "
                "[--diag-interval-ms <ms>] [--vk-validation] [--no-vk-validation] [--vk-gpu-validation] "
                "[--rdoc-capture-frame <N>] [--rdoc-capture-count <K>] "
                "[--cpu-sample-hz <N>] [--auto-press-ms <ms>]\n",
                argc > 0 ? argv[0] : "mlb17-run");
        return 2;
    }

    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.game_dir = argv[1];
    cfg.user_data_dir = "mlb17_userdata";
    LogLevel log_level = LOG_INFO;
    bool use_window = false;
    bool use_gpu = false;
    bool unlock_fps = false;
    const char *env_unlock = getenv("MLB17_UNLOCK_FPS");
    if (env_unlock && strcmp(env_unlock, "1") == 0) {
        unlock_fps = true;
    }
    bool neo_mode = false;
    bool neo_explicit = false;
    int cli_fullscreen = -1;
    const char *cli_resolution = NULL;
    uint32_t cli_res_height = 0u;
    int cli_vsync = -1;
    const char *cli_upscaler = NULL;
    const char *cli_upscale_preset = NULL;
    const char *cli_frame_gen = NULL;
    RuntimeRendererBackend renderer = RUNTIME_RENDERER_BBGPU;
    bool renderer_explicit = false;
    const char *bbgpu_dll_path = NULL;
    const char *env_renderer = getenv("MLB17_RENDERER");
    if (env_renderer && env_renderer[0]) {
        if (!parse_renderer(env_renderer, &renderer)) {
            fprintf(stderr, "Invalid MLB17_RENDERER value: %s (expected bbgpu|native)\n", env_renderer);
            return 2;
        }
        renderer_explicit = true;
    }
    const char *dump_frame_path = NULL;
    uint64_t dump_frame_index = 30u;
    uint64_t auto_press_flip = 0u;
    uint64_t rdoc_capture_frame = 0u;
    uint32_t rdoc_capture_count = 1u;
    uint32_t cpu_sample_hz = 0u;
    bool cpu_sample_hz_explicit = false;
    uint32_t auto_press_ms = 0u;
    VkContextOptions vk_opts = { false, false, false, false };
    DiagConfig diag_cfg;
    diag_config_default(&diag_cfg);
    char diag_dir_buf[640];
    diag_dir_buf[0] = '\0';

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
        } else if (strcmp(argv[i], "--dump-frame") == 0 && i + 1 < argc) {
            dump_frame_path = argv[++i];
            use_gpu = true;
        } else if (strcmp(argv[i], "--dump-frame-index") == 0 && i + 1 < argc) {
            dump_frame_index = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--auto-press-flip") == 0 && i + 1 < argc) {
            auto_press_flip = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            if (!diag_mode_from_string(argv[++i], &diag_cfg.mode)) {
                fprintf(stderr, "Invalid --profile value: %s (expected off|light|full)\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--diag-dir") == 0 && i + 1 < argc) {
            diag_cfg.output_dir = argv[++i];
        } else if (strcmp(argv[i], "--trace-out") == 0 && i + 1 < argc) {
            diag_cfg.trace_out_path = argv[++i];
        } else if (strcmp(argv[i], "--diag-interval-ms") == 0 && i + 1 < argc) {
            diag_cfg.periodic_flush_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--vk-validation") == 0) {
            vk_opts.enable_validation = true;
            vk_opts.enable_debug_utils = true;
        } else if (strcmp(argv[i], "--no-vk-validation") == 0) {
            vk_opts.enable_validation = false;
        } else if (strcmp(argv[i], "--vk-gpu-validation") == 0) {
            vk_opts.enable_validation = true;
            vk_opts.enable_gpu_assisted = true;
            vk_opts.enable_debug_utils = true;
        } else if (strcmp(argv[i], "--rdoc-capture-frame") == 0 && i + 1 < argc) {
            rdoc_capture_frame = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--rdoc-capture-count") == 0 && i + 1 < argc) {
            rdoc_capture_count = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--cpu-sample-hz") == 0 && i + 1 < argc) {
            cpu_sample_hz = (uint32_t)strtoul(argv[++i], NULL, 10);
            cpu_sample_hz_explicit = true;
        } else if (strcmp(argv[i], "--auto-press-ms") == 0 && i + 1 < argc) {
            auto_press_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--gpu") == 0) {
            use_gpu = true;
        } else if (strcmp(argv[i], "--window") == 0) {
            use_window = true;
            use_gpu = true;
        } else if (strcmp(argv[i], "--unlock-fps") == 0) {
            unlock_fps = true;
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            cli_fullscreen = 1;
        } else if (strcmp(argv[i], "--windowed") == 0) {
            cli_fullscreen = 0;
        } else if (strcmp(argv[i], "--neo") == 0 || strcmp(argv[i], "--ps4-pro") == 0) {
            neo_mode = true;
            neo_explicit = true;
        } else if (strcmp(argv[i], "--no-neo") == 0 || strcmp(argv[i], "--ps4-base") == 0) {
            neo_mode = false;
            neo_explicit = true;
        } else if (strcmp(argv[i], "--renderer") == 0 && i + 1 < argc) {
            if (!parse_renderer(argv[++i], &renderer)) {
                fprintf(stderr, "Invalid --renderer value: %s (expected bbgpu|native)\n", argv[i]);
                return 2;
            }
            renderer_explicit = true;
        } else if (strcmp(argv[i], "--bbgpu-dll") == 0 && i + 1 < argc) {
            bbgpu_dll_path = argv[++i];
        } else if (strcmp(argv[i], "--no-fs-patch") == 0) {
            cfg.patch_fs_to_gs = false;
        } else if (strcmp(argv[i], "--no-red-zone-patch") == 0) {
            cfg.patch_red_zone = false;
        } else {
            bool matched = false;
            const char *val = match_opt_value(argc, argv, &i, "--resolution", &matched);
            if (matched) {
                if (!val || !parse_resolution(val, &cli_resolution, &cli_res_height)) {
                    fprintf(stderr, "Invalid --resolution value: %s (expected 720p|1080p|1440p|4k|1280x720|1920x1080|2560x1440|3840x2160)\n",
                            val ? val : "<missing>");
                    return 2;
                }
                continue;
            }
            val = match_opt_value(argc, argv, &i, "--vsync", &matched);
            if (matched) {
                if (!val || !parse_vsync(val, &cli_vsync)) {
                    fprintf(stderr, "Invalid --vsync value: %s (expected on|off)\n",
                            val ? val : "<missing>");
                    return 2;
                }
                continue;
            }
            val = match_opt_value(argc, argv, &i, "--upscaler", &matched);
            if (matched) {
                if (!val || !parse_upscaler(val, &cli_upscaler)) {
                    fprintf(stderr, "Invalid --upscaler value: %s (expected off|fsr3|fsr4|fsr4_lite|fsr1|taa)\n",
                            val ? val : "<missing>");
                    return 2;
                }
                continue;
            }
            val = match_opt_value(argc, argv, &i, "--upscale-preset", &matched);
            if (matched) {
                if (!val || !parse_upscale_preset(val, &cli_upscale_preset)) {
                    fprintf(stderr, "Invalid --upscale-preset value: %s (expected 0..4|native|quality|balanced|performance|ultraperf)\n",
                            val ? val : "<missing>");
                    return 2;
                }
                continue;
            }
            val = match_opt_value(argc, argv, &i, "--frame-gen", &matched);
            if (matched) {
                if (!val || !parse_frame_gen(val, &cli_frame_gen)) {
                    fprintf(stderr, "Invalid --frame-gen value: %s (expected off|fsr3)\n",
                            val ? val : "<missing>");
                    return 2;
                }
                continue;
            }
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    log_init(log_level, false);
    if (!diag_cfg.output_dir || strcmp(diag_cfg.output_dir, "mlb17_userdata/diag") == 0) {
        snprintf(diag_dir_buf, sizeof(diag_dir_buf), "%s/diag",
                 cfg.user_data_dir ? cfg.user_data_dir : "mlb17_userdata");
        diag_cfg.output_dir = diag_dir_buf;
    }
    diag_cfg.rdoc_anomaly_trigger_fn = on_diag_rdoc_anomaly;
    diag_init(&diag_cfg);
    if (!cpu_sample_hz_explicit && diag_is_full()) {
        cpu_sample_hz = 500u;
    }
    diag_thread_register(use_window ? DIAG_THREAD_HOST_MAIN : DIAG_THREAD_GUEST,
                         use_window ? "host_sdl_main" : "guest_main", 0u);
    MLB17_TRACY_THREAD_NAME(use_window ? "host_sdl_main" : "guest_main");

    (void)rdoc_init();
    if (rdoc_is_available()) {
        char rdoc_tmpl[700];
        snprintf(rdoc_tmpl, sizeof(rdoc_tmpl), "%s/mlb17_capture", diag_cfg.output_dir);
        rdoc_set_capture_template(rdoc_tmpl);
    }

    if (cli_fullscreen >= 0) {
        set_env_force("BB_FULLSCREEN", cli_fullscreen ? "1" : "0");
    }
    if (cli_resolution) {
        set_env_force("BB_OUTPUT_RES", cli_resolution);
        set_env_force("BB_WINDOW_SIZE", cli_resolution);
    }
    if (cli_vsync >= 0 && !unlock_fps) {
        set_env_force("BB_PRESENT_MODE", cli_vsync ? "Mailbox" : "Immediate");
    }
    if (cli_upscaler) {
        set_env_force("BB_UPSCALER", cli_upscaler);
    }
    if (cli_upscale_preset) {
        set_env_force("BB_UPSCALE_PRESET", cli_upscale_preset);
    }
    if (cli_frame_gen) {
        set_env_force("BB_FRAME_GEN", cli_frame_gen);
    }

    if (unlock_fps) {
        cfg.unlock_fps = true;
        vk_opts.unlock_fps = true;
        set_env_if_unset("BB_UNLOCK_FPS", "1");
        set_env_if_unset("BB_PRESENT_MODE", "Immediate");
        set_env_if_unset("BB_VBLANK_HZ", "0");
        set_env_if_unset("BB_FPS_LIMIT", "0");
        set_env_if_unset("BB_SHOW_FPS", "1");
        set_env_if_unset("BB_FPS_LOG", "1");
    }

    if (use_window && cfg.game_dir && cfg.game_dir[0] != '\0') {
        char icon_path[768];
        snprintf(icon_path, sizeof(icon_path), "%s/sce_sys/icon0.png", cfg.game_dir);
        FILE *icon_fp = fopen(icon_path, "rb");
        if (icon_fp) {
            fclose(icon_fp);
            set_env_if_unset("MLB17_WINDOW_ICON", icon_path);
        }
    }

    if (use_gpu && dump_frame_path && !renderer_explicit) {
        renderer = RUNTIME_RENDERER_NATIVE;
        fprintf(stderr, "[INFO] --dump-frame requires native renderer; using --renderer native\n");
    }

    BbGpuBridge bbgpu;
    memset(&bbgpu, 0, sizeof(bbgpu));
    bool use_bbgpu = false;
    if (use_gpu && renderer == RUNTIME_RENDERER_BBGPU) {
        char load_err[512];
        if (bbgpu_bridge_load(&bbgpu, bbgpu_dll_path, load_err, sizeof(load_err))) {
            use_bbgpu = true;
        } else if (renderer_explicit) {
            fprintf(stderr, "[ERROR] Requested --renderer bbgpu failed to load: %s\n", load_err);
            diag_flush_outputs();
            diag_shutdown();
            return 1;
        } else {
            fprintf(stderr, "[WARN] bbgpu unavailable (%s); falling back to built-in native renderer.\n"
                            "       Run scripts\\build_bbgpu.ps1 to build bbgpu.dll, or pass --renderer native.\n",
                    load_err);
            renderer = RUNTIME_RENDERER_NATIVE;
        }
    }
    bool use_native_gpu = use_gpu && !use_bbgpu;

    VkContext vk;
    memset(&vk, 0, sizeof(vk));
    VideoCore *vc = NULL;
    SdlAudioBackend sdl_audio;
    memset(&sdl_audio, 0, sizeof(sdl_audio));
    char pipe_cache_path[700];
    pipe_cache_path[0] = '\0';
    if (use_native_gpu) {
        if (!vk_ctx_init_ex(&vk, !use_window, "MLB The Show 17 (compat - native)", 1280, 720, &vk_opts)) {
            fprintf(stderr, "vk_ctx_init failed\n");
            diag_flush_outputs();
            diag_shutdown();
            return 1;
        }
        if (cfg.user_data_dir && cfg.user_data_dir[0] != '\0') {
            snprintf(pipe_cache_path, sizeof(pipe_cache_path), "%s/vk_pipeline_cache.bin",
                     cfg.user_data_dir);
            (void)vk_ctx_load_pipeline_cache(&vk, pipe_cache_path);
        }
        vc = vc_create(&vk);
        if (!vc) {
            fprintf(stderr, "vc_create failed\n");
            vk_ctx_destroy(&vk);
            return 1;
        }
    }
    if (use_window) {
        if (sdl_audio_init(&sdl_audio)) {
            HleAudioBackend audio_be;
            sdl_audio_fill_hle_backend(&sdl_audio, &audio_be);
            hle_audio_set_backend(&audio_be);
        }
    }

    if (neo_explicit) {
        set_env_force("BB_NEO_MODE", neo_mode ? "1" : "0");
    } else {
        const char *env_neo = getenv("BB_NEO_MODE");
        if (env_neo && env_neo[0]) {
            neo_mode = env_flag_on(env_neo);
        } else {
            neo_mode = detect_neo_mode_from_ini();
        }
    }
    if (neo_mode) {
        set_env_if_unset("BB_NEO_MODE", "1");
        if (cli_res_height == 1080u) {
            set_env_if_unset("BB_NEO_DISPLAY_HEIGHT", "1080");
        } else if (cli_res_height == 1440u) {
            set_env_if_unset("BB_NEO_DISPLAY_HEIGHT", "1440");
        } else if (cli_res_height == 2160u) {
            set_env_if_unset("BB_NEO_DISPLAY_HEIGHT", "2160");
        }
        set_env_if_unset("BB_INTERNAL_WIDTH", "3840");
        set_env_if_unset("BB_INTERNAL_HEIGHT", "2160");
        cfg.vmem_direct_bytes = 0x140000000ULL; /* 5.0 GiB PS4 Pro direct memory */
    }

    RuntimeContext rt;
    if (!runtime_init(&rt, &cfg)) {
        fprintf(stderr, "runtime_init failed\n");
        hle_audio_set_backend(NULL);
        sdl_audio_destroy(&sdl_audio);
        if (vc) vc_destroy(vc);
        if (use_native_gpu) vk_ctx_destroy(&vk);
        return 1;
    }

    if (use_bbgpu) {
        set_env_if_unset("BB_MLB_TEMPORAL", "1");
        if (diag_is_enabled()) {
            set_env_if_unset("BB_PROFILE_DIR", diag_cfg.output_dir);
            set_env_if_unset("BB_FRAME_STATS", "1");
            set_env_if_unset("BB_VRAM_LOG", "1");
            set_env_if_unset("BB_FAULT_TIMES", "1");
            set_env_if_unset("BB_WAIT_STATS", "1");
            if (diag_is_full()) {
                set_env_if_unset("BB_GPU_PROFILE", "1");
                set_env_if_unset("BB_DRAW_PHASES", "1");
                set_env_if_unset("BB_SHADER_PROFILE", "1");
            }
        }
        if (!bbgpu_bridge_init(&bbgpu, &rt,
                               "MLB The Show 17 (bbgpu)",
                               "CUSA06387",
                               cfg.user_data_dir,
                               0x04008001u,
                               1280, 720)) {
            fprintf(stderr, "[ERROR] bbgpu_bridge_init failed\n");
            runtime_destroy(&rt);
            hle_audio_set_backend(NULL);
            sdl_audio_destroy(&sdl_audio);
            diag_flush_outputs();
            diag_shutdown();
            return 1;
        }
        runtime_attach_bbgpu(&rt, &bbgpu);
    }

    FlipCtx flip_ctx = {
        .rt = &rt,
        .vk = use_native_gpu ? &vk : NULL,
        .vc = vc,
        .dump_frame_path = dump_frame_path,
        .dump_frame_index = dump_frame_index,
        .auto_press_flip = auto_press_flip,
        .rdoc_capture_frame = rdoc_capture_frame,
        .rdoc_capture_count = rdoc_capture_count,
        .rdoc_capturing = false,
        .rdoc_captured_frames = 0u,
        .flip_seen = 0u,
        .dumped_once = false,
        .use_window = use_window,
        .unlock_fps = unlock_fps,
        .fps_last_ns = 0u,
        .fps_title_ns = 0u,
        .fps_title_frames = 0u,
        .fps_log_ns = 0u,
        .fps_log_frames = 0u,
        .fps_log_worst_ms = 0.0
    };
    runtime_set_watchdog_callback(&rt, on_watchdog, &flip_ctx);
    pm4_set_mapping_callback(&rt.pm4, runtime_is_guest_mapped, &rt);
    if (vc) {
        vc_set_mapping_callback(vc, runtime_is_guest_mapped, &rt);
        vc_attach_pm4(vc, &rt.pm4);
    }
    if (use_native_gpu) {
        hle_video_out_set_flip_callback(&rt.video_out, on_video_out_flip, &flip_ctx);
        if (use_window) {
            (void)vk_ctx_present_rgba8(&vk, NULL, 0, 0, 0);
        }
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
    printf("Renderer   : %s\n",
           use_bbgpu ? "bbgpu (shadPS4/ChronoRixun) [default; pass --renderer native to switch]"
         : use_native_gpu ? "native (built-in VideoCore)"
         : "headless (no GPU)");
    printf("FPS Limit  : %s\n",
           unlock_fps ? "UNLOCKED (gameplay 8192 Hz dt grid, menus/loading/FMV 60 FPS, Immediate present)"
                      : "default (60 Hz / VSync)");
    printf("Console    : %s\n",
           neo_mode ? "PS4 Pro (Neo, 5.0 GiB direct mem)"
                    : "Base PS4 (4.5 GiB direct mem)");
    printf("Diag       : mode=%s dir=%s tracy=%d vvl=%d rdoc=%d\n",
           diag_mode_name(diag_get_mode()),
           diag_cfg.output_dir,
           mlb17_tracy_is_compiled() ? 1 : 0,
           (use_native_gpu && vk.caps.validation_enabled) ? 1 : 0,
           rdoc_is_available() ? 1 : 0);

    if (!runtime_prepare_modules(&rt)) {
        fprintf(stderr, "runtime_prepare_modules failed\n");
        if (use_bbgpu) bbgpu_bridge_shutdown(&bbgpu);
        runtime_destroy(&rt);
        hle_audio_set_backend(NULL);
        sdl_audio_destroy(&sdl_audio);
        if (vc) vc_destroy(vc);
        if (use_native_gpu) vk_ctx_destroy(&vk);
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
    if (cli_fullscreen >= 0) {
        set_env_force("BB_FULLSCREEN", cli_fullscreen ? "1" : "0");
    }
    if (cli_resolution) {
        set_env_force("BB_OUTPUT_RES", cli_resolution);
        set_env_force("BB_WINDOW_SIZE", cli_resolution);
    }
    if (cli_vsync >= 0 && !unlock_fps) {
        set_env_force("BB_PRESENT_MODE", cli_vsync ? "Mailbox" : "Immediate");
    }
    if (cli_upscaler) {
        set_env_force("BB_UPSCALER", cli_upscaler);
    }
    if (cli_upscale_preset) {
        set_env_force("BB_UPSCALE_PRESET", cli_upscale_preset);
    }
    if (cli_frame_gen) {
        set_env_force("BB_FRAME_GEN", cli_frame_gen);
    }

    if (unlock_fps) {
        printf("UnlockFPS  : eboot_patched=%d (%s)\n",
               rt.stats.eboot_fps_unlocked ? 1 : 0,
               rt.stats.eboot_fps_unlocked
                   ? "gameplay unlocked (8192 Hz dt grid), menus/loading/FMV 60 FPS"
                   : "present unlocked only");
    }
    if (cpu_sample_hz > 0u) {
        for (size_t i = 0; i < rt.modmgr.module_count; ++i) {
            const LoadedModule *m = &rt.modmgr.modules[i];
            if (m->active && m->base_addr != 0 && m->mapped_size != 0) {
                cpu_sampler_register_guest_module(m->name, m->base_addr, m->mapped_size);
            }
        }
        if (cpu_sampler_start(cpu_sample_hz, diag_cfg.output_dir)) {
            printf("CPUSampler : active at %u Hz -> %s/cpu_samples.json\n",
                   cpu_sample_hz, diag_cfg.output_dir);
        }
    }
    fflush(stdout);

    int rc = 0;
    if (use_window && use_bbgpu) {
        GuestMainArgs ga = {
            .rt = &rt,
            .max_stage = cfg.max_stage,
            .rc = -1,
            .done = false
        };
        PlatThread guest_thread;
        if (!plat_thread_create(&guest_thread, guest_main_thread_fn, &ga)) {
            fprintf(stderr, "Failed to create guest_main thread\n");
            bbgpu_bridge_shutdown(&bbgpu);
            runtime_destroy(&rt);
            hle_audio_set_backend(NULL);
            sdl_audio_destroy(&sdl_audio);
            return 1;
        }
        uint64_t loop_start_ns = plat_time_ns();
        while (!atomic_load_explicit(&ga.done, memory_order_acquire)) {
            if (bbgpu_bridge_window_closed(&bbgpu)) {
                fprintf(stderr, "\n[INFO] bbgpu window closed while guest still running; flushing cache and exiting...\n");
                cpu_sampler_stop_and_dump();
                bbgpu_bridge_flush_profile(&bbgpu, diag_cfg.output_dir);
                diag_flush_outputs();
                bbgpu_bridge_shutdown(&bbgpu);
                fflush(stdout);
                fflush(stderr);
#ifdef _WIN32
                TerminateProcess(GetCurrentProcess(), 0u);
#endif
                _Exit(0);
            }
            if (bbgpu_bridge_overlay_captures_input(&bbgpu)) {
                hle_pad_set_state(0u, 128u, 128u, 128u, 128u, 0u, 0u);
            } else {
                BbGpuPadState ps;
                if (bbgpu_bridge_poll_pad(&bbgpu, &ps)) {
                    uint32_t btns = ps.buttons;
                    if (auto_press_ms > 0u && btns == 0u) {
                        uint64_t elapsed_ms = (plat_time_ns() - loop_start_ns) / 1000000ULL;
                        if (elapsed_ms >= auto_press_ms) {
                            uint64_t phase = (elapsed_ms - auto_press_ms) % 2500ULL;
                            if (phase < 200ULL) {
                                btns |= ORBIS_PAD_BUTTON_CROSS;
                            }
                        }
                    }
                    hle_pad_set_state(btns, ps.lx, ps.ly, ps.rx, ps.ry, ps.l2, ps.r2);
                }
            }
            plat_sleep_ns(4000000ULL);
        }
        (void)plat_thread_join(&guest_thread, NULL);
        rc = ga.rc;
    } else if (use_window) {
        (void)vk_ctx_poll_events(&vk);
        GuestMainArgs ga = {
            .rt = &rt,
            .max_stage = cfg.max_stage,
            .rc = -1,
            .done = false
        };
        PlatThread guest_thread;
        if (!plat_thread_create(&guest_thread, guest_main_thread_fn, &ga)) {
            fprintf(stderr, "Failed to create guest_main thread\n");
            runtime_destroy(&rt);
            hle_audio_set_backend(NULL);
            sdl_audio_destroy(&sdl_audio);
            if (vc) vc_destroy(vc);
            vk_ctx_destroy(&vk);
            return 1;
        }
        while (!atomic_load_explicit(&ga.done, memory_order_acquire)) {
            if (!vk_ctx_wait_events(&vk, 4)) {
                fprintf(stderr, "\n[INFO] Window closed / ESC pressed while guest still running; capturing live thread snapshot...\n");
                char snap_path[700];
                snprintf(snap_path, sizeof(snap_path), "%s/last_exit_snapshot.txt",
                         cfg.user_data_dir ? cfg.user_data_dir : ".");
                FILE *sfp = fopen(snap_path, "wb+");
                if (sfp != NULL) {
                    runtime_dump_live_threads(&rt, sfp);
                    fflush(sfp);
                    rewind(sfp);
                    char buf[4096];
                    size_t nread;
                    while ((nread = fread(buf, 1, sizeof(buf), sfp)) > 0) {
                        (void)fwrite(buf, 1, nread, stderr);
                    }
                    fclose(sfp);
                    fprintf(stderr, "Snapshot   : %s\n", snap_path);
                } else {
                    runtime_dump_live_threads(&rt, stderr);
                }
                if (pipe_cache_path[0] != '\0') {
                    (void)vk_ctx_save_pipeline_cache(&vk, pipe_cache_path);
                }
                diag_flush_outputs();
                fflush(stderr);
                _Exit(0);
            }
            VkPadState ps;
            vk_ctx_poll_pad_state(&vk, &ps);
            hle_pad_set_state(ps.buttons, ps.lx, ps.ly, ps.rx, ps.ry, ps.l2, ps.r2);
        }
        (void)plat_thread_join(&guest_thread, NULL);
        rc = ga.rc;
    } else {
        rc = runtime_execute_stages(&rt, cfg.max_stage);
    }

    if (dump_frame_path && !flip_ctx.dumped_once && vc) {
        uint64_t last_rt = vc_get_last_render_target_addr(vc);
        uint64_t nonblack = 0;
        if (last_rt != 0u && vc_dump_render_target_ppm(vc, last_rt, dump_frame_path, &nonblack)) {
            printf("FrameDump  : %s (final rt=0x%llx nonblack=%llu)\n",
                   dump_frame_path, (unsigned long long)last_rt, (unsigned long long)nonblack);
        }
    }

    printf("Stages     : libc=%d fios2=%d ffmpeg=%d eboot_entered=%d rc=%d\n",
           rt.stats.libc_initialized ? 1 : 0,
           rt.stats.fios2_initialized ? 1 : 0,
           rt.stats.ffmpeg_initialized ? 1 : 0,
           rt.stats.eboot_entered ? 1 : 0,
           rc);
    printf("VEH Stats  : fs_emulated=%llu sse4a_emulated=%llu vmem_faults=%llu gpu_faults=%llu "
           "bss_faults=%llu unhandled_faults=%llu rz_kept=%llu rz_unprot=%llu\n",
           (unsigned long long)atomic_load(&rt.stats.veh_fs_emulated),
           (unsigned long long)atomic_load(&rt.stats.veh_sse4a_emulated),
           (unsigned long long)atomic_load(&rt.stats.veh_vmem_faults),
           (unsigned long long)atomic_load(&rt.stats.veh_gpu_faults),
           (unsigned long long)atomic_load(&rt.stats.veh_bss_faults),
           (unsigned long long)atomic_load(&rt.stats.veh_unhandled_faults),
           (unsigned long long)atomic_load(&rt.red_zone.faults_kept),
           (unsigned long long)atomic_load(&rt.red_zone.unprotected_faults));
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
    print_gpu_stats(stdout, &rt, vc);
    printf("VideoOut   : flips=%llu\n",
           (unsigned long long)rt.video_out.ports[0].flip_count);
    if (diag_is_enabled()) {
        diag_dump_text_report(stdout);
        diag_flush_outputs();
    }
    cpu_sampler_stop_and_dump();
    if (use_bbgpu) {
        bbgpu_bridge_flush_profile(&bbgpu, diag_cfg.output_dir);
    }
    diag_shutdown();

    if (use_bbgpu) {
        bbgpu_bridge_shutdown(&bbgpu);
        fflush(stdout);
        fflush(stderr);
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), (UINT)((rc == 0) ? 0 : 1));
#endif
        _Exit((rc == 0) ? 0 : 1);
    }
    runtime_destroy(&rt);
    hle_audio_set_backend(NULL);
    sdl_audio_destroy(&sdl_audio);
    if (vc) vc_destroy(vc);
    if (use_native_gpu) {
        if (pipe_cache_path[0] != '\0') {
            (void)vk_ctx_save_pipeline_cache(&vk, pipe_cache_path);
        }
        vk_ctx_destroy(&vk);
    }
    return (rc == 0) ? 0 : 1;
}