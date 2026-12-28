#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/tracy_bridge.h"
#include "gpu/pm4.h"
#include "gpu/renderdoc_bridge.h"
#include "gpu/vk_context.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool file_contains(const char *path, const char *needle) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 16 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    char *buf = (char *)calloc(1, (size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    bool found = (strstr(buf, needle) != NULL);
    free(buf);
    return found;
}

typedef struct WorkerArgs {
    uint64_t tid_done;
} WorkerArgs;

static void *worker_thread_fn(void *arg) {
    WorkerArgs *wa = (WorkerArgs *)arg;
    diag_thread_register(DIAG_THREAD_GUEST, "test_worker_a", 0x20001000ULL);
    diag_thread_enter_wait(DIAG_TSTATE_SLEEPING, 0u, "sleep");
    plat_sleep_ns(2000000ULL);
    diag_thread_leave_wait(DIAG_TSTATE_SLEEPING, 2000000ULL);
    diag_thread_record_yield();
    diag_thread_unregister();
    wa->tid_done = plat_thread_current_id();
    return NULL;
}

static void test_modes_and_overhead(void) {
    DiagConfig cfg;
    diag_config_default(&cfg);
    cfg.mode = DIAG_MODE_OFF;
    cfg.output_dir = "diag_unit_test_out";
    diag_init(&cfg);
    TEST_CHECK(!diag_is_enabled());
    TEST_CHECK(diag_get_mode() == DIAG_MODE_OFF);

    DiagMode parsed = DIAG_MODE_OFF;
    TEST_CHECK(diag_mode_from_string("full", &parsed) && parsed == DIAG_MODE_FULL);
    TEST_CHECK(diag_mode_from_string("light", &parsed) && parsed == DIAG_MODE_LIGHT);
    TEST_CHECK(diag_mode_from_string("off", &parsed) && parsed == DIAG_MODE_OFF);

    /* Overhead smoke check: 100k OFF-mode guarded calls */
    uint64_t t0 = plat_time_ns();
    for (int i = 0; i < 100000; ++i) {
        diag_gpu_record_pm4_opcode(PM4_IT_NOP);
    }
    uint64_t off_ns = plat_time_ns() - t0;

    diag_set_mode(DIAG_MODE_LIGHT);
    TEST_CHECK(diag_is_enabled() && !diag_is_full());
    t0 = plat_time_ns();
    for (int i = 0; i < 100000; ++i) {
        diag_gpu_record_pm4_opcode(PM4_IT_NOP);
    }
    uint64_t light_ns = plat_time_ns() - t0;
    LOG_INFO_MSG(LOG_CAT_CORE, "100k PM4 opcode records: OFF=%.3f ms LIGHT=%.3f ms",
                 (double)off_ns / 1e6, (double)light_ns / 1e6);
    diag_shutdown();
}

static void test_all_ten_subsystems_and_exports(void) {
    DiagConfig cfg;
    diag_config_default(&cfg);
    cfg.mode = DIAG_MODE_FULL;
    cfg.output_dir = "diag_unit_test_out";
    cfg.stutter_threshold_ms = 10.0;
    cfg.enable_anomaly_capture = true;
    diag_init(&cfg);

    /* 1. Frame Profiler */
    diag_frame_begin();
    diag_frame_add_stage_ns(DIAG_STAGE_PM4_PARSE, 1500000ULL);
    diag_frame_add_stage_ns(DIAG_STAGE_DRAW_ENCODE, 8000000ULL);
    diag_frame_add_stage_ns(DIAG_STAGE_VK_SUBMIT_WAIT, 12000000ULL);
    diag_frame_record_gpu_ns(2000000ULL);
    diag_frame_record_wall_ns(24000000ULL);

    /* 2. Thread Profiler */
    diag_thread_register(DIAG_THREAD_HOST_MAIN, "host_main_test", 0u);
    WorkerArgs wa = { 0 };
    PlatThread wt;
    TEST_CHECK(plat_thread_create(&wt, worker_thread_fn, &wa));
    TEST_CHECK(plat_thread_join(&wt, NULL));
    TEST_CHECK(wa.tid_done != 0u);
    TEST_CHECK(plat_host_cpu_count() >= 1u);

    /* 3. Sync Tracker + Deadlock Cycle Detection */
    uint64_t m1 = 0x1001ULL, m2 = 0x1002ULL;
    diag_sync_register(m1, DIAG_SYNC_MUTEX, "mtx_A");
    diag_sync_register(m2, DIAG_SYNC_MUTEX, "mtx_B");
    diag_sync_acquire_begin(m1, DIAG_SYNC_MUTEX, "mtx_A");
    diag_sync_acquire_end(m1, DIAG_SYNC_MUTEX, false, false, 0u);
    /* Self-cycle test: current thread owns m1 and tries waiting on m1 */
    diag_sync_acquire_begin(m1, DIAG_SYNC_MUTEX, "mtx_A");
    diag_sync_acquire_end(m1, DIAG_SYNC_MUTEX, true, false, 500000ULL);
    diag_sync_release(m1, DIAG_SYNC_MUTEX);

    /* 4. API Compatibility Tracker */
    diag_api_register("libSceGnmDriver", "libSceGnmDriver", "testNid1234", "sceGnmTestStub", DIAG_API_STUB);
    diag_api_record_missing("eboot", "libSceFoo", "libSceFoo", "MissingNid1", 0x1234u, false);
    diag_api_record_call("libSceGnmDriver", "sceGnmTestStub", DIAG_API_STUB, -2147352576LL, true, 0x230001234ULL);

    /* 5. GPU Profiler + PM4 MRT inspection */
    Pm4Processor pm4;
    pm4_init(&pm4);
    uint32_t stream[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 6), PM4_CTX_CB_COLOR0_BASE,
        0x111000u, 0xFFu, 0x3FFFu, 0u, (10u << 2),
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 6), PM4_CTX_CB_COLOR1_BASE,
        0x112000u, 0xFFu, 0x3FFFu, 0u, (10u << 2),
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6), 0u, 0x100000u, 0u, 0x200000u, 0u, 4096u,
    };
    TEST_CHECK(pm4_process_stream(&pm4, stream, sizeof(stream) / sizeof(stream[0])) == PM4_OK);
    diag_gpu_record_pm4_dispatch(false);
    diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_ZERO_INDEX_OR_INDIRECT);
    diag_gpu_record_barrier(DIAG_BARRIER_COLOR_SELF_HAZARD);
    diag_gpu_record_marker("TestPass", true);

    /* 6. Shader / Pipeline Tracker */
    diag_shader_record_compile(DIAG_SH_PS, 0xDEAD1234ULL, 0x100000ULL, true, false, false, 42u, 2u, 3000000ULL, NULL);
    diag_shader_record_compile(DIAG_SH_PS, 0xDEAD5678ULL, 0x100000ULL, false, true, false, 0u, 0u, 1000000ULL, "err_test");
    diag_shader_record_unsupported_op(DIAG_SH_PS, 4u, 0x3Au, 0xDEAD1234ULL, 0x100000ULL);
    diag_pipeline_record(false, false, 4000000ULL);

    /* 7. Render Target Inspector */
    diag_rt_record_target(0x11100000ULL, false, 1920u, 1080u, 1920u, 44u, 10u, 0u, 1u, 2u, true, false, false, false, true);
    diag_rt_record_viewport_scissor(false, true, true, false);
    diag_tex_record_tsharp(true, DIAG_TSHARP_REJ_DIMS, 35u, 0x0Du, 250000ULL);

    /* 8. Memory / Resource Tracker */
    diag_mem_record_vmem(DIAG_VMEM_DIRECT_ALLOC, 65536u);
    diag_mem_record_veh_event(DIAG_VEH_VMEM_FAULT);
    diag_mem_record_vma_alloc(true, 1024u * 1024u);
    diag_mem_record_cache_event(DIAG_CACHE_DUMMY_SSBO, 12u);

    /* 9. Transfer / I/O Profiler */
    diag_io_record_gpu_transfer(DIAG_XFER_TEX_UPLOAD, 4096u, 100000ULL);
    diag_io_record_vfs(DIAG_VFS_PREAD, "/app0/test.pak", 8192u, 500000ULL, false, false);
    diag_io_record_ajm(512u, 10000ULL, false);
    diag_io_record_imagedec(true);

    /* 10. Timing Profiler */
    diag_timing_record_clock_query(DIAG_CLK_TSC);
    diag_timing_record_sleep(1000000ULL, 16000000ULL);
    diag_timing_set_flip_rate(0);
    diag_timing_set_present_mode("FIFO");

    /* Bridges smoke checks */
    (void)mlb17_tracy_is_compiled();
    (void)rdoc_init();
    TEST_CHECK(rdoc_get_num_captures() == 0u || rdoc_is_available());

    diag_flush_outputs();

    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.txt", "[1. FRAME PROFILER]"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.txt", "DEADLOCK"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.txt", "MRT draws (CB1..7 enabled)=1"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.txt", "test_worker_a"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.json", "\"pm4_dispatches_ignored\": 1"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_report.json", "\"sleep_gt5ms\": 1"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_trace.json", "traceEvents"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_anomalies.log", "COMPUTE_DROPPED"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_anomalies.log", "MRT_UNSUPPORTED"));
    TEST_CHECK(file_contains("diag_unit_test_out/diag_anomalies.log", "SLEEP_OVERSHOOT"));

    diag_shutdown();
}

static void test_vk_validation_init(void) {
    DiagConfig cfg;
    diag_config_default(&cfg);
    cfg.mode = DIAG_MODE_LIGHT;
    cfg.output_dir = "diag_unit_test_out";
    diag_init(&cfg);

    VkContext vk;
    VkContextOptions opts = { true, false, true, false };
    bool ok = vk_ctx_init_ex(&vk, true, "diag_test", 320, 240, &opts);
    TEST_CHECK(ok);
    TEST_CHECK(vk.caps.has_debug_utils || !vk.caps.validation_enabled);
    vk_ctx_destroy(&vk);
    diag_shutdown();
}

int main(void) {
    log_init(LOG_INFO, false);
    test_modes_and_overhead();
    test_all_ten_subsystems_and_exports();
    test_vk_validation_init();
    LOG_INFO_MSG(LOG_CAT_CORE, "test_compat_diag PASSED");
    return 0;
}
