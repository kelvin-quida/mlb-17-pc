#define _CRT_RAND_S
#include "hle/libkernel_ext.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/sync.h"
#include "hle/thread.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

static ModuleManager *g_modmgr = NULL;
static VmemManager *g_vmem = NULL;
static VfsContext *g_vfs = NULL;
static void *g_procparam = NULL;
static void **g_app_heap_api = NULL;

static _Thread_local int32_t tl_guest_errno = 0;
static uint64_t g_stack_chk_guard = 0x595E9FBD94FDA700ULL;
static const char *g_progname = "eboot.bin";

static _Atomic uint32_t g_handle_lock = 0;

static void hlock(void) {
    while (atomic_exchange_explicit(&g_handle_lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
}
static void hunlock(void) {
    atomic_store_explicit(&g_handle_lock, 0, memory_order_release);
}

void hle_kernel_attach(ModuleManager *modmgr, VmemManager *vmem, VfsContext *vfs) {
    g_modmgr = modmgr;
    g_vmem = vmem;
    g_vfs = vfs;
}

void hle_kernel_set_procparam(void *procparam) {
    g_procparam = procparam;
}

/* ---- Core CRT / RTLD / Stack guard ---- */
static PS4_ABI int32_t *k_errno(void) { return &tl_guest_errno; }
static PS4_ABI void k_stack_chk_fail(void) {
    LOG_FATAL_MSG(LOG_CAT_HLE, "__stack_chk_fail triggered");
    abort();
}
static PS4_ABI void *k_get_proc_param(void) { return g_procparam; }
static PS4_ABI void k_set_app_heap_api(void **api) { g_app_heap_api = api; (void)g_app_heap_api; }
static PS4_ABI int32_t k_is_neo_mode(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("BB_NEO_MODE");
        cached = (v && (v[0] == '1' || v[0] == 'y' || v[0] == 't')) ? 1 : 0;
    }
    return cached;
}
static PS4_ABI void k_pthread_cxa_finalize(void *dso) { (void)dso; }
static PS4_ABI int32_t k_elf_phdr_match_addr(void *info, void *addr) {
    (void)info; (void)addr; return 0;
}
static PS4_ABI void k_exit(int32_t code) {
    void *caller = __builtin_return_address(0);
    fprintf(stderr, "\n[GUEST EXIT] Guest _exit(%d) called from %p\n", code, caller);
    fflush(stderr);
    LOG_WARN_MSG(LOG_CAT_HLE, "Guest _exit(%d) called from %p", code, caller);
    log_flush();
    exit(code);
}
static PS4_ABI int32_t k_getpagesize(void) { return (int32_t)MLB17_PS4_PAGE_SIZE; }
static PS4_ABI void *k_tls_get_addr(const uint64_t *idx) {
    if (!g_modmgr || !idx) return NULL;
    return modmgr_tls_get_addr(g_modmgr, idx[0], idx[1]);
}

/* ---- Module inspection & RTLD ---- */
static const char *const k_linked_prx_paths[] = {
    "/app0/PS4/ffmpeg.prx",
    "/app0/sce_module/libc.prx",
    "/app0/sce_module/libSceFios2.prx"
};

static PS4_ABI int32_t k_load_start_module(const char *path, uint64_t argc, const void *argv,
                                           uint32_t flags, const void *opt, int32_t *res) {
    (void)argc; (void)argv; (void)flags; (void)opt;
    if (res) *res = 0;
    if (!path || !*path) return ORBIS_KERNEL_ERROR_EINVAL;
    for (size_t i = 0; i < sizeof(k_linked_prx_paths) / sizeof(k_linked_prx_paths[0]); ++i) {
        if (strcmp(path, k_linked_prx_paths[i]) == 0) {
            LOG_DEBUG_MSG(LOG_CAT_LOADER, "sceKernelLoadStartModule(%s) -> 0x%x",
                          path, (unsigned)(0x10 + i));
            return (int32_t)(0x10 + i);
        }
    }
    LOG_WARN_MSG(LOG_CAT_LOADER, "sceKernelLoadStartModule(%s) refused (not linked)", path);
    return ORBIS_KERNEL_ERROR_ENOENT;
}

static PS4_ABI int32_t k_stop_unload_module(int32_t handle, uint64_t args, const void *argp,
                                            uint32_t flags, const void *opt, int32_t *res) {
    (void)args; (void)argp; (void)flags; (void)opt;
    if (res) *res = 0;
    if (handle < 0x10 || handle >= 0x20) return ORBIS_KERNEL_ERROR_ESRCH;
    return ORBIS_OK;
}

static PS4_ABI int32_t k_dlsym(int32_t handle, const char *symbol, void **addrp) {
    if (!symbol || !addrp) return ORBIS_KERNEL_ERROR_EINVAL;
    *addrp = NULL;
    if (!g_modmgr || !g_modmgr->registry) return ORBIS_KERNEL_ERROR_ESRCH;

    char nid[12];
    nid_from_name(symbol, nid);
    const char *rname = NULL;

    /* Prioritize the requested module handle if valid */
    if (handle >= 0x10) {
        size_t idx = (size_t)(handle - 0x10);
        if (idx < g_modmgr->module_count && g_modmgr->modules[idx].active) {
            const char *mname = g_modmgr->modules[idx].name;
            void *p = nid_registry_resolve(g_modmgr->registry, mname, mname, nid, &rname);
            if (p) { *addrp = p; return ORBIS_OK; }
            if (strlen(symbol) == 11) {
                p = nid_registry_resolve(g_modmgr->registry, mname, mname, symbol, &rname);
                if (p) { *addrp = p; return ORBIS_OK; }
            }
        }
    }

    static const char *const mods[] = { "libc", "libSceFios2", "ffmpeg", "libkernel" };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); ++i) {
        void *p = nid_registry_resolve(g_modmgr->registry, mods[i], mods[i], nid, &rname);
        if (p) { *addrp = p; return ORBIS_OK; }
    }
    /* Also try raw NID directly */
    if (strlen(symbol) == 11) {
        for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); ++i) {
            void *p = nid_registry_resolve(g_modmgr->registry, mods[i], mods[i], symbol, &rname);
            if (p) { *addrp = p; return ORBIS_OK; }
        }
    }
    return ORBIS_KERNEL_ERROR_ESRCH;
}

static PS4_ABI int32_t k_get_module_list(int32_t *list, size_t num, size_t *actual) {
    if (!actual) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!g_modmgr) { *actual = 0; return ORBIS_OK; }
    size_t n = g_modmgr->module_count;
    *actual = n;
    if (list && num > 0) {
        size_t copy = (n < num) ? n : num;
        for (size_t i = 0; i < copy; ++i) {
            list[i] = (int32_t)(0x10 + i);
        }
        if (n > num) return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    return ORBIS_OK;
}

static int32_t elf_flags_to_orbis_prot(uint32_t elf_flags, uint32_t seg_type) {
    if (seg_type == PT_SCE_RELRO) return ORBIS_PROT_CPU_READ;
    int32_t prot = 0;
    if (elf_flags & 4u) prot |= ORBIS_PROT_CPU_READ;
    if (elf_flags & 2u) prot |= ORBIS_PROT_CPU_WRITE;
    if (elf_flags & 1u) prot |= ORBIS_PROT_CPU_EXEC;
    return prot;
}

static PS4_ABI int32_t k_get_module_info(int32_t handle, OrbisKernelModuleInfo *info) {
    if (!info || info->size < sizeof(OrbisKernelModuleInfo)) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!g_modmgr || handle < 0x10) return ORBIS_KERNEL_ERROR_ESRCH;
    size_t idx = (size_t)(handle - 0x10);
    if (idx >= g_modmgr->module_count || !g_modmgr->modules[idx].active) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const LoadedModule *m = &g_modmgr->modules[idx];
    uint64_t saved_sz = info->size;
    memset(info, 0, sizeof(*info));
    info->size = saved_sz;
    strncpy(info->name, m->name, sizeof(info->name) - 1);
    if (m->segment_count > 0) {
        size_t sc = (m->segment_count < 4u) ? m->segment_count : 4u;
        for (size_t s = 0; s < sc; ++s) {
            info->segment_info[s].address = m->base_addr + m->segments[s].vaddr;
            info->segment_info[s].size = (uint32_t)m->segments[s].memsz;
            info->segment_info[s].prot = elf_flags_to_orbis_prot(m->segments[s].elf_flags,
                                                                 m->segments[s].type);
        }
        info->segment_count = (uint32_t)sc;
    } else {
        info->segment_info[0].address = m->base_addr;
        info->segment_info[0].size = (uint32_t)m->mapped_size;
        info->segment_info[0].prot = ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_EXEC;
        info->segment_count = 1;
    }
    return ORBIS_OK;
}

static PS4_ABI int32_t k_get_module_info_from_addr(uintptr_t addr, int32_t flags,
                                                   OrbisKernelModuleInfo *info) {
    (void)flags;
    if (!info || !g_modmgr) return ORBIS_KERNEL_ERROR_EINVAL;
    for (size_t i = 0; i < g_modmgr->module_count; ++i) {
        const LoadedModule *m = &g_modmgr->modules[i];
        if (m->active && m->base_addr != 0 &&
            addr >= m->base_addr && addr < m->base_addr + m->mapped_size) {
            return k_get_module_info((int32_t)(0x10 + i), info);
        }
    }
    return ORBIS_KERNEL_ERROR_ESRCH;
}

static PS4_ABI int32_t k_get_module_info_for_unwind(uintptr_t addr, int32_t flags,
                                                    OrbisKernelModuleInfoForUnwind *info) {
    (void)flags;
    if (!info) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!g_modmgr) return ORBIS_KERNEL_ERROR_ESRCH;
    for (size_t i = 0; i < g_modmgr->module_count; ++i) {
        const LoadedModule *m = &g_modmgr->modules[i];
        if (m->active && m->base_addr != 0 &&
            addr >= m->base_addr && addr < m->base_addr + m->mapped_size) {
            uint64_t sz = info->st_size;
            memset(info, 0, sizeof(*info));
            info->st_size = sz ? sz : sizeof(*info);
            strncpy(info->name, m->name, sizeof(info->name) - 1);
            info->eh_frame_hdr_addr = m->eh_frame_hdr_addr;
            info->eh_frame_size = m->eh_frame_hdr_size;
            info->seg0_addr = m->base_addr;
            info->seg0_size = m->mapped_size;
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ESRCH;
}

static PS4_ABI int32_t k_internal_module_seg_info(void *info) {
    if (!info) return ORBIS_KERNEL_ERROR_EINVAL;
    return ORBIS_KERNEL_ERROR_ESRCH;
}

/* ---- Time, UUID & Process ---- */
typedef struct GuestTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} GuestTimespec;

typedef struct GuestTimeval {
    int64_t tv_sec;
    int64_t tv_usec;
} GuestTimeval;

typedef struct GuestOrbisTm {
    int32_t tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    int64_t tm_gmtoff;
    const char *tm_zone;
} GuestOrbisTm;

static PS4_ABI uint64_t k_get_tsc_freq(void) { return plat_tsc_freq(); }
static PS4_ABI uint64_t k_read_tsc(void) {
    diag_timing_record_clock_query(DIAG_CLK_TSC);
    return plat_tsc_read();
}
static PS4_ABI uint64_t k_get_proc_time(void) {
    diag_timing_record_clock_query(DIAG_CLK_PROC_TIME);
    return plat_time_ns() / 1000ULL;
}
static PS4_ABI uint64_t k_get_proc_time_counter(void) {
    diag_timing_record_clock_query(DIAG_CLK_PROC_TIME);
    return plat_time_ns();
}
static PS4_ABI uint64_t k_get_proc_time_counter_freq(void) { return 1000000000ULL; }

/* Single coherent host wall-clock sample in nanoseconds since Unix epoch.
 * Avoids stitching time(NULL) with plat_time_ns()%1e9 whose sub-second
 * boundaries are out of phase and cause ~1s backward jumps (breaking RADTimerRead). */
static uint64_t host_realtime_ns(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const uint64_t epoch_offset_100ns = 116444736000000000ULL;
    uint64_t t100 = uli.QuadPart;
    return (t100 > epoch_offset_100ns) ? ((t100 - epoch_offset_100ns) * 100ULL) : 0ULL;
#else
    struct timespec rts;
    clock_gettime(CLOCK_REALTIME, &rts);
    return (uint64_t)rts.tv_sec * 1000000000ULL + (uint64_t)rts.tv_nsec;
#endif
}

static PS4_ABI int32_t k_clock_gettime(int32_t clk, GuestTimespec *ts) {
    if (!ts) return ORBIS_KERNEL_ERROR_EINVAL;
    diag_timing_record_clock_query(DIAG_CLK_CLOCK_GETTIME);
    if (clk == 0 || clk == 13) { /* CLOCK_REALTIME */
        uint64_t rt_ns = host_realtime_ns();
        ts->tv_sec = (int64_t)(rt_ns / 1000000000ULL);
        ts->tv_nsec = (int64_t)(rt_ns % 1000000000ULL);
    } else {
        uint64_t ns = plat_time_ns();
        ts->tv_sec = (int64_t)(ns / 1000000000ULL);
        ts->tv_nsec = (int64_t)(ns % 1000000000ULL);
    }
    return ORBIS_OK;
}

static PS4_ABI int32_t posix_clock_gettime(int32_t clk, GuestTimespec *ts) {
    int32_t r = k_clock_gettime(clk, ts);
    if (r != ORBIS_OK) { tl_guest_errno = ORBIS_POSIX_EINVAL; return -1; }
    return 0;
}

static PS4_ABI int32_t k_gettimeofday(GuestTimeval *tv, void *tz) {
    (void)tz;
    if (!tv) return ORBIS_KERNEL_ERROR_EINVAL;
    diag_timing_record_clock_query(DIAG_CLK_GETTIMEOFDAY);
    uint64_t rt_ns = host_realtime_ns();
    tv->tv_sec = (int64_t)(rt_ns / 1000000000ULL);
    tv->tv_usec = (int64_t)((rt_ns / 1000ULL) % 1000000ULL);
    return ORBIS_OK;
}

static void sleep_measured_ns(uint64_t ns) {
    if (!diag_is_enabled()) {
        plat_sleep_ns(ns);
        return;
    }
    uint64_t t0 = plat_time_ns();
    diag_thread_enter_wait(DIAG_TSTATE_SLEEPING, 0u, "sleep");
    plat_sleep_ns(ns);
    uint64_t actual = plat_time_ns() - t0;
    diag_thread_leave_wait(DIAG_TSTATE_SLEEPING, actual);
    diag_timing_record_sleep(ns, actual);
}

static PS4_ABI int32_t k_nanosleep(const GuestTimespec *req, GuestTimespec *rem) {
    if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000LL) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    uint64_t ns = (uint64_t)req->tv_sec * 1000000000ULL + (uint64_t)req->tv_nsec;
    sleep_measured_ns(ns);
    if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return ORBIS_OK;
}

static PS4_ABI int32_t posix_nanosleep(const GuestTimespec *req, GuestTimespec *rem) {
    if (k_nanosleep(req, rem) != ORBIS_OK) { tl_guest_errno = ORBIS_POSIX_EINVAL; return -1; }
    return 0;
}

static PS4_ABI int32_t k_usleep(uint32_t us) { sleep_measured_ns((uint64_t)us * 1000ULL); return ORBIS_OK; }
static PS4_ABI int32_t k_sleep(uint32_t s) { sleep_measured_ns((uint64_t)s * 1000000000ULL); return ORBIS_OK; }

static void fill_orbis_tm(GuestOrbisTm *out, const struct tm *src) {
    out->tm_sec = src->tm_sec;
    out->tm_min = src->tm_min;
    out->tm_hour = src->tm_hour;
    out->tm_mday = src->tm_mday;
    out->tm_mon = src->tm_mon;
    out->tm_year = src->tm_year;
    out->tm_wday = src->tm_wday;
    out->tm_yday = src->tm_yday;
    out->tm_isdst = src->tm_isdst;
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
}

static PS4_ABI int32_t k_utc_to_local(int64_t utc, int64_t *local, void *tz, uint64_t sec_diff) {
    (void)tz; (void)sec_diff;
    if (!local) return ORBIS_KERNEL_ERROR_EINVAL;
    *local = utc;
    return ORBIS_OK;
}

static PS4_ABI int32_t k_local_to_utc(int64_t local, int64_t *utc, void *tz, uint64_t sec_diff) {
    (void)tz; (void)sec_diff;
    if (!utc) return ORBIS_KERNEL_ERROR_EINVAL;
    *utc = local;
    return ORBIS_OK;
}

static PS4_ABI int32_t k_uuid_create(OrbisKernelUuid *uuid) {
    if (!uuid) return ORBIS_KERNEL_ERROR_EINVAL;
    uint8_t raw[16];
#ifdef _WIN32
    for (int i = 0; i < 4; ++i) {
        unsigned int r = 0;
        if (rand_s(&r) != 0) return ORBIS_KERNEL_ERROR_EAGAIN;
        memcpy(raw + i * 4, &r, 4);
    }
#else
    FILE *fp = fopen("/dev/urandom", "rb");
    if (!fp || fread(raw, 1, 16, fp) != 16) {
        if (fp) fclose(fp);
        return ORBIS_KERNEL_ERROR_EAGAIN;
    }
    fclose(fp);
#endif
    memcpy(uuid, raw, 16);
    /* RFC 4122 version 4 & variant 10xx */
    uuid->time_hi_and_version = (uint16_t)((uuid->time_hi_and_version & 0x0FFFu) | 0x4000u);
    uuid->clock_seq_hi_and_reserved = (uint8_t)((uuid->clock_seq_hi_and_reserved & 0x3Fu) | 0x80u);
    return ORBIS_OK;
}

static PS4_ABI int32_t k_getrusage(int32_t who, void *usage) {
    (void)who;
    if (!usage) { tl_guest_errno = ORBIS_POSIX_EINVAL; return -1; }
    memset(usage, 0, 144);
    return 0;
}

/* ---- Signals & Debug ---- */
static PS4_ABI int32_t k_sigfillset(uint32_t *set) {
    if (!set) { tl_guest_errno = ORBIS_POSIX_EINVAL; return -1; }
    set[0] = 0xFFFFFFFFu; set[1] = 0xFFFFFFFFu; set[2] = 0xFFFFFFFFu; set[3] = 0xFFFFFFFFu;
    return 0;
}
static PS4_ABI int32_t k_sigprocmask(int32_t how, const void *set, void *oset) {
    (void)how; (void)set;
    if (oset) memset(oset, 0, 16);
    return 0;
}
static PS4_ABI void *k_signal(int32_t sig, void *handler) { (void)sig; return handler; }
static PS4_ABI int32_t k_is_signal_return(void *ctx) { (void)ctx; return 0; }
static PS4_ABI int32_t k_sigreturn(void *ctx) { (void)ctx; return ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t k_debug_raise(int32_t err, int32_t flag) {
    LOG_ERROR_MSG(LOG_CAT_HLE, "sceKernelDebugRaiseException(err=0x%x flag=0x%x)", err, flag);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_print_backtrace(int32_t flag) {
    (void)flag;
    LOG_WARN_MSG(LOG_CAT_HLE, "sceKernelPrintBacktraceWithModuleInfo requested");
    return ORBIS_OK;
}

/* ---- VMem wrappers ---- */
static PS4_ABI int64_t k_get_direct_mem_size(void) {
    return g_vmem ? (int64_t)g_vmem->direct_total : (int64_t)(5ULL * 1024ULL * 1024ULL * 1024ULL);
}
static PS4_ABI int32_t k_alloc_direct(int64_t s0, int64_t s1, uint64_t len, uint64_t align,
                                      int32_t mtype, int64_t *out_off) {
    if (!g_vmem) return ORBIS_KERNEL_ERROR_ENOSYS;
    uint64_t off = 0;
    int32_t rc = hle_allocate_direct_memory(g_vmem, (uint64_t)s0, (uint64_t)s1, len, align, mtype, &off);
    if (rc == ORBIS_OK) {
        if (out_off) *out_off = (int64_t)off;
        LOG_DEBUG_MSG(LOG_CAT_VMEM,
                      "sceKernelAllocateDirectMemory(len=0x%llx align=0x%llx type=%d) -> off=0x%llx",
                      (unsigned long long)len, (unsigned long long)align, mtype, (unsigned long long)off);
    } else {
        LOG_WARN_MSG(LOG_CAT_VMEM,
                     "sceKernelAllocateDirectMemory(len=0x%llx align=0x%llx type=%d) failed: 0x%08x",
                     (unsigned long long)len, (unsigned long long)align, mtype, (unsigned)rc);
    }
    return rc;
}
static PS4_ABI int32_t k_release_direct(int64_t off, uint64_t len) {
    return g_vmem ? hle_release_direct_memory(g_vmem, (uint64_t)off, len) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_map_direct(void **addr, uint64_t len, int32_t prot, int32_t flags,
                                    int64_t off, uint64_t align) {
    (void)flags;
    if (!g_vmem) return ORBIS_KERNEL_ERROR_ENOSYS;
    int32_t rc = hle_map_direct_memory(g_vmem, addr, len, (uint32_t)prot, (uint64_t)off, align, "direct");
    if (rc == ORBIS_OK) {
        LOG_DEBUG_MSG(LOG_CAT_VMEM,
                      "sceKernelMapDirectMemory(len=0x%llx prot=0x%x off=0x%llx) -> %p",
                      (unsigned long long)len, (unsigned)prot, (unsigned long long)off, addr ? *addr : NULL);
    } else {
        LOG_WARN_MSG(LOG_CAT_VMEM,
                     "sceKernelMapDirectMemory(len=0x%llx prot=0x%x off=0x%llx) failed: 0x%08x",
                     (unsigned long long)len, (unsigned)prot, (unsigned long long)off, (unsigned)rc);
    }
    return rc;
}
static PS4_ABI int32_t k_map_flexible(void **addr, uint64_t len, int32_t prot, int32_t flags) {
    (void)flags;
    if (!g_vmem) return ORBIS_KERNEL_ERROR_ENOSYS;
    int32_t rc = hle_map_flexible_memory(g_vmem, addr, len, (uint32_t)prot, "flex");
    if (rc == ORBIS_OK) {
        LOG_DEBUG_MSG(LOG_CAT_VMEM,
                      "sceKernelMapFlexibleMemory(len=0x%llx prot=0x%x) -> %p",
                      (unsigned long long)len, (unsigned)prot, addr ? *addr : NULL);
    } else {
        LOG_WARN_MSG(LOG_CAT_VMEM,
                     "sceKernelMapFlexibleMemory(len=0x%llx prot=0x%x) failed: 0x%08x",
                     (unsigned long long)len, (unsigned)prot, (unsigned)rc);
    }
    return rc;
}
static PS4_ABI int32_t k_map_named_flexible(void **addr, uint64_t len, int32_t prot,
                                            int32_t flags, const char *name) {
    (void)flags;
    if (!g_vmem) return ORBIS_KERNEL_ERROR_ENOSYS;
    int32_t rc = hle_map_flexible_memory(g_vmem, addr, len, (uint32_t)prot, name);
    if (rc == ORBIS_OK) {
        LOG_DEBUG_MSG(LOG_CAT_VMEM,
                      "sceKernelMapNamedFlexibleMemory(name=%s len=0x%llx prot=0x%x) -> %p",
                      name ? name : "", (unsigned long long)len, (unsigned)prot, addr ? *addr : NULL);
    } else {
        LOG_WARN_MSG(LOG_CAT_VMEM,
                     "sceKernelMapNamedFlexibleMemory(name=%s len=0x%llx prot=0x%x) failed: 0x%08x",
                     name ? name : "", (unsigned long long)len, (unsigned)prot, (unsigned)rc);
    }
    return rc;
}
static PS4_ABI int32_t k_munmap(void *addr, uint64_t len) {
    return g_vmem ? hle_munmap(g_vmem, addr, len) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_mprotect(const void *addr, uint64_t len, int32_t prot) {
    return g_vmem ? hle_mprotect(g_vmem, addr, len, (uint32_t)prot) : ORBIS_KERNEL_ERROR_ENOSYS;
}
_Static_assert(sizeof(OrbisKernelVirtualQueryInfo) == 0x48u, "OrbisKernelVirtualQueryInfo must be 72 bytes");
_Static_assert(offsetof(OrbisKernelVirtualQueryInfo, flags) == 0x20u, "OrbisKernelVirtualQueryInfo.flags must be at +0x20");

static PS4_ABI int32_t k_virtual_query(const void *addr, int32_t flags, void *info, uint64_t info_sz) {
    if (!g_vmem || !info || info_sz < 40) return ORBIS_KERNEL_ERROR_EINVAL;
    VmemQueryResult q;
    int32_t rc = hle_virtual_query_ex(g_vmem, addr, (flags & 1) != 0, &q);
    if (rc != ORBIS_OK) return rc;
    OrbisKernelVirtualQueryInfo out;
    memset(&out, 0, sizeof(out));
    out.start = q.start;
    out.end = q.end;
    out.offset = (int64_t)q.offset;
    out.protection = (int32_t)q.prot;
    out.memory_type = q.memory_type;
    out.flags = (1u << 4); /* isCommitted */
    if (q.kind == VMEM_KIND_FLEXIBLE) out.flags |= (1u << 0);
    else if (q.kind == VMEM_KIND_DIRECT) out.flags |= (1u << 1);
    else if (q.kind == VMEM_KIND_POOL) out.flags |= (1u << 3);
    strncpy(out.name, q.name, sizeof(out.name) - 1);
    memset(info, 0, (size_t)info_sz);
    size_t copy_sz = info_sz < sizeof(out) ? (size_t)info_sz : sizeof(out);
    memcpy(info, &out, copy_sz);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_query_mem_prot(const void *addr, void **start, void **end, int32_t *prot) {
    if (!g_vmem) return ORBIS_KERNEL_ERROR_ENOSYS;
    VmemQueryResult q;
    int32_t rc = hle_virtual_query(g_vmem, addr, &q);
    if (rc != ORBIS_OK) return rc;
    if (start) *start = (void *)(uintptr_t)q.start;
    if (end) *end = (void *)(uintptr_t)q.end;
    if (prot) *prot = (int32_t)q.prot;
    return ORBIS_OK;
}
static PS4_ABI void *k_mmap(void *addr, uint64_t len, int32_t prot, int32_t flags, int32_t fd, int64_t off) {
    (void)flags; (void)fd; (void)off;
    if (!g_vmem) { tl_guest_errno = ORBIS_POSIX_ENOMEM; return (void *)(intptr_t)-1; }
    void *target = addr;
    if (hle_map_flexible_memory(g_vmem, &target, plat_align_up(len, MLB17_PS4_PAGE_SIZE),
                                (uint32_t)prot, "mmap") != ORBIS_OK) {
        tl_guest_errno = ORBIS_POSIX_ENOMEM;
        return (void *)(intptr_t)-1;
    }
    return target;
}
static PS4_ABI int32_t k_mlock(const void *addr, uint64_t len) {
    if (!addr || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    return ORBIS_OK;
}
static PS4_ABI int32_t k_msync(void *addr, uint64_t len, int32_t flags) {
    (void)flags;
    if (!addr || len == 0) { tl_guest_errno = ORBIS_POSIX_EINVAL; return -1; }
    return 0;
}

/* ---- VFS wrappers ---- */
static PS4_ABI int32_t k_open(const char *path, int32_t flags, int32_t mode) {
    int32_t rc = g_vfs ? hle_vfs_open(g_vfs, path, flags, mode) : ORBIS_KERNEL_ERROR_ENOSYS;
    LOG_DEBUG_MSG(LOG_CAT_VFS, "sceKernelOpen(%s, flags=0x%x) -> %d",
                  path ? path : "(null)", (unsigned)flags, rc);
    return rc;
}
static PS4_ABI int32_t k_close(int32_t fd) {
    return g_vfs ? hle_vfs_close(g_vfs, fd) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static void k_ensure_guest_buf(const void *buf, uint64_t sz, bool is_write) {
    if (!buf || sz == 0) return;
    if (g_vmem) (void)hle_vmem_ensure_committed(g_vmem, buf, sz, is_write);
    if (g_modmgr) (void)modmgr_ensure_committed(g_modmgr, buf, sz, is_write);
}

static PS4_ABI int64_t k_read(int32_t fd, void *buf, uint64_t sz) {
    k_ensure_guest_buf(buf, sz, true);
    return g_vfs ? hle_vfs_read(g_vfs, fd, buf, sz) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int64_t k_pread(int32_t fd, void *buf, uint64_t sz, int64_t off) {
    k_ensure_guest_buf(buf, sz, true);
    return g_vfs ? hle_vfs_pread(g_vfs, fd, buf, sz, off) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int64_t k_write(int32_t fd, const void *buf, uint64_t sz) {
    k_ensure_guest_buf(buf, sz, false);
    if ((fd == 1 || fd == 2) && buf) {
        FILE *fp = (fd == 2) ? stderr : stdout;
        return (int64_t)fwrite(buf, 1, (size_t)sz, fp);
    }
    return g_vfs ? hle_vfs_write(g_vfs, fd, buf, sz) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int64_t k_pwrite(int32_t fd, const void *buf, uint64_t sz, int64_t off) {
    k_ensure_guest_buf(buf, sz, false);
    if (!g_vfs) return ORBIS_KERNEL_ERROR_ENOSYS;
    if (hle_vfs_lseek(g_vfs, fd, off, ORBIS_SEEK_SET) < 0) return ORBIS_KERNEL_ERROR_EINVAL;
    return hle_vfs_write(g_vfs, fd, buf, sz);
}
static PS4_ABI int64_t k_lseek(int32_t fd, int64_t off, int32_t whence) {
    return g_vfs ? hle_vfs_lseek(g_vfs, fd, off, whence) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_mkdir(const char *p, int32_t m) {
    (void)m;
    return g_vfs ? hle_vfs_mkdir(g_vfs, p) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_unlink(const char *p) {
    return g_vfs ? hle_vfs_unlink(g_vfs, p) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_rename(const char *a, const char *b) {
    return g_vfs ? hle_vfs_rename(g_vfs, a, b) : ORBIS_KERNEL_ERROR_ENOSYS;
}
_Static_assert(sizeof(OrbisKernelStat) == 120, "OrbisKernelStat must be 120 bytes");
_Static_assert(offsetof(OrbisKernelStat, st_mode) == 8, "st_mode offset");
_Static_assert(offsetof(OrbisKernelStat, st_size) == 72, "st_size offset");

static void fill_orbis_stat(void *out, const VfsStat *st) {
    OrbisKernelStat *s = (OrbisKernelStat *)out;
    memset(s, 0, sizeof(*s));
    s->st_dev = 1u;
    s->st_ino = 1u;
    s->st_mode = st->is_dir ? (uint16_t)(0x4000u | 0755u) : (uint16_t)(0x8000u | 0644u);
    s->st_nlink = st->is_dir ? 2u : 1u;
    s->st_atim.tv_sec = st->mtime_sec;
    s->st_mtim.tv_sec = st->mtime_sec;
    s->st_ctim.tv_sec = st->mtime_sec;
    s->st_birthtim.tv_sec = st->mtime_sec;
    s->st_size = (int64_t)st->size;
    s->st_blocks = (int64_t)((st->size + 511ULL) / 512ULL);
    s->st_blksize = 4096u;
}

static PS4_ABI int32_t k_stat(const char *p, void *out) {
    if (!g_vfs || !out) return ORBIS_KERNEL_ERROR_EINVAL;
    VfsStat st;
    int32_t rc = hle_vfs_stat(g_vfs, p, &st);
    LOG_DEBUG_MSG(LOG_CAT_VFS, "sceKernelStat(%s) -> 0x%x (size=%llu)",
                  p ? p : "(null)", (unsigned)rc, (unsigned long long)(rc == ORBIS_OK ? st.size : 0));
    if (rc != ORBIS_OK) return rc;
    fill_orbis_stat(out, &st);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_fstat(int32_t fd, void *out) {
    if (!g_vfs || !out) return ORBIS_KERNEL_ERROR_EINVAL;
    VfsStat st;
    int32_t rc = hle_vfs_fstat(g_vfs, fd, &st);
    if (rc != ORBIS_OK) return rc;
    fill_orbis_stat(out, &st);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_fsync(int32_t fd) { (void)fd; return ORBIS_OK; }
static PS4_ABI int32_t k_ftruncate(int32_t fd, int64_t sz) {
    return g_vfs ? hle_vfs_ftruncate(g_vfs, fd, sz) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_truncate(const char *p, int64_t sz) {
    return g_vfs ? hle_vfs_truncate(g_vfs, p, sz) : ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_rmdir(const char *p) { return k_unlink(p); }
static PS4_ABI int32_t k_fcntl(int32_t fd, int32_t cmd, int64_t arg) {
    (void)fd; (void)cmd; (void)arg;
    DIAG_API_TRACK("libkernel", "sceKernelFcntl", DIAG_API_STUB, 0);
    return 0;
}
static PS4_ABI int32_t k_getdirentries(int32_t fd, char *buf, uint64_t sz, int64_t *basep) {
    k_ensure_guest_buf(buf, sz, true);
    int32_t rc = g_vfs ? hle_vfs_getdirentries(g_vfs, fd, buf, sz, basep) : ORBIS_KERNEL_ERROR_ENOSYS;
    LOG_DEBUG_MSG(LOG_CAT_VFS, "sceKernelGetdirentries(fd=%d sz=%llu) -> %d",
                  fd, (unsigned long long)sz, rc);
    return rc;
}
static PS4_ABI int32_t k_getdents(int32_t fd, char *buf, uint64_t sz) {
    return k_getdirentries(fd, buf, sz, NULL);
}

/* ---- Sync & Pthread wrappers (backed by hle_mutex / hle_cond / hle_rwlock / hle_sema / hle_equeue) ---- */
static PS4_ABI int32_t k_mutexattr_init(int32_t **attr) {
    if (!attr) return ORBIS_KERNEL_ERROR_EINVAL;
    *attr = (int32_t *)calloc(1, sizeof(int32_t));
    return *attr ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t k_mutexattr_destroy(int32_t **attr) {
    if (!attr || !*attr) return ORBIS_KERNEL_ERROR_EINVAL;
    free(*attr); *attr = NULL; return ORBIS_OK;
}
static PS4_ABI int32_t k_mutexattr_settype(int32_t **attr, int32_t type) {
    if (!attr || !*attr) return ORBIS_KERNEL_ERROR_EINVAL;
    **attr = type; return ORBIS_OK;
}
static PS4_ABI int32_t k_mutexattr_setproto(int32_t **attr, int32_t proto) {
    (void)proto;
    return (attr && *attr) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}
static HleMutex *ensure_mutex_init(HleMutex **m) {
    if (!m) return NULL;
    if (*m) return *m;
    hlock();
    if (!*m) {
        HleMutex *nm = (HleMutex *)calloc(1, sizeof(HleMutex));
        if (nm) {
            if (hle_mutex_init(nm, HLE_MUTEX_NORMAL) == ORBIS_OK) {
                *m = nm;
            } else {
                free(nm);
            }
        }
    }
    HleMutex *res = *m;
    hunlock();
    return res;
}

static HleCond *ensure_cond_init(HleCond **c) {
    if (!c) return NULL;
    if (*c) return *c;
    hlock();
    if (!*c) {
        HleCond *nc = (HleCond *)calloc(1, sizeof(HleCond));
        if (nc) {
            if (hle_cond_init(nc) == ORBIS_OK) {
                *c = nc;
            } else {
                free(nc);
            }
        }
    }
    HleCond *res = *c;
    hunlock();
    return res;
}

static HleRwLock *ensure_rwlock_init(HleRwLock **rw) {
    if (!rw) return NULL;
    if (*rw) return *rw;
    hlock();
    if (!*rw) {
        HleRwLock *nrw = (HleRwLock *)calloc(1, sizeof(HleRwLock));
        if (nrw) {
            if (hle_rwlock_init(nrw) == ORBIS_OK) {
                *rw = nrw;
            } else {
                free(nrw);
            }
        }
    }
    HleRwLock *res = *rw;
    hunlock();
    return res;
}

static PS4_ABI int32_t k_mutex_init(HleMutex **out, int32_t **attr, const char *name) {
    (void)name;
    if (!out) return ORBIS_KERNEL_ERROR_EINVAL;
    HleMutexType t = HLE_MUTEX_ERRORCHECK;
    if (attr && *attr) {
        if (**attr == 1) t = HLE_MUTEX_ERRORCHECK;
        else if (**attr == 2) t = HLE_MUTEX_RECURSIVE;
        else if (**attr == 3 || **attr == 4) t = HLE_MUTEX_NORMAL;
    }
    HleMutex *m = (HleMutex *)calloc(1, sizeof(HleMutex));
    if (!m) return ORBIS_KERNEL_ERROR_ENOMEM;
    int32_t rc = hle_mutex_init(m, t);
    if (rc != ORBIS_OK) {
        free(m);
        return rc;
    }
    *out = m;
    return ORBIS_OK;
}
static PS4_ABI int32_t k_mutex_destroy(HleMutex **m) {
    if (!m || !*m) return ORBIS_KERNEL_ERROR_EINVAL;
    int32_t rc = hle_mutex_destroy(*m);
    if (rc == ORBIS_OK) {
        free(*m);
        *m = NULL;
    }
    return rc;
}
static PS4_ABI int32_t k_mutex_lock(HleMutex **m) {
    HleMutex *hm = ensure_mutex_init(m);
    return hm ? hle_mutex_lock(hm) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_mutex_trylock(HleMutex **m) {
    HleMutex *hm = ensure_mutex_init(m);
    return hm ? hle_mutex_trylock(hm) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_mutex_timedlock(HleMutex **m, uint32_t usec) {
    (void)usec;
    HleMutex *hm = ensure_mutex_init(m);
    return hm ? hle_mutex_lock(hm) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_mutex_unlock(HleMutex **m) {
    return (m && *m) ? hle_mutex_unlock(*m) : ORBIS_KERNEL_ERROR_EINVAL;
}

static PS4_ABI int32_t k_condattr_init(void **attr) {
    if (!attr) return ORBIS_KERNEL_ERROR_EINVAL;
    *attr = calloc(1, 8);
    return *attr ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t k_condattr_destroy(void **attr) {
    if (!attr || !*attr) return ORBIS_KERNEL_ERROR_EINVAL;
    free(*attr); *attr = NULL; return ORBIS_OK;
}
static PS4_ABI int32_t k_cond_init(HleCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return ORBIS_KERNEL_ERROR_EINVAL;
    HleCond *c = (HleCond *)calloc(1, sizeof(HleCond));
    if (!c) return ORBIS_KERNEL_ERROR_ENOMEM;
    int32_t rc = hle_cond_init(c);
    if (rc != ORBIS_OK) {
        free(c);
        return rc;
    }
    *out = c;
    return ORBIS_OK;
}
static PS4_ABI int32_t k_cond_destroy(HleCond **c) {
    if (!c || !*c) return ORBIS_KERNEL_ERROR_EINVAL;
    int32_t rc = hle_cond_destroy(*c);
    if (rc == ORBIS_OK) {
        free(*c);
        *c = NULL;
    }
    return rc;
}
static PS4_ABI int32_t k_cond_wait(HleCond **c, HleMutex **m) {
    HleCond *hc = ensure_cond_init(c);
    HleMutex *hm = ensure_mutex_init(m);
    return (hc && hm) ? hle_cond_wait(hc, hm) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_cond_timedwait(HleCond **c, HleMutex **m, uint32_t usec) {
    HleCond *hc = ensure_cond_init(c);
    HleMutex *hm = ensure_mutex_init(m);
    return (hc && hm) ? hle_cond_timedwait(hc, hm, (uint64_t)usec) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_cond_signal(HleCond **c) {
    HleCond *hc = ensure_cond_init(c);
    return hc ? hle_cond_signal(hc) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_cond_signalto(HleCond **c, void *thr) {
    (void)thr;
    HleCond *hc = ensure_cond_init(c);
    return hc ? hle_cond_signal(hc) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_cond_broadcast(HleCond **c) {
    HleCond *hc = ensure_cond_init(c);
    return hc ? hle_cond_broadcast(hc) : ORBIS_KERNEL_ERROR_EINVAL;
}

static PS4_ABI int32_t k_rwlock_init(HleRwLock **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return ORBIS_KERNEL_ERROR_EINVAL;
    HleRwLock *rw = (HleRwLock *)calloc(1, sizeof(HleRwLock));
    if (!rw) return ORBIS_KERNEL_ERROR_ENOMEM;
    int32_t rc = hle_rwlock_init(rw);
    if (rc != ORBIS_OK) {
        free(rw);
        return rc;
    }
    *out = rw;
    return ORBIS_OK;
}
static PS4_ABI int32_t k_rwlock_destroy(HleRwLock **rw) {
    if (!rw || !*rw) return ORBIS_KERNEL_ERROR_EINVAL;
    int32_t rc = hle_rwlock_destroy(*rw);
    if (rc == ORBIS_OK) {
        free(*rw);
        *rw = NULL;
    }
    return rc;
}
static PS4_ABI int32_t k_rwlock_rdlock(HleRwLock **rw) {
    HleRwLock *hrw = ensure_rwlock_init(rw);
    return hrw ? hle_rwlock_rdlock(hrw) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_rwlock_tryrdlock(HleRwLock **rw) {
    HleRwLock *hrw = ensure_rwlock_init(rw);
    return hrw ? hle_rwlock_tryrdlock(hrw) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_rwlock_wrlock(HleRwLock **rw) {
    HleRwLock *hrw = ensure_rwlock_init(rw);
    return hrw ? hle_rwlock_wrlock(hrw) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_rwlock_trywrlock(HleRwLock **rw) {
    HleRwLock *hrw = ensure_rwlock_init(rw);
    return hrw ? hle_rwlock_trywrlock(hrw) : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_rwlock_unlock(HleRwLock **rw) {
    return (rw && *rw) ? hle_rwlock_unlock(*rw, false) : ORBIS_KERNEL_ERROR_EINVAL;
}

static PS4_ABI int32_t k_sema_create(HleSema **out, const char *name, uint32_t attr,
                                     int32_t init, int32_t max, const void *opt) {
    (void)attr; (void)opt;
    if (!out) return ORBIS_KERNEL_ERROR_EINVAL;
    HleSema *s = (HleSema *)calloc(1, sizeof(HleSema));
    if (!s) return ORBIS_KERNEL_ERROR_ENOMEM;
    int32_t rc = hle_sema_create(s, name, init, max);
    if (rc != ORBIS_OK) {
        free(s);
        return rc;
    }
    *out = s;
    LOG_DEBUG_MSG(LOG_CAT_HLE, "sceKernelCreateSema(%s, init=%d, max=%d) -> 0x%x",
                  name ? name : "", init, max, (unsigned)rc);
    return rc;
}
static PS4_ABI int32_t k_sema_delete(HleSema *s) {
    if (!s) return ORBIS_KERNEL_ERROR_EINVAL;
    int32_t rc = hle_sema_delete(s);
    if (rc == ORBIS_OK) free(s);
    return rc;
}
static PS4_ABI int32_t k_sema_wait(HleSema *s, int32_t need, uint32_t *tmo) {
    return hle_sema_wait(s, need, tmo);
}
static PS4_ABI int32_t k_sema_poll(HleSema *s, int32_t need) { return hle_sema_poll(s, need); }
static PS4_ABI int32_t k_sema_signal(HleSema *s, int32_t cnt) { return hle_sema_signal(s, cnt); }

static PS4_ABI int32_t k_eq_create(HleEqueue **out, const char *name) {
    if (!out) return ORBIS_KERNEL_ERROR_EINVAL;
    HleEqueue *eq = (HleEqueue *)calloc(1, sizeof(HleEqueue));
    if (!eq) return ORBIS_KERNEL_ERROR_ENOMEM;
    int32_t rc = hle_equeue_create(eq, name);
    if (rc != ORBIS_OK) {
        free(eq);
        return rc;
    }
    *out = eq;
    LOG_DEBUG_MSG(LOG_CAT_HLE, "sceKernelCreateEqueue(%s) -> 0x%x",
                  name ? name : "", (unsigned)rc);
    return rc;
}
static PS4_ABI int32_t k_eq_delete(HleEqueue *eq) {
    if (!eq) return ORBIS_KERNEL_ERROR_EINVAL;
    int32_t rc = hle_equeue_delete(eq);
    if (rc == ORBIS_OK) free(eq);
    return rc;
}
static PS4_ABI int32_t k_eq_add_user(HleEqueue *eq, uintptr_t id, void *udata) {
    return hle_equeue_add_user_event(eq, id, udata);
}
static PS4_ABI int32_t k_eq_del_user(HleEqueue *eq, uintptr_t id) {
    return hle_equeue_delete_user_event(eq, id);
}
static PS4_ABI int32_t k_eq_trigger_user(HleEqueue *eq, uintptr_t id, void *udata) {
    return hle_equeue_trigger_user_event(eq, id, udata);
}
static PS4_ABI int32_t k_eq_wait(HleEqueue *eq, HleKevent *ev, int32_t num,
                                 int32_t *out, uint32_t *tmo) {
    return hle_equeue_wait(eq, ev, num, out, tmo);
}
static PS4_ABI void *k_eq_get_udata(const HleKevent *ev) {
    return ev ? ev->udata : NULL;
}

/* ---- Thread & attr wrappers ---- */
static PS4_ABI int32_t k_attr_init(void **a) {
    if (!a) return ORBIS_KERNEL_ERROR_EINVAL;
    *a = calloc(1, 64);
    return *a ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t k_attr_destroy(void **a) {
    if (!a || !*a) return ORBIS_KERNEL_ERROR_EINVAL;
    free(*a); *a = NULL; return ORBIS_OK;
}
static PS4_ABI int32_t k_attr_ok(void **a, uintptr_t v) {
    (void)v; return (a && *a) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t k_attr_get_aff(void **a, uint64_t *mask) {
    (void)a; if (!mask) return ORBIS_KERNEL_ERROR_EINVAL; *mask = 0x3Fu; return ORBIS_OK;
}
static PS4_ABI int32_t k_attr_get_param(void *thr, void **a) {
    (void)thr; return k_attr_init(a);
}
static PS4_ABI int32_t k_thread_create(HleThreadHandle **out, void **attr,
                                       HleGuestThreadEntry entry, void *arg, const char *name) {
    (void)attr;
    int32_t rc = hle_thread_create(out, entry, arg, name);
    LOG_DEBUG_MSG(LOG_CAT_HLE, "scePthreadCreate(%s, entry=%p) -> 0x%x",
                  name ? name : "", (void *)(uintptr_t)entry, (unsigned)rc);
    return rc;
}
static PS4_ABI int32_t k_thread_join(HleThreadHandle *t, void **ret) {
    return hle_thread_join(t, ret);
}
static PS4_ABI int32_t k_thread_detach(HleThreadHandle *t) {
    return hle_thread_detach(t);
}
static PS4_ABI void k_thread_exit(void *ret) { hle_thread_exit(ret); }
static PS4_ABI void k_thread_yield(void) { hle_thread_yield(); }
static PS4_ABI uint64_t k_thread_self(void) {
    return (uint64_t)(uintptr_t)hle_thread_self();
}
static PS4_ABI int32_t k_thread_equal(uint64_t a, uint64_t b) { return a == b ? 1 : 0; }
static PS4_ABI int32_t k_thread_prio_ok(uint64_t t, int32_t p) {
    (void)t;
    diag_thread_set_priority(0u, p);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_thread_getprio(uint64_t t, int32_t *p) {
    (void)t; if (!p) return ORBIS_KERNEL_ERROR_EINVAL; *p = 700; return ORBIS_OK;
}
static PS4_ABI int32_t k_thread_setaff(uint64_t t, uint64_t m) {
    (void)t;
    diag_thread_set_affinity(0u, m);
    DIAG_API_TRACK("libkernel", "scePthreadSetaffinity", DIAG_API_PARTIAL, ORBIS_OK);
    return ORBIS_OK;
}
static PS4_ABI int32_t k_thread_getaff(uint64_t t, uint64_t *m) {
    (void)t; if (!m) return ORBIS_KERNEL_ERROR_EINVAL; *m = 0x3Fu; return ORBIS_OK;
}
static PS4_ABI int32_t k_thread_cancel(HleThreadHandle *t) {
    (void)t;
    DIAG_API_TRACK("libkernel", "scePthreadCancel", DIAG_API_STUB, ORBIS_KERNEL_ERROR_ENOSYS);
    return ORBIS_KERNEL_ERROR_ENOSYS;
}
static PS4_ABI int32_t k_thread_once(HleOnce *o, void (PS4_ABI *fn)(void)) { return hle_thread_once(o, fn); }
static PS4_ABI int32_t k_key_create(uint32_t *k, void (PS4_ABI *d)(void *)) { return hle_key_create(k, d); }
static PS4_ABI int32_t k_key_delete(uint32_t k) { return hle_key_delete(k); }
static PS4_ABI int32_t k_setspecific(uint32_t k, const void *v) { return hle_setspecific(k, v); }
static PS4_ABI void *k_getspecific(uint32_t k) { return hle_getspecific(k); }
static PS4_ABI int32_t k_schedparam_get(uint64_t t, int32_t *pol, int32_t *param) {
    (void)t; if (pol) *pol = 0; if (param) *param = 700; return ORBIS_OK;
}
static PS4_ABI int32_t k_schedparam_set(uint64_t t, int32_t pol, const int32_t *param) {
    (void)t; (void)pol; (void)param; return ORBIS_OK;
}

/* Registration table covering all 147 libkernel + 19 libScePosix MLB 17 symbols */
typedef struct SymDef {
    const char *lib;
    const char *name;
    const char *nid_override;
    void *fn;
    uint32_t flags;
} SymDef;

size_t hle_register_kernel_ext_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    const SymDef defs[] = {
        /* libScePosix (19) */
        { "libScePosix", "pthread_cond_init",           NULL, (void *)&k_cond_init, 0 },
        { "libScePosix", "pthread_cond_signal",         NULL, (void *)&k_cond_signal, 0 },
        { "libScePosix", "pthread_cond_wait",           NULL, (void *)&k_cond_wait, 0 },
        { "libScePosix", "pthread_cond_destroy",        NULL, (void *)&k_cond_destroy, 0 },
        { "libScePosix", "pthread_cond_broadcast",      NULL, (void *)&k_cond_broadcast, 0 },
        { "libScePosix", "pthread_mutex_init",          NULL, (void *)&k_mutex_init, 0 },
        { "libScePosix", "pthread_mutex_lock",          NULL, (void *)&k_mutex_lock, 0 },
        { "libScePosix", "pthread_mutex_trylock",       NULL, (void *)&k_mutex_trylock, 0 },
        { "libScePosix", "pthread_mutex_unlock",        NULL, (void *)&k_mutex_unlock, 0 },
        { "libScePosix", "pthread_mutex_destroy",       NULL, (void *)&k_mutex_destroy, 0 },
        { "libScePosix", "pthread_mutexattr_init",      NULL, (void *)&k_mutexattr_init, 0 },
        { "libScePosix", "pthread_mutexattr_settype",   NULL, (void *)&k_mutexattr_settype, 0 },
        { "libScePosix", "pthread_mutexattr_destroy",   NULL, (void *)&k_mutexattr_destroy, 0 },
        { "libScePosix", "pthread_create",              NULL, (void *)&k_thread_create, 0 },
        { "libScePosix", "pthread_join",                NULL, (void *)&k_thread_join, 0 },
        { "libScePosix", "pthread_self",                NULL, (void *)&k_thread_self, 0 },
        { "libScePosix", "pthread_getschedparam",       NULL, (void *)&k_schedparam_get, 0 },
        { "libScePosix", "pthread_setschedparam",       NULL, (void *)&k_schedparam_set, 0 },
        { "libScePosix", "rename",                      NULL, (void *)&k_rename, 0 },

        /* libkernel (147) */
        { "libkernel", "__error",                       NULL, (void *)&k_errno, 0 },
        { "libkernel", "__stack_chk_fail",              NULL, (void *)&k_stack_chk_fail, 0 },
        { "libkernel", "__stack_chk_guard",             NULL, (void *)&g_stack_chk_guard, NID_SYM_DATA },
        { "libkernel", "__progname",                    NULL, (void *)&g_progname, NID_SYM_DATA },
        { "libkernel", "__tls_get_addr",                NULL, (void *)&k_tls_get_addr, 0 },
        { "libkernel", "__elf_phdr_match_addr",         NULL, (void *)&k_elf_phdr_match_addr, 0 },
        { "libkernel", "__pthread_cxa_finalize",        NULL, (void *)&k_pthread_cxa_finalize, 0 },
        { "libkernel", "_sceKernelRtldSetApplicationHeapAPI", NULL, (void *)&k_set_app_heap_api, 0 },
        { "libkernel", "_exit",                         NULL, (void *)&k_exit, 0 },
        { "libkernel", "_read",                         NULL, (void *)&k_read, 0 },
        { "libkernel", "_write",                        NULL, (void *)&k_write, 0 },
        { "libkernel", "_sigprocmask",                  NULL, (void *)&k_sigprocmask, 0 },
        { "libkernel", "_is_signal_return",             NULL, (void *)&k_is_signal_return, 0 },
        { "libkernel", "getpagesize",                   NULL, (void *)&k_getpagesize, 0 },
        { "libkernel", "getrusage",                     NULL, (void *)&k_getrusage, 0 },
        { "libkernel", "gettimeofday",                  NULL, (void *)&k_gettimeofday, 0 },
        { "libkernel", "clock_gettime",                 NULL, (void *)&posix_clock_gettime, 0 },
        { "libkernel", "nanosleep",                     NULL, (void *)&posix_nanosleep, 0 },
        { "libkernel", "sched_yield",                   NULL, (void *)&k_thread_yield, 0 },
        { "libkernel", "mmap",                          NULL, (void *)&k_mmap, 0 },
        { "libkernel", "msync",                         NULL, (void *)&k_msync, 0 },
        { "libkernel", "signal",                        NULL, (void *)&k_signal, 0 },
        { "libkernel", "sigfillset",                    NULL, (void *)&k_sigfillset, 0 },
        { "libkernel", "sigprocmask",                   NULL, (void *)&k_sigprocmask, 0 },
        { "libkernel", "sigreturn",                     NULL, (void *)&k_sigreturn, 0 },

        { "libkernel", "sceKernelGetProcParam",         NULL, (void *)&k_get_proc_param, 0 },
        { "libkernel", "sceKernelIsNeoMode",            NULL, (void *)&k_is_neo_mode, 0 },
        { "libkernel", "sceKernelLoadStartModule",      NULL, (void *)&k_load_start_module, 0 },
        { "libkernel", "sceKernelStopUnloadModule",     NULL, (void *)&k_stop_unload_module, 0 },
        { "libkernel", "sceKernelDlsym",                NULL, (void *)&k_dlsym, 0 },
        { "libkernel", "sceKernelGetModuleList",        NULL, (void *)&k_get_module_list, 0 },
        { "libkernel", "sceKernelGetModuleInfo",        NULL, (void *)&k_get_module_info, 0 },
        { "libkernel", "sceKernelGetModuleInfoFromAddr", NULL, (void *)&k_get_module_info_from_addr, 0 },
        { "libkernel", "sceKernelGetModuleInfoForUnwind", NULL, (void *)&k_get_module_info_for_unwind, 0 },
        { "libkernel", "sceKernelInternalMemoryGetModuleSegmentInfo", NULL, (void *)&k_internal_module_seg_info, 0 },
        { "libkernel", "sceKernelUuidCreate",           "Xjoosiw+XPI", (void *)&k_uuid_create, 0 },
        { "libkernel", "sceKernelDebugRaiseException",  NULL, (void *)&k_debug_raise, 0 },
        { "libkernel", "sceKernelDebugRaiseExceptionOnReleaseMode", NULL, (void *)&k_debug_raise, 0 },
        { "libkernel", "sceKernelPrintBacktraceWithModuleInfo", NULL, (void *)&k_print_backtrace, 0 },

        /* Time */
        { "libkernel", "sceKernelGetTscFrequency",      NULL, (void *)&k_get_tsc_freq, 0 },
        { "libkernel", "sceKernelReadTsc",              NULL, (void *)&k_read_tsc, 0 },
        { "libkernel", "sceKernelGetProcessTime",       NULL, (void *)&k_get_proc_time, 0 },
        { "libkernel", "sceKernelGetProcessTimeCounter", NULL, (void *)&k_get_proc_time_counter, 0 },
        { "libkernel", "sceKernelGetProcessTimeCounterFrequency", NULL, (void *)&k_get_proc_time_counter_freq, 0 },
        { "libkernel", "sceKernelClockGettime",         NULL, (void *)&k_clock_gettime, 0 },
        { "libkernel", "sceKernelGettimeofday",         NULL, (void *)&k_gettimeofday, 0 },
        { "libkernel", "sceKernelNanosleep",            NULL, (void *)&k_nanosleep, 0 },
        { "libkernel", "sceKernelUsleep",               NULL, (void *)&k_usleep, 0 },
        { "libkernel", "sceKernelSleep",                NULL, (void *)&k_sleep, 0 },
        { "libkernel", "sceKernelConvertUtcToLocaltime", NULL, (void *)&k_utc_to_local, 0 },
        { "libkernel", "sceKernelConvertLocaltimeToUtc", NULL, (void *)&k_local_to_utc, 0 },

        /* Memory */
        { "libkernel", "sceKernelGetDirectMemorySize",  NULL, (void *)&k_get_direct_mem_size, 0 },
        { "libkernel", "sceKernelAllocateDirectMemory", NULL, (void *)&k_alloc_direct, 0 },
        { "libkernel", "sceKernelReleaseDirectMemory",  NULL, (void *)&k_release_direct, 0 },
        { "libkernel", "sceKernelMapDirectMemory",      NULL, (void *)&k_map_direct, 0 },
        { "libkernel", "sceKernelMapFlexibleMemory",    NULL, (void *)&k_map_flexible, 0 },
        { "libkernel", "sceKernelMapNamedFlexibleMemory", NULL, (void *)&k_map_named_flexible, 0 },
        { "libkernel", "sceKernelMmap",                 NULL, (void *)&k_mmap, 0 },
        { "libkernel", "sceKernelMunmap",               NULL, (void *)&k_munmap, 0 },
        { "libkernel", "sceKernelMprotect",             NULL, (void *)&k_mprotect, 0 },
        { "libkernel", "sceKernelMlock",                NULL, (void *)&k_mlock, 0 },
        { "libkernel", "sceKernelVirtualQuery",         NULL, (void *)&k_virtual_query, 0 },
        { "libkernel", "sceKernelQueryMemoryProtection", NULL, (void *)&k_query_mem_prot, 0 },

        /* VFS */
        { "libkernel", "sceKernelOpen",                 NULL, (void *)&k_open, 0 },
        { "libkernel", "sceKernelClose",                NULL, (void *)&k_close, 0 },
        { "libkernel", "sceKernelRead",                 NULL, (void *)&k_read, 0 },
        { "libkernel", "sceKernelPread",                NULL, (void *)&k_pread, 0 },
        { "libkernel", "sceKernelWrite",                NULL, (void *)&k_write, 0 },
        { "libkernel", "sceKernelPwrite",               NULL, (void *)&k_pwrite, 0 },
        { "libkernel", "sceKernelLseek",                NULL, (void *)&k_lseek, 0 },
        { "libkernel", "sceKernelMkdir",                NULL, (void *)&k_mkdir, 0 },
        { "libkernel", "sceKernelRmdir",                NULL, (void *)&k_rmdir, 0 },
        { "libkernel", "sceKernelUnlink",               NULL, (void *)&k_unlink, 0 },
        { "libkernel", "sceKernelRename",               NULL, (void *)&k_rename, 0 },
        { "libkernel", "sceKernelStat",                 NULL, (void *)&k_stat, 0 },
        { "libkernel", "sceKernelFstat",                NULL, (void *)&k_fstat, 0 },
        { "libkernel", "sceKernelFsync",                NULL, (void *)&k_fsync, 0 },
        { "libkernel", "sceKernelFtruncate",            NULL, (void *)&k_ftruncate, 0 },
        { "libkernel", "sceKernelTruncate",             NULL, (void *)&k_truncate, 0 },
        { "libkernel", "sceKernelFcntl",                NULL, (void *)&k_fcntl, NID_SYM_STUB },
        { "libkernel", "sceKernelGetdirentries",        NULL, (void *)&k_getdirentries, 0 },
        { "libkernel", "sceKernelGetdents",             NULL, (void *)&k_getdents, 0 },

        /* Equeue & Sema */
        { "libkernel", "sceKernelCreateEqueue",         NULL, (void *)&k_eq_create, 0 },
        { "libkernel", "sceKernelDeleteEqueue",         NULL, (void *)&k_eq_delete, 0 },
        { "libkernel", "sceKernelAddUserEvent",         NULL, (void *)&k_eq_add_user, 0 },
        { "libkernel", "sceKernelDeleteUserEvent",      NULL, (void *)&k_eq_del_user, 0 },
        { "libkernel", "sceKernelTriggerUserEvent",     NULL, (void *)&k_eq_trigger_user, 0 },
        { "libkernel", "sceKernelWaitEqueue",           NULL, (void *)&k_eq_wait, 0 },
        { "libkernel", "sceKernelGetEventUserData",     NULL, (void *)&k_eq_get_udata, 0 },
        { "libkernel", "sceKernelCreateSema",           NULL, (void *)&k_sema_create, 0 },
        { "libkernel", "sceKernelDeleteSema",           NULL, (void *)&k_sema_delete, 0 },
        { "libkernel", "sceKernelWaitSema",             NULL, (void *)&k_sema_wait, 0 },
        { "libkernel", "sceKernelPollSema",             NULL, (void *)&k_sema_poll, 0 },
        { "libkernel", "sceKernelSignalSema",           NULL, (void *)&k_sema_signal, 0 },

        /* Pthread mutex / cond / rwlock */
        { "libkernel", "scePthreadMutexattrInit",       NULL, (void *)&k_mutexattr_init, 0 },
        { "libkernel", "scePthreadMutexattrDestroy",    NULL, (void *)&k_mutexattr_destroy, 0 },
        { "libkernel", "scePthreadMutexattrSettype",    NULL, (void *)&k_mutexattr_settype, 0 },
        { "libkernel", "scePthreadMutexattrSetprotocol", NULL, (void *)&k_mutexattr_setproto, 0 },
        { "libkernel", "scePthreadMutexInit",           NULL, (void *)&k_mutex_init, 0 },
        { "libkernel", "scePthreadMutexDestroy",        NULL, (void *)&k_mutex_destroy, 0 },
        { "libkernel", "scePthreadMutexLock",           NULL, (void *)&k_mutex_lock, 0 },
        { "libkernel", "scePthreadMutexTrylock",        NULL, (void *)&k_mutex_trylock, 0 },
        { "libkernel", "scePthreadMutexTimedlock",      NULL, (void *)&k_mutex_timedlock, 0 },
        { "libkernel", "scePthreadMutexUnlock",         NULL, (void *)&k_mutex_unlock, 0 },
        { "libkernel", "scePthreadCondattrInit",        NULL, (void *)&k_condattr_init, 0 },
        { "libkernel", "scePthreadCondattrDestroy",     NULL, (void *)&k_condattr_destroy, 0 },
        { "libkernel", "scePthreadCondInit",            NULL, (void *)&k_cond_init, 0 },
        { "libkernel", "scePthreadCondDestroy",         NULL, (void *)&k_cond_destroy, 0 },
        { "libkernel", "scePthreadCondWait",            NULL, (void *)&k_cond_wait, 0 },
        { "libkernel", "scePthreadCondTimedwait",       NULL, (void *)&k_cond_timedwait, 0 },
        { "libkernel", "scePthreadCondSignal",          NULL, (void *)&k_cond_signal, 0 },
        { "libkernel", "scePthreadCondSignalto",        NULL, (void *)&k_cond_signalto, 0 },
        { "libkernel", "scePthreadCondBroadcast",       NULL, (void *)&k_cond_broadcast, 0 },
        { "libkernel", "scePthreadRwlockInit",          NULL, (void *)&k_rwlock_init, 0 },
        { "libkernel", "scePthreadRwlockDestroy",       NULL, (void *)&k_rwlock_destroy, 0 },
        { "libkernel", "scePthreadRwlockRdlock",        NULL, (void *)&k_rwlock_rdlock, 0 },
        { "libkernel", "scePthreadRwlockTryrdlock",     NULL, (void *)&k_rwlock_tryrdlock, 0 },
        { "libkernel", "scePthreadRwlockWrlock",        NULL, (void *)&k_rwlock_wrlock, 0 },
        { "libkernel", "scePthreadRwlockTrywrlock",     NULL, (void *)&k_rwlock_trywrlock, 0 },
        { "libkernel", "scePthreadRwlockUnlock",        NULL, (void *)&k_rwlock_unlock, 0 },

        /* Pthread threads / attr / TLS */
        { "libkernel", "scePthreadAttrInit",            NULL, (void *)&k_attr_init, 0 },
        { "libkernel", "scePthreadAttrDestroy",         NULL, (void *)&k_attr_destroy, 0 },
        { "libkernel", "scePthreadAttrGet",             NULL, (void *)&k_attr_get_param, 0 },
        { "libkernel", "scePthreadAttrSetdetachstate",  NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrSetaffinity",     NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrGetaffinity",     NULL, (void *)&k_attr_get_aff, 0 },
        { "libkernel", "scePthreadAttrSetschedpolicy",  NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrSetschedparam",   NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrSetguardsize",    NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrSetstacksize",    NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadAttrSetinheritsched", NULL, (void *)&k_attr_ok, 0 },
        { "libkernel", "scePthreadCreate",              NULL, (void *)&k_thread_create, 0 },
        { "libkernel", "scePthreadJoin",                NULL, (void *)&k_thread_join, 0 },
        { "libkernel", "scePthreadDetach",              NULL, (void *)&k_thread_detach, 0 },
        { "libkernel", "scePthreadExit",                NULL, (void *)&k_thread_exit, 0 },
        { "libkernel", "scePthreadYield",               NULL, (void *)&k_thread_yield, 0 },
        { "libkernel", "scePthreadSelf",                NULL, (void *)&k_thread_self, 0 },
        { "libkernel", "scePthreadEqual",               NULL, (void *)&k_thread_equal, 0 },
        { "libkernel", "scePthreadGetprio",             NULL, (void *)&k_thread_getprio, 0 },
        { "libkernel", "scePthreadSetprio",             NULL, (void *)&k_thread_prio_ok, 0 },
        { "libkernel", "scePthreadSetaffinity",         NULL, (void *)&k_thread_setaff, NID_SYM_PARTIAL },
        { "libkernel", "scePthreadGetaffinity",         NULL, (void *)&k_thread_getaff, 0 },
        { "libkernel", "scePthreadCancel",              NULL, (void *)&k_thread_cancel, NID_SYM_STUB },
        { "libkernel", "scePthreadOnce",                NULL, (void *)&k_thread_once, 0 },
        { "libkernel", "scePthreadKeyCreate",           NULL, (void *)&k_key_create, 0 },
        { "libkernel", "scePthreadKeyDelete",           NULL, (void *)&k_key_delete, 0 },
        { "libkernel", "scePthreadSetspecific",         NULL, (void *)&k_setspecific, 0 },
        { "libkernel", "scePthreadGetspecific",         NULL, (void *)&k_getspecific, 0 },
    };

    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        const SymDef *d = &defs[i];
        bool ok;
        if (d->nid_override) {
            ok = nid_registry_register(reg, "libkernel", d->lib, d->nid_override,
                                       d->name, d->fn, NID_SYM_HLE | d->flags);
        } else {
            ok = nid_registry_register_by_name(reg, "libkernel", d->lib, d->name,
                                               d->fn, NID_SYM_HLE | d->flags);
        }
        if (ok) count++;
    }
    (void)fill_orbis_tm;
    return count;
}
