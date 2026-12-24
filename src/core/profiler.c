#include "core/profiler.h"
#include "core/platform.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct FrameRing {
    uint64_t samples_ns[PROF_FRAME_HISTORY_CAP];
    _Atomic size_t write_idx;
    _Atomic size_t count;
} FrameRing;

typedef struct ProfilerState {
    FrameRing cpu_frames;
    FrameRing gpu_frames;

    _Atomic uint64_t total_frames;
    _Atomic uint64_t stutters;
    double stutter_threshold_ms;

    _Atomic uint64_t pm4_packets;
    _Atomic uint64_t pm4_ns;
    _Atomic uint64_t draw_calls;
    _Atomic uint64_t compute_dispatches;

    _Atomic uint64_t shader_compiles;
    _Atomic uint64_t shader_compile_ns;
    _Atomic uint64_t pipeline_creates;
    _Atomic uint64_t pipeline_create_ns;
    _Atomic uint64_t pipeline_cache_hits;
    _Atomic uint64_t pipeline_cache_misses;

    _Atomic uint64_t tex_cache_hits;
    _Atomic uint64_t tex_cache_misses;
    _Atomic uint64_t tex_cache_evictions;
    _Atomic uint64_t buf_cache_hits;
    _Atomic uint64_t buf_cache_misses;

    _Atomic uint64_t mem_allocs;
    _Atomic uint64_t mem_alloc_bytes;
    _Atomic uint64_t mem_transfers;
    _Atomic uint64_t mem_transfer_bytes;

    _Atomic uint64_t mutex_acquires;
    _Atomic uint64_t mutex_contentions;
    _Atomic uint64_t mutex_wait_ns;
    _Atomic uint64_t cpu_gpu_syncs;
    _Atomic uint64_t cpu_gpu_sync_ns;
    _Atomic uint64_t gpu_readbacks;
    _Atomic uint64_t gpu_readback_ns;

    _Atomic uint64_t descriptor_updates;

    ProfGpuBreadcrumb breadcrumbs[PROF_BREADCRUMB_CAP];
    _Atomic uint64_t bc_seq;
} ProfilerState;

static ProfilerState g_prof = {
    .stutter_threshold_ms = 33.333
};

void prof_reset(void) {
    memset(&g_prof, 0, sizeof(g_prof));
    g_prof.stutter_threshold_ms = 33.333;
}

void prof_set_stutter_threshold_ms(double ms) {
    if (ms > 0.0) {
        g_prof.stutter_threshold_ms = ms;
    }
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

static void ring_push(FrameRing *ring, uint64_t ns) {
    size_t idx = atomic_fetch_add_explicit(&ring->write_idx, 1, memory_order_relaxed)
                 % PROF_FRAME_HISTORY_CAP;
    ring->samples_ns[idx] = ns;
    size_t cnt = atomic_load_explicit(&ring->count, memory_order_relaxed);
    if (cnt < PROF_FRAME_HISTORY_CAP) {
        atomic_store_explicit(&ring->count, cnt + 1, memory_order_relaxed);
    }
}

static double rolling_median_ms(const FrameRing *ring, size_t window) {
    size_t cnt = atomic_load_explicit(&ring->count, memory_order_relaxed);
    if (cnt < 8) return 0.0;
    if (window > cnt) window = cnt;
    if (window > 64) window = 64;

    uint64_t tmp[64];
    size_t w = atomic_load_explicit(&ring->write_idx, memory_order_relaxed);
    for (size_t i = 0; i < window; ++i) {
        size_t idx = (w + PROF_FRAME_HISTORY_CAP - 1 - i) % PROF_FRAME_HISTORY_CAP;
        tmp[i] = ring->samples_ns[idx];
    }
    qsort(tmp, window, sizeof(tmp[0]), cmp_u64);
    return (double)tmp[window / 2] / 1e6;
}

void prof_record_cpu_frame_ns(uint64_t duration_ns) {
    double ms = (double)duration_ns / 1e6;
    double med = rolling_median_ms(&g_prof.cpu_frames, 32);
    ring_push(&g_prof.cpu_frames, duration_ns);
    atomic_fetch_add_explicit(&g_prof.total_frames, 1, memory_order_relaxed);

    if (ms > g_prof.stutter_threshold_ms || (med > 0.0 && ms > med * 2.5)) {
        atomic_fetch_add_explicit(&g_prof.stutters, 1, memory_order_relaxed);
    }
}

void prof_record_gpu_frame_ns(uint64_t duration_ns) {
    ring_push(&g_prof.gpu_frames, duration_ns);
}

void prof_add_pm4(uint64_t packets, uint64_t ns) {
    atomic_fetch_add_explicit(&g_prof.pm4_packets, packets, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.pm4_ns, ns, memory_order_relaxed);
}

void prof_add_draw_calls(uint64_t count) {
    atomic_fetch_add_explicit(&g_prof.draw_calls, count, memory_order_relaxed);
}

void prof_add_compute_dispatches(uint64_t count) {
    atomic_fetch_add_explicit(&g_prof.compute_dispatches, count, memory_order_relaxed);
}

void prof_add_shader_compile(uint64_t ns) {
    atomic_fetch_add_explicit(&g_prof.shader_compiles, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.shader_compile_ns, ns, memory_order_relaxed);
}

void prof_add_pipeline_create(uint64_t ns) {
    atomic_fetch_add_explicit(&g_prof.pipeline_creates, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.pipeline_create_ns, ns, memory_order_relaxed);
}

void prof_add_pipeline_cache_hit(void) {
    atomic_fetch_add_explicit(&g_prof.pipeline_cache_hits, 1, memory_order_relaxed);
}

void prof_add_pipeline_cache_miss(void) {
    atomic_fetch_add_explicit(&g_prof.pipeline_cache_misses, 1, memory_order_relaxed);
}

void prof_add_tex_cache_hit(void) {
    atomic_fetch_add_explicit(&g_prof.tex_cache_hits, 1, memory_order_relaxed);
}

void prof_add_tex_cache_miss(void) {
    atomic_fetch_add_explicit(&g_prof.tex_cache_misses, 1, memory_order_relaxed);
}

void prof_add_tex_cache_eviction(void) {
    atomic_fetch_add_explicit(&g_prof.tex_cache_evictions, 1, memory_order_relaxed);
}

void prof_add_buf_cache_hit(void) {
    atomic_fetch_add_explicit(&g_prof.buf_cache_hits, 1, memory_order_relaxed);
}

void prof_add_buf_cache_miss(void) {
    atomic_fetch_add_explicit(&g_prof.buf_cache_misses, 1, memory_order_relaxed);
}

void prof_add_mem_alloc(uint64_t bytes) {
    atomic_fetch_add_explicit(&g_prof.mem_allocs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.mem_alloc_bytes, bytes, memory_order_relaxed);
}

void prof_add_mem_transfer(uint64_t bytes) {
    atomic_fetch_add_explicit(&g_prof.mem_transfers, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.mem_transfer_bytes, bytes, memory_order_relaxed);
}

void prof_add_mutex_acquire(bool contended, uint64_t wait_ns) {
    atomic_fetch_add_explicit(&g_prof.mutex_acquires, 1, memory_order_relaxed);
    if (contended) {
        atomic_fetch_add_explicit(&g_prof.mutex_contentions, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_prof.mutex_wait_ns, wait_ns, memory_order_relaxed);
    }
}

void prof_add_cpu_gpu_sync(uint64_t wait_ns) {
    atomic_fetch_add_explicit(&g_prof.cpu_gpu_syncs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.cpu_gpu_sync_ns, wait_ns, memory_order_relaxed);
}

void prof_add_gpu_readback(uint64_t wait_ns) {
    atomic_fetch_add_explicit(&g_prof.gpu_readbacks, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof.gpu_readback_ns, wait_ns, memory_order_relaxed);
}

void prof_add_descriptor_updates(uint64_t count) {
    atomic_fetch_add_explicit(&g_prof.descriptor_updates, count, memory_order_relaxed);
}

void prof_gpu_breadcrumb_push(uint32_t stage, uint32_t opcode,
                              uint64_t shader_hash, uint64_t gpu_addr,
                              const char *tag) {
    uint64_t seq = atomic_fetch_add_explicit(&g_prof.bc_seq, 1, memory_order_acq_rel) + 1;
    ProfGpuBreadcrumb *bc = &g_prof.breadcrumbs[(seq - 1) % PROF_BREADCRUMB_CAP];
    bc->seq = seq;
    bc->timestamp_ns = plat_time_ns();
    bc->stage = stage;
    bc->opcode = opcode;
    bc->shader_hash = shader_hash;
    bc->gpu_addr = gpu_addr;
    if (tag) {
        strncpy(bc->tag, tag, sizeof(bc->tag) - 1);
        bc->tag[sizeof(bc->tag) - 1] = '\0';
    } else {
        bc->tag[0] = '\0';
    }
}

size_t prof_gpu_breadcrumb_copy(ProfGpuBreadcrumb *out, size_t max_count) {
    if (!out || max_count == 0) return 0;
    uint64_t latest = atomic_load_explicit(&g_prof.bc_seq, memory_order_acquire);
    size_t available = (latest < PROF_BREADCRUMB_CAP) ? (size_t)latest : PROF_BREADCRUMB_CAP;
    if (available > max_count) available = max_count;
    for (size_t i = 0; i < available; ++i) {
        uint64_t seq = latest - available + 1 + i;
        out[i] = g_prof.breadcrumbs[(seq - 1) % PROF_BREADCRUMB_CAP];
    }
    return available;
}

void prof_gpu_breadcrumb_dump(FILE *fp, const char *reason) {
    if (!fp) fp = stderr;
    ProfGpuBreadcrumb items[PROF_BREADCRUMB_CAP];
    size_t n = prof_gpu_breadcrumb_copy(items, PROF_BREADCRUMB_CAP);
    fprintf(fp, "=== GPU BREADCRUMB DUMP (%s): %zu entries ===\n",
            reason ? reason : "diagnostic", n);
    for (size_t i = 0; i < n; ++i) {
        fprintf(fp, "  #%llu stage=%u op=0x%02x shader=%016llx addr=0x%012llx tag=%s\n",
                (unsigned long long)items[i].seq,
                items[i].stage,
                items[i].opcode,
                (unsigned long long)items[i].shader_hash,
                (unsigned long long)items[i].gpu_addr,
                items[i].tag[0] ? items[i].tag : "-");
    }
    fflush(fp);
}

static uint64_t percentile_sorted(const uint64_t *sorted, size_t n, double p) {
    if (n == 0) return 0;
    if (n == 1) return sorted[0];
    double rank = (p / 100.0) * (double)(n - 1);
    size_t idx = (size_t)ceil(rank);
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

static void compute_ring_percentiles(const FrameRing *ring, ProfPercentiles *out) {
    memset(out, 0, sizeof(*out));
    size_t n = atomic_load_explicit(&ring->count, memory_order_relaxed);
    if (n == 0) return;

    uint64_t *sorted = (uint64_t *)malloc(n * sizeof(uint64_t));
    if (!sorted) return;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sorted[i] = ring->samples_ns[i];
        sum += (double)sorted[i];
    }
    qsort(sorted, n, sizeof(sorted[0]), cmp_u64);

    out->sample_count = n;
    out->min_ms  = (double)sorted[0] / 1e6;
    out->p50_ms  = (double)percentile_sorted(sorted, n, 50.0) / 1e6;
    out->p95_ms  = (double)percentile_sorted(sorted, n, 95.0) / 1e6;
    out->p99_ms  = (double)percentile_sorted(sorted, n, 99.0) / 1e6;
    out->p999_ms = (double)percentile_sorted(sorted, n, 99.9) / 1e6;
    out->max_ms  = (double)sorted[n - 1] / 1e6;
    out->mean_ms = (sum / (double)n) / 1e6;
    free(sorted);
}

void prof_snapshot(ProfSnapshot *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->total_frames = atomic_load_explicit(&g_prof.total_frames, memory_order_relaxed);
    out->stutters = atomic_load_explicit(&g_prof.stutters, memory_order_relaxed);
    out->stutter_threshold_ms = g_prof.stutter_threshold_ms;

    compute_ring_percentiles(&g_prof.cpu_frames, &out->cpu_frame);
    compute_ring_percentiles(&g_prof.gpu_frames, &out->gpu_frame);

    out->pm4_packets = atomic_load_explicit(&g_prof.pm4_packets, memory_order_relaxed);
    out->pm4_ns = atomic_load_explicit(&g_prof.pm4_ns, memory_order_relaxed);
    out->draw_calls = atomic_load_explicit(&g_prof.draw_calls, memory_order_relaxed);
    out->compute_dispatches = atomic_load_explicit(&g_prof.compute_dispatches, memory_order_relaxed);

    out->shader_compiles = atomic_load_explicit(&g_prof.shader_compiles, memory_order_relaxed);
    out->shader_compile_ns = atomic_load_explicit(&g_prof.shader_compile_ns, memory_order_relaxed);
    out->pipeline_creates = atomic_load_explicit(&g_prof.pipeline_creates, memory_order_relaxed);
    out->pipeline_create_ns = atomic_load_explicit(&g_prof.pipeline_create_ns, memory_order_relaxed);
    out->pipeline_cache_hits = atomic_load_explicit(&g_prof.pipeline_cache_hits, memory_order_relaxed);
    out->pipeline_cache_misses = atomic_load_explicit(&g_prof.pipeline_cache_misses, memory_order_relaxed);

    out->tex_cache_hits = atomic_load_explicit(&g_prof.tex_cache_hits, memory_order_relaxed);
    out->tex_cache_misses = atomic_load_explicit(&g_prof.tex_cache_misses, memory_order_relaxed);
    out->tex_cache_evictions = atomic_load_explicit(&g_prof.tex_cache_evictions, memory_order_relaxed);
    out->buf_cache_hits = atomic_load_explicit(&g_prof.buf_cache_hits, memory_order_relaxed);
    out->buf_cache_misses = atomic_load_explicit(&g_prof.buf_cache_misses, memory_order_relaxed);

    out->mem_allocs = atomic_load_explicit(&g_prof.mem_allocs, memory_order_relaxed);
    out->mem_alloc_bytes = atomic_load_explicit(&g_prof.mem_alloc_bytes, memory_order_relaxed);
    out->mem_transfers = atomic_load_explicit(&g_prof.mem_transfers, memory_order_relaxed);
    out->mem_transfer_bytes = atomic_load_explicit(&g_prof.mem_transfer_bytes, memory_order_relaxed);

    out->mutex_acquires = atomic_load_explicit(&g_prof.mutex_acquires, memory_order_relaxed);
    out->mutex_contentions = atomic_load_explicit(&g_prof.mutex_contentions, memory_order_relaxed);
    out->mutex_wait_ns = atomic_load_explicit(&g_prof.mutex_wait_ns, memory_order_relaxed);
    out->cpu_gpu_syncs = atomic_load_explicit(&g_prof.cpu_gpu_syncs, memory_order_relaxed);
    out->cpu_gpu_sync_ns = atomic_load_explicit(&g_prof.cpu_gpu_sync_ns, memory_order_relaxed);
    out->gpu_readbacks = atomic_load_explicit(&g_prof.gpu_readbacks, memory_order_relaxed);
    out->gpu_readback_ns = atomic_load_explicit(&g_prof.gpu_readback_ns, memory_order_relaxed);
    out->descriptor_updates = atomic_load_explicit(&g_prof.descriptor_updates, memory_order_relaxed);
}

void prof_dump_report(FILE *fp) {
    if (!fp) fp = stdout;
    ProfSnapshot s;
    prof_snapshot(&s);
    fprintf(fp, "=== MLB17 PROFILER REPORT ===\n");
    fprintf(fp, "Frames: %llu (stutters=%llu, threshold=%.2f ms)\n",
            (unsigned long long)s.total_frames,
            (unsigned long long)s.stutters,
            s.stutter_threshold_ms);
    fprintf(fp, "CPU ms: P50=%.3f P95=%.3f P99=%.3f P99.9=%.3f Max=%.3f (n=%zu)\n",
            s.cpu_frame.p50_ms, s.cpu_frame.p95_ms,
            s.cpu_frame.p99_ms, s.cpu_frame.p999_ms,
            s.cpu_frame.max_ms, s.cpu_frame.sample_count);
    fprintf(fp, "GPU ms: P50=%.3f P95=%.3f P99=%.3f P99.9=%.3f Max=%.3f (n=%zu)\n",
            s.gpu_frame.p50_ms, s.gpu_frame.p95_ms,
            s.gpu_frame.p99_ms, s.gpu_frame.p999_ms,
            s.gpu_frame.max_ms, s.gpu_frame.sample_count);
    fprintf(fp, "PM4: %llu pkts (%.3f ms), draws=%llu, dispatches=%llu\n",
            (unsigned long long)s.pm4_packets, (double)s.pm4_ns / 1e6,
            (unsigned long long)s.draw_calls, (unsigned long long)s.compute_dispatches);
    fprintf(fp, "Shaders: %llu compiled (%.3f ms), Pipelines: %llu created (%.3f ms), cache=%llu/%llu hit/miss\n",
            (unsigned long long)s.shader_compiles, (double)s.shader_compile_ns / 1e6,
            (unsigned long long)s.pipeline_creates, (double)s.pipeline_create_ns / 1e6,
            (unsigned long long)s.pipeline_cache_hits, (unsigned long long)s.pipeline_cache_misses);
    fprintf(fp, "Caches: tex=%llu/%llu (evict=%llu), buf=%llu/%llu, desc_updates=%llu\n",
            (unsigned long long)s.tex_cache_hits, (unsigned long long)s.tex_cache_misses,
            (unsigned long long)s.tex_cache_evictions,
            (unsigned long long)s.buf_cache_hits, (unsigned long long)s.buf_cache_misses,
            (unsigned long long)s.descriptor_updates);
    fprintf(fp, "Memory: allocs=%llu (%llu B), transfers=%llu (%llu B)\n",
            (unsigned long long)s.mem_allocs, (unsigned long long)s.mem_alloc_bytes,
            (unsigned long long)s.mem_transfers, (unsigned long long)s.mem_transfer_bytes);
    fprintf(fp, "Sync: mutex=%llu (contended=%llu, %.3f ms), cpu_gpu=%llu (%.3f ms), readbacks=%llu (%.3f ms)\n",
            (unsigned long long)s.mutex_acquires, (unsigned long long)s.mutex_contentions,
            (double)s.mutex_wait_ns / 1e6,
            (unsigned long long)s.cpu_gpu_syncs, (double)s.cpu_gpu_sync_ns / 1e6,
            (unsigned long long)s.gpu_readbacks, (double)s.gpu_readback_ns / 1e6);
    fflush(fp);
}
