#ifdef _WIN32

#include "core/platform.h"
#include "core/orbis_error.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

_Static_assert(sizeof(CRITICAL_SECTION) <= sizeof(((PlatMutex *)0)->opaque),
               "PlatMutex opaque storage too small");
_Static_assert(sizeof(CONDITION_VARIABLE) <= sizeof(((PlatCond *)0)->opaque),
               "PlatCond opaque storage too small");
_Static_assert(sizeof(SRWLOCK) <= sizeof(((PlatRwLock *)0)->opaque),
               "PlatRwLock opaque storage too small");

static DWORD prot_to_win32(uint32_t prot) {
    bool r = (prot & PLAT_PROT_READ) != 0;
    bool w = (prot & PLAT_PROT_WRITE) != 0;
    bool x = (prot & PLAT_PROT_EXEC) != 0;
    if (x && w) return PAGE_EXECUTE_READWRITE;
    if (x && r) return PAGE_EXECUTE_READ;
    if (x) return PAGE_EXECUTE;
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

static uint32_t win32_to_prot(DWORD p) {
    uint32_t out = PLAT_PROT_NONE;
    switch (p & 0xFFu) {
    case PAGE_READONLY: out = PLAT_PROT_READ; break;
    case PAGE_READWRITE:
    case PAGE_WRITECOPY: out = PLAT_PROT_READ | PLAT_PROT_WRITE; break;
    case PAGE_EXECUTE: out = PLAT_PROT_EXEC; break;
    case PAGE_EXECUTE_READ: out = PLAT_PROT_READ | PLAT_PROT_EXEC; break;
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: out = PLAT_PROT_READ | PLAT_PROT_WRITE | PLAT_PROT_EXEC; break;
    default: break;
    }
    return out;
}

void *plat_vm_reserve(void *hint, size_t size) {
    if (size == 0) return NULL;
    return VirtualAlloc(hint, size, MEM_RESERVE, PAGE_NOACCESS);
}

bool plat_vm_commit(void *addr, size_t size, uint32_t prot) {
    if (!addr || size == 0) return false;
    return VirtualAlloc(addr, size, MEM_COMMIT, prot_to_win32(prot)) != NULL;
}

bool plat_vm_decommit(void *addr, size_t size) {
    if (!addr || size == 0) return false;
    return VirtualFree(addr, size, MEM_DECOMMIT) != 0;
}

bool plat_vm_release(void *addr, size_t size) {
    (void)size;
    if (!addr) return false;
    return VirtualFree(addr, 0, MEM_RELEASE) != 0;
}

bool plat_vm_protect(void *addr, size_t size, uint32_t prot) {
    if (!addr || size == 0) return false;
    DWORD old_prot = 0;
    return VirtualProtect(addr, size, prot_to_win32(prot), &old_prot) != 0;
}

bool plat_vm_query(const void *addr, PlatVmRegionInfo *out_info) {
    if (!out_info) return false;
    MEMORY_BASIC_INFORMATION mbi;
    memset(&mbi, 0, sizeof(mbi));
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    out_info->base = (uintptr_t)mbi.BaseAddress;
    out_info->size = (size_t)mbi.RegionSize;
    out_info->committed = (mbi.State == MEM_COMMIT);
    out_info->reserved = (mbi.State == MEM_RESERVE || mbi.State == MEM_COMMIT);
    out_info->prot = out_info->committed ? win32_to_prot(mbi.Protect) : PLAT_PROT_NONE;
    return true;
}

static uint64_t g_qpc_freq = 0;
static uint64_t g_tsc_freq = 0;

static void ensure_timer_init(void) {
    if (g_qpc_freq == 0) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        g_qpc_freq = (freq.QuadPart > 0) ? (uint64_t)freq.QuadPart : 10000000u;
    }
}

uint64_t plat_time_ns(void) {
    ensure_timer_init();
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    /* Avoid 64-bit overflow: split seconds + remainder */
    uint64_t q = (uint64_t)cnt.QuadPart;
    uint64_t sec = q / g_qpc_freq;
    uint64_t rem = q % g_qpc_freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / g_qpc_freq;
}

void plat_sleep_ns(uint64_t ns) {
    DWORD ms = (DWORD)((ns + 999999ULL) / 1000000ULL);
    if (ms == 0 && ns > 0) ms = 1;
    Sleep(ms);
}

uint64_t plat_tsc_read(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return (uint64_t)__rdtsc();
#else
    return plat_time_ns();
#endif
}

uint64_t plat_tsc_freq(void) {
    if (g_tsc_freq != 0) return g_tsc_freq;
    uint64_t t0 = plat_time_ns();
    uint64_t c0 = plat_tsc_read();
    Sleep(5);
    uint64_t t1 = plat_time_ns();
    uint64_t c1 = plat_tsc_read();
    uint64_t dt = (t1 > t0) ? (t1 - t0) : 1;
    uint64_t dc = (c1 > c0) ? (c1 - c0) : 1;
    g_tsc_freq = (uint64_t)(((double)dc * 1e9) / (double)dt);
    return g_tsc_freq;
}

void plat_init_guest_fpu(void) {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_setcsr(0x1F80u);
#endif
}

uint32_t plat_get_mxcsr(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return (uint32_t)_mm_getcsr();
#else
    return 0x1F80u;
#endif
}

bool plat_mutex_init(PlatMutex *m) {
    if (!m) return false;
    memset(m, 0, sizeof(*m));
    InitializeCriticalSection((CRITICAL_SECTION *)m->opaque);
    return true;
}

void plat_mutex_destroy(PlatMutex *m) {
    if (!m) return;
    DeleteCriticalSection((CRITICAL_SECTION *)m->opaque);
}

void plat_mutex_lock(PlatMutex *m) {
    EnterCriticalSection((CRITICAL_SECTION *)m->opaque);
}

bool plat_mutex_trylock(PlatMutex *m) {
    return TryEnterCriticalSection((CRITICAL_SECTION *)m->opaque) != 0;
}

void plat_mutex_unlock(PlatMutex *m) {
    LeaveCriticalSection((CRITICAL_SECTION *)m->opaque);
}

bool plat_cond_init(PlatCond *c) {
    if (!c) return false;
    memset(c, 0, sizeof(*c));
    InitializeConditionVariable((CONDITION_VARIABLE *)c->opaque);
    return true;
}

void plat_cond_destroy(PlatCond *c) {
    (void)c;
}

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    SleepConditionVariableCS((CONDITION_VARIABLE *)c->opaque,
                             (CRITICAL_SECTION *)m->opaque,
                             INFINITE);
}

bool plat_cond_timedwait_ns(PlatCond *c, PlatMutex *m, uint64_t timeout_ns) {
    DWORD ms = (timeout_ns == UINT64_MAX)
        ? INFINITE
        : (DWORD)((timeout_ns + 999999ULL) / 1000000ULL);
    return SleepConditionVariableCS((CONDITION_VARIABLE *)c->opaque,
                                    (CRITICAL_SECTION *)m->opaque,
                                    ms) != 0;
}

void plat_cond_signal(PlatCond *c) {
    WakeConditionVariable((CONDITION_VARIABLE *)c->opaque);
}

void plat_cond_broadcast(PlatCond *c) {
    WakeAllConditionVariable((CONDITION_VARIABLE *)c->opaque);
}

bool plat_rwlock_init(PlatRwLock *rw) {
    if (!rw) return false;
    memset(rw, 0, sizeof(*rw));
    InitializeSRWLock((SRWLOCK *)rw->opaque);
    return true;
}

void plat_rwlock_destroy(PlatRwLock *rw) {
    (void)rw;
}

void plat_rwlock_rdlock(PlatRwLock *rw) {
    AcquireSRWLockShared((SRWLOCK *)rw->opaque);
}

bool plat_rwlock_tryrdlock(PlatRwLock *rw) {
    return TryAcquireSRWLockShared((SRWLOCK *)rw->opaque) != 0;
}

void plat_rwlock_rdunlock(PlatRwLock *rw) {
    ReleaseSRWLockShared((SRWLOCK *)rw->opaque);
}

void plat_rwlock_wrlock(PlatRwLock *rw) {
    AcquireSRWLockExclusive((SRWLOCK *)rw->opaque);
}

bool plat_rwlock_trywrlock(PlatRwLock *rw) {
    return TryAcquireSRWLockExclusive((SRWLOCK *)rw->opaque) != 0;
}

void plat_rwlock_wrunlock(PlatRwLock *rw) {
    ReleaseSRWLockExclusive((SRWLOCK *)rw->opaque);
}

typedef struct WinThreadCtx {
    PlatThreadEntry entry;
    void *arg;
    void *ret;
    HANDLE handle;
} WinThreadCtx;

static DWORD WINAPI win_thread_trampoline(LPVOID param) {
    WinThreadCtx *ctx = (WinThreadCtx *)param;
    plat_init_guest_fpu();
    ctx->ret = ctx->entry(ctx->arg);
    return 0;
}

bool plat_thread_create(PlatThread *t, PlatThreadEntry entry, void *arg) {
    if (!t || !entry) return false;
    memset(t, 0, sizeof(*t));
    WinThreadCtx *ctx = (WinThreadCtx *)calloc(1, sizeof(WinThreadCtx));
    if (!ctx) return false;
    ctx->entry = entry;
    ctx->arg = arg;
    HANDLE h = CreateThread(NULL, 1024u * 1024u, win_thread_trampoline, ctx, 0, NULL);
    if (!h) {
        free(ctx);
        return false;
    }
    ctx->handle = h;
    t->opaque[0] = (uint64_t)(uintptr_t)ctx;
    return true;
}

bool plat_thread_join(PlatThread *t, void **out_ret) {
    if (!t || t->opaque[0] == 0) return false;
    WinThreadCtx *ctx = (WinThreadCtx *)(uintptr_t)t->opaque[0];
    DWORD wr = WaitForSingleObject(ctx->handle, INFINITE);
    if (wr != WAIT_OBJECT_0) return false;
    if (out_ret) *out_ret = ctx->ret;
    CloseHandle(ctx->handle);
    free(ctx);
    t->opaque[0] = 0;
    return true;
}

void plat_thread_detach(PlatThread *t) {
    if (!t || t->opaque[0] == 0) return;
    WinThreadCtx *ctx = (WinThreadCtx *)(uintptr_t)t->opaque[0];
    CloseHandle(ctx->handle);
    /* Detach transfers cleanup responsibility; only used for short-lived tests/daemons */
    t->opaque[0] = 0;
}

void plat_thread_yield(void) {
    SwitchToThread();
}

uint64_t plat_thread_current_id(void) {
    return (uint64_t)GetCurrentThreadId();
}

void plat_thread_set_name(const char *name) {
    if (!name) return;
    typedef HRESULT (WINAPI *SetThreadDescriptionFn)(HANDLE, PCWSTR);
    static SetThreadDescriptionFn fn = NULL;
    static int checked = 0;
    if (!checked) {
        checked = 1;
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) {
            fn = (SetThreadDescriptionFn)(void *)GetProcAddress(k32, "SetThreadDescription");
        }
    }
    if (fn) {
        wchar_t wname[128];
        int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 128);
        if (n > 0) fn(GetCurrentThread(), wname);
    }
}

static uint64_t filetime_to_ns(const FILETIME *ft) {
    ULARGE_INTEGER uli;
    uli.LowPart = ft->dwLowDateTime;
    uli.HighPart = ft->dwHighDateTime;
    return uli.QuadPart * 100ULL;
}

bool plat_thread_get_times_ns(void *os_handle, uint64_t *out_user_ns, uint64_t *out_kernel_ns) {
    HANDLE h = os_handle ? (HANDLE)os_handle : GetCurrentThread();
    FILETIME ft_create, ft_exit, ft_kernel, ft_user;
    if (!GetThreadTimes(h, &ft_create, &ft_exit, &ft_kernel, &ft_user)) {
        return false;
    }
    if (out_user_ns) *out_user_ns = filetime_to_ns(&ft_user);
    if (out_kernel_ns) *out_kernel_ns = filetime_to_ns(&ft_kernel);
    return true;
}

uint32_t plat_thread_get_cpu_index(void) {
    return (uint32_t)GetCurrentProcessorNumber();
}

uint64_t plat_thread_get_affinity_mask(void) {
    DWORD_PTR proc_mask = 0;
    DWORD_PTR sys_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask)) {
        return 0u;
    }
    return (uint64_t)proc_mask;
}

uint32_t plat_host_cpu_count(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n > 0) return (uint32_t)n;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (uint32_t)si.dwNumberOfProcessors : 1u;
}

#endif /* _WIN32 */
