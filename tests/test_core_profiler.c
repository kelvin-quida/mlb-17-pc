#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "test_check.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Verify direct x86-64 System V AMD64 ABI invocation (6 integer args in rdi..r9) */
static PS4_ABI int64_t sysv_six_arg_sum(int64_t a, int64_t b, int64_t c,
                                        int64_t d, int64_t e, int64_t f) {
    return a * 1 + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

static void test_orbis_errors(void) {
    TEST_CHECK(orbis_errno_from_host(0) == 0);
    TEST_CHECK(orbis_errno_from_host(ENOENT) == ORBIS_POSIX_ENOENT);
    TEST_CHECK(orbis_errno_from_host(EINVAL) == ORBIS_POSIX_EINVAL);
    TEST_CHECK(orbis_errno_from_host(EEXIST) == ORBIS_POSIX_EEXIST);
    TEST_CHECK(orbis_kernel_err_from_host(ENOENT) == ORBIS_KERNEL_ERROR_ENOENT);
    TEST_CHECK(orbis_kernel_err_from_host(0) == ORBIS_OK);
    TEST_CHECK(strcmp(orbis_error_name(ORBIS_OK), "ORBIS_OK") == 0);
    TEST_CHECK(strcmp(orbis_error_name(ORBIS_KERNEL_ERROR_ENOMEM), "ENOMEM") == 0);
}

static void test_platform_basics(void) {
    uint64_t t0 = plat_time_ns();
    plat_sleep_ns(2000000ULL);
    uint64_t t1 = plat_time_ns();
    TEST_CHECK(t1 > t0);

    uint64_t freq = plat_tsc_freq();
    TEST_CHECK(freq > 1000000ULL);

    plat_init_guest_fpu();
    TEST_CHECK(plat_get_mxcsr() == 0x1F80u);

    int64_t sum = sysv_six_arg_sum(1, 2, 3, 4, 5, 6);
    TEST_CHECK(sum == 1 + 4 + 9 + 16 + 25 + 36);

    TEST_CHECK(plat_align_up(1, 65536) == 65536);
    TEST_CHECK(plat_align_up(65536, 65536) == 65536);
    TEST_CHECK(plat_align_down(70000, 65536) == 65536);
    TEST_CHECK(plat_is_aligned(131072, 65536));
    TEST_CHECK(!plat_is_aligned(131073, 65536));

    /* Basic virtual memory reserve/commit/protect/decommit/release cycle */
    void *base = plat_vm_reserve(NULL, MLB17_PS4_PAGE_SIZE * 4);
    TEST_CHECK(base != NULL);
    TEST_CHECK(plat_vm_commit(base, MLB17_PS4_PAGE_SIZE, PLAT_PROT_READ | PLAT_PROT_WRITE));
    uint32_t *words = (uint32_t *)base;
    words[0] = 0x17C06387u;
    TEST_CHECK(words[0] == 0x17C06387u);
    TEST_CHECK(plat_vm_protect(base, MLB17_PS4_PAGE_SIZE, PLAT_PROT_READ));
    PlatVmRegionInfo info;
    TEST_CHECK(plat_vm_query(base, &info));
    TEST_CHECK(info.committed);
    TEST_CHECK((info.prot & PLAT_PROT_READ) != 0);
    TEST_CHECK((info.prot & PLAT_PROT_WRITE) == 0);
    TEST_CHECK(plat_vm_decommit(base, MLB17_PS4_PAGE_SIZE));
    TEST_CHECK(plat_vm_release(base, MLB17_PS4_PAGE_SIZE * 4));
}

static void test_profiler_percentiles_and_stutters(void) {
    prof_reset();
    prof_set_stutter_threshold_ms(50.0);

    for (uint64_t i = 1; i <= 1000; ++i) {
        uint64_t ns = i * 10000ULL; /* 0.01 ms .. 10.00 ms */
        prof_record_cpu_frame_ns(ns);
        prof_record_gpu_frame_ns(ns / 2);
    }
    /* Trigger stutter via threshold and rolling-median spike */
    prof_record_cpu_frame_ns(60000000ULL); /* 60 ms */
    prof_record_cpu_frame_ns(55000000ULL); /* 55 ms */

    ProfSnapshot s;
    prof_snapshot(&s);
    TEST_CHECK(s.total_frames == 1002);
    TEST_CHECK(s.stutters == 2);
    TEST_CHECK(s.cpu_frame.sample_count == 1002);
    TEST_CHECK(s.cpu_frame.p50_ms >= 4.9 && s.cpu_frame.p50_ms <= 5.2);
    TEST_CHECK(s.cpu_frame.p95_ms >= 9.4 && s.cpu_frame.p95_ms <= 9.6);
    TEST_CHECK(s.cpu_frame.p99_ms >= 9.85 && s.cpu_frame.p99_ms <= 9.95);
    TEST_CHECK(s.cpu_frame.p999_ms >= 50.0);
    TEST_CHECK(fabs(s.gpu_frame.max_ms - 5.0) < 0.01);

    /* Verify granular counters (explicit APIs) */
    prof_add_pm4(12, 3456);
    prof_add_draw_calls(5);
    prof_add_compute_dispatches(3);
    prof_add_shader_compile(9000);
    prof_add_pipeline_create(4000);
    prof_add_pipeline_cache_hit();
    prof_add_pipeline_cache_miss();
    prof_add_tex_cache_hit();
    prof_add_tex_cache_miss();
    prof_add_tex_cache_eviction();
    prof_add_buf_cache_hit();
    prof_add_buf_cache_miss();
    prof_add_mem_alloc(65536);
    prof_add_mem_transfer(4096);
    prof_add_mutex_acquire(true, 1234);
    prof_add_cpu_gpu_sync(5678);
    prof_add_gpu_readback(9101);
    prof_add_descriptor_updates(7);

    prof_snapshot(&s);
    TEST_CHECK(s.pm4_packets == 12 && s.pm4_ns == 3456);
    TEST_CHECK(s.draw_calls == 5 && s.compute_dispatches == 3);
    TEST_CHECK(s.shader_compiles == 1 && s.pipeline_creates == 1);
    TEST_CHECK(s.pipeline_cache_hits == 1 && s.pipeline_cache_misses == 1);
    TEST_CHECK(s.tex_cache_hits == 1 && s.tex_cache_misses == 1 && s.tex_cache_evictions == 1);
    TEST_CHECK(s.buf_cache_hits == 1 && s.buf_cache_misses == 1);
    TEST_CHECK(s.mem_allocs == 1 && s.mem_alloc_bytes == 65536);
    TEST_CHECK(s.mem_transfers == 1 && s.mem_transfer_bytes == 4096);
    TEST_CHECK(s.mutex_acquires == 1 && s.mutex_contentions == 1 && s.mutex_wait_ns == 1234);
    TEST_CHECK(s.cpu_gpu_syncs == 1 && s.cpu_gpu_sync_ns == 5678);
    TEST_CHECK(s.gpu_readbacks == 1 && s.gpu_readback_ns == 9101);
    TEST_CHECK(s.descriptor_updates == 7);

    /* Verify breadcrumb ring wrap-around preserves latest entries in order */
    for (uint32_t i = 0; i < PROF_BREADCRUMB_CAP + 5; ++i) {
        prof_gpu_breadcrumb_push(1, i & 0xFFu, 0xABCD0000ULL + i, 0x100000ULL + i, "test_bc");
    }
    ProfGpuBreadcrumb bc[PROF_BREADCRUMB_CAP];
    size_t n = prof_gpu_breadcrumb_copy(bc, PROF_BREADCRUMB_CAP);
    TEST_CHECK(n == PROF_BREADCRUMB_CAP);
    TEST_CHECK(bc[0].seq == 6);
    TEST_CHECK(bc[n - 1].seq == PROF_BREADCRUMB_CAP + 5);
    TEST_CHECK(bc[n - 1].shader_hash == 0xABCD0000ULL + PROF_BREADCRUMB_CAP + 4);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_orbis_errors();
    test_platform_basics();
    test_profiler_percentiles_and_stutters();
    LOG_INFO_MSG(LOG_CAT_CORE, "test_core_profiler PASSED (diagnostics=%d)", MLB17_ENABLE_DIAGNOSTICS);
    return 0;
}
