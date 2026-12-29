#ifndef MLB17_DIAG_H
#define MLB17_DIAG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Compatibility Profiling & Diagnostics Engine (MLB The Show 17 PS4 -> PC/Vulkan)
 * Pure C/C++20-compatible header (no C11 _Atomic exposed).
 * Modes: OFF (0), LIGHT (1), FULL (2).
 * ============================================================================ */

typedef enum DiagMode {
    DIAG_MODE_OFF   = 0,
    DIAG_MODE_LIGHT = 1,
    DIAG_MODE_FULL  = 2
} DiagMode;

/* Fast global mode flag for zero-overhead inline hot-path guards. */
extern volatile uint32_t g_diag_mode_fast;

static inline bool diag_is_enabled(void) {
    return g_diag_mode_fast != (uint32_t)DIAG_MODE_OFF;
}

static inline bool diag_is_full(void) {
    return g_diag_mode_fast >= (uint32_t)DIAG_MODE_FULL;
}

typedef enum DiagFrameStage {
    DIAG_STAGE_PM4_PARSE = 0,
    DIAG_STAGE_DRAW_ENCODE,
    DIAG_STAGE_SHADER_COMPILE,
    DIAG_STAGE_PIPELINE_CREATE,
    DIAG_STAGE_TEX_UPLOAD,
    DIAG_STAGE_BUF_UPLOAD,
    DIAG_STAGE_DESC_UPDATE,
    DIAG_STAGE_VK_SUBMIT_WAIT,
    DIAG_STAGE_VK_PRESENT,
    DIAG_STAGE_VFS_IO,
    DIAG_STAGE_SYNC_WAIT,
    DIAG_STAGE_GPU_ACTIVE,
    DIAG_STAGE_COUNT
} DiagFrameStage;

typedef enum DiagThreadKind {
    DIAG_THREAD_UNKNOWN = 0,
    DIAG_THREAD_GUEST,
    DIAG_THREAD_HOST_MAIN,
    DIAG_THREAD_HOST_AUDIO,
    DIAG_THREAD_HOST_WORKER
} DiagThreadKind;

typedef enum DiagThreadState {
    DIAG_TSTATE_RUNNING = 0,
    DIAG_TSTATE_WAIT_MUTEX,
    DIAG_TSTATE_WAIT_COND,
    DIAG_TSTATE_WAIT_RWLOCK,
    DIAG_TSTATE_WAIT_SEMA,
    DIAG_TSTATE_WAIT_EQUEUE,
    DIAG_TSTATE_WAIT_GPU,
    DIAG_TSTATE_WAIT_IO,
    DIAG_TSTATE_SLEEPING,
    DIAG_TSTATE_EXITED,
    DIAG_TSTATE_COUNT
} DiagThreadState;

typedef enum DiagSyncKind {
    DIAG_SYNC_MUTEX = 0,
    DIAG_SYNC_COND,
    DIAG_SYNC_RWLOCK,
    DIAG_SYNC_SEMA,
    DIAG_SYNC_EQUEUE,
    DIAG_SYNC_EVENT_FLAG,
    DIAG_SYNC_GPU_FENCE,
    DIAG_SYNC_PM4_EOP,
    DIAG_SYNC_COUNT
} DiagSyncKind;

typedef enum DiagApiStatus {
    DIAG_API_IMPLEMENTED = 0,
    DIAG_API_PARTIAL,
    DIAG_API_STUB,
    DIAG_API_MISSING
} DiagApiStatus;

typedef enum DiagDrawSkipReason {
    DIAG_DRAW_SKIP_NOT_READY = 0,
    DIAG_DRAW_SKIP_ZERO_INDEX_OR_INDIRECT,
    DIAG_DRAW_SKIP_NO_COLOR_OR_DEPTH,
    DIAG_DRAW_SKIP_RT_FAIL,
    DIAG_DRAW_SKIP_SHADER_FAIL,
    DIAG_DRAW_SKIP_PIPELINE_FAIL,
    DIAG_DRAW_SKIP_INDEX_BUF_FAIL,
    DIAG_DRAW_SKIP_DESC_ALLOC_FAIL,
    DIAG_DRAW_SKIP_CMD_FAIL,
    DIAG_DRAW_SKIP_COUNT
} DiagDrawSkipReason;

typedef enum DiagBarrierKind {
    DIAG_BARRIER_LAYOUT_TRANSITION = 0,
    DIAG_BARRIER_COLOR_SELF_HAZARD,
    DIAG_BARRIER_DEPTH_SELF_HAZARD,
    DIAG_BARRIER_RESOLVE,
    DIAG_BARRIER_TEX_UPLOAD,
    DIAG_BARRIER_PRESENT,
    DIAG_BARRIER_READBACK,
    DIAG_BARRIER_COUNT
} DiagBarrierKind;

typedef enum DiagShaderStage {
    DIAG_SH_VS = 0,
    DIAG_SH_PS,
    DIAG_SH_CS,
    DIAG_SH_GS,
    DIAG_SH_COUNT
} DiagShaderStage;

typedef enum DiagTsharpRejectReason {
    DIAG_TSHARP_REJ_DIMS = 0,
    DIAG_TSHARP_REJ_SIZE,
    DIAG_TSHARP_REJ_UNMAPPED,
    DIAG_TSHARP_REJ_COUNT
} DiagTsharpRejectReason;

typedef enum DiagAnomalyKind {
    DIAG_ANOMALY_STUTTER = 0,
    DIAG_ANOMALY_DEADLOCK,
    DIAG_ANOMALY_LONG_WAIT,
    DIAG_ANOMALY_PM4_ERROR,
    DIAG_ANOMALY_PM4_UNKNOWN,
    DIAG_ANOMALY_COMPUTE_DROPPED,
    DIAG_ANOMALY_MRT_UNSUPPORTED,
    DIAG_ANOMALY_SHADER_UNSUPPORTED_OP,
    DIAG_ANOMALY_SHADER_FALLBACK,
    DIAG_ANOMALY_API_MISSING,
    DIAG_ANOMALY_API_STUB_OR_FAIL,
    DIAG_ANOMALY_VK_VALIDATION,
    DIAG_ANOMALY_SLEEP_OVERSHOOT,
    DIAG_ANOMALY_INVALID_VIEWPORT_SCISSOR,
    DIAG_ANOMALY_TSHARP_REJECT,
    DIAG_ANOMALY_COUNT
} DiagAnomalyKind;

typedef void (*DiagAddrFormatFn)(void *ctx, uint64_t addr, char *out, size_t cap);
typedef void (*DiagRdocTriggerFn)(void *ctx, const char *reason);

typedef struct DiagConfig {
    DiagMode mode;
    const char *output_dir;
    const char *trace_out_path;
    double stutter_threshold_ms;
    uint64_t long_wait_threshold_ms;
    uint32_t periodic_flush_ms;
    bool enable_anomaly_capture;
    DiagAddrFormatFn addr_format_fn;
    void *addr_format_ctx;
    DiagRdocTriggerFn rdoc_anomaly_trigger_fn;
    void *rdoc_anomaly_ctx;
} DiagConfig;

typedef struct DiagPercentiles {
    size_t sample_count;
    double min_ms;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    double p999_ms;
    double max_ms;
    double mean_ms;
} DiagPercentiles;

/* Lifecycle & config */
void diag_config_default(DiagConfig *cfg);
void diag_init(const DiagConfig *cfg);
void diag_shutdown(void);
void diag_reset(void);
void diag_set_mode(DiagMode mode);
DiagMode diag_get_mode(void);
const char *diag_get_output_dir(void);
bool diag_mode_from_string(const char *s, DiagMode *out);
const char *diag_mode_name(DiagMode mode);
void diag_set_addr_formatter(DiagAddrFormatFn fn, void *ctx);
void diag_set_rdoc_trigger(DiagRdocTriggerFn fn, void *ctx);

/* 1. Frame Profiler */
void diag_frame_begin(void);
void diag_frame_end(uint64_t flip_index);
void diag_frame_add_stage_ns(DiagFrameStage stage, uint64_t ns);
void diag_frame_record_gpu_ns(uint64_t gpu_ns);
void diag_frame_record_wall_ns(uint64_t wall_ns);

/* 2. Thread Profiler */
void diag_thread_register(DiagThreadKind kind, const char *name, uint64_t entry_addr);
void diag_thread_set_name(const char *name);
void diag_thread_set_affinity(uint64_t tid, uint64_t mask);
void diag_thread_set_priority(uint64_t tid, int32_t prio);
void diag_thread_unregister(void);
void diag_thread_enter_wait(DiagThreadState st, uint64_t obj_id, const char *obj_name);
void diag_thread_leave_wait(DiagThreadState st, uint64_t elapsed_ns);
void diag_thread_record_yield(void);
void diag_thread_sample_all_os_times(void);

/* 3. Synchronization Tracker */
void diag_sync_register(uint64_t obj_id, DiagSyncKind kind, const char *name);
void diag_sync_set_owner_hint(uint64_t obj_id, DiagSyncKind kind, uint64_t owner_tid);
void diag_sync_acquire_begin(uint64_t obj_id, DiagSyncKind kind, const char *name);
void diag_sync_acquire_end(uint64_t obj_id, DiagSyncKind kind, bool contended,
                           bool timed_out, uint64_t wait_ns);
void diag_sync_release(uint64_t obj_id, DiagSyncKind kind);
void diag_sync_signal(uint64_t obj_id, DiagSyncKind kind);
uint32_t diag_sync_check_deadlocks_and_stalls(void);

/* 4. API Compatibility Tracker */
void diag_api_register(const char *module, const char *library, const char *nid,
                       const char *name, DiagApiStatus status);
void diag_api_record_missing(const char *req_module, const char *module,
                             const char *library, const char *nid,
                             uint64_t reloc_offset, bool weak);
void diag_api_record_call(const char *module, const char *nid_or_name,
                          DiagApiStatus status, int64_t ret_val,
                          bool is_error, uint64_t caller_addr);

/* 5. GPU Profiler */
void diag_gpu_record_pm4_opcode(uint32_t opcode);
void diag_gpu_record_pm4_stream_error(uint32_t hdr, uint32_t pos, uint32_t dw_count, int32_t rc);
void diag_gpu_record_pm4_zero_pad(void);
void diag_gpu_record_pm4_dispatch(bool handled_fast_clear);
void diag_gpu_record_gnm_submit(uint32_t dcb_count, bool failed);
void diag_gpu_record_render_pass(void);
void diag_gpu_record_draw_executed(void);
void diag_gpu_record_draw_skip(DiagDrawSkipReason reason);
void diag_gpu_record_vk_compute_dispatch(void);
void diag_gpu_record_cb_resolve(void);
void diag_gpu_record_rt_clear(void);
void diag_gpu_record_barrier(DiagBarrierKind kind);
void diag_gpu_record_vk_submit(uint64_t fence_wait_ns, bool wait_idle);
void diag_gpu_record_vk_present(bool from_rt, bool swapchain_recreated);
void diag_gpu_record_marker(const char *name, bool is_push);
void diag_gpu_record_vk_validation(uint32_t severity, const char *vuid, const char *message);

/* 6. Shader / Pipeline Tracker */
void diag_shader_record_compile(DiagShaderStage stage, uint64_t shader_hash,
                                uint64_t code_addr, bool ok, bool is_fallback,
                                bool cache_hit, uint32_t insn_count,
                                uint32_t unsupported_ops, uint64_t compile_ns,
                                const char *err);
void diag_shader_record_draw_use(uint64_t shader_hash);
void diag_shader_record_unsupported_op(DiagShaderStage stage, uint32_t fmt,
                                       uint32_t opcode, uint64_t shader_hash,
                                       uint64_t code_addr);
void diag_pipeline_record(bool is_compute, bool cache_hit, uint64_t create_ns);

/* 7. Render Target & State Inspector */
void diag_rt_record_target(uint64_t base_addr, bool is_depth, uint32_t width,
                           uint32_t height, uint32_t pitch_px, uint32_t vk_format,
                           uint32_t ps4_dfmt, uint32_t ps4_nfmt, uint32_t ps4_tile_mode,
                           uint32_t layout, bool is_draw, bool is_clear,
                           bool is_resolve, bool is_sampled, bool is_presented);
void diag_rt_record_draw_mrt(uint32_t cb_slot_mask, uint32_t cb_target_mask,
                             uint32_t cb_shader_mask, uint32_t cb0_dfmt);
void diag_rt_record_viewport_scissor(bool invalid_vp, bool neg_vp_h,
                                     bool zero_scissor, bool clamped_scissor);
void diag_tex_record_tsharp(bool accepted, DiagTsharpRejectReason rej_reason,
                            uint32_t dfmt, uint32_t tiling_mode, uint64_t detile_ns);

/* 8. Memory / Resource Tracker */
void diag_mem_record_vmem(uint32_t op, uint64_t bytes);
/* op codes for diag_mem_record_vmem: */
#define DIAG_VMEM_DIRECT_ALLOC   0u
#define DIAG_VMEM_DIRECT_RELEASE 1u
#define DIAG_VMEM_FLEX_MAP       2u
#define DIAG_VMEM_POOL_COMMIT    3u
#define DIAG_VMEM_UNMAP          4u
#define DIAG_VMEM_MPROTECT       5u
void diag_mem_record_veh_event(uint32_t kind);
#define DIAG_VEH_VMEM_FAULT      0u
#define DIAG_VEH_BSS_FAULT       1u
#define DIAG_VEH_FS_EMULATED     2u
#define DIAG_VEH_SSE4A_EMULATED  3u
#define DIAG_VEH_UNHANDLED       4u
#define DIAG_VEH_INVALID_RANGE   5u
void diag_mem_record_vma_alloc(bool is_image, uint64_t bytes);
void diag_mem_record_vma_free(bool is_image, uint64_t bytes);
void diag_mem_update_vma_budget(uint64_t usage_bytes, uint64_t budget_bytes);
void diag_mem_record_cache_event(uint32_t kind, uint64_t value);
#define DIAG_CACHE_BUF_HIT       0u
#define DIAG_CACHE_BUF_MISS      1u
#define DIAG_CACHE_BUF_SUBSLICE  2u
#define DIAG_CACHE_BUF_EVICT     3u
#define DIAG_CACHE_RING_PEAK     4u
#define DIAG_CACHE_RING_FLUSH    5u
#define DIAG_CACHE_DESC_ALLOC    6u
#define DIAG_CACHE_DESC_UPDATE   7u
#define DIAG_CACHE_DESC_RESET    8u
#define DIAG_CACHE_DUMMY_SSBO    9u
#define DIAG_CACHE_DUMMY_TEX     10u

/* 9. Transfer / I/O Profiler */
void diag_io_record_gpu_transfer(uint32_t kind, uint64_t bytes, uint64_t ns);
#define DIAG_XFER_BUF_UPLOAD     0u
#define DIAG_XFER_RING_UPLOAD    1u
#define DIAG_XFER_TEX_UPLOAD     2u
#define DIAG_XFER_READBACK       3u
void diag_io_record_pm4_dma(bool is_shader_prefetch, uint64_t bytes);
void diag_io_record_vfs(uint32_t op, const char *path, uint64_t bytes,
                        uint64_t ns, bool is_error, bool is_render_thread);
#define DIAG_VFS_OPEN            0u
#define DIAG_VFS_CLOSE           1u
#define DIAG_VFS_READ            2u
#define DIAG_VFS_PREAD           3u
#define DIAG_VFS_WRITE           4u
#define DIAG_VFS_STAT            5u
#define DIAG_VFS_FSTAT           6u
void diag_io_record_ajm(uint64_t bytes, uint64_t ns, bool is_error);
void diag_io_record_imagedec(bool is_error);

/* 10. Timing Profiler */
void diag_timing_record_clock_query(uint32_t kind);
#define DIAG_CLK_TSC             0u
#define DIAG_CLK_PROC_TIME       1u
#define DIAG_CLK_CLOCK_GETTIME   2u
#define DIAG_CLK_GETTIMEOFDAY    3u
void diag_timing_record_sleep(uint64_t requested_ns, uint64_t actual_ns);
void diag_timing_set_flip_rate(int32_t flip_rate);
void diag_timing_set_present_mode(const char *mode_name);

/* Trace Events (FULL mode) */
void diag_trace_event(char ph, const char *cat, const char *name,
                      uint64_t ts_ns, uint64_t dur_ns,
                      uint64_t arg0, uint64_t arg1);

/* Anomalies */
void diag_record_anomaly(DiagAnomalyKind kind, const char *subsystem,
                         const char *fmt, ...)
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/* Exports & Reports */
void diag_dump_text_report(FILE *fp);
bool diag_export_text_report(const char *path);
bool diag_export_json_report(const char *path);
bool diag_export_trace_json(const char *path);
void diag_flush_outputs(void);
void diag_maybe_periodic_flush(void);

/* Name helpers */
const char *diag_stage_name(DiagFrameStage st);
const char *diag_sync_kind_name(DiagSyncKind k);
const char *diag_api_status_name(DiagApiStatus s);
const char *diag_skip_reason_name(DiagDrawSkipReason r);
const char *diag_anomaly_name(DiagAnomalyKind k);

/* Convenience API tracking macro (safe in C/C++, returns original value untouched) */
#if defined(__clang__) || defined(__GNUC__)
#  define DIAG_API_TRACK(mod, name, status, rc_val)                                  \
    do {                                                                             \
        if (diag_is_enabled()) {                                                     \
            int64_t _d_rc = (int64_t)(rc_val);                                       \
            uint64_t _d_ret = (uint64_t)(uintptr_t)__builtin_return_address(0);      \
            diag_api_record_call((mod), (name), (status), _d_rc, (_d_rc < 0), _d_ret); \
        }                                                                            \
    } while (0)
#else
#  define DIAG_API_TRACK(mod, name, status, rc_val)                                  \
    do {                                                                             \
        if (diag_is_enabled()) {                                                     \
            int64_t _d_rc = (int64_t)(rc_val);                                       \
            diag_api_record_call((mod), (name), (status), _d_rc, (_d_rc < 0), 0u);   \
        }                                                                            \
    } while (0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* MLB17_DIAG_H */
