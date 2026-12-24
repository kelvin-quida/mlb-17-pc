#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/libc_internal.h"
#include "hle/libkernel_ext.h"
#include "hle/sync.h"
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

    /* Test sceKernelGettimeofday (ejekcaNQNq0) coherence & monotonicity */
    {
        typedef struct TestTimeval { int64_t tv_sec; int64_t tv_usec; } TestTimeval;
        typedef int32_t (PS4_ABI *GtodFn)(TestTimeval *, void *);
        GtodFn gtod = (GtodFn)nid_registry_resolve(&reg, "libkernel", "libkernel", "ejekcaNQNq0", &rn);
        TEST_CHECK(gtod != NULL);
        TestTimeval tv;
        TEST_CHECK(gtod(&tv, NULL) == ORBIS_OK);
        int64_t prev_us = tv.tv_sec * 1000000LL + tv.tv_usec;
        for (int i = 0; i < 500; ++i) {
            TEST_CHECK(gtod(&tv, NULL) == ORBIS_OK);
            TEST_CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000LL);
            int64_t cur_us = tv.tv_sec * 1000000LL + tv.tv_usec;
            TEST_CHECK(cur_us >= prev_us);
            prev_us = cur_us;
        }
    }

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

    /* Regression test: dynamic sync handle allocation (>256 mutexes, >256 conds)
     * and lazy initialization of PTHREAD_MUTEX_INITIALIZER (NULL handle). */
    {
        typedef int32_t (PS4_ABI *MutexInitFn)(HleMutex **, int32_t **, const char *);
        typedef int32_t (PS4_ABI *MutexOpFn)(HleMutex **);
        typedef int32_t (PS4_ABI *CondInitFn)(HleCond **, void **, const char *);
        typedef int32_t (PS4_ABI *CondOpFn)(HleCond **);
        char mi_nid[12], ml_nid[12], mu_nid[12], md_nid[12], ci_nid[12], cd_nid[12];
        nid_from_name("scePthreadMutexInit", mi_nid);
        nid_from_name("scePthreadMutexLock", ml_nid);
        nid_from_name("scePthreadMutexUnlock", mu_nid);
        nid_from_name("scePthreadMutexDestroy", md_nid);
        nid_from_name("scePthreadCondInit", ci_nid);
        nid_from_name("scePthreadCondDestroy", cd_nid);

        MutexInitFn m_init = (MutexInitFn)nid_registry_resolve(&reg, "libkernel", "libkernel", mi_nid, &rn);
        MutexOpFn m_lock = (MutexOpFn)nid_registry_resolve(&reg, "libkernel", "libkernel", ml_nid, &rn);
        MutexOpFn m_unlock = (MutexOpFn)nid_registry_resolve(&reg, "libkernel", "libkernel", mu_nid, &rn);
        MutexOpFn m_destroy = (MutexOpFn)nid_registry_resolve(&reg, "libkernel", "libkernel", md_nid, &rn);
        CondInitFn c_init = (CondInitFn)nid_registry_resolve(&reg, "libkernel", "libkernel", ci_nid, &rn);
        CondOpFn c_destroy = (CondOpFn)nid_registry_resolve(&reg, "libkernel", "libkernel", cd_nid, &rn);
        TEST_CHECK(m_init && m_lock && m_unlock && m_destroy && c_init && c_destroy);

        HleMutex *mutexes[400];
        for (size_t i = 0; i < 400u; ++i) {
            mutexes[i] = NULL;
            TEST_CHECK(m_init(&mutexes[i], NULL, "test_mtx") == ORBIS_OK && mutexes[i] != NULL);
            TEST_CHECK(m_lock(&mutexes[i]) == ORBIS_OK);
            TEST_CHECK(m_unlock(&mutexes[i]) == ORBIS_OK);
        }
        for (size_t i = 0; i < 400u; ++i) {
            TEST_CHECK(m_destroy(&mutexes[i]) == ORBIS_OK && mutexes[i] == NULL);
        }

        HleCond *conds[300];
        for (size_t i = 0; i < 300u; ++i) {
            conds[i] = NULL;
            TEST_CHECK(c_init(&conds[i], NULL, "test_cnd") == ORBIS_OK && conds[i] != NULL);
        }
        for (size_t i = 0; i < 300u; ++i) {
            TEST_CHECK(c_destroy(&conds[i]) == ORBIS_OK && conds[i] == NULL);
        }

        HleMutex *lazy = NULL;
        TEST_CHECK(m_lock(&lazy) == ORBIS_OK && lazy != NULL);
        TEST_CHECK(m_unlock(&lazy) == ORBIS_OK);
        TEST_CHECK(m_destroy(&lazy) == ORBIS_OK && lazy == NULL);
    }

    /* Regression test: sceKernelVirtualQuery 72-byte OrbisKernelVirtualQueryInfo contract */
    {
        typedef int32_t (PS4_ABI *AllocDirectFn)(int64_t, int64_t, uint64_t, uint64_t, int32_t, int64_t *);
        typedef int32_t (PS4_ABI *MapDirectFn)(void **, uint64_t, int32_t, int32_t, int64_t, uint64_t);
        typedef int32_t (PS4_ABI *MapFlexFn)(void **, uint64_t, int32_t, int32_t);
        typedef int32_t (PS4_ABI *MunmapFn)(void *, uint64_t);
        typedef int32_t (PS4_ABI *VQueryFn)(const void *, int32_t, void *, uint64_t);
        char ad_nid[12], md_nid[12], mf_nid[12], mu_nid[12], vq_nid[12];
        nid_from_name("sceKernelAllocateDirectMemory", ad_nid);
        nid_from_name("sceKernelMapDirectMemory", md_nid);
        nid_from_name("sceKernelMapFlexibleMemory", mf_nid);
        nid_from_name("sceKernelMunmap", mu_nid);
        nid_from_name("sceKernelVirtualQuery", vq_nid);

        AllocDirectFn alloc_d = (AllocDirectFn)nid_registry_resolve(&reg, "libkernel", "libkernel", ad_nid, &rn);
        MapDirectFn map_d = (MapDirectFn)nid_registry_resolve(&reg, "libkernel", "libkernel", md_nid, &rn);
        MapFlexFn map_f = (MapFlexFn)nid_registry_resolve(&reg, "libkernel", "libkernel", mf_nid, &rn);
        MunmapFn munmap_fn = (MunmapFn)nid_registry_resolve(&reg, "libkernel", "libkernel", mu_nid, &rn);
        VQueryFn vquery = (VQueryFn)nid_registry_resolve(&reg, "libkernel", "libkernel", vq_nid, &rn);
        TEST_CHECK(alloc_d && map_d && map_f && munmap_fn && vquery);
        TEST_CHECK(sizeof(OrbisKernelVirtualQueryInfo) == 0x48u);

        int64_t d_off = 0;
        const uint64_t len = 2u * 1024u * 1024u;
        TEST_CHECK(alloc_d(0, 8 * 1024 * 1024, len, MLB17_PS4_PAGE_SIZE, 3, &d_off) == ORBIS_OK);
        void *d_addr = NULL;
        TEST_CHECK(map_d(&d_addr, len, ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE, 0, d_off, MLB17_PS4_PAGE_SIZE) == ORBIS_OK);
        TEST_CHECK(d_addr != NULL);

        OrbisKernelVirtualQueryInfo info;
        memset(&info, 0, sizeof(info));
        TEST_CHECK(vquery((uint8_t *)d_addr + 4096, 0, &info, sizeof(info)) == ORBIS_OK);
        TEST_CHECK((info.flags & 0x02u) != 0u);  /* isDirectMemory */
        TEST_CHECK((info.flags & 0x10u) != 0u);  /* isCommitted */
        TEST_CHECK((info.flags & 0x01u) == 0u);  /* !isFlexibleMemory */
        TEST_CHECK(info.protection == (int32_t)(ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE));
        TEST_CHECK(info.memory_type == 3);
        TEST_CHECK(info.start <= (uint64_t)(uintptr_t)d_addr &&
                   (uint64_t)(uintptr_t)d_addr < info.end);

        void *f_addr = NULL;
        TEST_CHECK(map_f(&f_addr, 64u * 1024u, ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE, 0) == ORBIS_OK);
        TEST_CHECK(f_addr != NULL);
        memset(&info, 0, sizeof(info));
        TEST_CHECK(vquery(f_addr, 0, &info, sizeof(info)) == ORBIS_OK);
        TEST_CHECK((info.flags & 0x01u) != 0u);  /* isFlexibleMemory */
        TEST_CHECK((info.flags & 0x02u) == 0u);  /* !isDirectMemory */
        TEST_CHECK((info.flags & 0x10u) != 0u);  /* isCommitted */

        /* FIND_NEXT (flags = 1) from below the first mapping */
        memset(&info, 0, sizeof(info));
        TEST_CHECK(vquery((const void *)(uintptr_t)0x1000, 1, &info, sizeof(info)) == ORBIS_OK);
        TEST_CHECK(info.start >= 0x1000u && info.end > info.start);

        TEST_CHECK(munmap_fn(f_addr, 64u * 1024u) == ORBIS_OK);
        TEST_CHECK(munmap_fn(d_addr, len) == ORBIS_OK);
    }

    hle_vfs_destroy(&vfs);
    hle_vmem_destroy(&vm);
    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);

    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_kernel_libc PASSED (kernel=%zu libc=%zu)", k_cnt, lc_cnt);
    return 0;
}
