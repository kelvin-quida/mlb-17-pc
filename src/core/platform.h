#ifndef MLB17_PLATFORM_H
#define MLB17_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4 guest calling convention (x86-64 System V AMD64 ABI) */
#if defined(__x86_64__) || defined(_M_X64)
#  if defined(__clang__) || defined(__GNUC__)
#    define PS4_ABI __attribute__((sysv_abi))
#  else
#    define PS4_ABI
#  endif
#else
#  define PS4_ABI
#endif

#define MLB17_PS4_PAGE_SIZE  ((size_t)65536u)
#define MLB17_HOST_PAGE_SIZE ((size_t)4096u)

/* Memory protection bitmask (independent of OS constants) */
#define PLAT_PROT_NONE  0u
#define PLAT_PROT_READ  (1u << 0)
#define PLAT_PROT_WRITE (1u << 1)
#define PLAT_PROT_EXEC  (1u << 2)

typedef struct PlatVmRegionInfo {
    uintptr_t base;
    size_t size;
    uint32_t prot;
    bool committed;
    bool reserved;
} PlatVmRegionInfo;

/* Virtual memory primitives */
void *plat_vm_reserve(void *hint, size_t size);
bool plat_vm_commit(void *addr, size_t size, uint32_t prot);
bool plat_vm_decommit(void *addr, size_t size);
bool plat_vm_release(void *addr, size_t size);
bool plat_vm_protect(void *addr, size_t size, uint32_t prot);
bool plat_vm_query(const void *addr, PlatVmRegionInfo *out_info);

/* High-resolution monotonic clock & TSC */
uint64_t plat_time_ns(void);
void plat_sleep_ns(uint64_t ns);
uint64_t plat_tsc_read(void);
uint64_t plat_tsc_freq(void);

/* Guest FPU/MXCSR initialization (default PS4/x86-64 state: 0x1F80) */
void plat_init_guest_fpu(void);
uint32_t plat_get_mxcsr(void);

/* Native synchronization primitives */
typedef struct PlatMutex {
    uint64_t opaque[8];
} PlatMutex;

typedef struct PlatCond {
    uint64_t opaque[8];
} PlatCond;

typedef struct PlatRwLock {
    uint64_t opaque[8];
} PlatRwLock;

typedef struct PlatThread {
    uint64_t opaque[4];
} PlatThread;

typedef void *(*PlatThreadEntry)(void *arg);

bool plat_mutex_init(PlatMutex *m);
void plat_mutex_destroy(PlatMutex *m);
void plat_mutex_lock(PlatMutex *m);
bool plat_mutex_trylock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);

bool plat_cond_init(PlatCond *c);
void plat_cond_destroy(PlatCond *c);
void plat_cond_wait(PlatCond *c, PlatMutex *m);
/* Returns true if signaled, false on timeout */
bool plat_cond_timedwait_ns(PlatCond *c, PlatMutex *m, uint64_t timeout_ns);
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);

bool plat_rwlock_init(PlatRwLock *rw);
void plat_rwlock_destroy(PlatRwLock *rw);
void plat_rwlock_rdlock(PlatRwLock *rw);
bool plat_rwlock_tryrdlock(PlatRwLock *rw);
void plat_rwlock_rdunlock(PlatRwLock *rw);
void plat_rwlock_wrlock(PlatRwLock *rw);
bool plat_rwlock_trywrlock(PlatRwLock *rw);
void plat_rwlock_wrunlock(PlatRwLock *rw);

bool plat_thread_create(PlatThread *t, PlatThreadEntry entry, void *arg);
bool plat_thread_join(PlatThread *t, void **out_ret);
void plat_thread_detach(PlatThread *t);
void plat_thread_yield(void);
uint64_t plat_thread_current_id(void);
void plat_thread_set_name(const char *name);
bool plat_thread_get_times_ns(void *os_handle, uint64_t *out_user_ns, uint64_t *out_kernel_ns);
uint32_t plat_thread_get_cpu_index(void);
uint64_t plat_thread_get_affinity_mask(void);
uint32_t plat_host_cpu_count(void);

/* Host process environment helpers */
uint64_t plat_align_up(uint64_t value, uint64_t align);
uint64_t plat_align_down(uint64_t value, uint64_t align);
bool plat_is_aligned(uint64_t value, uint64_t align);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_PLATFORM_H */
