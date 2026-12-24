#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/libc_internal.h"
#include "hle/libkernel_ext.h"
#include "loader/module_manager.h"
#include "loader/nid.h"
#include "test_check.h"

#include <string.h>

int main(void) {
    log_init(LOG_INFO, false);

    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 512));

    ModuleManager mgr;
    TEST_CHECK(modmgr_init(&mgr, &reg));

    VmemManager vm;
    TEST_CHECK(hle_vmem_init(&vm, 16 * 1024 * 1024, 8 * 1024 * 1024) == ORBIS_OK);

    VfsContext vfs;
    TEST_CHECK(hle_vfs_init(&vfs) == ORBIS_OK);

    hle_kernel_attach(&mgr, &vm, &vfs);

    size_t k_cnt = hle_register_kernel_ext_symbols(&reg);
    size_t lc_cnt = hle_register_libc_internal_symbols(&reg);
    TEST_CHECK(k_cnt == 166u);   /* 147 libkernel + 19 libScePosix */
    TEST_CHECK(lc_cnt == 17u);   /* 16 libSceLibcInternal + 1 Ext */

    /* Test sceKernelUuidCreate (Xjoosiw+XPI) RFC 4122 v4 bits & uniqueness */
    const char *rn = NULL;
    typedef int32_t (PS4_ABI *UuidFn)(OrbisKernelUuid *);
    UuidFn uuid_fn = (UuidFn)nid_registry_resolve(&reg, "libkernel", "libkernel", "Xjoosiw+XPI", &rn);
    TEST_CHECK(uuid_fn != NULL);
    OrbisKernelUuid u1, u2;
    TEST_CHECK(uuid_fn(&u1) == ORBIS_OK);
    TEST_CHECK(uuid_fn(&u2) == ORBIS_OK);
    TEST_CHECK((u1.time_hi_and_version & 0xF000u) == 0x4000u);
    TEST_CHECK((u1.clock_seq_hi_and_reserved & 0xC0u) == 0x80u);
    TEST_CHECK(memcmp(&u1, &u2, sizeof(u1)) != 0);

    /* Test sceKernelLoadStartModule allowlist & refusal */
    typedef int32_t (PS4_ABI *LoadModFn)(const char *, uint64_t, const void *, uint32_t, const void *, int32_t *);
    char lm_nid[12];
    nid_from_name("sceKernelLoadStartModule", lm_nid);
    LoadModFn load_mod = (LoadModFn)nid_registry_resolve(&reg, "libkernel", "libkernel", lm_nid, &rn);
    TEST_CHECK(load_mod != NULL);
    int32_t res = -1;
    TEST_CHECK(load_mod("/app0/PS4/ffmpeg.prx", 0, NULL, 0, NULL, &res) == 0x10);
    TEST_CHECK(load_mod("/app0/nonexistent.prx", 0, NULL, 0, NULL, &res) == ORBIS_KERNEL_ERROR_ENOENT);

    /* Test libSceLibcInternal gmtime_s / mktime / malloc / free / heap trace */
    char gm_nid[12], heap_nid[12], mal_nid[12], free_nid[12];
    nid_from_name("gmtime_s", gm_nid);
    nid_from_name("sceLibcHeapGetTraceInfo", heap_nid);
    nid_from_name("malloc", mal_nid);
    nid_from_name("free", free_nid);

    typedef int32_t (PS4_ABI *GmtimeSFn)(const int64_t *, OrbisTm *);
    typedef int32_t (PS4_ABI *HeapTraceFn)(OrbisLibcHeapTraceInfo *);
    typedef void *(PS4_ABI *MallocFn)(size_t);
    typedef void (PS4_ABI *FreeFn)(void *);

    GmtimeSFn gm_s = (GmtimeSFn)nid_registry_resolve(&reg, "libSceLibcInternal", "libSceLibcInternal", gm_nid, &rn);
    HeapTraceFn htrace = (HeapTraceFn)nid_registry_resolve(&reg, "libSceLibcInternal", "libSceLibcInternalExt", heap_nid, &rn);
    MallocFn lmal = (MallocFn)nid_registry_resolve(&reg, "libSceLibcInternal", "libSceLibcInternal", mal_nid, &rn);
    FreeFn lfree = (FreeFn)nid_registry_resolve(&reg, "libSceLibcInternal", "libSceLibcInternal", free_nid, &rn);
    TEST_CHECK(gm_s && htrace && lmal && lfree);

    int64_t epoch0 = 0;
    OrbisTm tm0;
    TEST_CHECK(gm_s(&epoch0, &tm0) == 0);
    TEST_CHECK(tm0.tm_year == 70 && tm0.tm_mon == 0 && tm0.tm_mday == 1);

    OrbisLibcHeapTraceInfo ti;
    memset(&ti, 0, sizeof(ti));
    TEST_CHECK(htrace(&ti) == 0 && ti.max_system_size > 0);

    void *p = lmal(256);
    TEST_CHECK(p != NULL);
    lfree(p);

    /* Test libSceLibcInternal vsnprintf SysV formatting (%08x, %X, %zu, %s, %.1f, %%) */
#if defined(_WIN32) && defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))
    char vsn_nid[12];
    nid_from_name("vsnprintf", vsn_nid);
    typedef struct TestSysvVa {
        uint32_t gp_offset;
        uint32_t fp_offset;
        uint8_t *overflow_arg_area;
        uint8_t *reg_save_area;
    } TestSysvVa;
    typedef int32_t (PS4_ABI *VsnFn)(char *, size_t, const char *, TestSysvVa *);
    VsnFn lvsn = (VsnFn)nid_registry_resolve(&reg, "libSceLibcInternal", "libSceLibcInternal", vsn_nid, &rn);
    TEST_CHECK(lvsn != NULL);
    uint8_t save[176];
    memset(save, 0, sizeof(save));
    uint64_t a0 = 0x04008131ULL;
    uint64_t a1 = 0xABCDULL;
    uint64_t a2 = 42ULL;
    const char *a3 = "hello";
    double f0 = 3.5;
    memcpy(save + 0,  &a0, 8);
    memcpy(save + 8,  &a1, 8);
    memcpy(save + 16, &a2, 8);
    memcpy(save + 24, &a3, 8);
    memcpy(save + 48, &f0, 8);
    TestSysvVa ap = { 0u, 48u, NULL, save };
    char out_buf[128];
    int32_t n = lvsn(out_buf, sizeof(out_buf), "SDK 0x%08x %X %zu %s %.1f %%", &ap);
    TEST_CHECK(n > 0);
    TEST_CHECK(strcmp(out_buf, "SDK 0x04008131 ABCD 42 hello 3.5 %") == 0);
#endif

    hle_vfs_destroy(&vfs);
    hle_vmem_destroy(&vm);
    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);

    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_kernel_libc PASSED (kernel=%zu libc=%zu)", k_cnt, lc_cnt);
    return 0;
}
