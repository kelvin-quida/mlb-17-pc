#ifndef _WIN32

#define _GNU_SOURCE
#include "core/platform.h"
#include "core/orbis_error.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

static int prot_to_posix(uint32_t prot) {
    int out = PROT_NONE;
    if (prot & PLAT_PROT_READ) out |= PROT_READ;
    if (prot & PLAT_PROT_WRITE) out |= PROT_WRITE;
    if (prot & PLAT_PROT_EXEC) out |= PROT_EXEC;
    return out;
}

void *plat_vm_reserve(void *hint, size_t size) {
    if (size == 0) return NULL;
    void *p = mmap(hint, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

bool plat_vm_commit(void *addr, size_t size, uint32_t prot) {
    if (!addr || size == 0) return false;
    return mprotect(addr, size, prot_to_posix(prot)) == 0;
}

bool plat_vm_decommit(void *addr, size_t size) {
    if (!addr || size == 0) return false;
    (void)madvise(addr, size, MADV_DONTNEED);
    return mprotect(addr, size, PROT_NONE) == 0;
}

bool plat_vm_release(void *addr, size_t size) {
    if (!addr || size == 0) return false;
    return munmap(addr, size) == 0;
}

bool plat_vm_protect(void *addr, size_t size, uint32_t prot) {
    if (!addr || size == 0) return false;
    return mprotect(addr, size, prot_to_posix(prot)) == 0;
}

bool plat_vm_query(const void *addr, PlatVmRegionInfo *out_info) {
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));
    out_info->base = (uintptr_t)addr & ~(MLB17_HOST_PAGE_SIZE - 1u);
    out_info->size = MLB17_HOST_PAGE_SIZE;
    return true;
}

uint64_t plat_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void plat_sleep_ns(uint64_t ns) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ULL);
    ts.tv_nsec = (long)(ns % 1000000000ULL);
    nanosleep(&ts, NULL);
}

uint64_t plat_tsc_read(void) {
#if defined(__x86_64__)
    return (uint64_t)__rdtsc();
#else
    return plat_time_ns();
#endif
}

uint64_t plat_tsc_freq(void) {
    static uint64_t cached = 0;
    if (cached) return cached;
    uint64_t t0 = plat_time_ns();
    uint64_t c0 = plat_tsc_read();
    plat_sleep_ns(5000000ULL);
    uint64_t t1 = plat_time_ns();
    uint64_t c1 = plat_tsc_read();
    uint64_t dt = (t1 > t0) ? (t1 - t0) : 1;
    uint64_t dc = (c1 > c0) ? (c1 - c0) : 1;
    cached = (uint64_t)(((double)dc * 1e9) / (double)dt);
    return cached;
}

void plat_init_guest_fpu(void) {
#if defined(__x86_64__)
    _mm_setcsr(0x1F80u);
#endif
}

uint32_t plat_get_mxcsr(void) {
#if defined(__x86_64__)
    return (uint32_t)_mm_getcsr();
#else
    return 0x1F80u;
#endif
}

bool plat_mutex_init(PlatMutex *m) {
    if (!m) return false;
    return pthread_mutex_init((pthread_mutex_t *)m->opaque, NULL) == 0;
}

void plat_mutex_destroy(PlatMutex *m) {
    if (!m) return;
    pthread_mutex_destroy((pthread_mutex_t *)m->opaque);
}

void plat_mutex_lock(PlatMutex *m) {
    pthread_mutex_lock((pthread_mutex_t *)m->opaque);
}

bool plat_mutex_trylock(PlatMutex *m) {
    return pthread_mutex_trylock((pthread_mutex_t *)m->opaque) == 0;
}

void plat_mutex_unlock(PlatMutex *m) {
    pthread_mutex_unlock((pthread_mutex_t *)m->opaque);
}

bool plat_cond_init(PlatCond *c) {
    if (!c) return false;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    int r = pthread_cond_init((pthread_cond_t *)c->opaque, &attr);
    pthread_condattr_destroy(&attr);
    return r == 0;
}

void plat_cond_destroy(PlatCond *c) {
    if (!c) return;
    pthread_cond_destroy((pthread_cond_t *)c->opaque);
}

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    pthread_cond_wait((pthread_cond_t *)c->opaque, (pthread_mutex_t *)m->opaque);
}

bool plat_cond_timedwait_ns(PlatCond *c, PlatMutex *m, uint64_t timeout_ns) {
    if (timeout_ns == UINT64_MAX) {
        plat_cond_wait(c, m);
        return true;
    }
    uint64_t deadline = plat_time_ns() + timeout_ns;
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline / 1000000000ULL);
    ts.tv_nsec = (long)(deadline % 1000000000ULL);
    return pthread_cond_timedwait((pthread_cond_t *)c->opaque,
                                  (pthread_mutex_t *)m->opaque, &ts) == 0;
}

void plat_cond_signal(PlatCond *c) {
    pthread_cond_signal((pthread_cond_t *)c->opaque);
}

void plat_cond_broadcast(PlatCond *c) {
    pthread_cond_broadcast((pthread_cond_t *)c->opaque);
}

bool plat_rwlock_init(PlatRwLock *rw) {
    if (!rw) return false;
    return pthread_rwlock_init((pthread_rwlock_t *)rw->opaque, NULL) == 0;
}

void plat_rwlock_destroy(PlatRwLock *rw) {
    if (!rw) return;
    pthread_rwlock_destroy((pthread_rwlock_t *)rw->opaque);
}

void plat_rwlock_rdlock(PlatRwLock *rw) {
    pthread_rwlock_rdlock((pthread_rwlock_t *)rw->opaque);
}

bool plat_rwlock_tryrdlock(PlatRwLock *rw) {
    return pthread_rwlock_tryrdlock((pthread_rwlock_t *)rw->opaque) == 0;
}

void plat_rwlock_rdunlock(PlatRwLock *rw) {
    pthread_rwlock_unlock((pthread_rwlock_t *)rw->opaque);
}

void plat_rwlock_wrlock(PlatRwLock *rw) {
    pthread_rwlock_wrlock((pthread_rwlock_t *)rw->opaque);
}

bool plat_rwlock_trywrlock(PlatRwLock *rw) {
    return pthread_rwlock_trywrlock((pthread_rwlock_t *)rw->opaque) == 0;
}

void plat_rwlock_wrunlock(PlatRwLock *rw) {
    pthread_rwlock_unlock((pthread_rwlock_t *)rw->opaque);
}

bool plat_thread_create(PlatThread *t, PlatThreadEntry entry, void *arg) {
    if (!t || !entry) return false;
    memset(t, 0, sizeof(*t));
    pthread_t pt;
    if (pthread_create(&pt, NULL, entry, arg) != 0) return false;
    t->opaque[0] = (uint64_t)pt;
    return true;
}

bool plat_thread_join(PlatThread *t, void **out_ret) {
    if (!t || t->opaque[0] == 0) return false;
    int r = pthread_join((pthread_t)t->opaque[0], out_ret);
    t->opaque[0] = 0;
    return r == 0;
}

void plat_thread_detach(PlatThread *t) {
    if (!t || t->opaque[0] == 0) return;
    pthread_detach((pthread_t)t->opaque[0]);
    t->opaque[0] = 0;
}

void plat_thread_yield(void) {
    sched_yield();
}

uint64_t plat_thread_current_id(void) {
    return (uint64_t)(uintptr_t)pthread_self();
}

void plat_thread_set_name(const char *name) {
    if (name) pthread_setname_np(pthread_self(), name);
}

bool plat_thread_get_times_ns(void *os_handle, uint64_t *out_user_ns, uint64_t *out_kernel_ns) {
    if (os_handle != NULL) {
        return false;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return false;
    }
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    if (out_user_ns) *out_user_ns = ns;
    if (out_kernel_ns) *out_kernel_ns = 0u;
    return true;
}

uint32_t plat_thread_get_cpu_index(void) {
#if defined(__linux__)
    int cpu = sched_getcpu();
    return cpu >= 0 ? (uint32_t)cpu : 0u;
#else
    return 0u;
#endif
}

uint64_t plat_thread_get_affinity_mask(void) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (pthread_getaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
        return 0u;
    }
    uint64_t mask = 0u;
    for (int i = 0; i < 64; ++i) {
        if (CPU_ISSET(i, &set)) mask |= (1ULL << i);
    }
    return mask;
#else
    return 0u;
#endif
}

uint32_t plat_host_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1u;
}

#endif /* !_WIN32 */
