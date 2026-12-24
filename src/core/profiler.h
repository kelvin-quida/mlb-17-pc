#ifndef MLB17_PROFILER_H
#define MLB17_PROFILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROF_FRAME_HISTORY_CAP 4096u
#define PROF_BREADCRUMB_CAP    128u

typedef struct ProfPercentiles {
    size_t sample_count;
    double min_ms;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    double p999_ms;
    double max_ms;
    double mean_ms;
} ProfPercentiles;

typedef struct ProfGpuBreadcrumb {
    uint64_t seq;
    uint64_t timestamp_ns;
    uint32_t opcode;
    uint32_t stage;
    uint64_t shader_hash;
    uint64_t gpu_addr;
    char tag[32];
} ProfGpuBreadcrumb;

typedef struct ProfSnapshot {
    uint64_t total_frames;
    uint64_t stutters;
    double stutter_threshold_ms;

    ProfPercentiles cpu_frame;
    ProfPercentiles gpu_frame;

    /* PM4 / draws / compute */
    uint64_t pm4_packets;
    uint64_t pm4_ns;
    uint64_t draw_calls;
    uint64_t compute_dispatches;

    /* Shaders & pipelines */
    uint64_t shader_compiles;
    uint64_t shader_compile_ns;
    uint64_t pipeline_creates;
    uint64_t pipeline_create_ns;
    uint64_t pipeline_cache_hits;
    uint64_t pipeline_cache_misses;

    /* Caches */
    uint64_t tex_cache_hits;
    uint64_t tex_cache_misses;
    uint64_t tex_cache_evictions;
    uint64_t buf_cache_hits;
    uint64_t buf_cache_misses;

    /* Memory & transfers */
    uint64_t mem_allocs;
    uint64_t mem_alloc_bytes;
    uint64_t mem_transfers;
    uint64_t mem_transfer_bytes;

    /* Synchronization & contention */
    uint64_t mutex_acquires;
    uint64_t mutex_contentions;
    uint64_t mutex_wait_ns;
    uint64_t cpu_gpu_syncs;
    uint64_t cpu_gpu_sync_ns;
    uint64_t gpu_readbacks;
    uint64_t gpu_readback_ns;

    /* Descriptors */
    uint64_t descriptor_updates;
} ProfSnapshot;

void prof_reset(void);
void prof_set_stutter_threshold_ms(double ms);

/* Frame timing (always lightweight enough to keep enabled) */
void prof_record_cpu_frame_ns(uint64_t duration_ns);
void prof_record_gpu_frame_ns(uint64_t duration_ns);

/* Granular counters (called directly or via low-overhead macros below) */
void prof_add_pm4(uint64_t packets, uint64_t ns);
void prof_add_draw_calls(uint64_t count);
void prof_add_compute_dispatches(uint64_t count);
void prof_add_shader_compile(uint64_t ns);
void prof_add_pipeline_create(uint64_t ns);
void prof_add_pipeline_cache_hit(void);
void prof_add_pipeline_cache_miss(void);
void prof_add_tex_cache_hit(void);
void prof_add_tex_cache_miss(void);
void prof_add_tex_cache_eviction(void);
void prof_add_buf_cache_hit(void);
void prof_add_buf_cache_miss(void);
void prof_add_mem_alloc(uint64_t bytes);
void prof_add_mem_transfer(uint64_t bytes);
void prof_add_mutex_acquire(bool contended, uint64_t wait_ns);
void prof_add_cpu_gpu_sync(uint64_t wait_ns);
void prof_add_gpu_readback(uint64_t wait_ns);
void prof_add_descriptor_updates(uint64_t count);

/* Vulkan VK_ERROR_DEVICE_LOST breadcrumb ring buffer */
void prof_gpu_breadcrumb_push(uint32_t stage, uint32_t opcode,
                              uint64_t shader_hash, uint64_t gpu_addr,
                              const char *tag);
size_t prof_gpu_breadcrumb_copy(ProfGpuBreadcrumb *out, size_t max_count);
void prof_gpu_breadcrumb_dump(FILE *fp, const char *reason);

/* Compute snapshot including exact sorted P50/P95/P99/P99.9 percentiles */
void prof_snapshot(ProfSnapshot *out);
void prof_dump_report(FILE *fp);

/* Diagnostic macros: compile to no-ops in low-overhead production builds */
#if defined(MLB17_ENABLE_DIAGNOSTICS) && (MLB17_ENABLE_DIAGNOSTICS == 1)
#  define PROF_TIME_NOW()                 plat_time_ns()
#  define PROF_ADD_PM4(pkts, ns)          prof_add_pm4((pkts), (ns))
#  define PROF_ADD_DRAW(n)                prof_add_draw_calls((n))
#  define PROF_ADD_DISPATCH(n)            prof_add_compute_dispatches((n))
#  define PROF_ADD_SHADER_COMPILE(ns)     prof_add_shader_compile((ns))
#  define PROF_ADD_PIPELINE_CREATE(ns)    prof_add_pipeline_create((ns))
#  define PROF_ADD_PIPELINE_HIT()         prof_add_pipeline_cache_hit()
#  define PROF_ADD_PIPELINE_MISS()        prof_add_pipeline_cache_miss()
#  define PROF_ADD_TEX_HIT()              prof_add_tex_cache_hit()
#  define PROF_ADD_TEX_MISS()             prof_add_tex_cache_miss()
#  define PROF_ADD_TEX_EVICT()            prof_add_tex_cache_eviction()
#  define PROF_ADD_BUF_HIT()              prof_add_buf_cache_hit()
#  define PROF_ADD_BUF_MISS()             prof_add_buf_cache_miss()
#  define PROF_ADD_MEM_ALLOC(bytes)       prof_add_mem_alloc((bytes))
#  define PROF_ADD_MEM_TRANSFER(bytes)    prof_add_mem_transfer((bytes))
#  define PROF_ADD_MUTEX(cont, ns)        prof_add_mutex_acquire((cont), (ns))
#  define PROF_ADD_SYNC(ns)               prof_add_cpu_gpu_sync((ns))
#  define PROF_ADD_READBACK(ns)           prof_add_gpu_readback((ns))
#  define PROF_ADD_DESC_UPDATES(n)        prof_add_descriptor_updates((n))
#  define PROF_BREADCRUMB(st, op, sh, addr, tag) \
       prof_gpu_breadcrumb_push((st), (op), (sh), (addr), (tag))
#else
#  define PROF_TIME_NOW()                 ((uint64_t)0)
#  define PROF_ADD_PM4(pkts, ns)          ((void)0)
#  define PROF_ADD_DRAW(n)                ((void)0)
#  define PROF_ADD_DISPATCH(n)            ((void)0)
#  define PROF_ADD_SHADER_COMPILE(ns)     ((void)0)
#  define PROF_ADD_PIPELINE_CREATE(ns)    ((void)0)
#  define PROF_ADD_PIPELINE_HIT()         ((void)0)
#  define PROF_ADD_PIPELINE_MISS()        ((void)0)
#  define PROF_ADD_TEX_HIT()              ((void)0)
#  define PROF_ADD_TEX_MISS()             ((void)0)
#  define PROF_ADD_TEX_EVICT()            ((void)0)
#  define PROF_ADD_BUF_HIT()              ((void)0)
#  define PROF_ADD_BUF_MISS()             ((void)0)
#  define PROF_ADD_MEM_ALLOC(bytes)       ((void)0)
#  define PROF_ADD_MEM_TRANSFER(bytes)    ((void)0)
#  define PROF_ADD_MUTEX(cont, ns)        ((void)0)
#  define PROF_ADD_SYNC(ns)               ((void)0)
#  define PROF_ADD_READBACK(ns)           ((void)0)
#  define PROF_ADD_DESC_UPDATES(n)        ((void)0)
#  define PROF_BREADCRUMB(st, op, sh, addr, tag) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* MLB17_PROFILER_H */
