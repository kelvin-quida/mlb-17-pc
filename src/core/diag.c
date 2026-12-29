#include "core/diag.h"
#include "core/platform.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define diag_mkdir(p) _mkdir(p)
#else
#include <pthread.h>
#include <sys/stat.h>
#define diag_mkdir(p) mkdir((p), 0755)
#endif

/* ============================================================================
 * Uninstrumented OS mutex so diag.c never recurses into plat_mutex_* / sync.c
 * ============================================================================ */
#ifdef _WIN32
static CRITICAL_SECTION g_diag_cs;
static _Atomic int g_diag_cs_state = 0; /* 0=uninit, 1=initing, 2=ready */

static void diag_lock_init(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_diag_cs_state, &expected, 1)) {
        InitializeCriticalSection(&g_diag_cs);
        atomic_store_explicit(&g_diag_cs_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_diag_cs_state, memory_order_acquire) != 2) {
            SwitchToThread();
        }
    }
}
static inline void diag_lock(void) {
    if (atomic_load_explicit(&g_diag_cs_state, memory_order_acquire) != 2) diag_lock_init();
    EnterCriticalSection(&g_diag_cs);
}
static inline void diag_unlock(void) {
    LeaveCriticalSection(&g_diag_cs);
}
#else
static pthread_mutex_t g_diag_cs = PTHREAD_MUTEX_INITIALIZER;
static inline void diag_lock_init(void) {}
static inline void diag_lock(void) { pthread_mutex_lock(&g_diag_cs); }
static inline void diag_unlock(void) { pthread_mutex_unlock(&g_diag_cs); }
#endif

/* ============================================================================
 * Constants & Tables
 * ============================================================================ */
#define DIAG_FRAME_CAP          1024u
#define DIAG_MAX_THREADS        128u
#define DIAG_MAX_SYNC_OBJS      512u
#define DIAG_MAX_API_ENTRIES    1024u
#define DIAG_MAX_MISSING_APIS   128u
#define DIAG_MAX_SHADERS        512u
#define DIAG_MAX_SHADER_ADDRS   512u
#define DIAG_MAX_UNSUP_OPS      128u
#define DIAG_MAX_RTS            256u
#define DIAG_MAX_HOT_FILES      32u
#define DIAG_MAX_VK_VAL_MSGS    32u
#define DIAG_TRACE_CAP          65536u
#define DIAG_ANOMALY_LOG_LIMIT  32u

volatile uint32_t g_diag_mode_fast = (uint32_t)DIAG_MODE_OFF;

typedef struct DiagFrameRecord {
    uint64_t flip_index;
    uint64_t wall_ns;
    uint64_t cpu_active_ns;
    uint64_t cpu_wait_ns;
    uint64_t gpu_ns;
    uint64_t stage_ns[DIAG_STAGE_COUNT];
    uint32_t critical_stage;
} DiagFrameRecord;

typedef struct DiagThreadEntry {
    bool active;
    bool exited;
    uint64_t os_tid;
    char name[48];
    DiagThreadKind kind;
    uint64_t entry_addr;
    uint64_t requested_affinity;
    uint32_t last_cpu;
    int32_t priority;
    uint64_t created_ns;
    uint64_t exited_ns;
    uint64_t os_user_ns;
    uint64_t os_kernel_ns;
    uint64_t wait_sync_ns;
    uint64_t wait_sleep_ns;
    uint64_t wait_gpu_ns;
    uint64_t wait_io_ns;
    uint64_t block_count;
    uint64_t longest_block_ns;
    uint64_t yield_count;
    DiagThreadState current_state;
    uint64_t current_wait_obj;
    char current_wait_name[32];
    uint64_t current_wait_since_ns;
    void *os_handle;
} DiagThreadEntry;

typedef struct DiagSyncObj {
    bool occupied;
    uint64_t obj_id;
    DiagSyncKind kind;
    char name[40];
    uint64_t acquires;
    uint64_t contentions;
    uint64_t waits;
    uint64_t timeouts;
    uint64_t signals;
    uint64_t total_wait_ns;
    uint64_t max_wait_ns;
    uint64_t owner_tid;
    uint64_t acquired_at_ns;
    uint64_t total_hold_ns;
    uint64_t max_hold_ns;
    uint64_t last_contended_owner_tid;
    uint64_t last_waiter_tid;
    uint64_t top_owner_tids[4];
    uint64_t top_owner_counts[4];
    uint32_t waiters_current;
    uint64_t wait_start_ns;
} DiagSyncObj;

typedef struct DiagApiEntry {
    bool occupied;
    char module[40];
    char library[40];
    char nid[16];
    char name[80];
    DiagApiStatus status;
    uint64_t call_count;
    uint64_t error_count;
    int64_t last_ret;
    uint64_t last_caller;
    uint64_t top_callers[4];
    uint64_t top_caller_counts[4];
} DiagApiEntry;

typedef struct DiagMissingApi {
    char req_module[32];
    char module[40];
    char library[40];
    char nid[16];
    uint64_t reloc_offset;
    bool weak;
    uint64_t hit_count;
} DiagMissingApi;

typedef struct DiagVkValMsg {
    uint32_t severity;
    char vuid[64];
    char message[256];
    uint64_t count;
} DiagVkValMsg;

typedef struct DiagShaderEntry {
    bool occupied;
    uint64_t hash;
    DiagShaderStage stage;
    uint64_t code_addr;
    uint32_t insn_count;
    uint32_t unsupported_ops;
    bool is_fallback;
    bool ok;
    uint64_t draw_uses;
    uint64_t compile_ns;
    char err[64];
} DiagShaderEntry;

typedef struct DiagShaderAddrMap {
    bool occupied;
    uint64_t code_addr;
    uint64_t last_hash;
    uint32_t compile_variants;
} DiagShaderAddrMap;

typedef struct DiagUnsupOp {
    bool occupied;
    DiagShaderStage stage;
    uint32_t fmt;
    uint32_t opcode;
    uint64_t count;
    uint64_t first_shader_hash;
    uint64_t first_code_addr;
} DiagUnsupOp;

typedef struct DiagRtEntry {
    bool occupied;
    uint64_t base_addr;
    bool is_depth;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_px;
    uint32_t vk_format;
    uint32_t ps4_dfmt;
    uint32_t ps4_nfmt;
    uint32_t ps4_tile_mode;
    uint32_t last_layout;
    uint64_t layout_transitions;
    uint64_t draw_count;
    uint64_t clear_count;
    uint64_t resolve_count;
    uint64_t sampled_count;
    uint64_t presented_count;
} DiagRtEntry;

typedef struct DiagHotFile {
    bool occupied;
    char path[128];
    uint64_t read_ops;
    uint64_t read_bytes;
    uint64_t read_ns;
    bool on_render_thread;
} DiagHotFile;

typedef struct DiagTraceEvent {
    uint64_t ts_ns;
    uint64_t dur_ns;
    uint64_t tid;
    uint64_t arg0;
    uint64_t arg1;
    const char *cat;
    const char *name;
    char ph;
} DiagTraceEvent;

typedef struct DiagState {
    bool initialized;
    DiagMode mode;
    char output_dir[512];
    char trace_out_path[512];
    double stutter_threshold_ms;
    uint64_t long_wait_threshold_ms;
    uint32_t periodic_flush_ms;
    bool enable_anomaly_capture;
    uint64_t start_ns;
    uint64_t last_periodic_flush_ns;
    DiagAddrFormatFn addr_format_fn;
    void *addr_format_ctx;
    DiagRdocTriggerFn rdoc_trigger_fn;
    void *rdoc_trigger_ctx;

    /* 1. Frame Profiler */
    DiagFrameRecord frames[DIAG_FRAME_CAP];
    size_t frame_write_idx;
    size_t frame_count;
    uint64_t total_frames;
    uint64_t stutter_count;
    uint64_t frame_open_ns;
    uint64_t cur_stage_ns[DIAG_STAGE_COUNT];
    uint64_t total_stage_ns[DIAG_STAGE_COUNT];
    uint64_t critical_stage_counts[DIAG_STAGE_COUNT];
    uint64_t last_gpu_frame_ns;
    uint64_t gpu_frame_samples[DIAG_FRAME_CAP];
    size_t gpu_frame_write_idx;
    size_t gpu_frame_count;
    uint64_t last_flip_ns;
    double inter_flip_jitter_sum_ms;
    uint64_t inter_flip_jitter_count;
    double last_inter_flip_ms;

    /* 2. Thread Profiler */
    DiagThreadEntry threads[DIAG_MAX_THREADS];
    size_t thread_count;

    /* 3. Synchronization Tracker */
    DiagSyncObj sync_objs[DIAG_MAX_SYNC_OBJS];
    uint64_t sync_acquires[DIAG_SYNC_COUNT];
    uint64_t sync_contentions[DIAG_SYNC_COUNT];
    uint64_t sync_waits[DIAG_SYNC_COUNT];
    uint64_t sync_timeouts[DIAG_SYNC_COUNT];
    uint64_t sync_signals[DIAG_SYNC_COUNT];
    uint64_t sync_wait_ns[DIAG_SYNC_COUNT];
    uint64_t sync_max_wait_ns[DIAG_SYNC_COUNT];
    uint64_t deadlocks_detected;
    uint64_t long_waits_detected;

    /* 4. API Compatibility Tracker */
    DiagApiEntry apis[DIAG_MAX_API_ENTRIES];
    size_t api_count;
    DiagMissingApi missing_apis[DIAG_MAX_MISSING_APIS];
    size_t missing_api_count;

    /* 5. GPU Profiler */
    _Atomic uint64_t pm4_opcode_counts[256];
    _Atomic uint64_t pm4_stream_errors;
    _Atomic uint64_t pm4_zero_pads;
    _Atomic uint64_t pm4_unknown_opcodes;
    _Atomic uint64_t pm4_dispatches_total;
    _Atomic uint64_t pm4_dispatches_fast_clear;
    _Atomic uint64_t pm4_dispatches_ignored;
    _Atomic uint64_t gnm_submits;
    _Atomic uint64_t gnm_submit_errors;
    _Atomic uint64_t gnm_dcbs_total;
    _Atomic uint32_t gnm_max_dcbs;
    _Atomic uint64_t render_passes;
    _Atomic uint64_t draws_executed;
    _Atomic uint64_t draws_skipped[DIAG_DRAW_SKIP_COUNT];
    _Atomic uint64_t vk_compute_dispatches;
    _Atomic uint64_t cb_resolves;
    _Atomic uint64_t rt_clears;
    _Atomic uint64_t barriers[DIAG_BARRIER_COUNT];
    _Atomic uint64_t vk_queue_submits;
    _Atomic uint64_t vk_fence_waits;
    _Atomic uint64_t vk_fence_wait_ns;
    _Atomic uint64_t vk_queue_wait_idles;
    _Atomic uint64_t vk_presents_rt;
    _Atomic uint64_t vk_presents_fallback;
    _Atomic uint64_t vk_swapchain_recreates;
    _Atomic uint64_t vk_val_errors;
    _Atomic uint64_t vk_val_warnings;
    _Atomic uint64_t vk_val_perf_warnings;
    DiagVkValMsg vk_val_msgs[DIAG_MAX_VK_VAL_MSGS];
    size_t vk_val_msg_count;
    char last_gnm_marker[64];

    /* 6. Shader / Pipeline Tracker */
    uint64_t sh_compile_ok[DIAG_SH_COUNT];
    uint64_t sh_compile_fail[DIAG_SH_COUNT];
    uint64_t sh_compile_fallback[DIAG_SH_COUNT];
    uint64_t sh_cache_hits[DIAG_SH_COUNT];
    uint64_t sh_cache_misses[DIAG_SH_COUNT];
    uint64_t sh_recompiles[DIAG_SH_COUNT];
    uint64_t sh_compile_ns[DIAG_SH_COUNT];
    uint64_t sh_max_compile_ns[DIAG_SH_COUNT];
    DiagShaderEntry shaders[DIAG_MAX_SHADERS];
    DiagShaderAddrMap shader_addrs[DIAG_MAX_SHADER_ADDRS];
    DiagUnsupOp unsup_ops[DIAG_MAX_UNSUP_OPS];
    uint64_t gfx_pipelines_created;
    uint64_t cs_pipelines_created;
    uint64_t pipeline_create_ns;
    uint64_t pipeline_cache_hits;
    uint64_t pipeline_cache_misses;

    /* 7. Render Target & State Inspector */
    DiagRtEntry rts[DIAG_MAX_RTS];
    _Atomic uint64_t draws_with_mrt;
    _Atomic uint64_t mrt_slot_usage[8];
    _Atomic uint64_t draws_cb_mask_gt_1;
    _Atomic uint64_t cb_format_hist[32];
    _Atomic uint64_t invalid_vp_draws;
    _Atomic uint64_t neg_vp_h_draws;
    _Atomic uint64_t zero_scissor_draws;
    _Atomic uint64_t clamped_scissor_draws;
    _Atomic uint64_t tsharp_accepted;
    _Atomic uint64_t tsharp_rejected[DIAG_TSHARP_REJ_COUNT];
    _Atomic uint64_t tex_tiling_hist[32];
    _Atomic uint64_t tex_format_hist[64];
    _Atomic uint64_t tex_detile_ns;

    /* 8. Memory / Resource Tracker */
    _Atomic uint64_t vmem_direct_allocs;
    _Atomic uint64_t vmem_direct_alloc_bytes;
    _Atomic uint64_t vmem_direct_releases;
    _Atomic uint64_t vmem_direct_release_bytes;
    _Atomic uint64_t vmem_flex_maps;
    _Atomic uint64_t vmem_flex_map_bytes;
    _Atomic uint64_t vmem_pool_commit_bytes;
    _Atomic uint64_t vmem_unmaps;
    _Atomic uint64_t vmem_mprotects;
    _Atomic uint64_t veh_counts[6];
    _Atomic uint64_t vma_buf_allocs;
    _Atomic uint64_t vma_buf_frees;
    _Atomic uint64_t vma_buf_live_bytes;
    _Atomic uint64_t vma_img_allocs;
    _Atomic uint64_t vma_img_frees;
    _Atomic uint64_t vma_img_live_bytes;
    _Atomic uint64_t vma_peak_bytes;
    _Atomic uint64_t vma_budget_usage_bytes;
    _Atomic uint64_t vma_budget_total_bytes;
    _Atomic uint64_t cache_buf_hits;
    _Atomic uint64_t cache_buf_misses;
    _Atomic uint64_t cache_buf_subslice;
    _Atomic uint64_t cache_buf_evictions;
    _Atomic uint64_t frame_ring_peak_bytes;
    _Atomic uint64_t frame_ring_flushes;
    _Atomic uint64_t desc_sets_alloc;
    _Atomic uint64_t desc_updates;
    _Atomic uint64_t desc_pool_resets;
    _Atomic uint64_t dummy_ssbo_binds;
    _Atomic uint64_t dummy_tex_binds;

    /* 9. Transfer / I/O Profiler */
    _Atomic uint64_t xfer_counts[4];
    _Atomic uint64_t xfer_bytes[4];
    _Atomic uint64_t xfer_ns[4];
    _Atomic uint64_t dma_total;
    _Atomic uint64_t dma_shader_prefetch;
    _Atomic uint64_t dma_general_ignored;
    _Atomic uint64_t dma_general_ignored_bytes;
    _Atomic uint64_t vfs_ops[7];
    _Atomic uint64_t vfs_errs[7];
    _Atomic uint64_t vfs_bytes[7];
    _Atomic uint64_t vfs_ns[7];
    DiagHotFile hot_files[DIAG_MAX_HOT_FILES];
    _Atomic uint64_t ajm_calls;
    _Atomic uint64_t ajm_bytes;
    _Atomic uint64_t ajm_ns;
    _Atomic uint64_t ajm_errors;
    _Atomic uint64_t imagedec_calls;
    _Atomic uint64_t imagedec_errors;

    /* 10. Timing Profiler */
    _Atomic uint64_t clk_queries[4];
    _Atomic uint64_t sleep_calls;
    _Atomic uint64_t sleep_req_ns;
    _Atomic uint64_t sleep_actual_ns;
    _Atomic uint64_t sleep_overshoot_ns;
    _Atomic uint64_t sleep_max_overshoot_ns;
    _Atomic uint64_t sleep_overshoot_gt5ms;
    int32_t flip_rate_setting;
    char present_mode_name[48];
    _Atomic uint64_t missed_16ms_frames;
    _Atomic uint64_t missed_33ms_frames;

    /* Anomalies */
    _Atomic uint64_t anomaly_counts[DIAG_ANOMALY_COUNT];
    uint32_t anomaly_logged[DIAG_ANOMALY_COUNT];

    /* Trace ring (FULL mode) */
    DiagTraceEvent *trace_ring;
    _Atomic uint64_t trace_write_idx;
} DiagState;

static DiagState g_diag;
static _Thread_local int tl_thread_slot = -1;
static _Thread_local bool tl_in_diag_anomaly = false;

/* ============================================================================
 * Helpers
 * ============================================================================ */
static uint64_t fnv1a_str(const char *s, uint64_t seed) {
    uint64_t h = seed;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_u64(uint64_t v, uint64_t seed) {
    uint64_t h = seed ^ v;
    h *= 1099511628211ULL;
    h ^= (h >> 30);
    return h;
}

static void ensure_dir_recursive(const char *path) {
    if (!path || !*path) return;
    char tmp[512];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    size_t len = strlen(tmp);
    for (size_t i = 1; i < len; ++i) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i];
            tmp[i] = '\0';
            (void)diag_mkdir(tmp);
            tmp[i] = c;
        }
    }
    (void)diag_mkdir(tmp);
}

static void format_addr(uint64_t addr, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (addr == 0u) {
        snprintf(out, cap, "0x0");
        return;
    }
    if (g_diag.addr_format_fn) {
        g_diag.addr_format_fn(g_diag.addr_format_ctx, addr, out, cap);
        return;
    }
    snprintf(out, cap, "0x%llx", (unsigned long long)addr);
}

static void json_escape(FILE *fp, const char *s) {
    if (!s) { fputs("", fp); return; }
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        switch (*p) {
        case '\"': fputs("\\\"", fp); break;
        case '\\': fputs("\\\\", fp); break;
        case '\b': fputs("\\b", fp); break;
        case '\f': fputs("\\f", fp); break;
        case '\n': fputs("\\n", fp); break;
        case '\r': fputs("\\r", fp); break;
        case '\t': fputs("\\t", fp); break;
        default:
            if (*p < 0x20u) {
                fprintf(fp, "\\u%04x", (unsigned)(*p));
            } else {
                fputc((int)(*p), fp);
            }
            break;
        }
    }
}

static void atomic_max_u64(_Atomic uint64_t *dst, uint64_t val) {
    uint64_t cur = atomic_load_explicit(dst, memory_order_relaxed);
    while (val > cur &&
           !atomic_compare_exchange_weak_explicit(dst, &cur, val,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
    }
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

static void compute_percentiles_u64(const uint64_t *samples, size_t n, DiagPercentiles *out) {
    memset(out, 0, sizeof(*out));
    if (!samples || n == 0) return;
    uint64_t *sorted = (uint64_t *)malloc(n * sizeof(uint64_t));
    if (!sorted) return;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sorted[i] = samples[i];
        sum += (double)samples[i];
    }
    qsort(sorted, n, sizeof(sorted[0]), cmp_u64);
    out->sample_count = n;
    out->min_ms  = (double)sorted[0] / 1e6;
    out->p50_ms  = (double)sorted[(size_t)ceil(0.50 * (double)(n - 1))] / 1e6;
    out->p95_ms  = (double)sorted[(size_t)ceil(0.95 * (double)(n - 1))] / 1e6;
    out->p99_ms  = (double)sorted[(size_t)ceil(0.99 * (double)(n - 1))] / 1e6;
    out->p999_ms = (double)sorted[(size_t)ceil(0.999 * (double)(n - 1))] / 1e6;
    out->max_ms  = (double)sorted[n - 1] / 1e6;
    out->mean_ms = (sum / (double)n) / 1e6;
    free(sorted);
}

/* ============================================================================
 * Name Helpers
 * ============================================================================ */
const char *diag_mode_name(DiagMode mode) {
    switch (mode) {
    case DIAG_MODE_OFF:   return "OFF";
    case DIAG_MODE_LIGHT: return "LIGHT";
    case DIAG_MODE_FULL:  return "FULL";
    default:              return "UNKNOWN";
    }
}

bool diag_mode_from_string(const char *s, DiagMode *out) {
    if (!s || !out) return false;
    if (strcmp(s, "off") == 0 || strcmp(s, "OFF") == 0 || strcmp(s, "0") == 0) {
        *out = DIAG_MODE_OFF; return true;
    }
    if (strcmp(s, "light") == 0 || strcmp(s, "LIGHT") == 0 || strcmp(s, "1") == 0) {
        *out = DIAG_MODE_LIGHT; return true;
    }
    if (strcmp(s, "full") == 0 || strcmp(s, "FULL") == 0 || strcmp(s, "2") == 0) {
        *out = DIAG_MODE_FULL; return true;
    }
    return false;
}

const char *diag_stage_name(DiagFrameStage st) {
    switch (st) {
    case DIAG_STAGE_PM4_PARSE:       return "pm4_parse";
    case DIAG_STAGE_DRAW_ENCODE:     return "draw_encode";
    case DIAG_STAGE_SHADER_COMPILE:  return "shader_compile";
    case DIAG_STAGE_PIPELINE_CREATE: return "pipeline_create";
    case DIAG_STAGE_TEX_UPLOAD:      return "tex_upload";
    case DIAG_STAGE_BUF_UPLOAD:      return "buf_upload";
    case DIAG_STAGE_DESC_UPDATE:     return "desc_update";
    case DIAG_STAGE_VK_SUBMIT_WAIT:  return "vk_submit_wait";
    case DIAG_STAGE_VK_PRESENT:      return "vk_present";
    case DIAG_STAGE_VFS_IO:          return "vfs_io";
    case DIAG_STAGE_SYNC_WAIT:       return "sync_wait";
    case DIAG_STAGE_GPU_ACTIVE:      return "gpu_active";
    default:                         return "unknown";
    }
}

const char *diag_sync_kind_name(DiagSyncKind k) {
    switch (k) {
    case DIAG_SYNC_MUTEX:      return "mutex";
    case DIAG_SYNC_COND:       return "cond";
    case DIAG_SYNC_RWLOCK:     return "rwlock";
    case DIAG_SYNC_SEMA:       return "sema";
    case DIAG_SYNC_EQUEUE:     return "equeue";
    case DIAG_SYNC_EVENT_FLAG: return "event_flag";
    case DIAG_SYNC_GPU_FENCE:  return "gpu_fence";
    case DIAG_SYNC_PM4_EOP:    return "pm4_eop";
    default:                   return "unknown";
    }
}

const char *diag_api_status_name(DiagApiStatus s) {
    switch (s) {
    case DIAG_API_IMPLEMENTED: return "IMPLEMENTED";
    case DIAG_API_PARTIAL:     return "PARTIAL";
    case DIAG_API_STUB:        return "STUB";
    case DIAG_API_MISSING:     return "MISSING";
    default:                   return "UNKNOWN";
    }
}

const char *diag_skip_reason_name(DiagDrawSkipReason r) {
    switch (r) {
    case DIAG_DRAW_SKIP_NOT_READY:              return "not_ready";
    case DIAG_DRAW_SKIP_ZERO_INDEX_OR_INDIRECT: return "zero_index_or_indirect";
    case DIAG_DRAW_SKIP_NO_COLOR_OR_DEPTH:      return "no_color_or_depth";
    case DIAG_DRAW_SKIP_RT_FAIL:                return "rt_fail";
    case DIAG_DRAW_SKIP_SHADER_FAIL:            return "shader_fail";
    case DIAG_DRAW_SKIP_PIPELINE_FAIL:          return "pipeline_fail";
    case DIAG_DRAW_SKIP_INDEX_BUF_FAIL:         return "index_buf_fail";
    case DIAG_DRAW_SKIP_DESC_ALLOC_FAIL:        return "desc_alloc_fail";
    case DIAG_DRAW_SKIP_CMD_FAIL:               return "cmd_fail";
    default:                                    return "unknown";
    }
}

const char *diag_anomaly_name(DiagAnomalyKind k) {
    switch (k) {
    case DIAG_ANOMALY_STUTTER:                 return "STUTTER";
    case DIAG_ANOMALY_DEADLOCK:                return "DEADLOCK";
    case DIAG_ANOMALY_LONG_WAIT:               return "LONG_WAIT";
    case DIAG_ANOMALY_PM4_ERROR:               return "PM4_ERROR";
    case DIAG_ANOMALY_PM4_UNKNOWN:             return "PM4_UNKNOWN";
    case DIAG_ANOMALY_COMPUTE_DROPPED:         return "COMPUTE_DROPPED";
    case DIAG_ANOMALY_MRT_UNSUPPORTED:         return "MRT_UNSUPPORTED";
    case DIAG_ANOMALY_SHADER_UNSUPPORTED_OP:   return "SHADER_UNSUPPORTED_OP";
    case DIAG_ANOMALY_SHADER_FALLBACK:         return "SHADER_FALLBACK";
    case DIAG_ANOMALY_API_MISSING:             return "API_MISSING";
    case DIAG_ANOMALY_API_STUB_OR_FAIL:        return "API_STUB_OR_FAIL";
    case DIAG_ANOMALY_VK_VALIDATION:           return "VK_VALIDATION";
    case DIAG_ANOMALY_SLEEP_OVERSHOOT:         return "SLEEP_OVERSHOOT";
    case DIAG_ANOMALY_INVALID_VIEWPORT_SCISSOR:return "INVALID_VP_SCISSOR";
    case DIAG_ANOMALY_TSHARP_REJECT:           return "TSHARP_REJECT";
    default:                                   return "UNKNOWN";
    }
}

static const char *thread_kind_name(DiagThreadKind k) {
    switch (k) {
    case DIAG_THREAD_GUEST:       return "guest";
    case DIAG_THREAD_HOST_MAIN:   return "host_main";
    case DIAG_THREAD_HOST_AUDIO:  return "host_audio";
    case DIAG_THREAD_HOST_WORKER: return "host_worker";
    default:                      return "unknown";
    }
}

static const char *thread_state_name(DiagThreadState s) {
    switch (s) {
    case DIAG_TSTATE_RUNNING:     return "RUNNING";
    case DIAG_TSTATE_WAIT_MUTEX:  return "WAIT_MUTEX";
    case DIAG_TSTATE_WAIT_COND:   return "WAIT_COND";
    case DIAG_TSTATE_WAIT_RWLOCK: return "WAIT_RWLOCK";
    case DIAG_TSTATE_WAIT_SEMA:   return "WAIT_SEMA";
    case DIAG_TSTATE_WAIT_EQUEUE: return "WAIT_EQUEUE";
    case DIAG_TSTATE_WAIT_GPU:    return "WAIT_GPU";
    case DIAG_TSTATE_WAIT_IO:     return "WAIT_IO";
    case DIAG_TSTATE_SLEEPING:    return "SLEEPING";
    case DIAG_TSTATE_EXITED:      return "EXITED";
    default:                      return "UNKNOWN";
    }
}

static const char *shader_stage_name(DiagShaderStage st) {
    switch (st) {
    case DIAG_SH_VS: return "VS";
    case DIAG_SH_PS: return "PS";
    case DIAG_SH_CS: return "CS";
    case DIAG_SH_GS: return "GS";
    default:         return "?";
    }
}

static const char *barrier_kind_name(DiagBarrierKind k) {
    switch (k) {
    case DIAG_BARRIER_LAYOUT_TRANSITION: return "layout_transition";
    case DIAG_BARRIER_COLOR_SELF_HAZARD: return "color_self_hazard";
    case DIAG_BARRIER_DEPTH_SELF_HAZARD: return "depth_self_hazard";
    case DIAG_BARRIER_RESOLVE:           return "resolve";
    case DIAG_BARRIER_TEX_UPLOAD:        return "tex_upload";
    case DIAG_BARRIER_PRESENT:           return "present";
    case DIAG_BARRIER_READBACK:          return "readback";
    default:                             return "unknown";
    }
}

/* ============================================================================
 * Lifecycle
 * ============================================================================ */
void diag_config_default(DiagConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = DIAG_MODE_OFF;
    const char *env_mode = getenv("MLB17_PROFILE_MODE");
    if (env_mode && *env_mode) {
        (void)diag_mode_from_string(env_mode, &cfg->mode);
    }
    cfg->output_dir = "mlb17_userdata/diag";
    cfg->trace_out_path = NULL;
    cfg->stutter_threshold_ms = 33.333;
    cfg->long_wait_threshold_ms = 2000u;
    cfg->periodic_flush_ms = 0u;
    cfg->enable_anomaly_capture = true;
}

static void close_thread_handles_locked(void) {
#ifdef _WIN32
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        if (g_diag.threads[i].os_handle) {
            CloseHandle((HANDLE)g_diag.threads[i].os_handle);
            g_diag.threads[i].os_handle = NULL;
        }
    }
#endif
}

static void diag_clear_data_locked(void) {
    close_thread_handles_locked();
    DiagTraceEvent *ring = g_diag.trace_ring;
    DiagMode mode = g_diag.mode;
    char out_dir[512], trace_path[512];
    memcpy(out_dir, g_diag.output_dir, sizeof(out_dir));
    memcpy(trace_path, g_diag.trace_out_path, sizeof(trace_path));
    double stutter_ms = g_diag.stutter_threshold_ms;
    uint64_t long_wait_ms = g_diag.long_wait_threshold_ms;
    uint32_t periodic_ms = g_diag.periodic_flush_ms;
    bool anom = g_diag.enable_anomaly_capture;
    DiagAddrFormatFn fmt_fn = g_diag.addr_format_fn;
    void *fmt_ctx = g_diag.addr_format_ctx;
    DiagRdocTriggerFn rd_fn = g_diag.rdoc_trigger_fn;
    void *rd_ctx = g_diag.rdoc_trigger_ctx;
    bool init = g_diag.initialized;

    memset(&g_diag, 0, sizeof(g_diag));
    g_diag.trace_ring = ring;
    g_diag.initialized = init;
    g_diag.mode = mode;
    memcpy(g_diag.output_dir, out_dir, sizeof(out_dir));
    memcpy(g_diag.trace_out_path, trace_path, sizeof(trace_path));
    g_diag.stutter_threshold_ms = stutter_ms;
    g_diag.long_wait_threshold_ms = long_wait_ms;
    g_diag.periodic_flush_ms = periodic_ms;
    g_diag.enable_anomaly_capture = anom;
    g_diag.addr_format_fn = fmt_fn;
    g_diag.addr_format_ctx = fmt_ctx;
    g_diag.rdoc_trigger_fn = rd_fn;
    g_diag.rdoc_trigger_ctx = rd_ctx;
    g_diag.start_ns = plat_time_ns();
    g_diag.last_periodic_flush_ns = g_diag.start_ns;
    strncpy(g_diag.present_mode_name, "unknown", sizeof(g_diag.present_mode_name) - 1);
    tl_thread_slot = -1;
}

void diag_init(const DiagConfig *cfg) {
    DiagConfig def;
    if (!cfg) {
        diag_config_default(&def);
        cfg = &def;
    }
    diag_lock();
    if (g_diag.trace_ring) {
        free(g_diag.trace_ring);
        g_diag.trace_ring = NULL;
    }
    close_thread_handles_locked();
    memset(&g_diag, 0, sizeof(g_diag));
    g_diag.mode = cfg->mode;
    g_diag.stutter_threshold_ms = cfg->stutter_threshold_ms > 0.0 ? cfg->stutter_threshold_ms : 33.333;
    g_diag.long_wait_threshold_ms = cfg->long_wait_threshold_ms > 0u ? cfg->long_wait_threshold_ms : 2000u;
    g_diag.periodic_flush_ms = cfg->periodic_flush_ms;
    g_diag.enable_anomaly_capture = cfg->enable_anomaly_capture;
    g_diag.addr_format_fn = cfg->addr_format_fn;
    g_diag.addr_format_ctx = cfg->addr_format_ctx;
    g_diag.rdoc_trigger_fn = cfg->rdoc_anomaly_trigger_fn;
    g_diag.rdoc_trigger_ctx = cfg->rdoc_anomaly_ctx;

    const char *dir = (cfg->output_dir && *cfg->output_dir) ? cfg->output_dir : "mlb17_userdata/diag";
    strncpy(g_diag.output_dir, dir, sizeof(g_diag.output_dir) - 1);
    if (cfg->trace_out_path && *cfg->trace_out_path) {
        strncpy(g_diag.trace_out_path, cfg->trace_out_path, sizeof(g_diag.trace_out_path) - 1);
    } else {
        snprintf(g_diag.trace_out_path, sizeof(g_diag.trace_out_path), "%s/diag_trace.json", g_diag.output_dir);
    }
    strncpy(g_diag.present_mode_name, "unknown", sizeof(g_diag.present_mode_name) - 1);

    if (cfg->mode == DIAG_MODE_FULL) {
        g_diag.trace_ring = (DiagTraceEvent *)calloc(DIAG_TRACE_CAP, sizeof(DiagTraceEvent));
    }
    if (cfg->mode != DIAG_MODE_OFF) {
        ensure_dir_recursive(g_diag.output_dir);
        char anom_path[600];
        snprintf(anom_path, sizeof(anom_path), "%s/diag_anomalies.log", g_diag.output_dir);
        FILE *afp = fopen(anom_path, "w");
        if (afp) fclose(afp);
    }

    g_diag.start_ns = plat_time_ns();
    g_diag.last_periodic_flush_ns = g_diag.start_ns;
    g_diag.initialized = true;
    g_diag_mode_fast = (uint32_t)cfg->mode;
    tl_thread_slot = -1;
    diag_unlock();
}

void diag_shutdown(void) {
    diag_lock();
    if (!g_diag.initialized) {
        diag_unlock();
        return;
    }
    g_diag_mode_fast = (uint32_t)DIAG_MODE_OFF;
    close_thread_handles_locked();
    free(g_diag.trace_ring);
    g_diag.trace_ring = NULL;
    g_diag.initialized = false;
    diag_unlock();
}

void diag_reset(void) {
    diag_lock();
    diag_clear_data_locked();
    diag_unlock();
}

void diag_set_mode(DiagMode mode) {
    diag_lock();
    g_diag.mode = mode;
    if (mode == DIAG_MODE_FULL && !g_diag.trace_ring) {
        g_diag.trace_ring = (DiagTraceEvent *)calloc(DIAG_TRACE_CAP, sizeof(DiagTraceEvent));
    }
    if (mode != DIAG_MODE_OFF && g_diag.output_dir[0]) {
        ensure_dir_recursive(g_diag.output_dir);
    }
    g_diag_mode_fast = (uint32_t)mode;
    diag_unlock();
}

DiagMode diag_get_mode(void) {
    return (DiagMode)g_diag_mode_fast;
}

const char *diag_get_output_dir(void) {
    return g_diag.output_dir[0] ? g_diag.output_dir : "mlb17_userdata/diag";
}

void diag_set_addr_formatter(DiagAddrFormatFn fn, void *ctx) {
    diag_lock();
    g_diag.addr_format_fn = fn;
    g_diag.addr_format_ctx = ctx;
    diag_unlock();
}

void diag_set_rdoc_trigger(DiagRdocTriggerFn fn, void *ctx) {
    diag_lock();
    g_diag.rdoc_trigger_fn = fn;
    g_diag.rdoc_trigger_ctx = ctx;
    diag_unlock();
}

/* ============================================================================
 * Trace Events (lock-free ring write in FULL mode)
 * ============================================================================ */
void diag_trace_event(char ph, const char *cat, const char *name,
                      uint64_t ts_ns, uint64_t dur_ns,
                      uint64_t arg0, uint64_t arg1) {
    if (g_diag_mode_fast < (uint32_t)DIAG_MODE_FULL || !g_diag.trace_ring) return;
    uint64_t idx = atomic_fetch_add_explicit(&g_diag.trace_write_idx, 1u, memory_order_relaxed);
    DiagTraceEvent *ev = &g_diag.trace_ring[idx % DIAG_TRACE_CAP];
    ev->ts_ns = ts_ns;
    ev->dur_ns = dur_ns;
    ev->tid = plat_thread_current_id();
    ev->arg0 = arg0;
    ev->arg1 = arg1;
    ev->cat = cat ? cat : "core";
    ev->name = name ? name : "event";
    ev->ph = ph;
}

/* ============================================================================
 * Anomalies
 * ============================================================================ */
void diag_record_anomaly(DiagAnomalyKind kind, const char *subsystem, const char *fmt, ...) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_ANOMALY_COUNT) return;
    uint64_t total = atomic_fetch_add_explicit(&g_diag.anomaly_counts[kind], 1u, memory_order_relaxed) + 1u;
    if (!g_diag.enable_anomaly_capture || tl_in_diag_anomaly) return;
    if (total > DIAG_ANOMALY_LOG_LIMIT) return;

    tl_in_diag_anomaly = true;
    char msg[512];
    msg[0] = '\0';
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    }

    uint64_t elapsed_ms = (plat_time_ns() - g_diag.start_ns) / 1000000ULL;
    uint64_t tid = plat_thread_current_id();
    char log_path[600];
    snprintf(log_path, sizeof(log_path), "%s/diag_anomalies.log",
             g_diag.output_dir[0] ? g_diag.output_dir : ".");

    diag_lock();
    bool do_write = (g_diag.anomaly_logged[kind] < DIAG_ANOMALY_LOG_LIMIT);
    if (do_write) g_diag.anomaly_logged[kind]++;
    DiagRdocTriggerFn rd_fn = g_diag.rdoc_trigger_fn;
    void *rd_ctx = g_diag.rdoc_trigger_ctx;
    bool trigger_rdoc = (g_diag.mode == DIAG_MODE_FULL && rd_fn != NULL &&
                         (kind == DIAG_ANOMALY_DEADLOCK || kind == DIAG_ANOMALY_PM4_ERROR));
    if (do_write) {
        FILE *fp = fopen(log_path, "a");
        if (fp) {
            fprintf(fp, "[+%llums][T%llu][%s][%s #%llu] %s\n",
                    (unsigned long long)elapsed_ms,
                    (unsigned long long)tid,
                    subsystem ? subsystem : "core",
                    diag_anomaly_name(kind),
                    (unsigned long long)total,
                    msg);
            fclose(fp);
        }
    }
    diag_unlock();

    if (trigger_rdoc && total == 1u) {
        rd_fn(rd_ctx, diag_anomaly_name(kind));
    }
    tl_in_diag_anomaly = false;
}

/* ============================================================================
 * 1. Frame Profiler
 * ============================================================================ */
void diag_frame_begin(void) {
    if (!diag_is_enabled()) return;
    diag_lock();
    g_diag.frame_open_ns = plat_time_ns();
    memset(g_diag.cur_stage_ns, 0, sizeof(g_diag.cur_stage_ns));
    diag_unlock();
}

void diag_frame_add_stage_ns(DiagFrameStage stage, uint64_t ns) {
    if (!diag_is_enabled() || (uint32_t)stage >= (uint32_t)DIAG_STAGE_COUNT || ns == 0u) return;
    diag_lock();
    g_diag.cur_stage_ns[stage] += ns;
    g_diag.total_stage_ns[stage] += ns;
    diag_unlock();
}

void diag_frame_record_gpu_ns(uint64_t gpu_ns) {
    if (!diag_is_enabled() || gpu_ns == 0u) return;
    diag_lock();
    g_diag.last_gpu_frame_ns = gpu_ns;
    g_diag.cur_stage_ns[DIAG_STAGE_GPU_ACTIVE] += gpu_ns;
    g_diag.total_stage_ns[DIAG_STAGE_GPU_ACTIVE] += gpu_ns;
    size_t idx = g_diag.gpu_frame_write_idx % DIAG_FRAME_CAP;
    g_diag.gpu_frame_samples[idx] = gpu_ns;
    g_diag.gpu_frame_write_idx++;
    if (g_diag.gpu_frame_count < DIAG_FRAME_CAP) g_diag.gpu_frame_count++;
    diag_unlock();
    diag_trace_event('X', "gpu", "gpu_frame", plat_time_ns() - gpu_ns, gpu_ns, 0, 0);
}

static void record_frame_locked(uint64_t flip_index, uint64_t wall_ns) {
    DiagFrameRecord *rec = &g_diag.frames[g_diag.frame_write_idx % DIAG_FRAME_CAP];
    memset(rec, 0, sizeof(*rec));
    rec->flip_index = flip_index;
    rec->wall_ns = wall_ns;
    rec->gpu_ns = g_diag.last_gpu_frame_ns;
    g_diag.last_gpu_frame_ns = 0u;

    uint64_t cpu_active = 0u;
    uint64_t cpu_wait = 0u;
    uint64_t best_ns = 0u;
    uint32_t best_stage = DIAG_STAGE_PM4_PARSE;
    for (uint32_t i = 0; i < (uint32_t)DIAG_STAGE_COUNT; ++i) {
        rec->stage_ns[i] = g_diag.cur_stage_ns[i];
        if (i == DIAG_STAGE_VK_SUBMIT_WAIT || i == DIAG_STAGE_SYNC_WAIT || i == DIAG_STAGE_VK_PRESENT) {
            cpu_wait += rec->stage_ns[i];
        } else if (i != DIAG_STAGE_GPU_ACTIVE) {
            cpu_active += rec->stage_ns[i];
        }
        if (rec->stage_ns[i] > best_ns) {
            best_ns = rec->stage_ns[i];
            best_stage = i;
        }
    }
    rec->cpu_active_ns = cpu_active;
    rec->cpu_wait_ns = cpu_wait;
    rec->critical_stage = best_stage;
    if (best_ns > 0u) {
        g_diag.critical_stage_counts[best_stage]++;
    }

    g_diag.frame_write_idx++;
    if (g_diag.frame_count < DIAG_FRAME_CAP) g_diag.frame_count++;
    g_diag.total_frames++;

    double ms = (double)wall_ns / 1e6;
    if (ms > 16.667) atomic_fetch_add_explicit(&g_diag.missed_16ms_frames, 1u, memory_order_relaxed);
    if (ms > 33.333) atomic_fetch_add_explicit(&g_diag.missed_33ms_frames, 1u, memory_order_relaxed);
    if (g_diag.last_inter_flip_ms > 0.0) {
        g_diag.inter_flip_jitter_sum_ms += fabs(ms - g_diag.last_inter_flip_ms);
        g_diag.inter_flip_jitter_count++;
    }
    g_diag.last_inter_flip_ms = ms;

    memset(g_diag.cur_stage_ns, 0, sizeof(g_diag.cur_stage_ns));
}

void diag_frame_record_wall_ns(uint64_t wall_ns) {
    if (!diag_is_enabled() || wall_ns == 0u) return;
    bool stutter = false;
    uint64_t fidx = 0;
    diag_lock();
    fidx = g_diag.total_frames + 1u;
    record_frame_locked(fidx, wall_ns);
    if ((double)wall_ns / 1e6 > g_diag.stutter_threshold_ms) {
        g_diag.stutter_count++;
        stutter = true;
    }
    diag_unlock();
    if (stutter && g_diag.mode == DIAG_MODE_FULL) {
        diag_record_anomaly(DIAG_ANOMALY_STUTTER, "frame",
                            "frame=%llu wall=%.2f ms (threshold=%.2f ms)",
                            (unsigned long long)fidx,
                            (double)wall_ns / 1e6,
                            g_diag.stutter_threshold_ms);
    }
}

void diag_frame_end(uint64_t flip_index) {
    if (!diag_is_enabled()) return;
    uint64_t now = plat_time_ns();
    uint64_t wall_ns = 0u;
    bool stutter = false;
    uint32_t crit = 0u;
    double thresh = 0.0;
    diag_lock();
    if (g_diag.last_flip_ns > 0u && now > g_diag.last_flip_ns) {
        wall_ns = now - g_diag.last_flip_ns;
        record_frame_locked(flip_index, wall_ns);
        crit = g_diag.frames[(g_diag.frame_write_idx - 1u) % DIAG_FRAME_CAP].critical_stage;
        thresh = g_diag.stutter_threshold_ms;
        if ((double)wall_ns / 1e6 > thresh) {
            g_diag.stutter_count++;
            stutter = true;
        }
    }
    g_diag.last_flip_ns = now;
    g_diag.frame_open_ns = now;
    diag_unlock();

    if (wall_ns > 0u) {
        diag_trace_event('X', "frame", "video_out_flip", now - wall_ns, wall_ns, flip_index, crit);
        if (stutter && g_diag.mode == DIAG_MODE_FULL) {
            diag_record_anomaly(DIAG_ANOMALY_STUTTER, "frame",
                                "flip=%llu wall=%.2f ms critical=%s",
                                (unsigned long long)flip_index,
                                (double)wall_ns / 1e6,
                                diag_stage_name((DiagFrameStage)crit));
        }
    }
    diag_maybe_periodic_flush();
}

/* ============================================================================
 * 2. Thread Profiler
 * ============================================================================ */
static int find_or_alloc_thread_slot_locked(uint64_t tid) {
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        if (g_diag.threads[i].os_tid == tid) return (int)i;
    }
    if (g_diag.thread_count >= DIAG_MAX_THREADS) return -1;
    int idx = (int)g_diag.thread_count++;
    DiagThreadEntry *te = &g_diag.threads[idx];
    memset(te, 0, sizeof(*te));
    te->active = true;
    te->os_tid = tid;
    te->created_ns = plat_time_ns();
    te->last_cpu = plat_thread_get_cpu_index();
    te->requested_affinity = plat_thread_get_affinity_mask();
    te->current_state = DIAG_TSTATE_RUNNING;
    snprintf(te->name, sizeof(te->name), "T%llu", (unsigned long long)tid);
#ifdef _WIN32
    HANDLE dup = NULL;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                        GetCurrentProcess(), &dup,
                        THREAD_QUERY_INFORMATION, FALSE, 0)) {
        te->os_handle = dup;
    }
#endif
    return idx;
}

static int ensure_current_thread_slot_locked(void) {
    uint64_t tid = plat_thread_current_id();
    if (tl_thread_slot >= 0 && (size_t)tl_thread_slot < g_diag.thread_count &&
        g_diag.threads[tl_thread_slot].os_tid == tid) {
        return tl_thread_slot;
    }
    int idx = find_or_alloc_thread_slot_locked(tid);
    tl_thread_slot = idx;
    return idx;
}

void diag_thread_register(DiagThreadKind kind, const char *name, uint64_t entry_addr) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[idx];
        te->kind = kind;
        te->entry_addr = entry_addr;
        te->active = true;
        te->exited = false;
        te->last_cpu = plat_thread_get_cpu_index();
        if (name && *name) {
            strncpy(te->name, name, sizeof(te->name) - 1);
            te->name[sizeof(te->name) - 1] = '\0';
        }
    }
    diag_unlock();
}

void diag_thread_set_name(const char *name) {
    if (!diag_is_enabled() || !name || !*name) return;
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) {
        strncpy(g_diag.threads[idx].name, name, sizeof(g_diag.threads[idx].name) - 1);
        g_diag.threads[idx].name[sizeof(g_diag.threads[idx].name) - 1] = '\0';
    }
    diag_unlock();
}

void diag_thread_set_affinity(uint64_t tid, uint64_t mask) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = find_or_alloc_thread_slot_locked(tid ? tid : plat_thread_current_id());
    if (idx >= 0) g_diag.threads[idx].requested_affinity = mask;
    diag_unlock();
}

void diag_thread_set_priority(uint64_t tid, int32_t prio) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = find_or_alloc_thread_slot_locked(tid ? tid : plat_thread_current_id());
    if (idx >= 0) g_diag.threads[idx].priority = prio;
    diag_unlock();
}

void diag_thread_unregister(void) {
    if (!diag_is_enabled()) return;
    uint64_t u = 0, k = 0;
    (void)plat_thread_get_times_ns(NULL, &u, &k);
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[idx];
        te->exited = true;
        te->exited_ns = plat_time_ns();
        te->current_state = DIAG_TSTATE_EXITED;
        if (u || k) {
            te->os_user_ns = u;
            te->os_kernel_ns = k;
        }
        te->last_cpu = plat_thread_get_cpu_index();
    }
    diag_unlock();
}

void diag_thread_enter_wait(DiagThreadState st, uint64_t obj_id, const char *obj_name) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[idx];
        te->current_state = st;
        te->current_wait_obj = obj_id;
        te->current_wait_since_ns = plat_time_ns();
        if (obj_name && *obj_name) {
            strncpy(te->current_wait_name, obj_name, sizeof(te->current_wait_name) - 1);
            te->current_wait_name[sizeof(te->current_wait_name) - 1] = '\0';
        } else {
            te->current_wait_name[0] = '\0';
        }
    }
    diag_unlock();
}

void diag_thread_leave_wait(DiagThreadState st, uint64_t elapsed_ns) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[idx];
        te->current_state = DIAG_TSTATE_RUNNING;
        te->current_wait_obj = 0u;
        te->current_wait_since_ns = 0u;
        te->block_count++;
        if (elapsed_ns > te->longest_block_ns) te->longest_block_ns = elapsed_ns;
        switch (st) {
        case DIAG_TSTATE_WAIT_GPU:    te->wait_gpu_ns += elapsed_ns; break;
        case DIAG_TSTATE_WAIT_IO:     te->wait_io_ns += elapsed_ns; break;
        case DIAG_TSTATE_SLEEPING:    te->wait_sleep_ns += elapsed_ns; break;
        default:                      te->wait_sync_ns += elapsed_ns; break;
        }
        te->last_cpu = plat_thread_get_cpu_index();
    }
    diag_unlock();
}

void diag_thread_record_yield(void) {
    if (!diag_is_enabled()) return;
    diag_lock();
    int idx = ensure_current_thread_slot_locked();
    if (idx >= 0) g_diag.threads[idx].yield_count++;
    diag_unlock();
}

void diag_thread_sample_all_os_times(void) {
    if (!diag_is_enabled()) return;
    diag_lock();
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        DiagThreadEntry *te = &g_diag.threads[i];
        if (!te->active || te->exited) continue;
        uint64_t u = 0, k = 0;
        if (plat_thread_get_times_ns(te->os_handle, &u, &k)) {
            te->os_user_ns = u;
            te->os_kernel_ns = k;
        }
    }
    diag_unlock();
}

/* ============================================================================
 * 3. Synchronization Tracker & Deadlock Detection
 * ============================================================================ */
static DiagSyncObj *find_or_alloc_sync_locked(uint64_t obj_id, DiagSyncKind kind, const char *name) {
    size_t start = (size_t)(fnv1a_u64(obj_id, 14695981039346656037ULL) % DIAG_MAX_SYNC_OBJS);
    DiagSyncObj *empty = NULL;
    for (size_t p = 0; p < DIAG_MAX_SYNC_OBJS; ++p) {
        DiagSyncObj *s = &g_diag.sync_objs[(start + p) % DIAG_MAX_SYNC_OBJS];
        if (s->occupied && s->obj_id == obj_id && s->kind == kind) {
            if (name && *name && s->name[0] == '\0') {
                strncpy(s->name, name, sizeof(s->name) - 1);
            }
            return s;
        }
        if (!s->occupied && !empty) empty = s;
    }
    if (!empty) return NULL;
    memset(empty, 0, sizeof(*empty));
    empty->occupied = true;
    empty->obj_id = obj_id;
    empty->kind = kind;
    if (name && *name) strncpy(empty->name, name, sizeof(empty->name) - 1);
    return empty;
}

static const char *find_thread_name_locked(uint64_t tid) {
    if (tid == 0u) return "";
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        if (g_diag.threads[i].os_tid == tid) {
            return g_diag.threads[i].name;
        }
    }
    return "";
}

static void record_contended_owner_locked(DiagSyncObj *s, uint64_t owner_tid) {
    if (!s || owner_tid == 0u) return;
    size_t min_idx = 0u;
    for (size_t i = 0; i < 4u; ++i) {
        if (s->top_owner_tids[i] == owner_tid) {
            s->top_owner_counts[i]++;
            return;
        }
        if (s->top_owner_tids[i] == 0u) {
            s->top_owner_tids[i] = owner_tid;
            s->top_owner_counts[i] = 1u;
            return;
        }
        if (s->top_owner_counts[i] < s->top_owner_counts[min_idx]) {
            min_idx = i;
        }
    }
    s->top_owner_tids[min_idx] = owner_tid;
    s->top_owner_counts[min_idx] = 1u;
}

static int cmp_sync_obj_desc(const void *a, const void *b) {
    const DiagSyncObj *sa = *(const DiagSyncObj *const *)a;
    const DiagSyncObj *sb = *(const DiagSyncObj *const *)b;
    if (sb->total_wait_ns != sa->total_wait_ns) {
        return (sb->total_wait_ns > sa->total_wait_ns) ? 1 : -1;
    }
    if (sb->contentions != sa->contentions) {
        return (sb->contentions > sa->contentions) ? 1 : -1;
    }
    if (sb->acquires != sa->acquires) {
        return (sb->acquires > sa->acquires) ? 1 : -1;
    }
    return 0;
}

void diag_sync_register(uint64_t obj_id, DiagSyncKind kind, const char *name) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT) return;
    diag_lock();
    (void)find_or_alloc_sync_locked(obj_id, kind, name);
    diag_unlock();
}

void diag_sync_set_owner_hint(uint64_t obj_id, DiagSyncKind kind, uint64_t owner_tid) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT || owner_tid == 0u) return;
    diag_lock();
    DiagSyncObj *s = find_or_alloc_sync_locked(obj_id, kind, NULL);
    if (s) {
        s->owner_tid = owner_tid;
    }
    diag_unlock();
}

static bool detect_cycle_locked(uint64_t start_tid, uint64_t target_obj_id) {
    uint64_t cur_obj = target_obj_id;
    for (int hop = 0; hop < 16; ++hop) {
        if (cur_obj == 0u) return false;
        uint64_t owner = 0u;
        size_t start = (size_t)(fnv1a_u64(cur_obj, 14695981039346656037ULL) % DIAG_MAX_SYNC_OBJS);
        for (size_t p = 0; p < DIAG_MAX_SYNC_OBJS; ++p) {
            DiagSyncObj *s = &g_diag.sync_objs[(start + p) % DIAG_MAX_SYNC_OBJS];
            if (s->occupied && s->obj_id == cur_obj && s->owner_tid != 0u) {
                owner = s->owner_tid;
                break;
            }
        }
        if (owner == 0u) return false;
        if (owner == start_tid) return true;
        uint64_t next_obj = 0u;
        for (size_t i = 0; i < g_diag.thread_count; ++i) {
            if (g_diag.threads[i].os_tid == owner && !g_diag.threads[i].exited) {
                next_obj = g_diag.threads[i].current_wait_obj;
                break;
            }
        }
        cur_obj = next_obj;
    }
    return false;
}

void diag_sync_acquire_begin(uint64_t obj_id, DiagSyncKind kind, const char *name) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT) return;
    bool deadlock = false;
    uint64_t tid = plat_thread_current_id();
    diag_lock();
    DiagSyncObj *s = find_or_alloc_sync_locked(obj_id, kind, name);
    if (s) {
        s->waiters_current++;
        if (s->wait_start_ns == 0u) s->wait_start_ns = plat_time_ns();
        if (s->owner_tid != 0u && s->owner_tid != tid) {
            s->last_contended_owner_tid = s->owner_tid;
            s->last_waiter_tid = tid;
            record_contended_owner_locked(s, s->owner_tid);
        }
    }
    int tidx = ensure_current_thread_slot_locked();
    if (tidx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[tidx];
        te->current_wait_obj = obj_id;
        te->current_wait_since_ns = plat_time_ns();
        switch (kind) {
        case DIAG_SYNC_MUTEX:     te->current_state = DIAG_TSTATE_WAIT_MUTEX; break;
        case DIAG_SYNC_COND:      te->current_state = DIAG_TSTATE_WAIT_COND; break;
        case DIAG_SYNC_RWLOCK:    te->current_state = DIAG_TSTATE_WAIT_RWLOCK; break;
        case DIAG_SYNC_SEMA:      te->current_state = DIAG_TSTATE_WAIT_SEMA; break;
        case DIAG_SYNC_EQUEUE:    te->current_state = DIAG_TSTATE_WAIT_EQUEUE; break;
        case DIAG_SYNC_GPU_FENCE: te->current_state = DIAG_TSTATE_WAIT_GPU; break;
        default:                  te->current_state = DIAG_TSTATE_WAIT_MUTEX; break;
        }
    }
    if (g_diag.mode == DIAG_MODE_FULL && kind != DIAG_SYNC_COND && kind != DIAG_SYNC_EQUEUE) {
        if (detect_cycle_locked(tid, obj_id)) {
            g_diag.deadlocks_detected++;
            deadlock = true;
        }
    }
    diag_unlock();

    if (deadlock) {
        diag_record_anomaly(DIAG_ANOMALY_DEADLOCK, "sync",
                            "cycle detected: T%llu waiting on %s 0x%llx (%s)",
                            (unsigned long long)tid,
                            diag_sync_kind_name(kind),
                            (unsigned long long)obj_id,
                            name ? name : "-");
    }
}

void diag_sync_acquire_end(uint64_t obj_id, DiagSyncKind kind, bool contended,
                           bool timed_out, uint64_t wait_ns) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT) return;
    uint64_t tid = plat_thread_current_id();
    diag_lock();
    g_diag.sync_acquires[kind]++;
    if (contended) {
        g_diag.sync_contentions[kind]++;
        g_diag.sync_waits[kind]++;
        g_diag.sync_wait_ns[kind] += wait_ns;
        if (wait_ns > g_diag.sync_max_wait_ns[kind]) g_diag.sync_max_wait_ns[kind] = wait_ns;
    }
    if (timed_out) g_diag.sync_timeouts[kind]++;
    DiagSyncObj *s = find_or_alloc_sync_locked(obj_id, kind, NULL);
    if (s) {
        s->acquires++;
        if (contended) {
            s->contentions++;
            s->waits++;
            s->total_wait_ns += wait_ns;
            if (wait_ns > s->max_wait_ns) s->max_wait_ns = wait_ns;
        }
        if (timed_out) s->timeouts++;
        if (s->waiters_current > 0u) s->waiters_current--;
        if (s->waiters_current == 0u) s->wait_start_ns = 0u;
        if (!timed_out && (kind == DIAG_SYNC_MUTEX || kind == DIAG_SYNC_RWLOCK)) {
            s->owner_tid = tid;
            s->acquired_at_ns = plat_time_ns();
        }
    }
    int tidx = ensure_current_thread_slot_locked();
    if (tidx >= 0) {
        DiagThreadEntry *te = &g_diag.threads[tidx];
        te->current_state = DIAG_TSTATE_RUNNING;
        te->current_wait_obj = 0u;
        te->current_wait_since_ns = 0u;
        if (contended) {
            te->block_count++;
            if (wait_ns > te->longest_block_ns) te->longest_block_ns = wait_ns;
            if (kind == DIAG_SYNC_GPU_FENCE) te->wait_gpu_ns += wait_ns;
            else te->wait_sync_ns += wait_ns;
        }
    }
    if (contended && wait_ns > 0u) {
        if (kind == DIAG_SYNC_GPU_FENCE) {
            g_diag.cur_stage_ns[DIAG_STAGE_VK_SUBMIT_WAIT] += wait_ns;
            g_diag.total_stage_ns[DIAG_STAGE_VK_SUBMIT_WAIT] += wait_ns;
        } else {
            g_diag.cur_stage_ns[DIAG_STAGE_SYNC_WAIT] += wait_ns;
            g_diag.total_stage_ns[DIAG_STAGE_SYNC_WAIT] += wait_ns;
        }
    }
    diag_unlock();

    if (contended && g_diag.mode == DIAG_MODE_FULL && wait_ns >= 100000ULL) {
        diag_trace_event('X', "sync", diag_sync_kind_name(kind),
                         plat_time_ns() - wait_ns, wait_ns, obj_id, timed_out ? 1u : 0u);
    }
}

void diag_sync_release(uint64_t obj_id, DiagSyncKind kind) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT) return;
    diag_lock();
    DiagSyncObj *s = find_or_alloc_sync_locked(obj_id, kind, NULL);
    if (s) {
        if (s->acquired_at_ns != 0u) {
            uint64_t now = plat_time_ns();
            if (now >= s->acquired_at_ns) {
                uint64_t hold_ns = now - s->acquired_at_ns;
                s->total_hold_ns += hold_ns;
                if (hold_ns > s->max_hold_ns) s->max_hold_ns = hold_ns;
            }
            s->acquired_at_ns = 0u;
        }
        s->owner_tid = 0u;
    }
    diag_unlock();
}

void diag_sync_signal(uint64_t obj_id, DiagSyncKind kind) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_SYNC_COUNT) return;
    diag_lock();
    g_diag.sync_signals[kind]++;
    DiagSyncObj *s = find_or_alloc_sync_locked(obj_id, kind, NULL);
    if (s) s->signals++;
    diag_unlock();
}

uint32_t diag_sync_check_deadlocks_and_stalls(void) {
    if (!diag_is_enabled()) return 0u;
    uint32_t found = 0u;
    uint64_t now = plat_time_ns();
    uint64_t thresh_ns = g_diag.long_wait_threshold_ms * 1000000ULL;

    diag_lock();
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        const DiagThreadEntry *te = &g_diag.threads[i];
        if (!te->active || te->exited || te->current_state == DIAG_TSTATE_RUNNING) continue;
        if (te->current_wait_since_ns > 0u && now > te->current_wait_since_ns &&
            (now - te->current_wait_since_ns) >= thresh_ns) {
            g_diag.long_waits_detected++;
            found++;
        }
        if (te->current_wait_obj != 0u &&
            (te->current_state == DIAG_TSTATE_WAIT_MUTEX || te->current_state == DIAG_TSTATE_WAIT_RWLOCK)) {
            if (detect_cycle_locked(te->os_tid, te->current_wait_obj)) {
                g_diag.deadlocks_detected++;
                found++;
            }
        }
    }
    diag_unlock();
    return found;
}

/* ============================================================================
 * 4. API Compatibility Tracker
 * ============================================================================ */
static DiagApiEntry *find_or_alloc_api_locked(const char *module, const char *library,
                                              const char *nid, const char *name,
                                              DiagApiStatus status, bool create) {
    const char *key = (nid && *nid) ? nid : (name ? name : "");
    uint64_t h = fnv1a_str(module ? module : "", 14695981039346656037ULL);
    h = fnv1a_str(key, h);
    size_t start = (size_t)(h % DIAG_MAX_API_ENTRIES);
    DiagApiEntry *empty = NULL;
    for (size_t p = 0; p < DIAG_MAX_API_ENTRIES; ++p) {
        DiagApiEntry *e = &g_diag.apis[(start + p) % DIAG_MAX_API_ENTRIES];
        if (e->occupied) {
            bool mod_ok = (!module || !*module || strcmp(e->module, module) == 0);
            bool nid_ok = (nid && *nid && strcmp(e->nid, nid) == 0);
            bool name_ok = (name && *name && strcmp(e->name, name) == 0);
            if (mod_ok && (nid_ok || name_ok)) return e;
        } else if (!empty) {
            empty = e;
            break;
        }
    }
    if (!create || !empty) return NULL;
    memset(empty, 0, sizeof(*empty));
    empty->occupied = true;
    if (module) strncpy(empty->module, module, sizeof(empty->module) - 1);
    if (library) strncpy(empty->library, library, sizeof(empty->library) - 1);
    if (nid) strncpy(empty->nid, nid, sizeof(empty->nid) - 1);
    if (name) strncpy(empty->name, name, sizeof(empty->name) - 1);
    empty->status = status;
    g_diag.api_count++;
    return empty;
}

void diag_api_register(const char *module, const char *library, const char *nid,
                       const char *name, DiagApiStatus status) {
    if (!diag_is_enabled()) return;
    diag_lock();
    DiagApiEntry *e = find_or_alloc_api_locked(module, library, nid, name, status, true);
    if (e) {
        e->status = status;
        if (name && *name) strncpy(e->name, name, sizeof(e->name) - 1);
        if (nid && *nid) strncpy(e->nid, nid, sizeof(e->nid) - 1);
    }
    diag_unlock();
}

void diag_api_record_missing(const char *req_module, const char *module,
                             const char *library, const char *nid,
                             uint64_t reloc_offset, bool weak) {
    if (!diag_is_enabled()) return;
    diag_lock();
    bool merged = false;
    for (size_t i = 0; i < g_diag.missing_api_count; ++i) {
        DiagMissingApi *m = &g_diag.missing_apis[i];
        if (strcmp(m->module, module ? module : "") == 0 &&
            strcmp(m->nid, nid ? nid : "") == 0) {
            m->hit_count++;
            merged = true;
            break;
        }
    }
    if (!merged && g_diag.missing_api_count < DIAG_MAX_MISSING_APIS) {
        DiagMissingApi *m = &g_diag.missing_apis[g_diag.missing_api_count++];
        memset(m, 0, sizeof(*m));
        if (req_module) strncpy(m->req_module, req_module, sizeof(m->req_module) - 1);
        if (module) strncpy(m->module, module, sizeof(m->module) - 1);
        if (library) strncpy(m->library, library, sizeof(m->library) - 1);
        if (nid) strncpy(m->nid, nid, sizeof(m->nid) - 1);
        m->reloc_offset = reloc_offset;
        m->weak = weak;
        m->hit_count = 1u;
    }
    diag_unlock();

    diag_record_anomaly(DIAG_ANOMALY_API_MISSING, "api",
                        "missing %s::%s NID=%s req_by=%s reloc=0x%llx weak=%d",
                        module ? module : "?", library ? library : "?",
                        nid ? nid : "?", req_module ? req_module : "?",
                        (unsigned long long)reloc_offset, weak ? 1 : 0);
}

void diag_api_record_call(const char *module, const char *nid_or_name,
                          DiagApiStatus status, int64_t ret_val,
                          bool is_error, uint64_t caller_addr) {
    if (!diag_is_enabled()) return;
    bool notify = false;
    uint64_t calls = 0u;
    diag_lock();
    DiagApiEntry *e = find_or_alloc_api_locked(module, module, NULL, nid_or_name, status, true);
    if (e) {
        if (e->status < status) e->status = status;
        e->call_count++;
        calls = e->call_count;
        if (is_error) e->error_count++;
        e->last_ret = ret_val;
        e->last_caller = caller_addr;
        if (caller_addr != 0u) {
            bool placed = false;
            for (int i = 0; i < 4; ++i) {
                if (e->top_callers[i] == caller_addr) {
                    e->top_caller_counts[i]++;
                    placed = true;
                    break;
                }
                if (e->top_callers[i] == 0u) {
                    e->top_callers[i] = caller_addr;
                    e->top_caller_counts[i] = 1u;
                    placed = true;
                    break;
                }
            }
            if (!placed) e->top_caller_counts[3]++;
        }
        if ((e->status == DIAG_API_STUB || e->status == DIAG_API_MISSING || is_error) &&
            (calls == 1u || calls == 100u || calls == 1000u)) {
            notify = true;
        }
    }
    diag_unlock();

    if (notify) {
        char caller_str[128];
        format_addr(caller_addr, caller_str, sizeof(caller_str));
        diag_record_anomaly(DIAG_ANOMALY_API_STUB_OR_FAIL, "api",
                            "%s::%s status=%s calls=%llu ret=0x%llx err=%d caller=%s",
                            module ? module : "?", nid_or_name ? nid_or_name : "?",
                            diag_api_status_name(status),
                            (unsigned long long)calls,
                            (unsigned long long)ret_val,
                            is_error ? 1 : 0, caller_str);
    }
}

/* ============================================================================
 * 5. GPU Profiler
 * ============================================================================ */
void diag_gpu_record_pm4_opcode(uint32_t opcode) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.pm4_opcode_counts[opcode & 0xFFu], 1u, memory_order_relaxed);
}

void diag_gpu_record_pm4_stream_error(uint32_t hdr, uint32_t pos, uint32_t dw_count, int32_t rc) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.pm4_stream_errors, 1u, memory_order_relaxed);
    diag_record_anomaly(DIAG_ANOMALY_PM4_ERROR, "pm4",
                        "rc=%d hdr=0x%08x pos=%u/%u", rc, hdr, pos, dw_count);
}

void diag_gpu_record_pm4_zero_pad(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.pm4_zero_pads, 1u, memory_order_relaxed);
}

void diag_gpu_record_pm4_dispatch(bool handled_fast_clear) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.pm4_dispatches_total, 1u, memory_order_relaxed);
    if (handled_fast_clear) {
        atomic_fetch_add_explicit(&g_diag.pm4_dispatches_fast_clear, 1u, memory_order_relaxed);
    } else {
        uint64_t ign = atomic_fetch_add_explicit(&g_diag.pm4_dispatches_ignored, 1u, memory_order_relaxed) + 1u;
        if (ign == 1u || ign == 100u || ign == 10000u || ign == 100000u) {
            diag_record_anomaly(DIAG_ANOMALY_COMPUTE_DROPPED, "gpu",
                                "PM4 compute dispatches ignored (not fast-clear): count=%llu",
                                (unsigned long long)ign);
        }
    }
}

void diag_gpu_record_gnm_submit(uint32_t dcb_count, bool failed) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.gnm_submits, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.gnm_dcbs_total, dcb_count, memory_order_relaxed);
    if (failed) atomic_fetch_add_explicit(&g_diag.gnm_submit_errors, 1u, memory_order_relaxed);
    uint32_t cur = atomic_load_explicit(&g_diag.gnm_max_dcbs, memory_order_relaxed);
    while (dcb_count > cur &&
           !atomic_compare_exchange_weak_explicit(&g_diag.gnm_max_dcbs, &cur, dcb_count,
                                                  memory_order_relaxed, memory_order_relaxed)) {
    }
}

void diag_gpu_record_render_pass(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.render_passes, 1u, memory_order_relaxed);
}

void diag_gpu_record_draw_executed(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.draws_executed, 1u, memory_order_relaxed);
}

void diag_gpu_record_draw_skip(DiagDrawSkipReason reason) {
    if (!diag_is_enabled() || (uint32_t)reason >= (uint32_t)DIAG_DRAW_SKIP_COUNT) return;
    atomic_fetch_add_explicit(&g_diag.draws_skipped[reason], 1u, memory_order_relaxed);
}

void diag_gpu_record_vk_compute_dispatch(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.vk_compute_dispatches, 1u, memory_order_relaxed);
}

void diag_gpu_record_cb_resolve(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.cb_resolves, 1u, memory_order_relaxed);
}

void diag_gpu_record_rt_clear(void) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.rt_clears, 1u, memory_order_relaxed);
}

void diag_gpu_record_barrier(DiagBarrierKind kind) {
    if (!diag_is_enabled() || (uint32_t)kind >= (uint32_t)DIAG_BARRIER_COUNT) return;
    atomic_fetch_add_explicit(&g_diag.barriers[kind], 1u, memory_order_relaxed);
}

void diag_gpu_record_vk_submit(uint64_t fence_wait_ns, bool wait_idle) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.vk_queue_submits, 1u, memory_order_relaxed);
    if (fence_wait_ns > 0u) {
        atomic_fetch_add_explicit(&g_diag.vk_fence_waits, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vk_fence_wait_ns, fence_wait_ns, memory_order_relaxed);
        diag_frame_add_stage_ns(DIAG_STAGE_VK_SUBMIT_WAIT, fence_wait_ns);
    }
    if (wait_idle) {
        atomic_fetch_add_explicit(&g_diag.vk_queue_wait_idles, 1u, memory_order_relaxed);
    }
}

void diag_gpu_record_vk_present(bool from_rt, bool swapchain_recreated) {
    if (!diag_is_enabled()) return;
    if (from_rt) atomic_fetch_add_explicit(&g_diag.vk_presents_rt, 1u, memory_order_relaxed);
    else atomic_fetch_add_explicit(&g_diag.vk_presents_fallback, 1u, memory_order_relaxed);
    if (swapchain_recreated) {
        atomic_fetch_add_explicit(&g_diag.vk_swapchain_recreates, 1u, memory_order_relaxed);
    }
}

void diag_gpu_record_marker(const char *name, bool is_push) {
    if (!diag_is_enabled()) return;
    if (is_push && name && *name) {
        diag_lock();
        strncpy(g_diag.last_gnm_marker, name, sizeof(g_diag.last_gnm_marker) - 1);
        g_diag.last_gnm_marker[sizeof(g_diag.last_gnm_marker) - 1] = '\0';
        diag_unlock();
    }
    if (g_diag.mode == DIAG_MODE_FULL && is_push && name && *name) {
        diag_trace_event('i', "gnm_marker", name, plat_time_ns(), 0, 0, 0);
    }
}

void diag_gpu_record_vk_validation(uint32_t severity, const char *vuid, const char *message) {
    if (!diag_is_enabled()) return;
    /* Match VK_DEBUG_UTILS_MESSAGE_SEVERITY_* bits */
    if (severity & 0x1000u) {
        atomic_fetch_add_explicit(&g_diag.vk_val_errors, 1u, memory_order_relaxed);
    } else if (severity & 0x0100u) {
        atomic_fetch_add_explicit(&g_diag.vk_val_warnings, 1u, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_diag.vk_val_perf_warnings, 1u, memory_order_relaxed);
    }

    const char *id = (vuid && *vuid) ? vuid : "UNKNOWN_VUID";
    bool is_new = false;
    diag_lock();
    bool found = false;
    for (size_t i = 0; i < g_diag.vk_val_msg_count; ++i) {
        if (strcmp(g_diag.vk_val_msgs[i].vuid, id) == 0) {
            g_diag.vk_val_msgs[i].count++;
            found = true;
            break;
        }
    }
    if (!found && g_diag.vk_val_msg_count < DIAG_MAX_VK_VAL_MSGS) {
        DiagVkValMsg *m = &g_diag.vk_val_msgs[g_diag.vk_val_msg_count++];
        memset(m, 0, sizeof(*m));
        m->severity = severity;
        strncpy(m->vuid, id, sizeof(m->vuid) - 1);
        if (message) strncpy(m->message, message, sizeof(m->message) - 1);
        m->count = 1u;
        is_new = true;
    }
    diag_unlock();

    if (is_new && (severity & 0x1100u)) {
        diag_record_anomaly(DIAG_ANOMALY_VK_VALIDATION, "vulkan",
                            "[sev=0x%x][%s] %.220s", severity, id, message ? message : "");
    }
}

/* ============================================================================
 * 6. Shader / Pipeline Tracker
 * ============================================================================ */
void diag_shader_record_compile(DiagShaderStage stage, uint64_t shader_hash,
                                uint64_t code_addr, bool ok, bool is_fallback,
                                bool cache_hit, uint32_t insn_count,
                                uint32_t unsupported_ops, uint64_t compile_ns,
                                const char *err) {
    if (!diag_is_enabled() || (uint32_t)stage >= (uint32_t)DIAG_SH_COUNT) return;
    bool notify_fb = false;
    diag_lock();
    if (cache_hit) {
        g_diag.sh_cache_hits[stage]++;
    } else {
        g_diag.sh_cache_misses[stage]++;
        g_diag.sh_compile_ns[stage] += compile_ns;
        if (compile_ns > g_diag.sh_max_compile_ns[stage]) g_diag.sh_max_compile_ns[stage] = compile_ns;
        if (is_fallback) { g_diag.sh_compile_fallback[stage]++; notify_fb = true; }
        else if (ok) g_diag.sh_compile_ok[stage]++;
        else g_diag.sh_compile_fail[stage]++;

        if (code_addr != 0u) {
            size_t astart = (size_t)(fnv1a_u64(code_addr, 14695981039346656037ULL) % DIAG_MAX_SHADER_ADDRS);
            for (size_t p = 0; p < DIAG_MAX_SHADER_ADDRS; ++p) {
                DiagShaderAddrMap *am = &g_diag.shader_addrs[(astart + p) % DIAG_MAX_SHADER_ADDRS];
                if (am->occupied && am->code_addr == code_addr) {
                    if (am->last_hash != shader_hash) {
                        am->last_hash = shader_hash;
                        am->compile_variants++;
                        g_diag.sh_recompiles[stage]++;
                    }
                    break;
                }
                if (!am->occupied) {
                    am->occupied = true;
                    am->code_addr = code_addr;
                    am->last_hash = shader_hash;
                    am->compile_variants = 1u;
                    break;
                }
            }
        }

        size_t sstart = (size_t)(fnv1a_u64(shader_hash, 14695981039346656037ULL) % DIAG_MAX_SHADERS);
        for (size_t p = 0; p < DIAG_MAX_SHADERS; ++p) {
            DiagShaderEntry *se = &g_diag.shaders[(sstart + p) % DIAG_MAX_SHADERS];
            if (se->occupied && se->hash == shader_hash) {
                se->draw_uses++;
                break;
            }
            if (!se->occupied) {
                memset(se, 0, sizeof(*se));
                se->occupied = true;
                se->hash = shader_hash;
                se->stage = stage;
                se->code_addr = code_addr;
                se->insn_count = insn_count;
                se->unsupported_ops = unsupported_ops;
                se->is_fallback = is_fallback;
                se->ok = ok;
                se->draw_uses = 1u;
                se->compile_ns = compile_ns;
                if (err && *err) strncpy(se->err, err, sizeof(se->err) - 1);
                break;
            }
        }
    }
    diag_unlock();

    if (notify_fb) {
        diag_record_anomaly(DIAG_ANOMALY_SHADER_FALLBACK, "shader",
                            "%s hash=%016llx addr=0x%llx err=%s",
                            shader_stage_name(stage),
                            (unsigned long long)shader_hash,
                            (unsigned long long)code_addr,
                            err ? err : "compile_failed");
    }
}

void diag_shader_record_draw_use(uint64_t shader_hash) {
    if (!diag_is_enabled() || shader_hash == 0u) return;
    diag_lock();
    size_t sstart = (size_t)(fnv1a_u64(shader_hash, 14695981039346656037ULL) % DIAG_MAX_SHADERS);
    for (size_t p = 0; p < DIAG_MAX_SHADERS; ++p) {
        DiagShaderEntry *se = &g_diag.shaders[(sstart + p) % DIAG_MAX_SHADERS];
        if (!se->occupied) break;
        if (se->hash == shader_hash) {
            se->draw_uses++;
            break;
        }
    }
    diag_unlock();
}

void diag_shader_record_unsupported_op(DiagShaderStage stage, uint32_t fmt,
                                       uint32_t opcode, uint64_t shader_hash,
                                       uint64_t code_addr) {
    if (!diag_is_enabled()) return;
    bool is_new = false;
    diag_lock();
    uint64_t key = ((uint64_t)stage << 40) | ((uint64_t)fmt << 24) | (uint64_t)opcode;
    size_t start = (size_t)(fnv1a_u64(key, 14695981039346656037ULL) % DIAG_MAX_UNSUP_OPS);
    for (size_t p = 0; p < DIAG_MAX_UNSUP_OPS; ++p) {
        DiagUnsupOp *u = &g_diag.unsup_ops[(start + p) % DIAG_MAX_UNSUP_OPS];
        if (u->occupied && u->stage == stage && u->fmt == fmt && u->opcode == opcode) {
            u->count++;
            break;
        }
        if (!u->occupied) {
            u->occupied = true;
            u->stage = stage;
            u->fmt = fmt;
            u->opcode = opcode;
            u->count = 1u;
            u->first_shader_hash = shader_hash;
            u->first_code_addr = code_addr;
            is_new = true;
            break;
        }
    }
    diag_unlock();

    if (is_new) {
        diag_record_anomaly(DIAG_ANOMALY_SHADER_UNSUPPORTED_OP, "shader",
                            "%s fmt=%u op=0x%02x shader=%016llx addr=0x%llx",
                            shader_stage_name(stage), fmt, opcode,
                            (unsigned long long)shader_hash,
                            (unsigned long long)code_addr);
    }
}

void diag_pipeline_record(bool is_compute, bool cache_hit, uint64_t create_ns) {
    if (!diag_is_enabled()) return;
    diag_lock();
    if (cache_hit) {
        g_diag.pipeline_cache_hits++;
    } else {
        g_diag.pipeline_cache_misses++;
        if (is_compute) g_diag.cs_pipelines_created++;
        else g_diag.gfx_pipelines_created++;
        g_diag.pipeline_create_ns += create_ns;
    }
    diag_unlock();
}

/* ============================================================================
 * 7. Render Target & State Inspector
 * ============================================================================ */
void diag_rt_record_target(uint64_t base_addr, bool is_depth, uint32_t width,
                           uint32_t height, uint32_t pitch_px, uint32_t vk_format,
                           uint32_t ps4_dfmt, uint32_t ps4_nfmt, uint32_t ps4_tile_mode,
                           uint32_t layout, bool is_draw, bool is_clear,
                           bool is_resolve, bool is_sampled, bool is_presented) {
    if (!diag_is_enabled() || base_addr == 0u) return;
    diag_lock();
    size_t start = (size_t)(fnv1a_u64(base_addr ^ (is_depth ? 1u : 0u), 14695981039346656037ULL) % DIAG_MAX_RTS);
    for (size_t p = 0; p < DIAG_MAX_RTS; ++p) {
        DiagRtEntry *e = &g_diag.rts[(start + p) % DIAG_MAX_RTS];
        if (e->occupied && e->base_addr == base_addr && e->is_depth == is_depth) {
            if (e->last_layout != layout) {
                e->layout_transitions++;
                e->last_layout = layout;
            }
            if (width) e->width = width;
            if (height) e->height = height;
            if (pitch_px) e->pitch_px = pitch_px;
            if (vk_format) e->vk_format = vk_format;
            if (is_draw) e->draw_count++;
            if (is_clear) e->clear_count++;
            if (is_resolve) e->resolve_count++;
            if (is_sampled) e->sampled_count++;
            if (is_presented) e->presented_count++;
            break;
        }
        if (!e->occupied) {
            memset(e, 0, sizeof(*e));
            e->occupied = true;
            e->base_addr = base_addr;
            e->is_depth = is_depth;
            e->width = width;
            e->height = height;
            e->pitch_px = pitch_px;
            e->vk_format = vk_format;
            e->ps4_dfmt = ps4_dfmt;
            e->ps4_nfmt = ps4_nfmt;
            e->ps4_tile_mode = ps4_tile_mode;
            e->last_layout = layout;
            e->draw_count = is_draw ? 1u : 0u;
            e->clear_count = is_clear ? 1u : 0u;
            e->resolve_count = is_resolve ? 1u : 0u;
            e->sampled_count = is_sampled ? 1u : 0u;
            e->presented_count = is_presented ? 1u : 0u;
            break;
        }
    }
    diag_unlock();
}

void diag_rt_record_draw_mrt(uint32_t cb_slot_mask, uint32_t cb_target_mask,
                             uint32_t cb_shader_mask, uint32_t cb0_dfmt) {
    if (!diag_is_enabled()) return;
    (void)cb_shader_mask;
    if (cb0_dfmt < 32u) {
        atomic_fetch_add_explicit(&g_diag.cb_format_hist[cb0_dfmt], 1u, memory_order_relaxed);
    }
    for (uint32_t i = 0; i < 8u; ++i) {
        if (cb_slot_mask & (1u << i)) {
            atomic_fetch_add_explicit(&g_diag.mrt_slot_usage[i], 1u, memory_order_relaxed);
        }
    }
    if ((cb_slot_mask & 0xFEu) != 0u) {
        uint64_t n = atomic_fetch_add_explicit(&g_diag.draws_with_mrt, 1u, memory_order_relaxed) + 1u;
        if (n == 1u || n == 1000u) {
            diag_record_anomaly(DIAG_ANOMALY_MRT_UNSUPPORTED, "rt",
                                "MRT draw detected: slot_mask=0x%02x target_mask=0x%08x (total=%llu)",
                                cb_slot_mask, cb_target_mask, (unsigned long long)n);
        }
    }
    if ((cb_target_mask & 0xFFFFFFF0u) != 0u) {
        atomic_fetch_add_explicit(&g_diag.draws_cb_mask_gt_1, 1u, memory_order_relaxed);
    }
}

void diag_rt_record_viewport_scissor(bool invalid_vp, bool neg_vp_h,
                                     bool zero_scissor, bool clamped_scissor) {
    if (!diag_is_enabled()) return;
    if (invalid_vp) atomic_fetch_add_explicit(&g_diag.invalid_vp_draws, 1u, memory_order_relaxed);
    if (neg_vp_h) atomic_fetch_add_explicit(&g_diag.neg_vp_h_draws, 1u, memory_order_relaxed);
    if (zero_scissor) {
        uint64_t z = atomic_fetch_add_explicit(&g_diag.zero_scissor_draws, 1u, memory_order_relaxed) + 1u;
        if (z == 1u || z == 100u) {
            diag_record_anomaly(DIAG_ANOMALY_INVALID_VIEWPORT_SCISSOR, "rt",
                                "zero-area scissor draw count=%llu", (unsigned long long)z);
        }
    }
    if (clamped_scissor) atomic_fetch_add_explicit(&g_diag.clamped_scissor_draws, 1u, memory_order_relaxed);
}

void diag_tex_record_tsharp(bool accepted, DiagTsharpRejectReason rej_reason,
                            uint32_t dfmt, uint32_t tiling_mode, uint64_t detile_ns) {
    if (!diag_is_enabled()) return;
    if (accepted) {
        atomic_fetch_add_explicit(&g_diag.tsharp_accepted, 1u, memory_order_relaxed);
    } else if ((uint32_t)rej_reason < (uint32_t)DIAG_TSHARP_REJ_COUNT) {
        atomic_fetch_add_explicit(&g_diag.tsharp_rejected[rej_reason], 1u, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&g_diag.tex_tiling_hist[tiling_mode & 31u], 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.tex_format_hist[dfmt & 63u], 1u, memory_order_relaxed);
    if (detile_ns > 0u) {
        atomic_fetch_add_explicit(&g_diag.tex_detile_ns, detile_ns, memory_order_relaxed);
    }
}

/* ============================================================================
 * 8. Memory / Resource Tracker
 * ============================================================================ */
void diag_mem_record_vmem(uint32_t op, uint64_t bytes) {
    if (!diag_is_enabled()) return;
    switch (op) {
    case DIAG_VMEM_DIRECT_ALLOC:
        atomic_fetch_add_explicit(&g_diag.vmem_direct_allocs, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vmem_direct_alloc_bytes, bytes, memory_order_relaxed);
        break;
    case DIAG_VMEM_DIRECT_RELEASE:
        atomic_fetch_add_explicit(&g_diag.vmem_direct_releases, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vmem_direct_release_bytes, bytes, memory_order_relaxed);
        break;
    case DIAG_VMEM_FLEX_MAP:
        atomic_fetch_add_explicit(&g_diag.vmem_flex_maps, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vmem_flex_map_bytes, bytes, memory_order_relaxed);
        break;
    case DIAG_VMEM_POOL_COMMIT:
        atomic_fetch_add_explicit(&g_diag.vmem_pool_commit_bytes, bytes, memory_order_relaxed);
        break;
    case DIAG_VMEM_UNMAP:
        atomic_fetch_add_explicit(&g_diag.vmem_unmaps, 1u, memory_order_relaxed);
        break;
    case DIAG_VMEM_MPROTECT:
        atomic_fetch_add_explicit(&g_diag.vmem_mprotects, 1u, memory_order_relaxed);
        break;
    default: break;
    }
}

void diag_mem_record_veh_event(uint32_t kind) {
    if (!diag_is_enabled() || kind >= 6u) return;
    /* Strictly lock-free relaxed atomic for VEH handler safety */
    atomic_fetch_add_explicit(&g_diag.veh_counts[kind], 1u, memory_order_relaxed);
}

void diag_mem_record_vma_alloc(bool is_image, uint64_t bytes) {
    if (!diag_is_enabled()) return;
    if (is_image) {
        atomic_fetch_add_explicit(&g_diag.vma_img_allocs, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vma_img_live_bytes, bytes, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_diag.vma_buf_allocs, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.vma_buf_live_bytes, bytes, memory_order_relaxed);
    }
    uint64_t live = atomic_load_explicit(&g_diag.vma_buf_live_bytes, memory_order_relaxed) +
                    atomic_load_explicit(&g_diag.vma_img_live_bytes, memory_order_relaxed);
    atomic_max_u64(&g_diag.vma_peak_bytes, live);
}

void diag_mem_record_vma_free(bool is_image, uint64_t bytes) {
    if (!diag_is_enabled()) return;
    if (is_image) {
        atomic_fetch_add_explicit(&g_diag.vma_img_frees, 1u, memory_order_relaxed);
        uint64_t cur = atomic_load_explicit(&g_diag.vma_img_live_bytes, memory_order_relaxed);
        atomic_store_explicit(&g_diag.vma_img_live_bytes, cur > bytes ? cur - bytes : 0u, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_diag.vma_buf_frees, 1u, memory_order_relaxed);
        uint64_t cur = atomic_load_explicit(&g_diag.vma_buf_live_bytes, memory_order_relaxed);
        atomic_store_explicit(&g_diag.vma_buf_live_bytes, cur > bytes ? cur - bytes : 0u, memory_order_relaxed);
    }
}

void diag_mem_update_vma_budget(uint64_t usage_bytes, uint64_t budget_bytes) {
    if (!diag_is_enabled()) return;
    atomic_store_explicit(&g_diag.vma_budget_usage_bytes, usage_bytes, memory_order_relaxed);
    atomic_store_explicit(&g_diag.vma_budget_total_bytes, budget_bytes, memory_order_relaxed);
}

void diag_mem_record_cache_event(uint32_t kind, uint64_t value) {
    if (!diag_is_enabled()) return;
    uint64_t inc = value ? value : 1u;
    switch (kind) {
    case DIAG_CACHE_BUF_HIT:      atomic_fetch_add_explicit(&g_diag.cache_buf_hits, inc, memory_order_relaxed); break;
    case DIAG_CACHE_BUF_MISS:     atomic_fetch_add_explicit(&g_diag.cache_buf_misses, inc, memory_order_relaxed); break;
    case DIAG_CACHE_BUF_SUBSLICE: atomic_fetch_add_explicit(&g_diag.cache_buf_subslice, inc, memory_order_relaxed); break;
    case DIAG_CACHE_BUF_EVICT:    atomic_fetch_add_explicit(&g_diag.cache_buf_evictions, inc, memory_order_relaxed); break;
    case DIAG_CACHE_RING_PEAK:    atomic_max_u64(&g_diag.frame_ring_peak_bytes, value); break;
    case DIAG_CACHE_RING_FLUSH:   atomic_fetch_add_explicit(&g_diag.frame_ring_flushes, inc, memory_order_relaxed); break;
    case DIAG_CACHE_DESC_ALLOC:   atomic_fetch_add_explicit(&g_diag.desc_sets_alloc, inc, memory_order_relaxed); break;
    case DIAG_CACHE_DESC_UPDATE:  atomic_fetch_add_explicit(&g_diag.desc_updates, inc, memory_order_relaxed); break;
    case DIAG_CACHE_DESC_RESET:   atomic_fetch_add_explicit(&g_diag.desc_pool_resets, inc, memory_order_relaxed); break;
    case DIAG_CACHE_DUMMY_SSBO:   atomic_fetch_add_explicit(&g_diag.dummy_ssbo_binds, inc, memory_order_relaxed); break;
    case DIAG_CACHE_DUMMY_TEX:    atomic_fetch_add_explicit(&g_diag.dummy_tex_binds, inc, memory_order_relaxed); break;
    default: break;
    }
}

/* ============================================================================
 * 9. Transfer / I/O Profiler
 * ============================================================================ */
void diag_io_record_gpu_transfer(uint32_t kind, uint64_t bytes, uint64_t ns) {
    if (!diag_is_enabled() || kind >= 4u) return;
    atomic_fetch_add_explicit(&g_diag.xfer_counts[kind], 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.xfer_bytes[kind], bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.xfer_ns[kind], ns, memory_order_relaxed);
}

void diag_io_record_pm4_dma(bool is_shader_prefetch, uint64_t bytes) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.dma_total, 1u, memory_order_relaxed);
    if (is_shader_prefetch) {
        atomic_fetch_add_explicit(&g_diag.dma_shader_prefetch, 1u, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_diag.dma_general_ignored, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_diag.dma_general_ignored_bytes, bytes, memory_order_relaxed);
    }
}

void diag_io_record_vfs(uint32_t op, const char *path, uint64_t bytes,
                        uint64_t ns, bool is_error, bool is_render_thread) {
    if (!diag_is_enabled() || op >= 7u) return;
    atomic_fetch_add_explicit(&g_diag.vfs_ops[op], 1u, memory_order_relaxed);
    if (is_error) atomic_fetch_add_explicit(&g_diag.vfs_errs[op], 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.vfs_bytes[op], bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.vfs_ns[op], ns, memory_order_relaxed);
    if (ns > 0u) diag_frame_add_stage_ns(DIAG_STAGE_VFS_IO, ns);

    if (path && *path && (op == DIAG_VFS_READ || op == DIAG_VFS_PREAD)) {
        diag_lock();
        DiagHotFile *slot = NULL;
        DiagHotFile *min_slot = &g_diag.hot_files[0];
        for (size_t i = 0; i < DIAG_MAX_HOT_FILES; ++i) {
            DiagHotFile *hf = &g_diag.hot_files[i];
            if (hf->occupied && strcmp(hf->path, path) == 0) {
                slot = hf;
                break;
            }
            if (!hf->occupied && !slot) slot = hf;
            if (hf->read_bytes < min_slot->read_bytes) min_slot = hf;
        }
        if (!slot && bytes > min_slot->read_bytes) {
            slot = min_slot;
            memset(slot, 0, sizeof(*slot));
        }
        if (slot) {
            if (!slot->occupied) {
                slot->occupied = true;
                strncpy(slot->path, path, sizeof(slot->path) - 1);
            }
            slot->read_ops++;
            slot->read_bytes += bytes;
            slot->read_ns += ns;
            if (is_render_thread) slot->on_render_thread = true;
        }
        diag_unlock();
    }
}

void diag_io_record_ajm(uint64_t bytes, uint64_t ns, bool is_error) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.ajm_calls, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.ajm_bytes, bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.ajm_ns, ns, memory_order_relaxed);
    if (is_error) atomic_fetch_add_explicit(&g_diag.ajm_errors, 1u, memory_order_relaxed);
}

void diag_io_record_imagedec(bool is_error) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.imagedec_calls, 1u, memory_order_relaxed);
    if (is_error) atomic_fetch_add_explicit(&g_diag.imagedec_errors, 1u, memory_order_relaxed);
}

/* ============================================================================
 * 10. Timing Profiler
 * ============================================================================ */
void diag_timing_record_clock_query(uint32_t kind) {
    if (!diag_is_enabled() || kind >= 4u) return;
    atomic_fetch_add_explicit(&g_diag.clk_queries[kind], 1u, memory_order_relaxed);
}

void diag_timing_record_sleep(uint64_t requested_ns, uint64_t actual_ns) {
    if (!diag_is_enabled()) return;
    atomic_fetch_add_explicit(&g_diag.sleep_calls, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.sleep_req_ns, requested_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag.sleep_actual_ns, actual_ns, memory_order_relaxed);
    if (actual_ns > requested_ns) {
        uint64_t over = actual_ns - requested_ns;
        atomic_fetch_add_explicit(&g_diag.sleep_overshoot_ns, over, memory_order_relaxed);
        atomic_max_u64(&g_diag.sleep_max_overshoot_ns, over);
        if (over > 5000000ULL) {
            uint64_t cnt = atomic_fetch_add_explicit(&g_diag.sleep_overshoot_gt5ms, 1u, memory_order_relaxed) + 1u;
            if (cnt == 1u || cnt == 100u) {
                diag_record_anomaly(DIAG_ANOMALY_SLEEP_OVERSHOOT, "timing",
                                    "sleep req=%.2f ms actual=%.2f ms overshoot=%.2f ms (gt5ms_count=%llu)",
                                    (double)requested_ns / 1e6,
                                    (double)actual_ns / 1e6,
                                    (double)over / 1e6,
                                    (unsigned long long)cnt);
            }
        }
    }
}

void diag_timing_set_flip_rate(int32_t flip_rate) {
    if (!diag_is_enabled()) return;
    diag_lock();
    g_diag.flip_rate_setting = flip_rate;
    diag_unlock();
}

void diag_timing_set_present_mode(const char *mode_name) {
    if (!diag_is_enabled() || !mode_name) return;
    diag_lock();
    strncpy(g_diag.present_mode_name, mode_name, sizeof(g_diag.present_mode_name) - 1);
    g_diag.present_mode_name[sizeof(g_diag.present_mode_name) - 1] = '\0';
    diag_unlock();
}

/* ============================================================================
 * Reporting & Exports
 * ============================================================================ */
static void compute_frame_stats_locked(DiagPercentiles *wall_p,
                                       DiagPercentiles *cpu_act_p,
                                       DiagPercentiles *cpu_wait_p,
                                       DiagPercentiles *gpu_p) {
    size_t n = g_diag.frame_count;
    if (n > 0) {
        uint64_t *w = (uint64_t *)malloc(n * sizeof(uint64_t));
        uint64_t *ca = (uint64_t *)malloc(n * sizeof(uint64_t));
        uint64_t *cw = (uint64_t *)malloc(n * sizeof(uint64_t));
        if (w && ca && cw) {
            for (size_t i = 0; i < n; ++i) {
                w[i] = g_diag.frames[i].wall_ns;
                ca[i] = g_diag.frames[i].cpu_active_ns;
                cw[i] = g_diag.frames[i].cpu_wait_ns;
            }
            compute_percentiles_u64(w, n, wall_p);
            compute_percentiles_u64(ca, n, cpu_act_p);
            compute_percentiles_u64(cw, n, cpu_wait_p);
        }
        free(w); free(ca); free(cw);
    } else {
        memset(wall_p, 0, sizeof(*wall_p));
        memset(cpu_act_p, 0, sizeof(*cpu_act_p));
        memset(cpu_wait_p, 0, sizeof(*cpu_wait_p));
    }
    compute_percentiles_u64(g_diag.gpu_frame_samples, g_diag.gpu_frame_count, gpu_p);
}

void diag_dump_text_report(FILE *fp) {
    if (!fp) fp = stdout;
    diag_thread_sample_all_os_times();
    (void)diag_sync_check_deadlocks_and_stalls();

    diag_lock();
    uint64_t elapsed_ns = plat_time_ns() - g_diag.start_ns;
    double elapsed_s = elapsed_ns > 0 ? ((double)elapsed_ns / 1e9) : 0.001;
    DiagPercentiles wall_p, cpu_act_p, cpu_wait_p, gpu_p;
    compute_frame_stats_locked(&wall_p, &cpu_act_p, &cpu_wait_p, &gpu_p);

    fprintf(fp, "========================================================================\n");
    fprintf(fp, "MLB17 COMPATIBILITY PROFILING & DIAGNOSTICS REPORT\n");
    fprintf(fp, "Mode=%s  Elapsed=%.3f s  HostCPUs=%u\n",
            diag_mode_name(g_diag.mode), elapsed_s, plat_host_cpu_count());
    fprintf(fp, "========================================================================\n");

    /* 1. Frame Profiler */
    fprintf(fp, "\n[1. FRAME PROFILER]\n");
    fprintf(fp, "  Total frames: %llu  Stutters (>%.2f ms): %llu  AvgFPS: %.2f\n",
            (unsigned long long)g_diag.total_frames,
            g_diag.stutter_threshold_ms,
            (unsigned long long)g_diag.stutter_count,
            wall_p.mean_ms > 0.0 ? (1000.0 / wall_p.mean_ms) : 0.0);
    fprintf(fp, "  Wall ms    : P50=%.3f P95=%.3f P99=%.3f P99.9=%.3f Max=%.3f Mean=%.3f (n=%zu)\n",
            wall_p.p50_ms, wall_p.p95_ms, wall_p.p99_ms, wall_p.p999_ms, wall_p.max_ms, wall_p.mean_ms, wall_p.sample_count);
    fprintf(fp, "  CPU act ms : P50=%.3f P95=%.3f P99=%.3f Max=%.3f Mean=%.3f\n",
            cpu_act_p.p50_ms, cpu_act_p.p95_ms, cpu_act_p.p99_ms, cpu_act_p.max_ms, cpu_act_p.mean_ms);
    fprintf(fp, "  CPU wait ms: P50=%.3f P95=%.3f P99=%.3f Max=%.3f Mean=%.3f\n",
            cpu_wait_p.p50_ms, cpu_wait_p.p95_ms, cpu_wait_p.p99_ms, cpu_wait_p.max_ms, cpu_wait_p.mean_ms);
    fprintf(fp, "  GPU ms     : P50=%.3f P95=%.3f P99=%.3f Max=%.3f Mean=%.3f (n=%zu)\n",
            gpu_p.p50_ms, gpu_p.p95_ms, gpu_p.p99_ms, gpu_p.max_ms, gpu_p.mean_ms, gpu_p.sample_count);
    fprintf(fp, "  Stage totals & critical-path hits:\n");
    for (uint32_t i = 0; i < (uint32_t)DIAG_STAGE_COUNT; ++i) {
        if (g_diag.total_stage_ns[i] == 0u && g_diag.critical_stage_counts[i] == 0u) continue;
        fprintf(fp, "    %-16s total=%10.3f ms  critical_frames=%llu\n",
                diag_stage_name((DiagFrameStage)i),
                (double)g_diag.total_stage_ns[i] / 1e6,
                (unsigned long long)g_diag.critical_stage_counts[i]);
    }

    /* 2. Thread Profiler */
    uint64_t total_cpu_ns = 0u;
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        total_cpu_ns += g_diag.threads[i].os_user_ns + g_diag.threads[i].os_kernel_ns;
    }
    fprintf(fp, "\n[2. THREAD PROFILER] (threads=%zu, parallel_cpu_cores_avg=%.2f)\n",
            g_diag.thread_count, (double)total_cpu_ns / (double)(elapsed_ns ? elapsed_ns : 1u));
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        const DiagThreadEntry *te = &g_diag.threads[i];
        char entry_sym[64];
        format_addr(te->entry_addr, entry_sym, sizeof(entry_sym));
        double cpu_ms = (double)(te->os_user_ns + te->os_kernel_ns) / 1e6;
        double wait_ms = (double)(te->wait_sync_ns + te->wait_sleep_ns + te->wait_gpu_ns + te->wait_io_ns) / 1e6;
        fprintf(fp, "  T%-6llu %-22s kind=%-11s state=%-11s cpu=%8.1fms (u=%.1f k=%.1f) "
                    "wait=%8.1fms (sync=%.1f gpu=%.1f io=%.1f slp=%.1f) blk=%llu yld=%llu "
                    "core=%u prio=%d aff=0x%llx entry=%s\n",
                (unsigned long long)te->os_tid, te->name, thread_kind_name(te->kind),
                thread_state_name(te->current_state),
                cpu_ms, (double)te->os_user_ns / 1e6, (double)te->os_kernel_ns / 1e6,
                wait_ms, (double)te->wait_sync_ns / 1e6, (double)te->wait_gpu_ns / 1e6,
                (double)te->wait_io_ns / 1e6, (double)te->wait_sleep_ns / 1e6,
                (unsigned long long)te->block_count, (unsigned long long)te->yield_count,
                te->last_cpu, te->priority, (unsigned long long)te->requested_affinity,
                entry_sym);
    }

    /* 3. Synchronization Tracker */
    fprintf(fp, "\n[3. SYNCHRONIZATION TRACKER] (deadlocks=%llu, long_waits=%llu)\n",
            (unsigned long long)g_diag.deadlocks_detected,
            (unsigned long long)g_diag.long_waits_detected);
    for (uint32_t k = 0; k < (uint32_t)DIAG_SYNC_COUNT; ++k) {
        if (g_diag.sync_acquires[k] == 0u && g_diag.sync_signals[k] == 0u) continue;
        fprintf(fp, "  %-10s acq=%llu cont=%llu waits=%llu tmo=%llu sig=%llu wait_total=%.2fms wait_max=%.2fms\n",
                diag_sync_kind_name((DiagSyncKind)k),
                (unsigned long long)g_diag.sync_acquires[k],
                (unsigned long long)g_diag.sync_contentions[k],
                (unsigned long long)g_diag.sync_waits[k],
                (unsigned long long)g_diag.sync_timeouts[k],
                (unsigned long long)g_diag.sync_signals[k],
                (double)g_diag.sync_wait_ns[k] / 1e6,
                (double)g_diag.sync_max_wait_ns[k] / 1e6);
    }

    /* 4. API Compatibility Tracker */
    size_t api_impl = 0, api_part = 0, api_stub = 0, api_miss = g_diag.missing_api_count;
    for (size_t i = 0; i < DIAG_MAX_API_ENTRIES; ++i) {
        if (!g_diag.apis[i].occupied) continue;
        switch (g_diag.apis[i].status) {
        case DIAG_API_IMPLEMENTED: api_impl++; break;
        case DIAG_API_PARTIAL:     api_part++; break;
        case DIAG_API_STUB:        api_stub++; break;
        case DIAG_API_MISSING:     api_miss++; break;
        }
    }
    fprintf(fp, "\n[4. API COMPATIBILITY TRACKER]\n");
    fprintf(fp, "  Registered: impl=%zu partial=%zu stub=%zu missing=%zu\n",
            api_impl, api_part, api_stub, api_miss);
    for (size_t i = 0; i < g_diag.missing_api_count; ++i) {
        const DiagMissingApi *m = &g_diag.missing_apis[i];
        fprintf(fp, "  [MISSING] %s::%s NID=%s req_by=%s reloc=0x%llx weak=%d hits=%llu\n",
                m->module, m->library, m->nid, m->req_module,
                (unsigned long long)m->reloc_offset, m->weak ? 1 : 0,
                (unsigned long long)m->hit_count);
    }
    int api_shown = 0;
    for (size_t i = 0; i < DIAG_MAX_API_ENTRIES && api_shown < 30; ++i) {
        const DiagApiEntry *e = &g_diag.apis[i];
        if (!e->occupied || e->call_count == 0u) continue;
        if (e->status == DIAG_API_IMPLEMENTED && e->error_count == 0u) continue;
        char cstr[64];
        format_addr(e->last_caller, cstr, sizeof(cstr));
        fprintf(fp, "  [%-7s] %s::%s (%s) calls=%llu err=%llu last_ret=0x%llx caller=%s\n",
                diag_api_status_name(e->status), e->module, e->name, e->nid,
                (unsigned long long)e->call_count, (unsigned long long)e->error_count,
                (unsigned long long)e->last_ret, cstr);
        api_shown++;
    }

    /* 5. GPU Profiler */
    fprintf(fp, "\n[5. GPU PROFILER]\n");
    fprintf(fp, "  RenderPasses=%llu DrawsExecuted=%llu Resolves=%llu Clears=%llu VkCompute=%llu\n",
            (unsigned long long)atomic_load(&g_diag.render_passes),
            (unsigned long long)atomic_load(&g_diag.draws_executed),
            (unsigned long long)atomic_load(&g_diag.cb_resolves),
            (unsigned long long)atomic_load(&g_diag.rt_clears),
            (unsigned long long)atomic_load(&g_diag.vk_compute_dispatches));
    fprintf(fp, "  PM4 Dispatches: total=%llu fast_clear=%llu IGNORED=%llu\n",
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_total),
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_fast_clear),
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_ignored));
    fprintf(fp, "  GNM Submits=%llu err=%llu dcbs=%llu max_dcbs=%u  LastMarker=\"%s\"\n",
            (unsigned long long)atomic_load(&g_diag.gnm_submits),
            (unsigned long long)atomic_load(&g_diag.gnm_submit_errors),
            (unsigned long long)atomic_load(&g_diag.gnm_dcbs_total),
            atomic_load(&g_diag.gnm_max_dcbs),
            g_diag.last_gnm_marker[0] ? g_diag.last_gnm_marker : "-");
    fprintf(fp, "  VkQueue: submits=%llu fence_waits=%llu (%.2fms) wait_idles=%llu pres_rt=%llu pres_fb=%llu sw_recreate=%llu\n",
            (unsigned long long)atomic_load(&g_diag.vk_queue_submits),
            (unsigned long long)atomic_load(&g_diag.vk_fence_waits),
            (double)atomic_load(&g_diag.vk_fence_wait_ns) / 1e6,
            (unsigned long long)atomic_load(&g_diag.vk_queue_wait_idles),
            (unsigned long long)atomic_load(&g_diag.vk_presents_rt),
            (unsigned long long)atomic_load(&g_diag.vk_presents_fallback),
            (unsigned long long)atomic_load(&g_diag.vk_swapchain_recreates));
    fprintf(fp, "  Draws Skipped:");
    for (uint32_t i = 0; i < (uint32_t)DIAG_DRAW_SKIP_COUNT; ++i) {
        uint64_t v = atomic_load(&g_diag.draws_skipped[i]);
        if (v) fprintf(fp, " %s=%llu", diag_skip_reason_name((DiagDrawSkipReason)i), (unsigned long long)v);
    }
    fprintf(fp, "\n  Barriers:");
    for (uint32_t i = 0; i < (uint32_t)DIAG_BARRIER_COUNT; ++i) {
        uint64_t v = atomic_load(&g_diag.barriers[i]);
        if (v) fprintf(fp, " %s=%llu", barrier_kind_name((DiagBarrierKind)i), (unsigned long long)v);
    }
    fprintf(fp, "\n  PM4 Errors=%llu ZeroPads=%llu  Top Opcodes:",
            (unsigned long long)atomic_load(&g_diag.pm4_stream_errors),
            (unsigned long long)atomic_load(&g_diag.pm4_zero_pads));
    for (uint32_t op = 0; op < 256u; ++op) {
        uint64_t v = atomic_load(&g_diag.pm4_opcode_counts[op]);
        if (v > 0u) fprintf(fp, " 0x%02x=%llu", op, (unsigned long long)v);
    }
    fprintf(fp, "\n  VkValidation: errors=%llu warnings=%llu perf=%llu unique=%zu\n",
            (unsigned long long)atomic_load(&g_diag.vk_val_errors),
            (unsigned long long)atomic_load(&g_diag.vk_val_warnings),
            (unsigned long long)atomic_load(&g_diag.vk_val_perf_warnings),
            g_diag.vk_val_msg_count);
    for (size_t i = 0; i < g_diag.vk_val_msg_count; ++i) {
        fprintf(fp, "    [sev=0x%x][%s x%llu] %.140s\n",
                g_diag.vk_val_msgs[i].severity, g_diag.vk_val_msgs[i].vuid,
                (unsigned long long)g_diag.vk_val_msgs[i].count,
                g_diag.vk_val_msgs[i].message);
    }

    /* 6. Shader / Pipeline Tracker */
    fprintf(fp, "\n[6. SHADER & PIPELINE TRACKER]\n");
    for (uint32_t s = 0; s < (uint32_t)DIAG_SH_COUNT; ++s) {
        fprintf(fp, "  %-2s: ok=%llu fail=%llu fb=%llu hit=%llu miss=%llu recompile=%llu time=%.2fms (max=%.2fms)\n",
                shader_stage_name((DiagShaderStage)s),
                (unsigned long long)g_diag.sh_compile_ok[s],
                (unsigned long long)g_diag.sh_compile_fail[s],
                (unsigned long long)g_diag.sh_compile_fallback[s],
                (unsigned long long)g_diag.sh_cache_hits[s],
                (unsigned long long)g_diag.sh_cache_misses[s],
                (unsigned long long)g_diag.sh_recompiles[s],
                (double)g_diag.sh_compile_ns[s] / 1e6,
                (double)g_diag.sh_max_compile_ns[s] / 1e6);
    }
    fprintf(fp, "  Pipelines: gfx=%llu cs=%llu time=%.2fms hit=%llu miss=%llu\n",
            (unsigned long long)g_diag.gfx_pipelines_created,
            (unsigned long long)g_diag.cs_pipelines_created,
            (double)g_diag.pipeline_create_ns / 1e6,
            (unsigned long long)g_diag.pipeline_cache_hits,
            (unsigned long long)g_diag.pipeline_cache_misses);
    fprintf(fp, "  Unsupported GCN ops:");
    bool any_unsup = false;
    for (size_t i = 0; i < DIAG_MAX_UNSUP_OPS; ++i) {
        if (!g_diag.unsup_ops[i].occupied) continue;
        any_unsup = true;
        fprintf(fp, " %s:fmt%u:0x%02x(x%llu)",
                shader_stage_name(g_diag.unsup_ops[i].stage),
                g_diag.unsup_ops[i].fmt,
                g_diag.unsup_ops[i].opcode,
                (unsigned long long)g_diag.unsup_ops[i].count);
    }
    if (!any_unsup) fprintf(fp, " none");
    fprintf(fp, "\n");

    /* 7. Render Target Inspector */
    fprintf(fp, "\n[7. RENDER TARGET & STATE INSPECTOR]\n");
    fprintf(fp, "  MRT draws (CB1..7 enabled)=%llu  cb_target_mask>0xF=%llu  Slots:",
            (unsigned long long)atomic_load(&g_diag.draws_with_mrt),
            (unsigned long long)atomic_load(&g_diag.draws_cb_mask_gt_1));
    for (uint32_t i = 0; i < 8u; ++i) {
        uint64_t v = atomic_load(&g_diag.mrt_slot_usage[i]);
        if (v) fprintf(fp, " CB%u=%llu", i, (unsigned long long)v);
    }
    fprintf(fp, "\n  VP/Scissor: invalid_vp=%llu neg_vp_h=%llu zero_sc=%llu clamped_sc=%llu\n",
            (unsigned long long)atomic_load(&g_diag.invalid_vp_draws),
            (unsigned long long)atomic_load(&g_diag.neg_vp_h_draws),
            (unsigned long long)atomic_load(&g_diag.zero_scissor_draws),
            (unsigned long long)atomic_load(&g_diag.clamped_scissor_draws));
    fprintf(fp, "  T# accepted=%llu rej(dims=%llu size=%llu unmap=%llu) detile=%.2fms\n  Tex tiling:",
            (unsigned long long)atomic_load(&g_diag.tsharp_accepted),
            (unsigned long long)atomic_load(&g_diag.tsharp_rejected[DIAG_TSHARP_REJ_DIMS]),
            (unsigned long long)atomic_load(&g_diag.tsharp_rejected[DIAG_TSHARP_REJ_SIZE]),
            (unsigned long long)atomic_load(&g_diag.tsharp_rejected[DIAG_TSHARP_REJ_UNMAPPED]),
            (double)atomic_load(&g_diag.tex_detile_ns) / 1e6);
    for (uint32_t i = 0; i < 32u; ++i) {
        uint64_t v = atomic_load(&g_diag.tex_tiling_hist[i]);
        if (v) fprintf(fp, " mode0x%02x=%llu", i, (unsigned long long)v);
    }
    fprintf(fp, "\n  RenderTargets tracked:\n");
    int rt_shown = 0;
    for (size_t i = 0; i < DIAG_MAX_RTS && rt_shown < 20; ++i) {
        const DiagRtEntry *r = &g_diag.rts[i];
        if (!r->occupied) continue;
        fprintf(fp, "    %s 0x%llx %ux%u pitch=%u vkFmt=%u ps4(d=%u n=%u t=%u) layout=%u trans=%llu draw=%llu clr=%llu res=%llu samp=%llu pres=%llu\n",
                r->is_depth ? "DB" : "CB", (unsigned long long)r->base_addr,
                r->width, r->height, r->pitch_px, r->vk_format,
                r->ps4_dfmt, r->ps4_nfmt, r->ps4_tile_mode, r->last_layout,
                (unsigned long long)r->layout_transitions,
                (unsigned long long)r->draw_count,
                (unsigned long long)r->clear_count,
                (unsigned long long)r->resolve_count,
                (unsigned long long)r->sampled_count,
                (unsigned long long)r->presented_count);
        rt_shown++;
    }

    /* 8. Memory / Resource Tracker */
    fprintf(fp, "\n[8. MEMORY & RESOURCE TRACKER]\n");
    fprintf(fp, "  VMem: direct_alloc=%llu (%llu MiB) rel=%llu flex=%llu (%llu MiB) unmap=%llu mprot=%llu\n",
            (unsigned long long)atomic_load(&g_diag.vmem_direct_allocs),
            (unsigned long long)(atomic_load(&g_diag.vmem_direct_alloc_bytes) / (1024ULL * 1024ULL)),
            (unsigned long long)atomic_load(&g_diag.vmem_direct_releases),
            (unsigned long long)atomic_load(&g_diag.vmem_flex_maps),
            (unsigned long long)(atomic_load(&g_diag.vmem_flex_map_bytes) / (1024ULL * 1024ULL)),
            (unsigned long long)atomic_load(&g_diag.vmem_unmaps),
            (unsigned long long)atomic_load(&g_diag.vmem_mprotects));
    fprintf(fp, "  VEH : vmem=%llu bss=%llu fs=%llu sse4a=%llu unhandled=%llu invalid_range=%llu\n",
            (unsigned long long)atomic_load(&g_diag.veh_counts[0]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[1]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[2]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[3]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[4]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[5]));
    fprintf(fp, "  VMA : buf_alloc=%llu/free=%llu live=%.1fMiB  img_alloc=%llu/free=%llu live=%.1fMiB  peak=%.1fMiB  budget=%.1f/%.1fMiB\n",
            (unsigned long long)atomic_load(&g_diag.vma_buf_allocs),
            (unsigned long long)atomic_load(&g_diag.vma_buf_frees),
            (double)atomic_load(&g_diag.vma_buf_live_bytes) / (1024.0 * 1024.0),
            (unsigned long long)atomic_load(&g_diag.vma_img_allocs),
            (unsigned long long)atomic_load(&g_diag.vma_img_frees),
            (double)atomic_load(&g_diag.vma_img_live_bytes) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.vma_peak_bytes) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.vma_budget_usage_bytes) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.vma_budget_total_bytes) / (1024.0 * 1024.0));
    fprintf(fp, "  Cache: buf_hit=%llu miss=%llu subslice=%llu evict=%llu ring_peak=%.1fMiB ring_flush=%llu\n",
            (unsigned long long)atomic_load(&g_diag.cache_buf_hits),
            (unsigned long long)atomic_load(&g_diag.cache_buf_misses),
            (unsigned long long)atomic_load(&g_diag.cache_buf_subslice),
            (unsigned long long)atomic_load(&g_diag.cache_buf_evictions),
            (double)atomic_load(&g_diag.frame_ring_peak_bytes) / (1024.0 * 1024.0),
            (unsigned long long)atomic_load(&g_diag.frame_ring_flushes));
    fprintf(fp, "  Desc : sets_alloc=%llu updates=%llu resets=%llu dummy_ssbo=%llu dummy_tex=%llu\n",
            (unsigned long long)atomic_load(&g_diag.desc_sets_alloc),
            (unsigned long long)atomic_load(&g_diag.desc_updates),
            (unsigned long long)atomic_load(&g_diag.desc_pool_resets),
            (unsigned long long)atomic_load(&g_diag.dummy_ssbo_binds),
            (unsigned long long)atomic_load(&g_diag.dummy_tex_binds));

    /* 9. Transfer / I/O Profiler */
    fprintf(fp, "\n[9. TRANSFER & I/O PROFILER]\n");
    static const char *const xnames[4] = { "buf_upload", "ring_upload", "tex_upload", "readback" };
    for (uint32_t i = 0; i < 4u; ++i) {
        fprintf(fp, "  %-12s count=%llu bytes=%.2fMiB time=%.2fms\n",
                xnames[i],
                (unsigned long long)atomic_load(&g_diag.xfer_counts[i]),
                (double)atomic_load(&g_diag.xfer_bytes[i]) / (1024.0 * 1024.0),
                (double)atomic_load(&g_diag.xfer_ns[i]) / 1e6);
    }
    fprintf(fp, "  PM4 DMA: total=%llu shader_prefetch=%llu general_ignored=%llu (%.2fMiB)\n",
            (unsigned long long)atomic_load(&g_diag.dma_total),
            (unsigned long long)atomic_load(&g_diag.dma_shader_prefetch),
            (unsigned long long)atomic_load(&g_diag.dma_general_ignored),
            (double)atomic_load(&g_diag.dma_general_ignored_bytes) / (1024.0 * 1024.0));
    fprintf(fp, "  VFS: opens=%llu(err=%llu) closes=%llu reads=%llu(%.1fMiB %.1fms) preads=%llu(%.1fMiB %.1fms) writes=%llu stats=%llu\n",
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_OPEN]),
            (unsigned long long)atomic_load(&g_diag.vfs_errs[DIAG_VFS_OPEN]),
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_CLOSE]),
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_READ]),
            (double)atomic_load(&g_diag.vfs_bytes[DIAG_VFS_READ]) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.vfs_ns[DIAG_VFS_READ]) / 1e6,
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_PREAD]),
            (double)atomic_load(&g_diag.vfs_bytes[DIAG_VFS_PREAD]) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.vfs_ns[DIAG_VFS_PREAD]) / 1e6,
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_WRITE]),
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_STAT]));
    fprintf(fp, "  AJM: calls=%llu bytes=%.2fMiB time=%.2fms err=%llu  ImageDec: calls=%llu err=%llu\n",
            (unsigned long long)atomic_load(&g_diag.ajm_calls),
            (double)atomic_load(&g_diag.ajm_bytes) / (1024.0 * 1024.0),
            (double)atomic_load(&g_diag.ajm_ns) / 1e6,
            (unsigned long long)atomic_load(&g_diag.ajm_errors),
            (unsigned long long)atomic_load(&g_diag.imagedec_calls),
            (unsigned long long)atomic_load(&g_diag.imagedec_errors));

    /* 10. Timing Profiler */
    fprintf(fp, "\n[10. TIMING PROFILER]\n");
    fprintf(fp, "  Clocks: tsc=%llu proc_time=%llu clock_gettime=%llu gettimeofday=%llu tsc_freq=%llu\n",
            (unsigned long long)atomic_load(&g_diag.clk_queries[DIAG_CLK_TSC]),
            (unsigned long long)atomic_load(&g_diag.clk_queries[DIAG_CLK_PROC_TIME]),
            (unsigned long long)atomic_load(&g_diag.clk_queries[DIAG_CLK_CLOCK_GETTIME]),
            (unsigned long long)atomic_load(&g_diag.clk_queries[DIAG_CLK_GETTIMEOFDAY]),
            (unsigned long long)plat_tsc_freq());
    fprintf(fp, "  Sleeps: calls=%llu req=%.2fms actual=%.2fms overshoot=%.2fms max_over=%.2fms gt5ms=%llu\n",
            (unsigned long long)atomic_load(&g_diag.sleep_calls),
            (double)atomic_load(&g_diag.sleep_req_ns) / 1e6,
            (double)atomic_load(&g_diag.sleep_actual_ns) / 1e6,
            (double)atomic_load(&g_diag.sleep_overshoot_ns) / 1e6,
            (double)atomic_load(&g_diag.sleep_max_overshoot_ns) / 1e6,
            (unsigned long long)atomic_load(&g_diag.sleep_overshoot_gt5ms));
    fprintf(fp, "  Pacing: flip_rate=%d present_mode=%s missed_16ms=%llu missed_33ms=%llu avg_jitter=%.2fms\n",
            g_diag.flip_rate_setting, g_diag.present_mode_name,
            (unsigned long long)atomic_load(&g_diag.missed_16ms_frames),
            (unsigned long long)atomic_load(&g_diag.missed_33ms_frames),
            g_diag.inter_flip_jitter_count ? (g_diag.inter_flip_jitter_sum_ms / (double)g_diag.inter_flip_jitter_count) : 0.0);

    /* Automated Root-Cause Hints */
    fprintf(fp, "\n[ANOMALY SUMMARY]\n");
    for (uint32_t i = 0; i < (uint32_t)DIAG_ANOMALY_COUNT; ++i) {
        uint64_t v = atomic_load(&g_diag.anomaly_counts[i]);
        if (v) fprintf(fp, "  %-22s count=%llu\n", diag_anomaly_name((DiagAnomalyKind)i), (unsigned long long)v);
    }
    fprintf(fp, "========================================================================\n");
    diag_unlock();
    fflush(fp);
}

bool diag_export_text_report(const char *path) {
    if (!path || !*path) return false;
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    diag_dump_text_report(fp);
    return fclose(fp) == 0;
}

bool diag_export_json_report(const char *path) {
    if (!path || !*path) return false;
    diag_thread_sample_all_os_times();
    (void)diag_sync_check_deadlocks_and_stalls();

    FILE *fp = fopen(path, "w");
    if (!fp) return false;

    diag_lock();
    uint64_t elapsed_ns = plat_time_ns() - g_diag.start_ns;
    DiagPercentiles wall_p, cpu_act_p, cpu_wait_p, gpu_p;
    compute_frame_stats_locked(&wall_p, &cpu_act_p, &cpu_wait_p, &gpu_p);

    fprintf(fp, "{\n");
    fprintf(fp, "  \"mode\": \"%s\",\n", diag_mode_name(g_diag.mode));
    fprintf(fp, "  \"elapsed_ms\": %.3f,\n", (double)elapsed_ns / 1e6);
    fprintf(fp, "  \"host_cpus\": %u,\n", plat_host_cpu_count());

    fprintf(fp, "  \"frame\": {\n");
    fprintf(fp, "    \"total_frames\": %llu, \"stutters\": %llu, \"threshold_ms\": %.3f,\n",
            (unsigned long long)g_diag.total_frames, (unsigned long long)g_diag.stutter_count, g_diag.stutter_threshold_ms);
    fprintf(fp, "    \"wall_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f, \"n\": %zu},\n",
            wall_p.p50_ms, wall_p.p95_ms, wall_p.p99_ms, wall_p.max_ms, wall_p.mean_ms, wall_p.sample_count);
    fprintf(fp, "    \"cpu_active_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f},\n",
            cpu_act_p.p50_ms, cpu_act_p.p95_ms, cpu_act_p.p99_ms, cpu_act_p.max_ms, cpu_act_p.mean_ms);
    fprintf(fp, "    \"cpu_wait_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f},\n",
            cpu_wait_p.p50_ms, cpu_wait_p.p95_ms, cpu_wait_p.p99_ms, cpu_wait_p.max_ms, cpu_wait_p.mean_ms);
    fprintf(fp, "    \"gpu_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f, \"n\": %zu},\n",
            gpu_p.p50_ms, gpu_p.p95_ms, gpu_p.p99_ms, gpu_p.max_ms, gpu_p.mean_ms, gpu_p.sample_count);
    fprintf(fp, "    \"stages\": {");
    for (uint32_t i = 0; i < (uint32_t)DIAG_STAGE_COUNT; ++i) {
        fprintf(fp, "%s\"%s\": {\"total_ms\": %.3f, \"critical_hits\": %llu}",
                i ? ", " : "", diag_stage_name((DiagFrameStage)i),
                (double)g_diag.total_stage_ns[i] / 1e6,
                (unsigned long long)g_diag.critical_stage_counts[i]);
    }
    fprintf(fp, "}\n  },\n");

    fprintf(fp, "  \"threads\": [\n");
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        const DiagThreadEntry *te = &g_diag.threads[i];
        char esym[64];
        format_addr(te->entry_addr, esym, sizeof(esym));
        fprintf(fp, "    {\"tid\": %llu, \"name\": \"", (unsigned long long)te->os_tid);
        json_escape(fp, te->name);
        fprintf(fp, "\", \"kind\": \"%s\", \"state\": \"%s\", \"user_ms\": %.3f, \"kernel_ms\": %.3f, "
                    "\"wait_sync_ms\": %.3f, \"wait_gpu_ms\": %.3f, \"wait_io_ms\": %.3f, \"wait_sleep_ms\": %.3f, "
                    "\"blocks\": %llu, \"yields\": %llu, \"cpu\": %u, \"prio\": %d, \"affinity\": \"0x%llx\", \"entry\": \"",
                thread_kind_name(te->kind), thread_state_name(te->current_state),
                (double)te->os_user_ns / 1e6, (double)te->os_kernel_ns / 1e6,
                (double)te->wait_sync_ns / 1e6, (double)te->wait_gpu_ns / 1e6,
                (double)te->wait_io_ns / 1e6, (double)te->wait_sleep_ns / 1e6,
                (unsigned long long)te->block_count, (unsigned long long)te->yield_count,
                te->last_cpu, te->priority, (unsigned long long)te->requested_affinity);
        json_escape(fp, esym);
        fprintf(fp, "\"}%s\n", (i + 1u < g_diag.thread_count) ? "," : "");
    }
    fprintf(fp, "  ],\n");

    fprintf(fp, "  \"sync\": {\"deadlocks\": %llu, \"long_waits\": %llu, \"kinds\": {",
            (unsigned long long)g_diag.deadlocks_detected, (unsigned long long)g_diag.long_waits_detected);
    for (uint32_t k = 0; k < (uint32_t)DIAG_SYNC_COUNT; ++k) {
        fprintf(fp, "%s\"%s\": {\"acq\": %llu, \"cont\": %llu, \"waits\": %llu, \"tmo\": %llu, \"sig\": %llu, \"wait_ms\": %.3f, \"max_ms\": %.3f}",
                k ? ", " : "", diag_sync_kind_name((DiagSyncKind)k),
                (unsigned long long)g_diag.sync_acquires[k], (unsigned long long)g_diag.sync_contentions[k],
                (unsigned long long)g_diag.sync_waits[k], (unsigned long long)g_diag.sync_timeouts[k],
                (unsigned long long)g_diag.sync_signals[k],
                (double)g_diag.sync_wait_ns[k] / 1e6, (double)g_diag.sync_max_wait_ns[k] / 1e6);
    }
    fprintf(fp, "}, \"top_objects\": [\n");
    const DiagSyncObj *sync_ptrs[DIAG_MAX_SYNC_OBJS];
    size_t sync_n = 0u;
    for (size_t i = 0; i < DIAG_MAX_SYNC_OBJS; ++i) {
        if (g_diag.sync_objs[i].occupied) {
            sync_ptrs[sync_n++] = &g_diag.sync_objs[i];
        }
    }
    if (sync_n > 1u) {
        qsort(sync_ptrs, sync_n, sizeof(sync_ptrs[0]), cmp_sync_obj_desc);
    }
    size_t sync_emit = (sync_n < 40u) ? sync_n : 40u;
    for (size_t i = 0; i < sync_emit; ++i) {
        const DiagSyncObj *s = sync_ptrs[i];
        fprintf(fp, "    {\"obj_id\": \"0x%llx\", \"kind\": \"%s\", \"name\": \"",
                (unsigned long long)s->obj_id, diag_sync_kind_name(s->kind));
        json_escape(fp, s->name);
        fprintf(fp, "\", \"acquires\": %llu, \"contentions\": %llu, \"waits\": %llu, "
                    "\"wait_ms\": %.3f, \"max_wait_ms\": %.3f, \"hold_ms\": %.3f, \"max_hold_ms\": %.3f, "
                    "\"owner_tid\": %llu, \"last_waiter_tid\": %llu, \"last_waiter_name\": \"",
                (unsigned long long)s->acquires,
                (unsigned long long)s->contentions,
                (unsigned long long)s->waits,
                (double)s->total_wait_ns / 1e6,
                (double)s->max_wait_ns / 1e6,
                (double)s->total_hold_ns / 1e6,
                (double)s->max_hold_ns / 1e6,
                (unsigned long long)s->owner_tid,
                (unsigned long long)s->last_waiter_tid);
        json_escape(fp, find_thread_name_locked(s->last_waiter_tid));
        fprintf(fp, "\", \"top_owners\": [");
        bool first_o = true;
        for (size_t o = 0; o < 4u; ++o) {
            if (s->top_owner_tids[o] == 0u || s->top_owner_counts[o] == 0u) continue;
            fprintf(fp, "%s{\"tid\": %llu, \"name\": \"",
                    first_o ? "" : ", ", (unsigned long long)s->top_owner_tids[o]);
            json_escape(fp, find_thread_name_locked(s->top_owner_tids[o]));
            fprintf(fp, "\", \"count\": %llu}", (unsigned long long)s->top_owner_counts[o]);
            first_o = false;
        }
        fprintf(fp, "]}%s\n", (i + 1u < sync_emit) ? "," : "");
    }
    fprintf(fp, "  ]},\n");

    fprintf(fp, "  \"gpu\": {\n");
    fprintf(fp, "    \"render_passes\": %llu, \"draws_executed\": %llu, \"resolves\": %llu, \"clears\": %llu,\n",
            (unsigned long long)atomic_load(&g_diag.render_passes),
            (unsigned long long)atomic_load(&g_diag.draws_executed),
            (unsigned long long)atomic_load(&g_diag.cb_resolves),
            (unsigned long long)atomic_load(&g_diag.rt_clears));
    fprintf(fp, "    \"pm4_dispatches_total\": %llu, \"pm4_dispatches_fast_clear\": %llu, \"pm4_dispatches_ignored\": %llu,\n",
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_total),
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_fast_clear),
            (unsigned long long)atomic_load(&g_diag.pm4_dispatches_ignored));
    fprintf(fp, "    \"gnm_submits\": %llu, \"gnm_dcbs\": %llu, \"gnm_max_dcbs\": %u,\n",
            (unsigned long long)atomic_load(&g_diag.gnm_submits),
            (unsigned long long)atomic_load(&g_diag.gnm_dcbs_total),
            atomic_load(&g_diag.gnm_max_dcbs));
    fprintf(fp, "    \"vk_submits\": %llu, \"vk_fence_waits\": %llu, \"vk_fence_wait_ms\": %.3f, \"vk_wait_idles\": %llu,\n",
            (unsigned long long)atomic_load(&g_diag.vk_queue_submits),
            (unsigned long long)atomic_load(&g_diag.vk_fence_waits),
            (double)atomic_load(&g_diag.vk_fence_wait_ns) / 1e6,
            (unsigned long long)atomic_load(&g_diag.vk_queue_wait_idles));
    fprintf(fp, "    \"vk_val_errors\": %llu, \"vk_val_warnings\": %llu, \"vk_val_perf\": %llu\n",
            (unsigned long long)atomic_load(&g_diag.vk_val_errors),
            (unsigned long long)atomic_load(&g_diag.vk_val_warnings),
            (unsigned long long)atomic_load(&g_diag.vk_val_perf_warnings));
    fprintf(fp, "  },\n");

    fprintf(fp, "  \"shaders\": {\"gfx_pipelines\": %llu, \"cs_pipelines\": %llu, \"pipeline_ms\": %.3f, \"unsupported_ops\": [",
            (unsigned long long)g_diag.gfx_pipelines_created,
            (unsigned long long)g_diag.cs_pipelines_created,
            (double)g_diag.pipeline_create_ns / 1e6);
    bool first = true;
    for (size_t i = 0; i < DIAG_MAX_UNSUP_OPS; ++i) {
        if (!g_diag.unsup_ops[i].occupied) continue;
        fprintf(fp, "%s{\"stage\": \"%s\", \"fmt\": %u, \"op\": \"0x%02x\", \"count\": %llu}",
                first ? "" : ", ", shader_stage_name(g_diag.unsup_ops[i].stage),
                g_diag.unsup_ops[i].fmt, g_diag.unsup_ops[i].opcode,
                (unsigned long long)g_diag.unsup_ops[i].count);
        first = false;
    }
    fprintf(fp, "]},\n");

    fprintf(fp, "  \"rt\": {\"mrt_draws\": %llu, \"cb_mask_gt_1\": %llu, \"invalid_vp\": %llu, \"zero_scissor\": %llu, \"tsharp_accepted\": %llu, \"tex_detile_ms\": %.3f},\n",
            (unsigned long long)atomic_load(&g_diag.draws_with_mrt),
            (unsigned long long)atomic_load(&g_diag.draws_cb_mask_gt_1),
            (unsigned long long)atomic_load(&g_diag.invalid_vp_draws),
            (unsigned long long)atomic_load(&g_diag.zero_scissor_draws),
            (unsigned long long)atomic_load(&g_diag.tsharp_accepted),
            (double)atomic_load(&g_diag.tex_detile_ns) / 1e6);

    fprintf(fp, "  \"memory\": {\"vma_buf_live\": %llu, \"vma_img_live\": %llu, \"vma_peak\": %llu, \"veh_vmem\": %llu, \"veh_bss\": %llu, \"desc_updates\": %llu, \"dummy_ssbo\": %llu, \"dummy_tex\": %llu},\n",
            (unsigned long long)atomic_load(&g_diag.vma_buf_live_bytes),
            (unsigned long long)atomic_load(&g_diag.vma_img_live_bytes),
            (unsigned long long)atomic_load(&g_diag.vma_peak_bytes),
            (unsigned long long)atomic_load(&g_diag.veh_counts[0]),
            (unsigned long long)atomic_load(&g_diag.veh_counts[1]),
            (unsigned long long)atomic_load(&g_diag.desc_updates),
            (unsigned long long)atomic_load(&g_diag.dummy_ssbo_binds),
            (unsigned long long)atomic_load(&g_diag.dummy_tex_binds));

    fprintf(fp, "  \"allocations\": {\"vmem_direct_allocs\": %llu, \"vmem_direct_alloc_bytes\": %llu, "
                "\"vmem_direct_releases\": %llu, \"vmem_direct_release_bytes\": %llu, "
                "\"vmem_flex_maps\": %llu, \"vmem_flex_map_bytes\": %llu, "
                "\"vmem_pool_commit_bytes\": %llu, \"vmem_unmaps\": %llu, \"vmem_mprotects\": %llu, "
                "\"vma_buf_allocs\": %llu, \"vma_img_allocs\": %llu, \"desc_sets_alloc\": %llu},\n",
            (unsigned long long)atomic_load(&g_diag.vmem_direct_allocs),
            (unsigned long long)atomic_load(&g_diag.vmem_direct_alloc_bytes),
            (unsigned long long)atomic_load(&g_diag.vmem_direct_releases),
            (unsigned long long)atomic_load(&g_diag.vmem_direct_release_bytes),
            (unsigned long long)atomic_load(&g_diag.vmem_flex_maps),
            (unsigned long long)atomic_load(&g_diag.vmem_flex_map_bytes),
            (unsigned long long)atomic_load(&g_diag.vmem_pool_commit_bytes),
            (unsigned long long)atomic_load(&g_diag.vmem_unmaps),
            (unsigned long long)atomic_load(&g_diag.vmem_mprotects),
            (unsigned long long)atomic_load(&g_diag.vma_buf_allocs),
            (unsigned long long)atomic_load(&g_diag.vma_img_allocs),
            (unsigned long long)atomic_load(&g_diag.desc_sets_alloc));

    fprintf(fp, "  \"io\": {\"dma_total\": %llu, \"dma_shader_prefetch\": %llu, \"dma_general_ignored\": %llu, \"vfs_reads\": %llu, \"vfs_preads\": %llu, \"ajm_calls\": %llu, \"imagedec_calls\": %llu},\n",
            (unsigned long long)atomic_load(&g_diag.dma_total),
            (unsigned long long)atomic_load(&g_diag.dma_shader_prefetch),
            (unsigned long long)atomic_load(&g_diag.dma_general_ignored),
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_READ]),
            (unsigned long long)atomic_load(&g_diag.vfs_ops[DIAG_VFS_PREAD]),
            (unsigned long long)atomic_load(&g_diag.ajm_calls),
            (unsigned long long)atomic_load(&g_diag.imagedec_calls));

    fprintf(fp, "  \"timing\": {\"sleep_calls\": %llu, \"sleep_overshoot_ms\": %.3f, \"sleep_max_over_ms\": %.3f, \"sleep_gt5ms\": %llu, \"present_mode\": \"",
            (unsigned long long)atomic_load(&g_diag.sleep_calls),
            (double)atomic_load(&g_diag.sleep_overshoot_ns) / 1e6,
            (double)atomic_load(&g_diag.sleep_max_overshoot_ns) / 1e6,
            (unsigned long long)atomic_load(&g_diag.sleep_overshoot_gt5ms));
    json_escape(fp, g_diag.present_mode_name);
    fprintf(fp, "\", \"flip_rate\": %d},\n", g_diag.flip_rate_setting);

    fprintf(fp, "  \"anomalies\": {");
    for (uint32_t i = 0; i < (uint32_t)DIAG_ANOMALY_COUNT; ++i) {
        fprintf(fp, "%s\"%s\": %llu", i ? ", " : "", diag_anomaly_name((DiagAnomalyKind)i),
                (unsigned long long)atomic_load(&g_diag.anomaly_counts[i]));
    }
    fprintf(fp, "}\n}\n");

    diag_unlock();
    return fclose(fp) == 0;
}

bool diag_export_trace_json(const char *path) {
    if (!path || !*path) return false;
    FILE *fp = fopen(path, "w");
    if (!fp) return false;

    diag_lock();
    uint64_t t0 = g_diag.start_ns;
    fprintf(fp, "{\"traceEvents\":[\n");
    bool first = true;
    for (size_t i = 0; i < g_diag.thread_count; ++i) {
        const DiagThreadEntry *te = &g_diag.threads[i];
        fprintf(fp, "%s{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":%llu,\"args\":{\"name\":\"",
                first ? "" : ",\n", (unsigned long long)te->os_tid);
        json_escape(fp, te->name);
        fprintf(fp, "\"}}");
        first = false;
    }
    if (g_diag.trace_ring) {
        uint64_t total = atomic_load_explicit(&g_diag.trace_write_idx, memory_order_acquire);
        uint64_t start = (total > DIAG_TRACE_CAP) ? (total - DIAG_TRACE_CAP) : 0u;
        for (uint64_t idx = start; idx < total; ++idx) {
            const DiagTraceEvent *ev = &g_diag.trace_ring[idx % DIAG_TRACE_CAP];
            if (!ev->name) continue;
            double ts_us = (ev->ts_ns >= t0) ? ((double)(ev->ts_ns - t0) / 1000.0) : 0.0;
            double dur_us = (double)ev->dur_ns / 1000.0;
            fprintf(fp, "%s{\"name\":\"", first ? "" : ",\n");
            json_escape(fp, ev->name);
            fprintf(fp, "\",\"cat\":\"%s\",\"ph\":\"%c\",\"pid\":1,\"tid\":%llu,\"ts\":%.3f",
                    ev->cat ? ev->cat : "core", ev->ph ? ev->ph : 'i',
                    (unsigned long long)ev->tid, ts_us);
            if (ev->ph == 'X') fprintf(fp, ",\"dur\":%.3f", dur_us);
            if (ev->arg0 || ev->arg1) {
                fprintf(fp, ",\"args\":{\"a0\":%llu,\"a1\":%llu}",
                        (unsigned long long)ev->arg0, (unsigned long long)ev->arg1);
            }
            fputc('}', fp);
            first = false;
        }
    }
    fprintf(fp, "\n]}\n");
    diag_unlock();
    return fclose(fp) == 0;
}

void diag_flush_outputs(void) {
    if (!diag_is_enabled()) return;
    ensure_dir_recursive(g_diag.output_dir);
    char txt_path[600], json_path[600];
    snprintf(txt_path, sizeof(txt_path), "%s/diag_report.txt", g_diag.output_dir);
    snprintf(json_path, sizeof(json_path), "%s/diag_report.json", g_diag.output_dir);
    (void)diag_export_text_report(txt_path);
    (void)diag_export_json_report(json_path);
    if (g_diag.mode == DIAG_MODE_FULL && g_diag.trace_out_path[0]) {
        (void)diag_export_trace_json(g_diag.trace_out_path);
    }
}

void diag_maybe_periodic_flush(void) {
    if (!diag_is_enabled() || g_diag.periodic_flush_ms == 0u) return;
    uint64_t now = plat_time_ns();
    uint64_t interval_ns = (uint64_t)g_diag.periodic_flush_ms * 1000000ULL;
    if (now > g_diag.last_periodic_flush_ns && (now - g_diag.last_periodic_flush_ns) >= interval_ns) {
        g_diag.last_periodic_flush_ns = now;
        diag_flush_outputs();
    }
}
