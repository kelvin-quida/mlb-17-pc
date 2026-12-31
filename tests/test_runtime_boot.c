#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "cpu/cpu_patch.h"
#include "hle/thread.h"
#include "hle/vfs.h"
#include "runtime/runtime.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define test_rmdir(p) _rmdir(p)
#define test_mkdir(p) _mkdir(p)
#else
#include <unistd.h>
#define test_rmdir(p) rmdir(p)
#define test_mkdir(p) mkdir((p), 0755)
#endif

typedef PS4_ABI uint64_t (*ReadQwordFn)(void);

static void cleanup_user_dir(const char *root) {
    char p[512];
    static const char *const k_dirs[] = { "savedata0", "temp0", "download0", "download1" };
    for (size_t i = 0; i < 4; ++i) {
        snprintf(p, sizeof(p), "%s/%s", root, k_dirs[i]);
        (void)test_rmdir(p);
    }
    (void)test_rmdir(root);
}

static void test_cpu_fs_helpers(void) {
    /* mov rax, fs:[0x0]; mov rcx, fs:[0x28]; mov rdx, fs:[0x10];
     * 12-byte TLS-relaxed `66 66 66 mov rax, fs:[0x0]`; ret */
    uint8_t code[] = {
        0x64, 0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00,
        0x64, 0x48, 0x8B, 0x0C, 0x25, 0x28, 0x00, 0x00, 0x00,
        0x64, 0x48, 0x8B, 0x14, 0x25, 0x10, 0x00, 0x00, 0x00,
        0x66, 0x66, 0x66, 0x64, 0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00,
        0xC3
    };

    CpuFsAccessInfo ai;
    TEST_CHECK(cpu_decode_fs_access(code, sizeof(code), &ai));
    TEST_CHECK(ai.valid && ai.length == 9 && ai.dst_gpr == 0 && ai.access_bits == 64 && ai.disp == 0);

    TEST_CHECK(cpu_decode_fs_access(code + 9, sizeof(code) - 9, &ai));
    TEST_CHECK(ai.valid && ai.length == 9 && ai.dst_gpr == 1 && ai.access_bits == 64 && ai.disp == 0x28);

    char dis[128];
    uint8_t ilen = 0;
    TEST_CHECK(cpu_format_instruction(code, sizeof(code), 0x1000, dis, sizeof(dis), &ilen));
    TEST_CHECK(ilen == 9 && strncmp(dis, "mov rax", 7) == 0);

    CpuFsPatchStats stats;
    TEST_CHECK(cpu_patch_fs_to_gs_buffer(code, sizeof(code), 0x1500u, 0x1508u, &stats));
    TEST_CHECK(stats.tcb_sites_patched == 2u);
    TEST_CHECK(stats.canary_sites_patched == 1u);
    TEST_CHECK(stats.other_fs_sites == 1u);
    TEST_CHECK(code[0] == 0x65u);
    TEST_CHECK(code[9] == 0x65u);
    TEST_CHECK(code[18] == 0x64u); /* unpatched disp=0x10 */
    TEST_CHECK(code[27] == 0x66u && code[30] == 0x65u); /* TLS-relaxed prefix preserved, 0x64->0x65 */

    uint32_t d0 = 0, d1 = 0, d2 = 0;
    memcpy(&d0, code + 5, 4);
    memcpy(&d1, code + 14, 4);
    memcpy(&d2, code + 35, 4);
    TEST_CHECK(d0 == 0x1500u && d1 == 0x1508u && d2 == 0x1500u);
}

typedef struct WorkerTcbCtx {
    ReadQwordFn fn;
    uint64_t tcb_val;
    uint64_t tcb_self;
} WorkerTcbCtx;

static PS4_ABI void *worker_tcb_entry(void *arg) {
    WorkerTcbCtx *wc = (WorkerTcbCtx *)arg;
    wc->tcb_val = wc->fn();
    wc->tcb_self = wc->tcb_val ? *(const uint64_t *)(uintptr_t)wc->tcb_val : 0ULL;
    return wc;
}

static void test_runtime_gs_veh_and_vfs(void) {
    const char *app_dir = "mlb17_test_rt_app";
    const char *usr_dir = "mlb17_test_rt_usr";
    cleanup_user_dir(usr_dir);
    (void)test_rmdir(app_dir);
    TEST_CHECK(test_mkdir(app_dir) == 0);

    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.game_dir = app_dir;
    cfg.user_data_dir = usr_dir;
    cfg.vmem_arena_bytes = 64u * 1024u * 1024u;
    cfg.vmem_direct_bytes = 64u * 1024u * 1024u;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));
    TEST_CHECK(rt.stats.gs_fast_path_verified);
    TEST_CHECK(rt.stats.gs_tcb_off >= 0x1480u && rt.stats.gs_canary_off >= 0x1480u);

    /* VFS: /app0 must reject writes (RO), /temp0 must allow write+read+unlink (RW) */
    TEST_CHECK(hle_vfs_open(&rt.vfs, "/app0/should_fail.bin",
                            ORBIS_O_WRONLY | ORBIS_O_CREAT, 0644) < 0);
    int32_t fd = hle_vfs_open(&rt.vfs, "/temp0/rt_probe.bin",
                              ORBIS_O_RDWR | ORBIS_O_CREAT | ORBIS_O_TRUNC, 0644);
    TEST_CHECK(fd >= 3);
    const char msg[] = "mlb17-rt";
    TEST_CHECK(hle_vfs_write(&rt.vfs, fd, msg, sizeof(msg)) == (int64_t)sizeof(msg));
    TEST_CHECK(hle_vfs_lseek(&rt.vfs, fd, 0, ORBIS_SEEK_SET) == 0);
    char rbuf[16] = {0};
    TEST_CHECK(hle_vfs_read(&rt.vfs, fd, rbuf, sizeof(msg)) == (int64_t)sizeof(msg));
    TEST_CHECK(strcmp(rbuf, msg) == 0);
    TEST_CHECK(hle_vfs_close(&rt.vfs, fd) == ORBIS_OK);
    TEST_CHECK(hle_vfs_unlink(&rt.vfs, "/temp0/rt_probe.bin") == ORBIS_OK);

    /* Execute real x86-64 code on an RX page:
     *   @0x00: patched mov rax, fs:[0x0]; ret
     *   @0x10: patched mov rax, fs:[0x28]; ret
     *   @0x20: UNPATCHED mov rax, fs:[0x0]; ret  (VEH fallback test)
     */
    uint8_t *page = (uint8_t *)plat_vm_reserve(NULL, MLB17_HOST_PAGE_SIZE);
    TEST_CHECK(page != NULL);
    TEST_CHECK(plat_vm_commit(page, MLB17_HOST_PAGE_SIZE, PLAT_PROT_READ | PLAT_PROT_WRITE));
    static const uint8_t k_fs0[]  = { 0x64, 0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0xC3 };
    static const uint8_t k_fs28[] = { 0x64, 0x48, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, 0xC3 };
    memcpy(page + 0x00, k_fs0, sizeof(k_fs0));
    memcpy(page + 0x10, k_fs28, sizeof(k_fs28));
    memcpy(page + 0x20, k_fs0, sizeof(k_fs0));

    CpuFsPatchStats fps;
    TEST_CHECK(cpu_patch_fs_to_gs_buffer(page, 0x20, rt.stats.gs_tcb_off, rt.stats.gs_canary_off, &fps));
    TEST_CHECK(fps.tcb_sites_patched == 1u && fps.canary_sites_patched == 1u);
    TEST_CHECK(plat_vm_protect(page, MLB17_HOST_PAGE_SIZE, PLAT_PROT_READ | PLAT_PROT_EXEC));

    ReadQwordFn fn_tcb_fast    = (ReadQwordFn)(uintptr_t)(page + 0x00);
    ReadQwordFn fn_canary_fast = (ReadQwordFn)(uintptr_t)(page + 0x10);
    ReadQwordFn fn_tcb_veh     = (ReadQwordFn)(uintptr_t)(page + 0x20);

    uint64_t main_tcb = (uint64_t)(uintptr_t)runtime_current_tcb();
    TEST_CHECK(main_tcb != 0);
    TEST_CHECK(fn_tcb_fast() == main_tcb);
    TEST_CHECK(fn_canary_fast() == runtime_current_canary());
    TEST_CHECK(atomic_load(&rt.stats.veh_fs_emulated) == 0u);

    /* Unpatched FS access must be transparently emulated by VEH */
    TEST_CHECK(fn_tcb_veh() == main_tcb);
    TEST_CHECK(atomic_load(&rt.stats.veh_fs_emulated) == 1u);

    /* Spawn a guest thread and confirm distinct Variant II TCB via lifecycle hook */
    WorkerTcbCtx wc = { fn_tcb_fast, 0, 0 };
    HleThreadHandle *th = NULL;
    TEST_CHECK(hle_thread_create(&th, worker_tcb_entry, &wc, "tcb_worker") == ORBIS_OK);
    TEST_CHECK(hle_thread_join(th, NULL) == ORBIS_OK);
    TEST_CHECK(wc.tcb_val != 0 && wc.tcb_val != main_tcb);
    TEST_CHECK(wc.tcb_self == wc.tcb_val);

    TEST_CHECK(plat_vm_release(page, MLB17_HOST_PAGE_SIZE));
    runtime_destroy(&rt);
    cleanup_user_dir(usr_dir);
    (void)test_rmdir(app_dir);
}

static void test_optional_live_mlb17_prepare(void) {
    const char *game_dir = getenv("MLB17_GAME_DIR");
    if (!game_dir || !*game_dir) {
        LOG_INFO_MSG(LOG_CAT_LOADER, "MLB17_GAME_DIR not set; skipping live runtime prepare test");
        return;
    }

    const char *usr_dir = "mlb17_test_live_usr";
    cleanup_user_dir(usr_dir);

    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.game_dir = game_dir;
    cfg.user_data_dir = usr_dir;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));
    TEST_CHECK(runtime_prepare_modules(&rt));

    TEST_CHECK(rt.stats.link.modules_linked == 4u);
    TEST_CHECK(rt.stats.link.totals.unresolved_count == 0u);
    TEST_CHECK(rt.stats.fs_patch_total.tcb_sites_patched >= 3400u);
    TEST_CHECK(rt.stats.fs_patch_total.canary_sites_patched >= 130u);

    const LoadedModule *eboot = modmgr_find(&rt.modmgr, "eboot");
    TEST_CHECK(eboot != NULL);
    TEST_CHECK(rt.stats.eboot_onramp_fade_patched);
    TEST_CHECK(rt.stats.eboot_fade_hooks_patched == 18u);
    TEST_CHECK(rt.stats.eboot_game_app_fade_gate_patched);
    TEST_CHECK(((uint64_t)(uintptr_t)rt.vmem.arena_base + rt.vmem.arena_size) <= 0x0000010000000000ULL);
    TEST_CHECK((eboot->base_addr + eboot->mapped_size) <= 0x0000010000000000ULL);

    if (eboot->tls_memsz == 0x970u && eboot->tls_filesz == 2u) {
        const uint8_t *tcb = (const uint8_t *)runtime_current_tcb();
        TEST_CHECK(tcb != NULL);
        TEST_CHECK(tcb[-0x970] == 0x01u && tcb[-0x96f] == 0x01u);
    }

    /* Confirm RX on PH[0] and RO on PT_SCE_RELRO */
    PlatVmRegionInfo vi;
    TEST_CHECK(plat_vm_query((const void *)(uintptr_t)eboot->base_addr, &vi));
    TEST_CHECK(vi.committed && vi.prot == (PLAT_PROT_READ | PLAT_PROT_EXEC));
    for (size_t s = 0; s < eboot->segment_count; ++s) {
        if (eboot->segments[s].type == PT_SCE_RELRO) {
            void *p = (void *)(uintptr_t)(eboot->base_addr + eboot->segments[s].vaddr);
            TEST_CHECK(plat_vm_query(p, &vi));
            TEST_CHECK(vi.committed && vi.prot == PLAT_PROT_READ);
        }
    }

    char sym[128];
    runtime_format_addr(&rt, eboot->entry_addr, sym, sizeof(sym));
    TEST_CHECK(strcmp(sym, "eboot+0xa0") == 0);

    char dis[128];
    uint8_t ilen = 0;
    TEST_CHECK(cpu_format_instruction((const uint8_t *)(uintptr_t)eboot->entry_addr, 15,
                                      eboot->entry_addr, dis, sizeof(dis), &ilen));
    TEST_CHECK(strncmp(dis, "push rbp", 8) == 0);

    LOG_INFO_MSG(LOG_CAT_LOADER,
                 "Live runtime prepare PASSED: fs_tcb=%zu fs_canary=%zu other_fs=%zu entry='%s'",
                 rt.stats.fs_patch_total.tcb_sites_patched,
                 rt.stats.fs_patch_total.canary_sites_patched,
                 rt.stats.fs_patch_total.other_fs_sites,
                 dis);

    runtime_destroy(&rt);
    cleanup_user_dir(usr_dir);
}

static void test_runtime_demand_paging(void) {
    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.vmem_arena_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    cfg.vmem_direct_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));
    TEST_CHECK(rt.vmem.demand_paging);
    TEST_CHECK(rt.modmgr.demand_page_bss);
    TEST_CHECK(((uint64_t)(uintptr_t)rt.vmem.arena_base + rt.vmem.arena_size) <= 0x0000010000000000ULL);

    /* Map 1 GiB direct memory with prot=0x32 (write implies read); 0 commit upfront. */
    const uint64_t one_gib = 1024ULL * 1024ULL * 1024ULL;
    uint64_t off = 0;
    TEST_CHECK(hle_allocate_direct_memory(&rt.vmem, 0, 0, one_gib, 0x200000ULL, 0, &off) == ORBIS_OK);
    void *addr = NULL;
    TEST_CHECK(hle_map_direct_memory(&rt.vmem, &addr, one_gib, 0x32u, off, 0x200000ULL, "dp_1g") == ORBIS_OK);
    TEST_CHECK(addr != NULL);

    PlatVmRegionInfo vi;
    TEST_CHECK(plat_vm_query(addr, &vi));
    TEST_CHECK(!vi.committed && vi.reserved);

    volatile uint64_t *p0 = (volatile uint64_t *)addr;
    volatile uint64_t *p1 = (volatile uint64_t *)((uint8_t *)addr + 512ULL * 1024ULL * 1024ULL);
    *p0 = 0x1122334455667788ULL;
    *p1 = 0xCAFEBABEDEADBEEFULL;
    TEST_CHECK(*p0 == 0x1122334455667788ULL);
    TEST_CHECK(*p1 == 0xCAFEBABEDEADBEEFULL);
    TEST_CHECK(atomic_load(&rt.stats.veh_vmem_faults) >= 2u);

    /* mprotect across partially committed subrange must succeed */
    TEST_CHECK(hle_mprotect(&rt.vmem, addr, 1024ULL * 1024ULL, ORBIS_PROT_CPU_READ) == ORBIS_OK);
    TEST_CHECK(hle_munmap(&rt.vmem, addr, one_gib) == ORBIS_OK);
    TEST_CHECK(hle_release_direct_memory(&rt.vmem, off, one_gib) == ORBIS_OK);
    runtime_destroy(&rt);
}

typedef struct MtPagingArgs {
    uint8_t *base;
    uint32_t thread_idx;
    _Atomic int *go;
    bool ok;
} MtPagingArgs;

static PS4_ABI void *mt_paging_worker(void *arg) {
    MtPagingArgs *a = (MtPagingArgs *)arg;
    while (atomic_load_explicit(a->go, memory_order_acquire) == 0) {
        plat_thread_yield();
    }
    for (uint32_t p = 0; p < 64u; ++p) {
        volatile uint64_t *slot = (volatile uint64_t *)(a->base + (size_t)p * 16384u + (size_t)a->thread_idx * 8u);
        uint64_t v = 0xA500000000000000ULL | ((uint64_t)a->thread_idx << 16) | p;
        *slot = v;
        if (*slot != v) {
            a->ok = false;
            return NULL;
        }
    }
    a->ok = true;
    return NULL;
}

static void test_runtime_mt_demand_paging(void) {
    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.vmem_arena_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.vmem_direct_bytes = 64ULL * 1024ULL * 1024ULL;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));
    uint64_t off = 0;
    const uint64_t sz = 2ULL * 1024ULL * 1024ULL;
    TEST_CHECK(hle_allocate_direct_memory(&rt.vmem, 0, 0, sz, 0x200000ULL, 0, &off) == ORBIS_OK);
    void *addr = NULL;
    TEST_CHECK(hle_map_direct_memory(&rt.vmem, &addr, sz,
                                     ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                     off, 0x200000ULL, "mt_dp") == ORBIS_OK);

    _Atomic int go;
    atomic_init(&go, 0);
    MtPagingArgs args[4];
    HleThreadHandle *th[4] = { NULL, NULL, NULL, NULL };
    for (uint32_t i = 0; i < 4u; ++i) {
        args[i].base = (uint8_t *)addr;
        args[i].thread_idx = i;
        args[i].go = &go;
        args[i].ok = false;
        TEST_CHECK(hle_thread_create(&th[i], mt_paging_worker, &args[i], "mt_dp_w") == ORBIS_OK);
    }
    atomic_store_explicit(&go, 1, memory_order_release);
    for (uint32_t i = 0; i < 4u; ++i) {
        TEST_CHECK(hle_thread_join(th[i], NULL) == ORBIS_OK);
        TEST_CHECK(args[i].ok);
    }
    TEST_CHECK(atomic_load(&rt.stats.veh_unhandled_faults) == 0u);
    TEST_CHECK(hle_munmap(&rt.vmem, addr, sz) == ORBIS_OK);
    TEST_CHECK(hle_release_direct_memory(&rt.vmem, off, sz) == ORBIS_OK);
    runtime_destroy(&rt);
}

typedef struct CaptureTestState {
    uint32_t dwords[16];
    size_t count;
    uint32_t calls;
} CaptureTestState;

static void test_pm4_capture_cb(void *udata, const uint32_t *dwords, size_t count) {
    CaptureTestState *st = (CaptureTestState *)udata;
    st->calls++;
    size_t copy = (count < 16) ? count : 16;
    memcpy(st->dwords, dwords, copy * sizeof(uint32_t));
    st->count = copy;
}

static PS4_ABI void *snapshot_worker_entry(void *arg) {
    (void)arg;
    plat_sleep_ns(120000000ULL);
    return NULL;
}

static void test_runtime_capture_and_snapshot(void) {
    Pm4Processor proc;
    pm4_init(&proc);
    CaptureTestState cst;
    memset(&cst, 0, sizeof(cst));
    pm4_set_capture_callback(&proc, test_pm4_capture_cb, &cst);

    const uint32_t pkt[] = { pm4_make_type3_header(PM4_IT_NOP, 1), 0x55AA1234u };
    TEST_CHECK(pm4_process_stream(&proc, pkt, 2) == PM4_OK);
    TEST_CHECK(cst.calls == 1u && cst.count == 2u && cst.dwords[1] == 0x55AA1234u);

    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.vmem_arena_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.vmem_direct_bytes = 64ULL * 1024ULL * 1024ULL;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));
    HleThreadHandle *th = NULL;
    TEST_CHECK(hle_thread_create(&th, snapshot_worker_entry, NULL, "snap_worker") == ORBIS_OK);
    plat_sleep_ns(20000000ULL);

    FILE *tf = tmpfile();
    TEST_CHECK(tf != NULL);
    runtime_dump_live_threads(&rt, tf);
    fseek(tf, 0, SEEK_END);
    TEST_CHECK(ftell(tf) > 100);
    fclose(tf);

    TEST_CHECK(hle_thread_join(th, NULL) == ORBIS_OK);
    runtime_destroy(&rt);
}

typedef struct TlsWorkerResult {
    bool aligned_64;
    uint8_t b_970;
    uint8_t b_96f;
    uint8_t b_980;
} TlsWorkerResult;

static PS4_ABI void *tls_offset_worker_entry(void *arg) {
    TlsWorkerResult *res = (TlsWorkerResult *)arg;
    const uint8_t *tcb = (const uint8_t *)runtime_current_tcb();
    if (tcb) {
        res->aligned_64 = (((uintptr_t)tcb) & 63u) == 0u;
        res->b_970 = tcb[-0x970];
        res->b_96f = tcb[-0x96f];
        res->b_980 = tcb[-0x980];
    }
    return res;
}

static void test_runtime_variant2_tls_offset(void) {
    static const uint8_t k_init[2] = { 0x01u, 0x01u };
    RuntimeConfig cfg;
    runtime_config_default(&cfg);
    cfg.vmem_arena_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.vmem_direct_bytes = 64ULL * 1024ULL * 1024ULL;

    RuntimeContext rt;
    TEST_CHECK(runtime_init(&rt, &cfg));

    rt.main_tls_memsz = 0x970u;
    rt.main_tls_filesz = 2u;
    rt.main_tls_align = 0x10u;
    rt.main_tls_init_data = k_init;

    runtime_teardown_current_thread_tcb();
    runtime_init_current_thread_tcb();

    const uint8_t *tcb = (const uint8_t *)runtime_current_tcb();
    TEST_CHECK(tcb != NULL);
    TEST_CHECK((((uintptr_t)tcb) & 63u) == 0u);
    TEST_CHECK(tcb[-0x970] == 0x01u);
    TEST_CHECK(tcb[-0x96f] == 0x01u);
    TEST_CHECK(tcb[-0x980] == 0x00u);

    TlsWorkerResult wr;
    memset(&wr, 0, sizeof(wr));
    HleThreadHandle *th = NULL;
    TEST_CHECK(hle_thread_create(&th, tls_offset_worker_entry, &wr, "tls_off_worker") == ORBIS_OK);
    TEST_CHECK(hle_thread_join(th, NULL) == ORBIS_OK);
    TEST_CHECK(wr.aligned_64);
    TEST_CHECK(wr.b_970 == 0x01u);
    TEST_CHECK(wr.b_96f == 0x01u);
    TEST_CHECK(wr.b_980 == 0x00u);

    runtime_destroy(&rt);
}

static int dummy_override_a(void) { return 1; }
static int dummy_override_b(void) { return 2; }

static void test_nid_override(void) {
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 64));
    TEST_CHECK(nid_registry_register(&reg, "libSceGnmDriver", "libSceGnmDriver",
                                     "TESTNID0001", "orig_fn", (void *)&dummy_override_a, NID_SYM_HLE));
    const char *rname = NULL;
    TEST_CHECK(nid_registry_resolve(&reg, "libSceGnmDriver", "libSceGnmDriver",
                                    "TESTNID0001", &rname) == (void *)&dummy_override_a);
    TEST_CHECK(nid_registry_register_override(&reg, "libSceGnmDriver", "libSceGnmDriver",
                                              "TESTNID0001", "bbgpu:orig_fn",
                                              (void *)&dummy_override_b, NID_SYM_HLE));
    TEST_CHECK(nid_registry_resolve(&reg, "libSceGnmDriver", "libSceGnmDriver",
                                    "TESTNID0001", &rname) == (void *)&dummy_override_b);
    TEST_CHECK(rname != NULL && strcmp(rname, "bbgpu:orig_fn") == 0);
    nid_registry_destroy(&reg);
}

static void test_eboot_fps_pacer_patch(void) {
    /* Verify gameplay allowlist vs capped menu/loading/FMV callers */
    TEST_CHECK(runtime_fps_pacer_caller_is_gameplay(0x9d696dULL));
    TEST_CHECK(runtime_fps_pacer_caller_is_gameplay(0x9d687fULL));
    TEST_CHECK(runtime_fps_pacer_caller_is_gameplay(0x961443ULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0x606cefULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0x61f972ULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0x52a623ULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0x144276ULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0x10a99f6ULL));
    TEST_CHECK(!runtime_fps_pacer_caller_is_gameplay(0ULL));

    static const uint64_t k_seg_sz = 0x1675210ULL;
    static const uint8_t k_sig_gate[21] = {
        0x48, 0x8b, 0x05, 0x4a, 0x3b, 0xb5, 0x0c,
        0x48, 0x85, 0xc0,
        0x74, 0x65,
        0x83, 0xb8, 0xa4, 0x02, 0x00, 0x00, 0x01,
        0x75, 0x5c
    };
    static const uint8_t k_sig_imm_neg[6] = { 0x41, 0xb8, 0x0f, 0x74, 0x5a, 0xba };
    static const uint8_t k_sig_imm_step[5] = { 0xb9, 0x89, 0x88, 0x88, 0x3c };
    static const uint8_t k_sig_pool[20] = {
        0xbd, 0x37, 0x86, 0x35,
        0x89, 0x88, 0x88, 0x3c,
        0x00, 0x00, 0x80, 0x3f,
        0x0f, 0x74, 0x5a, 0xba,
        0x00, 0x24, 0x74, 0x49
    };

    uint8_t *buf = (uint8_t *)calloc(1, (size_t)k_seg_sz);
    TEST_CHECK(buf != NULL);

    memcpy(buf + 0x5296efULL, k_sig_gate, sizeof(k_sig_gate));
    memcpy(buf + 0x5298b3ULL, k_sig_imm_neg, sizeof(k_sig_imm_neg));
    memcpy(buf + 0x5298e9ULL, k_sig_imm_step, sizeof(k_sig_imm_step));
    memcpy(buf + 0x16751fcULL, k_sig_pool, sizeof(k_sig_pool));

    /* Corrupt one pool byte -> patch must fail without mutating anything */
    buf[0x167520cULL] ^= 0xffu;
    TEST_CHECK(!runtime_patch_eboot_fps_pacer(buf, 0ULL, k_seg_sz, 0x10000000ULL));
    TEST_CHECK(memcmp(buf + 0x5296efULL, k_sig_gate, sizeof(k_sig_gate)) == 0);
    TEST_CHECK(memcmp(buf + 0x5298b3ULL, k_sig_imm_neg, sizeof(k_sig_imm_neg)) == 0);
    TEST_CHECK(memcmp(buf + 0x5298e9ULL, k_sig_imm_step, sizeof(k_sig_imm_step)) == 0);
    buf[0x167520cULL] ^= 0xffu;

    /* Valid signatures -> all 4 sites patched cleanly */
    TEST_CHECK(runtime_patch_eboot_fps_pacer(buf, 0ULL, k_seg_sz, 0x10000000ULL));

    static const uint8_t k_exp_gate_head[6] = { 0x48, 0x8b, 0x75, 0x08, 0x48, 0xb8 };
    static const uint8_t k_exp_gate_tail[7] = { 0xff, 0xd0, 0x89, 0xc7, 0xeb, 0x5d, 0x90 };
    TEST_CHECK(memcmp(buf + 0x5296efULL, k_exp_gate_head, sizeof(k_exp_gate_head)) == 0);
    TEST_CHECK(memcmp(buf + 0x5296efULL + 14, k_exp_gate_tail, sizeof(k_exp_gate_tail)) == 0);

    static const uint8_t k_exp_inv_8192[4] = { 0x00, 0x00, 0x00, 0x39 };
    static const uint8_t k_exp_neg_clamp[4] = { 0x00, 0x00, 0x00, 0xb7 };
    static const uint8_t k_exp_zero[4] = { 0x00, 0x00, 0x00, 0x00 };
    TEST_CHECK(memcmp(buf + 0x5298b3ULL + 2, k_exp_neg_clamp, 4) == 0);
    TEST_CHECK(memcmp(buf + 0x5298e9ULL + 1, k_exp_inv_8192, 4) == 0);
    TEST_CHECK(memcmp(buf + 0x16751fcULL, k_sig_pool, 4) == 0);        /* 1e-6f preserved */
    TEST_CHECK(memcmp(buf + 0x1675200ULL, k_exp_inv_8192, 4) == 0);    /* 1/8192f */
    TEST_CHECK(memcmp(buf + 0x1675204ULL, k_sig_pool + 8, 4) == 0);    /* 1.0f preserved */
    TEST_CHECK(memcmp(buf + 0x1675208ULL, k_exp_neg_clamp, 4) == 0);   /* -1/131072f */
    TEST_CHECK(memcmp(buf + 0x167520cULL, k_exp_zero, 4) == 0);        /* 0.0f */

    free(buf);
}

static void test_eboot_options_on_ramp_fade_patch(void) {
    static const uint64_t k_eboot_base = 0x10000000ULL;
    static const uint64_t k_relro_vaddr = 0x18cc000ULL;
    static const uint64_t k_vt_first_rva = 0x190f908ULL;
    static const uint64_t k_relro_sz = (0x190f938ULL - 0x18cc000ULL);
    static const uint64_t k_expected_rvas[6] = {
        0x0dc2190ULL,
        0x0dc21a0ULL,
        0x0c05170ULL,
        0x0dc21c0ULL,
        0x0dc2b70ULL,
        0x0dc2da0ULL
    };

    uint8_t *relro = (uint8_t *)calloc(1, (size_t)k_relro_sz);
    TEST_CHECK(relro != NULL);
    uint8_t *vt = relro + (k_vt_first_rva - k_relro_vaddr);
    for (size_t i = 0; i < 6; ++i) {
        uint64_t v = k_eboot_base + k_expected_rvas[i];
        memcpy(vt + i * sizeof(uint64_t), &v, sizeof(v));
    }

    /* Corrupt one slot -> patch must fail without mutating slots 3, 4, 5 */
    uint64_t bad = k_eboot_base + 0x0dead000ULL;
    memcpy(vt + 5u * sizeof(uint64_t), &bad, sizeof(bad));
    TEST_CHECK(!runtime_patch_eboot_options_on_ramp_fade(relro, k_relro_vaddr, k_relro_sz, k_eboot_base));
    for (size_t i = 3; i < 6; ++i) {
        uint64_t got = 0ULL;
        memcpy(&got, vt + i * sizeof(uint64_t), sizeof(got));
        if (i == 5) {
            TEST_CHECK(got == bad);
        } else {
            TEST_CHECK(got == k_eboot_base + k_expected_rvas[i]);
        }
    }

    /* Restore slot 5 -> patch succeeds, replaces slots 3, 4, 5 with distinct hooks */
    uint64_t orig5 = k_eboot_base + k_expected_rvas[5];
    memcpy(vt + 5u * sizeof(uint64_t), &orig5, sizeof(orig5));
    TEST_CHECK(runtime_patch_eboot_options_on_ramp_fade(relro, k_relro_vaddr, k_relro_sz, k_eboot_base));
    uint64_t hooks[3] = {0ULL, 0ULL, 0ULL};
    for (size_t i = 0; i < 6; ++i) {
        uint64_t got = 0ULL;
        memcpy(&got, vt + i * sizeof(uint64_t), sizeof(got));
        if (i >= 3) {
            TEST_CHECK(got != 0ULL && got != k_eboot_base + k_expected_rvas[i]);
            hooks[i - 3] = got;
        } else {
            TEST_CHECK(got == k_eboot_base + k_expected_rvas[i]);
        }
    }
    TEST_CHECK(hooks[0] != hooks[1] && hooks[0] != hooks[2] && hooks[1] != hooks[2]);
    free(relro);

    /* Test stuck Black Fade clearing helper */
    uint8_t fade[0x24];
    memset(fade, 0, sizeof(fade));
    fade[0x00] = 0x11u;
    fade[0x01] = 0x22u;
    fade[0x02] = 0x33u;
    TEST_CHECK(!runtime_clear_stuck_black_fade(fade));

    fade[0x03] = 0xffu; /* alpha */
    fade[0x04] = 0x01u; /* active */
    fade[0x0c] = 0x01u; /* dir */
    uint64_t cb = 0x1234ULL;
    uint32_t cbval = 7u;
    int32_t hold = 5;
    memcpy(fade + 0x14, &cb, sizeof(cb));
    memcpy(fade + 0x1c, &cbval, sizeof(cbval));
    memcpy(fade + 0x20, &hold, sizeof(hold));

    TEST_CHECK(runtime_clear_stuck_black_fade(fade));
    TEST_CHECK(fade[0x00] == 0x11u && fade[0x01] == 0x22u && fade[0x02] == 0x33u);
    TEST_CHECK(fade[0x03] == 0x00u && fade[0x04] == 0x00u && fade[0x0c] == 0x00u);
    memcpy(&cb, fade + 0x14, sizeof(cb));
    memcpy(&cbval, fade + 0x1c, sizeof(cbval));
    memcpy(&hold, fade + 0x20, sizeof(hold));
    TEST_CHECK(cb == 0ULL && cbval == 0u && hold == 0);
}

static void test_eboot_global_fade_fixes(void) {
    static const uint64_t k_eboot_base = 0x10000000ULL;
    static const uint64_t k_relro_vaddr = 0x18cc000ULL;
    static const uint64_t k_relro_sz = 0x7acf0ULL;
    static const uint64_t k_pres_vt_rvas[5] = {
        0x018dd448ULL, 0x0190f128ULL, 0x01917020ULL, 0x01926618ULL, 0x019318a0ULL
    };
    static const uint64_t k_pres_expected[3] = {
        0x012c5d90ULL, 0x012c5ea0ULL, 0x012c6730ULL
    };
    typedef struct GsSpec {
        uint64_t first_rva;
        uint64_t expected[6];
    } GsSpec;
    static const GsSpec k_gs_specs[9] = {
        { 0x0190fa40ULL, { 0x00dd3690ULL, 0x00dd36a0ULL, 0x00c05170ULL, 0x00dd3700ULL, 0x00dd37b0ULL, 0x00dd38e0ULL } },
        { 0x0190e4f0ULL, { 0x00c797e0ULL, 0x00c797f0ULL, 0x00c05170ULL, 0x00c79810ULL, 0x00c798f0ULL, 0x00c79920ULL } },
        { 0x0190dda0ULL, { 0x00c0ed10ULL, 0x00c0ed20ULL, 0x00c05170ULL, 0x00c0ed30ULL, 0x00c0f530ULL, 0x00c0f580ULL } },
        { 0x0190ec00ULL, { 0x00d2deb0ULL, 0x00d2dec0ULL, 0x00c05170ULL, 0x00d2dee0ULL, 0x00d2e4c0ULL, 0x00d2e6b0ULL } },
        { 0x0190e118ULL, { 0x00c55410ULL, 0x00c55420ULL, 0x00c05170ULL, 0x00c55430ULL, 0x00c554d0ULL, 0x00c554e0ULL } },
        { 0x0190e5e8ULL, { 0x00ceae80ULL, 0x00ceae90ULL, 0x00c05170ULL, 0x00ceaeb0ULL, 0x00ceb330ULL, 0x00ceb350ULL } },
        { 0x0190dee0ULL, { 0x00c1b950ULL, 0x00c1b960ULL, 0x00c05170ULL, 0x00c1b990ULL, 0x00c2c1d0ULL, 0x00c2c200ULL } },
        { 0x0190e980ULL, { 0x00cfc150ULL, 0x00cfc160ULL, 0x00c05170ULL, 0x00cfc190ULL, 0x00cfc750ULL, 0x00cfc990ULL } },
        { 0x0190e3b8ULL, { 0x00c6ce30ULL, 0x00c05160ULL, 0x00c05170ULL, 0x00c6ce40ULL, 0x00c6d2b0ULL, 0x00c6d4a0ULL } }
    };
    typedef struct AppInitSpec {
        uint64_t first_rva;
        uint64_t expected[4];
    } AppInitSpec;
    static const AppInitSpec k_app_init_specs[4] = {
        { 0x01909248ULL, { 0x00959fd0ULL, 0x009cdc60ULL, 0x0095b1c0ULL, 0x0095b240ULL } },
        { 0x019151b0ULL, { 0x00959fd0ULL, 0x00ed7880ULL, 0x0095b1c0ULL, 0x0095b240ULL } },
        { 0x01920550ULL, { 0x00959fd0ULL, 0x011c06f0ULL, 0x0095b1c0ULL, 0x0095b240ULL } },
        { 0x0192e380ULL, { 0x00959fd0ULL, 0x013a5e60ULL, 0x0095b1c0ULL, 0x0095b240ULL } }
    };

    uint8_t *relro = (uint8_t *)calloc(1, (size_t)k_relro_sz);
    TEST_CHECK(relro != NULL);
    for (size_t i = 0; i < 5; ++i) {
        uint8_t *vt = relro + (k_pres_vt_rvas[i] - k_relro_vaddr);
        for (size_t j = 0; j < 3; ++j) {
            uint64_t v = k_eboot_base + k_pres_expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }
    for (size_t i = 0; i < 9; ++i) {
        uint8_t *vt = relro + (k_gs_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 6; ++j) {
            uint64_t v = k_eboot_base + k_gs_specs[i].expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }
    for (size_t i = 0; i < 4; ++i) {
        uint8_t *vt = relro + (k_app_init_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 4; ++j) {
            uint64_t v = k_eboot_base + k_app_init_specs[i].expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }

    /* Corrupt one slot in PresentationDirector[1]: only the other 17 vtables patch. */
    uint8_t *corrupt_vt = relro + (k_pres_vt_rvas[1] - k_relro_vaddr);
    uint64_t bad = k_eboot_base + 0x0bad0000ULL;
    memcpy(corrupt_vt + 2u * sizeof(uint64_t), &bad, sizeof(bad));
    TEST_CHECK(runtime_patch_eboot_global_fade_fixes(relro, k_relro_vaddr, k_relro_sz, k_eboot_base) == 17u);
    uint64_t got = 0ULL;
    memcpy(&got, corrupt_vt + 1u * sizeof(uint64_t), sizeof(got));
    TEST_CHECK(got == k_eboot_base + k_pres_expected[1]);
    memcpy(&got, corrupt_vt + 2u * sizeof(uint64_t), sizeof(got));
    TEST_CHECK(got == bad);

    /* Fresh valid RELRO: all 18 vtables patch; untouched slots remain intact. */
    memset(relro, 0, (size_t)k_relro_sz);
    for (size_t i = 0; i < 5; ++i) {
        uint8_t *vt = relro + (k_pres_vt_rvas[i] - k_relro_vaddr);
        for (size_t j = 0; j < 3; ++j) {
            uint64_t v = k_eboot_base + k_pres_expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }
    for (size_t i = 0; i < 9; ++i) {
        uint8_t *vt = relro + (k_gs_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 6; ++j) {
            uint64_t v = k_eboot_base + k_gs_specs[i].expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }
    for (size_t i = 0; i < 4; ++i) {
        uint8_t *vt = relro + (k_app_init_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 4; ++j) {
            uint64_t v = k_eboot_base + k_app_init_specs[i].expected[j];
            memcpy(vt + j * sizeof(uint64_t), &v, sizeof(v));
        }
    }
    TEST_CHECK(runtime_patch_eboot_global_fade_fixes(relro, k_relro_vaddr, k_relro_sz, k_eboot_base) == 18u);
    for (size_t i = 0; i < 5; ++i) {
        uint8_t *vt = relro + (k_pres_vt_rvas[i] - k_relro_vaddr);
        memcpy(&got, vt + 0u * sizeof(uint64_t), sizeof(got));
        TEST_CHECK(got == k_eboot_base + k_pres_expected[0]);
        memcpy(&got, vt + 1u * sizeof(uint64_t), sizeof(got));
        TEST_CHECK(got != 0ULL && got != k_eboot_base + k_pres_expected[1]);
        memcpy(&got, vt + 2u * sizeof(uint64_t), sizeof(got));
        TEST_CHECK(got != 0ULL && got != k_eboot_base + k_pres_expected[2]);
    }
    for (size_t i = 0; i < 9; ++i) {
        uint8_t *vt = relro + (k_gs_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 6; ++j) {
            memcpy(&got, vt + j * sizeof(uint64_t), sizeof(got));
            if (j == 3u || j == 5u) {
                TEST_CHECK(got != 0ULL && got != k_eboot_base + k_gs_specs[i].expected[j]);
            } else {
                TEST_CHECK(got == k_eboot_base + k_gs_specs[i].expected[j]);
            }
        }
    }
    for (size_t i = 0; i < 4; ++i) {
        uint8_t *vt = relro + (k_app_init_specs[i].first_rva - k_relro_vaddr);
        for (size_t j = 0; j < 4; ++j) {
            memcpy(&got, vt + j * sizeof(uint64_t), sizeof(got));
            if (j == 2u) {
                TEST_CHECK(got != 0ULL && got != k_eboot_base + k_app_init_specs[i].expected[j]);
            } else {
                TEST_CHECK(got == k_eboot_base + k_app_init_specs[i].expected[j]);
            }
        }
    }
    free(relro);

    /* Sanitize helper cases */
    uint8_t fade[0x24];
    /* Clear */
    memset(fade, 0, sizeof(fade));
    TEST_CHECK(!runtime_sanitize_gameplay_black_fade(fade, "test-clear", false));
    /* Normal fade-out */
    fade[0x03] = 0x80u; fade[0x04] = 1u; fade[0x0c] = 0u;
    TEST_CHECK(!runtime_sanitize_gameplay_black_fade(fade, "test-out", false));
    /* Normal fade-in */
    fade[0x03] = 0x80u; fade[0x04] = 1u; fade[0x0c] = 1u;
    TEST_CHECK(!runtime_sanitize_gameplay_black_fade(fade, "test-in", false));
    /* Bug 3 snap (active=1, dir=1, alpha=0xff, hold=5, step=0 -> dir=0, step=15) */
    fade[0x03] = 0xffu; fade[0x04] = 1u; fade[0x0c] = 1u;
    uint32_t step = 0u;
    int32_t hold = 5;
    memcpy(fade + 0x08, &step, sizeof(step));
    memcpy(fade + 0x20, &hold, sizeof(hold));
    TEST_CHECK(runtime_sanitize_gameplay_black_fade(fade, "test-snap", false));
    memcpy(&step, fade + 0x08, sizeof(step));
    TEST_CHECK(fade[0x0c] == 0u && step == 15u);
    /* Stuck opaque (active=0, alpha=0xff) -> cleared */
    memset(fade, 0, sizeof(fade));
    fade[0x03] = 0xffu;
    fade[0x04] = 0u;
    TEST_CHECK(runtime_sanitize_gameplay_black_fade(fade, "test-opaque", false));
    TEST_CHECK(fade[0x03] == 0u && fade[0x04] == 0u);

    /* Wall-clock stuck-fade rescue grace timers */
    uint64_t since = 0ULL;
    /* Presentation state (idx=5, LINEUP_INTRO): 5.0s timeout */
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(5u, &since, 10000000000ULL));
    TEST_CHECK(since == 10000000000ULL);
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(5u, &since, 10400000000ULL));
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(5u, &since, 11500000000ULL));
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(5u, &since, 14999000000ULL));
    TEST_CHECK(runtime_gameplay_fade_should_rescue(5u, &since, 15000000000ULL));
    TEST_CHECK(since == 0ULL);

    /* Gameplay state (idx=0, PRE_PLAY): 2.5s timeout */
    since = 0ULL;
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(0u, &since, 20000000000ULL));
    TEST_CHECK(since == 20000000000ULL);
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(0u, &since, 21000000000ULL));
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(0u, &since, 22499000000ULL));
    TEST_CHECK(runtime_gameplay_fade_should_rescue(0u, &since, 22500000000ULL));
    TEST_CHECK(since == 0ULL);

    /* Backward clock guard: reset without underflow */
    since = 30000000000ULL;
    TEST_CHECK(!runtime_gameplay_fade_should_rescue(5u, &since, 25000000000ULL));
    TEST_CHECK(since == 25000000000ULL);
}

static void test_eboot_game_app_fade_gate(void) {
    static const uint64_t k_eboot_base = 0x10000000ULL;
    static const uint64_t k_seg_vaddr = 0x961f8aULL;
    static const uint8_t k_sig[32] = {
        0x41, 0x83, 0x7d, 0x3c, 0x00,
        0x0f, 0x84, 0xd0, 0x03, 0x00, 0x00,
        0x49, 0x8b, 0x45, 0x00,
        0x4c, 0x89, 0xef,
        0xff, 0x90, 0x58, 0x01, 0x00, 0x00,
        0x84, 0xc0,
        0x0f, 0x85, 0xb3, 0x03, 0x00, 0x00
    };

    uint8_t gate[32];
    memcpy(gate, k_sig, sizeof(gate));
    gate[15] ^= 0xffu; /* corrupt 1 byte */
    uint8_t expected_bad[32];
    memcpy(expected_bad, gate, sizeof(gate));
    TEST_CHECK(!runtime_patch_eboot_game_app_fade_gate(gate, k_seg_vaddr, sizeof(gate), k_eboot_base));
    TEST_CHECK(memcmp(gate, expected_bad, sizeof(gate)) == 0);

    memcpy(gate, k_sig, sizeof(gate));
    TEST_CHECK(runtime_patch_eboot_game_app_fade_gate(gate, k_seg_vaddr, sizeof(gate), k_eboot_base));
    TEST_CHECK(gate[0] == 0x41 && gate[1] == 0x83 && gate[2] == 0x7d && gate[3] == 0x3c && gate[4] == 0x00);
    TEST_CHECK(gate[5] == 0x74 && gate[6] == 0x13);
    TEST_CHECK(gate[7] == 0x4c && gate[8] == 0x89 && gate[9] == 0xef);
    TEST_CHECK(gate[10] == 0x48 && gate[11] == 0xb8);
    uint64_t hook_addr = 0ULL;
    memcpy(&hook_addr, gate + 12, sizeof(hook_addr));
    TEST_CHECK(hook_addr != 0ULL);
    TEST_CHECK(gate[20] == 0xff && gate[21] == 0xd0);
    TEST_CHECK(gate[22] == 0x84 && gate[23] == 0xc0);
    TEST_CHECK(gate[24] == 0x90 && gate[25] == 0x90);
    TEST_CHECK(gate[26] == 0x0f && gate[27] == 0x84 && gate[28] == 0xbb &&
               gate[29] == 0x03 && gate[30] == 0x00 && gate[31] == 0x00);

    /* Eval helper cases (eboot_base=0 skips xfade snapshot dereference on synthetic buffer) */
    uint8_t fade[0x24];
    uint32_t req = 0u;

    /* req == 0 -> 0 */
    memset(fade, 0, sizeof(fade));
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 0u, fade, 0ULL, NULL) == 0u);

    /* req == 1 racing active dir=1 alpha=0 zombie fade-in -> cancel fade-in, clear req, return 0 */
    memset(fade, 0, sizeof(fade));
    req = 1u; fade[0x03] = 0u; fade[0x04] = 1u; fade[0x0c] = 1u;
    uint64_t cb = 0x5555ULL; uint32_t cbval = 3u; int32_t hold = 4;
    memcpy(fade + 0x14, &cb, sizeof(cb));
    memcpy(fade + 0x1c, &cbval, sizeof(cbval));
    memcpy(fade + 0x20, &hold, sizeof(hold));
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 1u, fade, 0ULL, NULL) == 0u);
    memcpy(&cb, fade + 0x14, sizeof(cb));
    memcpy(&cbval, fade + 0x1c, sizeof(cbval));
    memcpy(&hold, fade + 0x20, sizeof(hold));
    TEST_CHECK(req == 0u && fade[0x04] == 0u && fade[0x0c] == 0u && cb == 0ULL && cbval == 0u && hold == 0);

    /* req == 1 racing active dir=1 alpha=0x40 fade-in -> flip to fade-out, clear req, return 0 */
    memset(fade, 0, sizeof(fade));
    req = 1u; fade[0x03] = 0x40u; fade[0x04] = 1u; fade[0x0c] = 1u;
    uint32_t step = 2u; hold = 9;
    memcpy(fade + 0x08, &step, sizeof(step));
    memcpy(fade + 0x20, &hold, sizeof(hold));
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 1u, fade, 0ULL, NULL) == 0u);
    memcpy(&step, fade + 0x08, sizeof(step));
    memcpy(&hold, fade + 0x20, sizeof(hold));
    TEST_CHECK(req == 0u && fade[0x04] == 1u && fade[0x0c] == 0u && step >= 15u && hold == 0);

    /* req == 1 with is_busy=1, active=0, alpha=0xff -> preserve req=1 (defer), return 0 */
    memset(fade, 0, sizeof(fade));
    req = 1u; fade[0x03] = 0xffu; fade[0x04] = 0u; fade[0x0c] = 1u;
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 1u, fade, 0ULL, NULL) == 0u);
    TEST_CHECK(req == 1u && fade[0x03] == 0xffu);

    /* req == 1 with is_busy=0, active=0, alpha=0xff -> proceed to original (return 1) */
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 0u, fade, 0ULL, NULL) == 1u);
    TEST_CHECK(req == 1u);

    /* req == 2 with is_busy=1 -> clear req=0, return 0 */
    req = 2u;
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 1u, fade, 0ULL, NULL) == 0u);
    TEST_CHECK(req == 0u);

    /* req == 2 with is_busy=0 -> return 1 */
    req = 2u;
    TEST_CHECK(runtime_eval_game_app_fade_gate(&req, 0u, fade, 0ULL, NULL) == 1u);
    TEST_CHECK(req == 2u);
}

static void test_eboot_neo_display_height_patch(void) {
    static const uint64_t k_neo_rva = 0x1773ad0ULL;
    static const uint64_t k_modes_rva = 0x177e260ULL;
    static const uint64_t k_size = (0x177e26cULL - 0x1773ad0ULL);
    static const uint32_t k_init_neo[8] = {
        1920u, 1080u, 2560u, 1440u, 3200u, 1800u, 3840u, 2160u
    };
    static const uint32_t k_init_modes[3] = { 1080u, 1440u, 2160u };

    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)k_size);
    TEST_CHECK(buf != NULL);

    /* 1440p lock */
    memcpy(buf, k_init_neo, sizeof(k_init_neo));
    memcpy(buf + (k_modes_rva - k_neo_rva), k_init_modes, sizeof(k_init_modes));
    TEST_CHECK(runtime_patch_eboot_neo_display_height(buf, k_neo_rva, k_size, 1440u));
    uint32_t neo_out[8], modes_out[3];
    memcpy(neo_out, buf, sizeof(neo_out));
    memcpy(modes_out, buf + (k_modes_rva - k_neo_rva), sizeof(modes_out));
    TEST_CHECK(neo_out[0] == 1920u && neo_out[1] == 1080u &&
               neo_out[2] == 2560u && neo_out[3] == 1440u &&
               neo_out[4] == 2560u && neo_out[5] == 1440u &&
               neo_out[6] == 2560u && neo_out[7] == 1440u);
    TEST_CHECK(modes_out[0] == 1440u && modes_out[1] == 1440u && modes_out[2] == 1440u);

    /* 1080p lock */
    memcpy(buf, k_init_neo, sizeof(k_init_neo));
    memcpy(buf + (k_modes_rva - k_neo_rva), k_init_modes, sizeof(k_init_modes));
    TEST_CHECK(runtime_patch_eboot_neo_display_height(buf, k_neo_rva, k_size, 1080u));
    memcpy(neo_out, buf, sizeof(neo_out));
    memcpy(modes_out, buf + (k_modes_rva - k_neo_rva), sizeof(modes_out));
    for (int i = 0; i < 4; ++i) {
        TEST_CHECK(neo_out[i * 2] == 1920u && neo_out[i * 2 + 1] == 1080u);
    }
    TEST_CHECK(modes_out[0] == 1080u && modes_out[1] == 1080u && modes_out[2] == 1080u);

    /* 2160p lock */
    memcpy(buf, k_init_neo, sizeof(k_init_neo));
    memcpy(buf + (k_modes_rva - k_neo_rva), k_init_modes, sizeof(k_init_modes));
    TEST_CHECK(runtime_patch_eboot_neo_display_height(buf, k_neo_rva, k_size, 2160u));
    memcpy(neo_out, buf, sizeof(neo_out));
    memcpy(modes_out, buf + (k_modes_rva - k_neo_rva), sizeof(modes_out));
    TEST_CHECK(memcmp(neo_out, k_init_neo, sizeof(k_init_neo)) == 0);
    TEST_CHECK(modes_out[0] == 2160u && modes_out[1] == 2160u && modes_out[2] == 2160u);

    /* Invalid height and corrupted signature must fail */
    memcpy(buf, k_init_neo, sizeof(k_init_neo));
    memcpy(buf + (k_modes_rva - k_neo_rva), k_init_modes, sizeof(k_init_modes));
    TEST_CHECK(!runtime_patch_eboot_neo_display_height(buf, k_neo_rva, k_size, 720u));
    buf[0] ^= 0xffu;
    TEST_CHECK(!runtime_patch_eboot_neo_display_height(buf, k_neo_rva, k_size, 1440u));

    free(buf);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_nid_override();
    test_cpu_fs_helpers();
    test_eboot_fps_pacer_patch();
    test_eboot_options_on_ramp_fade_patch();
    test_eboot_global_fade_fixes();
    test_eboot_game_app_fade_gate();
    test_eboot_neo_display_height_patch();
    test_runtime_gs_veh_and_vfs();
    test_runtime_variant2_tls_offset();
    test_runtime_demand_paging();
    test_runtime_mt_demand_paging();
    test_runtime_capture_and_snapshot();
    test_optional_live_mlb17_prepare();
    LOG_INFO_MSG(LOG_CAT_LOADER, "test_runtime_boot PASSED");
    return 0;
}
