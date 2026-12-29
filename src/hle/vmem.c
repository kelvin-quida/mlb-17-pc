#include "hle/vmem.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/profiler.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

static uint32_t orbis_prot_to_plat(uint32_t p) {
    uint32_t out = PLAT_PROT_NONE;
    if (p & (ORBIS_PROT_CPU_READ | ORBIS_PROT_GPU_READ |
             ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) {
        out |= PLAT_PROT_READ;
    }
    if (p & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) out |= PLAT_PROT_WRITE;
    if (p & ORBIS_PROT_CPU_EXEC) out |= PLAT_PROT_EXEC;
    return out;
}

/* Per-4 KiB page shadow flags (4 bits per page, 8 pages per uint32_t). */
#define VMEM_PF_COMMITTED     (1u << 0)
#define VMEM_PF_GPU_NO_WRITE  (1u << 1)
#define VMEM_PF_GPU_NO_READ   (1u << 2)
#define VMEM_PF_ALL_MASK      (VMEM_PF_COMMITTED | VMEM_PF_GPU_NO_WRITE | VMEM_PF_GPU_NO_READ)
#define VMEM_PROT_STRIPE_SHIFT 24u /* 16 MiB per SRWLOCK stripe */

static inline uint32_t vmem_page_flags_load(const VmemManager *vm, uint64_t addr) {
    if (!vm || !vm->page_flags) return 0u;
    uint64_t base = (uint64_t)(uintptr_t)vm->arena_base;
    if (addr < base) return 0u;
    uint64_t off = addr - base;
    size_t page = (size_t)(off >> 12);
    if (page >= vm->page_flags_count) return 0u;
    uint32_t word = atomic_load_explicit(&vm->page_flags[page >> 3], memory_order_acquire);
    return (word >> ((page & 7u) * 4u)) & 0xFu;
}

static void vmem_page_flags_update_range(VmemManager *vm, uint64_t start, uint64_t end,
                                         uint32_t set_bits, uint32_t clear_bits) {
    if (!vm || !vm->page_flags || end <= start || (!set_bits && !clear_bits)) return;
    uint64_t base = (uint64_t)(uintptr_t)vm->arena_base;
    uint64_t limit = base + (uint64_t)vm->arena_size;
    if (start < base) start = base;
    if (end > limit) end = limit;
    if (end <= start) return;

    uint64_t aligned_start = start & ~4095ULL;
    uint64_t aligned_end = (end + 4095ULL) & ~4095ULL;
    if (aligned_end < end || aligned_end > limit) aligned_end = limit;
    size_t p = (size_t)((aligned_start - base) >> 12);
    size_t p_end = (size_t)((aligned_end - base) >> 12);
    if (p_end > vm->page_flags_count) p_end = vm->page_flags_count;

    set_bits &= 0xFu;
    clear_bits &= 0xFu;
    while (p < p_end) {
        size_t w = p >> 3;
        size_t lo = p & 7u;
        size_t rem = p_end - p;
        size_t cnt = (rem < (8u - lo)) ? rem : (8u - lo);
        uint32_t set_mask = 0u;
        uint32_t clr_mask = 0u;
        for (size_t k = 0; k < cnt; ++k) {
            uint32_t sh = (uint32_t)((lo + k) * 4u);
            set_mask |= set_bits << sh;
            clr_mask |= clear_bits << sh;
        }
        if (set_mask && !clr_mask) {
            atomic_fetch_or_explicit(&vm->page_flags[w], set_mask, memory_order_release);
        } else if (!set_mask && clr_mask) {
            atomic_fetch_and_explicit(&vm->page_flags[w], ~clr_mask, memory_order_release);
        } else if (set_mask && clr_mask) {
            uint32_t old = atomic_load_explicit(&vm->page_flags[w], memory_order_relaxed);
            for (;;) {
                uint32_t nxt = (old & ~clr_mask) | set_mask;
                if (atomic_compare_exchange_weak_explicit(&vm->page_flags[w], &old, nxt,
                                                          memory_order_release,
                                                          memory_order_relaxed)) {
                    break;
                }
            }
        }
        p += cnt;
    }
}

#ifdef _WIN32
static inline bool vmem_prot_stripe_range(const VmemManager *vm, uint64_t start, uint64_t end,
                                          size_t *out_first, size_t *out_last) {
    if (!vm || !vm->page_prot_locks || vm->page_prot_lock_count == 0u || end <= start) {
        return false;
    }
    uint64_t base = (uint64_t)(uintptr_t)vm->arena_base;
    uint64_t limit = base + (uint64_t)vm->arena_size;
    if (start < base) start = base;
    if (end > limit) end = limit;
    if (end <= start) return false;
    size_t first = (size_t)((start - base) >> VMEM_PROT_STRIPE_SHIFT);
    size_t last = (size_t)(((end - 1u) - base) >> VMEM_PROT_STRIPE_SHIFT);
    if (last >= vm->page_prot_lock_count) last = vm->page_prot_lock_count - 1u;
    if (first > last) return false;
    *out_first = first;
    *out_last = last;
    return true;
}

static inline void vmem_prot_lock_exclusive(VmemManager *vm, size_t first, size_t last) {
    SRWLOCK *locks = (SRWLOCK *)vm->page_prot_locks;
    for (size_t i = first; i <= last; ++i) {
        AcquireSRWLockExclusive(&locks[i]);
    }
}

static inline void vmem_prot_unlock_exclusive(VmemManager *vm, size_t first, size_t last) {
    SRWLOCK *locks = (SRWLOCK *)vm->page_prot_locks;
    for (size_t i = last + 1u; i > first; --i) {
        ReleaseSRWLockExclusive(&locks[i - 1u]);
    }
}

static inline void vmem_prot_lock_shared(VmemManager *vm, size_t first, size_t last) {
    SRWLOCK *locks = (SRWLOCK *)vm->page_prot_locks;
    for (size_t i = first; i <= last; ++i) {
        AcquireSRWLockShared(&locks[i]);
    }
}

static inline void vmem_prot_unlock_shared(VmemManager *vm, size_t first, size_t last) {
    SRWLOCK *locks = (SRWLOCK *)vm->page_prot_locks;
    for (size_t i = last + 1u; i > first; --i) {
        ReleaseSRWLockShared(&locks[i - 1u]);
    }
}
#endif

static _Atomic uint64_t g_vmem_lock_owner_tid = 0u;
static _Atomic bool g_vmem_lock_contended = false;

static void lock_vm(VmemManager *vm) {
    uint64_t tid = plat_thread_current_id();
    if (plat_mutex_trylock(&vm->lock)) {
        atomic_store_explicit(&g_vmem_lock_owner_tid, tid, memory_order_release);
        PROF_ADD_MUTEX(false, 0);
        return;
    }
    uint64_t t0 = PROF_TIME_NOW();
    uint64_t dt0 = diag_is_enabled() ? plat_time_ns() : 0u;
    (void)t0;
    if (dt0 != 0u) {
        atomic_store_explicit(&g_vmem_lock_contended, true, memory_order_release);
        uint64_t owner = atomic_load_explicit(&g_vmem_lock_owner_tid, memory_order_acquire);
        if (owner != 0u) {
            diag_sync_set_owner_hint((uint64_t)(uintptr_t)&vm->lock, DIAG_SYNC_MUTEX, owner);
        }
        diag_sync_acquire_begin((uint64_t)(uintptr_t)&vm->lock, DIAG_SYNC_MUTEX, "vmem->lock");
    }
    plat_mutex_lock(&vm->lock);
    atomic_store_explicit(&g_vmem_lock_owner_tid, tid, memory_order_release);
    PROF_ADD_MUTEX(true, PROF_TIME_NOW() - t0);
    if (dt0 != 0u) {
        atomic_store_explicit(&g_vmem_lock_contended, true, memory_order_release);
        diag_sync_acquire_end((uint64_t)(uintptr_t)&vm->lock, DIAG_SYNC_MUTEX, true, false,
                              plat_time_ns() - dt0);
    }
}

static void unlock_vm(VmemManager *vm) {
    atomic_store_explicit(&g_vmem_lock_owner_tid, 0u, memory_order_release);
    if (atomic_exchange_explicit(&g_vmem_lock_contended, false, memory_order_acq_rel)) {
        diag_sync_release((uint64_t)(uintptr_t)&vm->lock, DIAG_SYNC_MUTEX);
    }
    plat_mutex_unlock(&vm->lock);
}

typedef struct VmemTlsCacheEntry {
    const VmemManager *vm;
    uint64_t gen;
    uint64_t start;
    uint64_t end;
    uint32_t prot;
} VmemTlsCacheEntry;

static _Thread_local VmemTlsCacheEntry tl_vmem_cache[8];
static _Thread_local uint32_t tl_vmem_cache_next = 0;

static bool vmem_lookup_mapping_tls(VmemManager *vm, uint64_t addr,
                                    uint64_t *out_start, uint64_t *out_end,
                                    uint32_t *out_prot) {
    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 8u; ++i) {
        const VmemTlsCacheEntry *e = &tl_vmem_cache[i];
        if (e->vm == vm && e->gen == gen && addr >= e->start && addr < e->end) {
            *out_start = e->start;
            *out_end = e->end;
            *out_prot = e->prot;
            return true;
        }
    }

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= addr) lo = mid + 1u;
        else hi = mid;
    }
    if (lo >= vm->mapping_count || vm->mappings[lo].start > addr) {
        unlock_vm(vm);
        return false;
    }
    const VmemMapping *m = &vm->mappings[lo];
    uint64_t mstart = m->start;
    uint64_t mend = m->end;
    uint32_t mprot = m->prot;
    uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
    uint32_t slot = tl_vmem_cache_next & 7u;
    tl_vmem_cache_next++;
    tl_vmem_cache[slot].vm = vm;
    tl_vmem_cache[slot].gen = cur_gen;
    tl_vmem_cache[slot].start = mstart;
    tl_vmem_cache[slot].end = mend;
    tl_vmem_cache[slot].prot = mprot;
    unlock_vm(vm);

    *out_start = mstart;
    *out_end = mend;
    *out_prot = mprot;
    return true;
}

int32_t hle_vmem_init(VmemManager *vm, size_t arena_size, uint64_t direct_total) {
    if (!vm || arena_size < MLB17_PS4_PAGE_SIZE) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(vm, 0, sizeof(*vm));
    arena_size = (size_t)plat_align_up((uint64_t)arena_size, MLB17_PS4_PAGE_SIZE);
    direct_total = plat_align_up(direct_total, MLB17_PS4_PAGE_SIZE);

    if (!plat_mutex_init(&vm->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;
    diag_sync_register((uint64_t)(uintptr_t)&vm->lock, DIAG_SYNC_MUTEX, "vmem->lock");

    /* PS4 / AMD Liverpool GPU virtual addresses (EOP/EOS fences, V#/T#, shader bases)
     * are strictly 40-bit (< 1 TiB). Probe fixed hints below 0x100_0000_0000 first. */
    const uint64_t gpu_va_limit = 0x0000010000000000ULL;
    for (uint64_t hint = 0x0000001000000000ULL;
         hint + (uint64_t)arena_size <= gpu_va_limit;
         hint += 0x0000000040000000ULL) {
        vm->arena_base = (uint8_t *)plat_vm_reserve((void *)(uintptr_t)hint, arena_size);
        if (vm->arena_base) break;
    }
    if (!vm->arena_base) {
        vm->arena_base = (uint8_t *)plat_vm_reserve(NULL, arena_size);
    }
    if (!vm->arena_base) {
        plat_mutex_destroy(&vm->lock);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    vm->arena_size = arena_size;
    vm->direct_total = direct_total;

    vm->direct_cap = 64;
    vm->direct_allocs = (VmemDirectAlloc *)calloc(vm->direct_cap, sizeof(VmemDirectAlloc));
    vm->mapping_cap = 128;
    vm->mappings = (VmemMapping *)calloc(vm->mapping_cap, sizeof(VmemMapping));
    size_t page_count = arena_size >> 12;
    size_t flag_words = (page_count + 7u) / 8u;
    vm->page_flags = (_Atomic uint32_t *)calloc(flag_words ? flag_words : 1u, sizeof(_Atomic uint32_t));
    vm->page_flags_count = page_count;
#ifdef _WIN32
    size_t stripe_count = (arena_size + (1ULL << VMEM_PROT_STRIPE_SHIFT) - 1ULL) >> VMEM_PROT_STRIPE_SHIFT;
    if (stripe_count == 0u) stripe_count = 1u;
    SRWLOCK *prot_locks = (SRWLOCK *)calloc(stripe_count, sizeof(SRWLOCK));
    if (prot_locks) {
        for (size_t i = 0; i < stripe_count; ++i) {
            InitializeSRWLock(&prot_locks[i]);
        }
    }
    vm->page_prot_locks = prot_locks;
    vm->page_prot_lock_count = stripe_count;
#endif
    if (!vm->direct_allocs || !vm->mappings || !vm->page_flags
#ifdef _WIN32
        || !vm->page_prot_locks
#endif
        ) {
        free(vm->direct_allocs);
        free(vm->mappings);
        free(vm->page_flags);
        free(vm->page_prot_locks);
        (void)plat_vm_release(vm->arena_base, vm->arena_size);
        plat_mutex_destroy(&vm->lock);
        memset(vm, 0, sizeof(*vm));
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    atomic_init(&vm->demand_faults, 0);
    atomic_init(&vm->demand_committed_bytes, 0);
    atomic_init(&vm->mapping_gen, 1);
    atomic_init(&vm->prof_is_mapped_tls_hits, 0);
    atomic_init(&vm->prof_is_mapped_lock_misses, 0);
    atomic_init(&vm->prof_clamp_tls_hits, 0);
    atomic_init(&vm->prof_clamp_lock_misses, 0);
    atomic_init(&vm->prof_region_tls_hits, 0);
    atomic_init(&vm->prof_region_lock_misses, 0);
    atomic_init(&vm->prof_gpu_protect_fast_hits, 0);
    atomic_init(&vm->prof_write_backing_vprot_toggles, 0);
    atomic_init(&vm->prof_write_backing_noop_skips, 0);
    atomic_init(&vm->prof_write_backing_fast_hits, 0);
    atomic_init(&vm->prof_fault_gpu_wp_fast_skips, 0);
    atomic_init(&vm->prof_gpu_protect_vquery_calls, 0);
    atomic_init(&vm->prof_gpu_protect_vprot_calls, 0);
    atomic_init(&vm->prof_gpu_protect_demand_commits, 0);
    vm->demand_paging = false;
    vm->initialized = true;
    return ORBIS_OK;
}

void hle_vmem_set_demand_paging(VmemManager *vm, bool enabled) {
    if (!vm || !vm->initialized) return;
    lock_vm(vm);
    vm->demand_paging = enabled;
    unlock_vm(vm);
}

static _Thread_local uintptr_t tl_vmem_race_page = 0;
static _Thread_local uint32_t tl_vmem_race_streak = 0;

bool hle_vmem_handle_page_fault(VmemManager *vm, uintptr_t fault_addr, bool is_write) {
    if (!vm || !vm->initialized || !vm->demand_paging) return false;
    uintptr_t base = (uintptr_t)vm->arena_base;
    if (fault_addr < base || fault_addr >= base + vm->arena_size) return false;

    /* Lock-free/syscall-free fast skip for GPU write-watch or readback faults recorded in
     * page_flags (avoids VirtualQuery / NtQueryVirtualMemory in the VEH hot path). */
    uint32_t pf = vmem_page_flags_load(vm, (uint64_t)fault_addr);
    if ((pf & VMEM_PF_COMMITTED) != 0u &&
        ((is_write && (pf & VMEM_PF_GPU_NO_WRITE) != 0u) ||
         (!is_write && (pf & VMEM_PF_GPU_NO_READ) != 0u))) {
        if (diag_is_enabled()) {
            atomic_fetch_add_explicit(&vm->prof_fault_gpu_wp_fast_skips, 1u, memory_order_relaxed);
        }
        return false;
    }

    /* Query OS page state BEFORE taking vmem->lock so GPU write-watch faults on
     * committed read-only pages return false completely lock-free. */
    PlatVmRegionInfo vi;
    if (!plat_vm_query((const void *)fault_addr, &vi)) {
        return false;
    }

    if (vi.committed) {
        bool perm_ok = is_write ? ((vi.prot & PLAT_PROT_WRITE) != 0)
                                : ((vi.prot & PLAT_PROT_READ) != 0);
        if (!perm_ok) {
            return false;
        }
        uint64_t mstart = 0, mend = 0;
        uint32_t mprot = 0;
        if (!vmem_lookup_mapping_tls(vm, (uint64_t)fault_addr, &mstart, &mend, &mprot)) {
            return false;
        }
        if (is_write) {
            if ((mprot & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) == 0) {
                return false;
            }
        } else {
            if ((mprot & (ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE |
                          ORBIS_PROT_GPU_READ | ORBIS_PROT_GPU_WRITE)) == 0) {
                return false;
            }
        }
        /* Concurrent demand-commit race: another thread committed this page after
         * our CPU raised the fault. Retry instruction with a loop guard. */
        uintptr_t page = fault_addr & ~(uintptr_t)(MLB17_HOST_PAGE_SIZE - 1u);
        if (page == tl_vmem_race_page) {
            if (++tl_vmem_race_streak > 8u) {
                return false;
            }
        } else {
            tl_vmem_race_page = page;
            tl_vmem_race_streak = 1u;
        }
        return true;
    }
    if (!vi.reserved) {
        return false;
    }

    uint64_t mstart = 0, mend = 0;
    uint32_t mprot = 0;
    if (!vmem_lookup_mapping_tls(vm, (uint64_t)fault_addr, &mstart, &mend, &mprot)) {
        return false;
    }
    if (is_write) {
        if ((mprot & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) == 0) {
            return false;
        }
    } else {
        if ((mprot & (ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE |
                      ORBIS_PROT_GPU_READ | ORBIS_PROT_GPU_WRITE)) == 0) {
            return false;
        }
    }

    uint64_t chunk_start = plat_align_down((uint64_t)fault_addr, MLB17_PS4_PAGE_SIZE);
    if (chunk_start < mstart) chunk_start = mstart;
    uint64_t chunk_end = chunk_start + MLB17_PS4_PAGE_SIZE;
    if (chunk_end > mend) chunk_end = mend;
    size_t chunk_sz = (size_t)(chunk_end - chunk_start);

    /* Commit outside vmem->lock so VirtualAlloc stalls never block other threads. */
    if (!plat_vm_commit((void *)(uintptr_t)chunk_start, chunk_sz, orbis_prot_to_plat(mprot))) {
        LOG_ERROR_MSG(LOG_CAT_VMEM,
                      "Demand commit failed at 0x%llx (size=0x%zx)",
                      (unsigned long long)chunk_start, chunk_sz);
        return false;
    }
    vmem_page_flags_update_range(vm, chunk_start, chunk_start + chunk_sz, VMEM_PF_COMMITTED, 0u);

    tl_vmem_race_page = 0;
    tl_vmem_race_streak = 0;
    atomic_fetch_add_explicit(&vm->demand_faults, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&vm->demand_committed_bytes, (uint64_t)chunk_sz, memory_order_relaxed);
    return true;
}

void hle_vmem_destroy(VmemManager *vm) {
    if (!vm || !vm->initialized) return;
    lock_vm(vm);
    atomic_fetch_add_explicit(&vm->mapping_gen, 1, memory_order_release);
    free(vm->direct_allocs);
    free(vm->mappings);
    free(vm->page_flags);
    free(vm->page_prot_locks);
    uint8_t *base = vm->arena_base;
    size_t sz = vm->arena_size;
    unlock_vm(vm);
    (void)plat_vm_release(base, sz);
    plat_mutex_destroy(&vm->lock);
    memset(vm, 0, sizeof(*vm));
}

static int cmp_direct_off(const void *a, const void *b) {
    uint64_t oa = ((const VmemDirectAlloc *)a)->offset;
    uint64_t ob = ((const VmemDirectAlloc *)b)->offset;
    return (oa > ob) - (oa < ob);
}

/* O(N) sweep over sorted mappings to find aligned free virtual range */
static bool find_free_va_locked(const VmemManager *vm, uint64_t len, uint64_t align, uint64_t *out_addr) {
    uint64_t base = (uint64_t)(uintptr_t)vm->arena_base;
    uint64_t limit = base + (uint64_t)vm->arena_size;
    uint64_t cursor = plat_align_up(base, align);

    for (size_t i = 0; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (cursor + len <= m->start) {
            *out_addr = cursor;
            return true;
        }
        if (m->end > cursor) {
            cursor = plat_align_up(m->end, align);
        }
        if (cursor > limit || len > limit - cursor) return false;
    }
    if (cursor <= limit && len <= limit - cursor) {
        *out_addr = cursor;
        return true;
    }
    return false;
}

static bool has_va_overlap_locked(const VmemManager *vm, uint64_t start, uint64_t end) {
    for (size_t i = 0; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (end <= m->start) break;
        if (start < m->end && end > m->start) return true;
    }
    return false;
}

static bool insert_mapping_sorted_locked(VmemManager *vm, const VmemMapping *nm) {
    if (vm->mapping_count == vm->mapping_cap) {
        size_t ncap = vm->mapping_cap * 2;
        VmemMapping *grown = (VmemMapping *)realloc(vm->mappings, ncap * sizeof(VmemMapping));
        if (!grown) return false;
        vm->mappings = grown;
        vm->mapping_cap = ncap;
    }
    size_t pos = vm->mapping_count;
    while (pos > 0 && vm->mappings[pos - 1].start > nm->start) {
        vm->mappings[pos] = vm->mappings[pos - 1];
        pos--;
    }
    vm->mappings[pos] = *nm;
    vm->mapping_count++;
    atomic_fetch_add_explicit(&vm->mapping_gen, 1, memory_order_release);
    return true;
}

int32_t hle_allocate_direct_memory(VmemManager *vm,
                                   uint64_t search_start,
                                   uint64_t search_end,
                                   uint64_t len,
                                   uint64_t alignment,
                                   int32_t memory_type,
                                   uint64_t *out_offset) {
    if (!vm || !vm->initialized || !out_offset || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!plat_is_aligned(len, MLB17_PS4_PAGE_SIZE)) return ORBIS_KERNEL_ERROR_EINVAL;
    if (alignment == 0) alignment = MLB17_PS4_PAGE_SIZE;
    if (!plat_is_aligned(alignment, MLB17_PS4_PAGE_SIZE)) return ORBIS_KERNEL_ERROR_EINVAL;
    if (search_end == 0 || search_end > vm->direct_total) search_end = vm->direct_total;
    if (search_start >= search_end) return ORBIS_KERNEL_ERROR_EINVAL;

    lock_vm(vm);
    /* Collect active direct blocks sorted by offset for O(N) sweep */
    uint64_t cursor = plat_align_up(search_start, alignment);
    bool found = false;

    if (vm->direct_count > 1) {
        qsort(vm->direct_allocs, vm->direct_count, sizeof(VmemDirectAlloc), cmp_direct_off);
    }

    for (size_t i = 0; i < vm->direct_count; ++i) {
        const VmemDirectAlloc *a = &vm->direct_allocs[i];
        if (!a->in_use) continue;
        if (cursor + len <= a->offset) {
            if (cursor + len <= search_end) found = true;
            break;
        }
        if (a->offset + a->size > cursor) {
            cursor = plat_align_up(a->offset + a->size, alignment);
        }
    }
    if (!found && cursor <= search_end && len <= search_end - cursor) {
        found = true;
    }

    if (!found) {
        unlock_vm(vm);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }

    if (vm->direct_count == vm->direct_cap) {
        size_t ncap = vm->direct_cap * 2;
        VmemDirectAlloc *grown = (VmemDirectAlloc *)realloc(vm->direct_allocs, ncap * sizeof(VmemDirectAlloc));
        if (!grown) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_ENOMEM;
        }
        vm->direct_allocs = grown;
        vm->direct_cap = ncap;
    }

    VmemDirectAlloc *slot = &vm->direct_allocs[vm->direct_count++];
    slot->offset = cursor;
    slot->size = len;
    slot->memory_type = memory_type;
    slot->in_use = true;
    *out_offset = cursor;
    PROF_ADD_MEM_ALLOC(len);
    diag_mem_record_vmem(DIAG_VMEM_DIRECT_ALLOC, len);
    unlock_vm(vm);
    return ORBIS_OK;
}

int32_t hle_release_direct_memory(VmemManager *vm, uint64_t offset, uint64_t len) {
    if (!vm || !vm->initialized || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    lock_vm(vm);
    for (size_t i = 0; i < vm->direct_count; ++i) {
        if (vm->direct_allocs[i].in_use &&
            vm->direct_allocs[i].offset == offset &&
            vm->direct_allocs[i].size == len) {
            vm->direct_allocs[i] = vm->direct_allocs[vm->direct_count - 1];
            vm->direct_count--;
            diag_mem_record_vmem(DIAG_VMEM_DIRECT_RELEASE, len);
            unlock_vm(vm);
            return ORBIS_OK;
        }
    }
    unlock_vm(vm);
    return ORBIS_KERNEL_ERROR_EINVAL;
}

static int32_t map_region_internal(VmemManager *vm,
                                   void **addr,
                                   uint64_t len,
                                   uint32_t prot,
                                   uint64_t direct_offset,
                                   uint64_t alignment,
                                   VmemRegionKind kind,
                                   const char *name) {
    if (!vm || !vm->initialized || !addr || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!plat_is_aligned(len, MLB17_PS4_PAGE_SIZE)) return ORBIS_KERNEL_ERROR_EINVAL;
    if (alignment == 0) alignment = MLB17_PS4_PAGE_SIZE;
    if (!plat_is_aligned(alignment, MLB17_PS4_PAGE_SIZE)) return ORBIS_KERNEL_ERROR_EINVAL;

    lock_vm(vm);
    uint64_t base = (uint64_t)(uintptr_t)vm->arena_base;
    uint64_t limit = base + (uint64_t)vm->arena_size;
    uint64_t target = (uint64_t)(uintptr_t)(*addr);

    if (target == 0) {
        if (!find_free_va_locked(vm, len, alignment, &target)) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_ENOMEM;
        }
    } else {
        if (!plat_is_aligned(target, MLB17_PS4_PAGE_SIZE) ||
            target < base || target > limit || len > limit - target) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        if (has_va_overlap_locked(vm, target, target + len)) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_EEXIST;
        }
    }

    if (!vm->demand_paging) {
        if (!plat_vm_commit((void *)(uintptr_t)target, (size_t)len, orbis_prot_to_plat(prot))) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_ENOMEM;
        }
        vmem_page_flags_update_range(vm, target, target + len, VMEM_PF_COMMITTED, VMEM_PF_GPU_NO_WRITE | VMEM_PF_GPU_NO_READ);
    }

    VmemMapping nm;
    memset(&nm, 0, sizeof(nm));
    nm.start = target;
    nm.end = target + len;
    nm.direct_offset = direct_offset;
    nm.prot = prot;
    nm.kind = kind;
    if (name) strncpy(nm.name, name, sizeof(nm.name) - 1);

    if (!insert_mapping_sorted_locked(vm, &nm)) {
        if (!vm->demand_paging) {
            (void)plat_vm_decommit((void *)(uintptr_t)target, (size_t)len);
            vmem_page_flags_update_range(vm, target, target + len, 0u, VMEM_PF_ALL_MASK);
        }
        unlock_vm(vm);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }

    *addr = (void *)(uintptr_t)target;
    VmemGpuRangeFn on_map = vm->gpu_on_map;
    void *hook_udata = vm->gpu_hook_udata;
    PROF_ADD_MEM_ALLOC(len);
    if (kind == VMEM_KIND_FLEXIBLE) diag_mem_record_vmem(DIAG_VMEM_FLEX_MAP, len);
    else if (kind == VMEM_KIND_POOL) diag_mem_record_vmem(DIAG_VMEM_POOL_COMMIT, len);
    unlock_vm(vm);
    if (on_map) on_map((uintptr_t)target, len, hook_udata);
    return ORBIS_OK;
}

int32_t hle_map_direct_memory(VmemManager *vm, void **addr, uint64_t len, uint32_t prot,
                              uint64_t direct_offset, uint64_t alignment, const char *name) {
    return map_region_internal(vm, addr, len, prot, direct_offset, alignment, VMEM_KIND_DIRECT, name);
}

int32_t hle_map_flexible_memory(VmemManager *vm, void **addr, uint64_t len, uint32_t prot,
                                const char *name) {
    return map_region_internal(vm, addr, len, prot, 0, MLB17_PS4_PAGE_SIZE, VMEM_KIND_FLEXIBLE, name);
}

int32_t hle_munmap(VmemManager *vm, void *addr, uint64_t len) {
    if (!vm || !vm->initialized || !addr || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t start = (uint64_t)(uintptr_t)addr;
    uint64_t end = start + len;
    if (end < start) return ORBIS_KERNEL_ERROR_EINVAL;

    lock_vm(vm);
    bool any = false;
    size_t i = 0;
    while (i < vm->mapping_count) {
        VmemMapping m = vm->mappings[i];
        if (m.end <= start) {
            i++;
            continue;
        }
        if (m.start >= end) break;
        any = true;

        bool is_pool = (m.kind == VMEM_KIND_POOL);
        if (m.start >= start && m.end <= end) {
            uint64_t seg_len = m.end - m.start;
#ifdef _WIN32
            size_t s0 = 0, s1 = 0;
            bool locked = vmem_prot_stripe_range(vm, m.start, m.end, &s0, &s1);
            if (locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
            (void)plat_vm_decommit((void *)(uintptr_t)m.start, (size_t)seg_len);
            vmem_page_flags_update_range(vm, m.start, m.end, 0u, VMEM_PF_ALL_MASK);
#ifdef _WIN32
            if (locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (is_pool) {
                vm->pool_committed = (vm->pool_committed >= seg_len) ? (vm->pool_committed - seg_len) : 0;
            }
            for (size_t j = i; j + 1 < vm->mapping_count; ++j) {
                vm->mappings[j] = vm->mappings[j + 1];
            }
            vm->mapping_count--;
            continue;
        }
        if (m.start < start && m.end > end) {
            uint64_t seg_len = end - start;
#ifdef _WIN32
            size_t s0 = 0, s1 = 0;
            bool locked = vmem_prot_stripe_range(vm, start, end, &s0, &s1);
            if (locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
            (void)plat_vm_decommit((void *)(uintptr_t)start, (size_t)seg_len);
            vmem_page_flags_update_range(vm, start, end, 0u, VMEM_PF_ALL_MASK);
#ifdef _WIN32
            if (locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (is_pool) {
                vm->pool_committed = (vm->pool_committed >= seg_len) ? (vm->pool_committed - seg_len) : 0;
            }
            vm->mappings[i].end = start;
            VmemMapping suf = m;
            suf.start = end;
            if (m.kind == VMEM_KIND_DIRECT) {
                suf.direct_offset = m.direct_offset + (end - m.start);
            }
            if (!insert_mapping_sorted_locked(vm, &suf)) {
                unlock_vm(vm);
                return ORBIS_KERNEL_ERROR_ENOMEM;
            }
            break;
        }
        if (m.start < start && m.end > start && m.end <= end) {
            uint64_t seg_len = m.end - start;
#ifdef _WIN32
            size_t s0 = 0, s1 = 0;
            bool locked = vmem_prot_stripe_range(vm, start, m.end, &s0, &s1);
            if (locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
            (void)plat_vm_decommit((void *)(uintptr_t)start, (size_t)seg_len);
            vmem_page_flags_update_range(vm, start, m.end, 0u, VMEM_PF_ALL_MASK);
#ifdef _WIN32
            if (locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (is_pool) {
                vm->pool_committed = (vm->pool_committed >= seg_len) ? (vm->pool_committed - seg_len) : 0;
            }
            vm->mappings[i].end = start;
            i++;
            continue;
        }
        /* Head overlap: m.start >= start && m.start < end && m.end > end */
        {
            uint64_t seg_len = end - m.start;
#ifdef _WIN32
            size_t s0 = 0, s1 = 0;
            bool locked = vmem_prot_stripe_range(vm, m.start, end, &s0, &s1);
            if (locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
            (void)plat_vm_decommit((void *)(uintptr_t)m.start, (size_t)seg_len);
            vmem_page_flags_update_range(vm, m.start, end, 0u, VMEM_PF_ALL_MASK);
#ifdef _WIN32
            if (locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (is_pool) {
                vm->pool_committed = (vm->pool_committed >= seg_len) ? (vm->pool_committed - seg_len) : 0;
            }
            vm->mappings[i].start = end;
            if (m.kind == VMEM_KIND_DIRECT) {
                vm->mappings[i].direct_offset = m.direct_offset + (end - m.start);
            }
            break;
        }
    }
    if (any) {
        atomic_fetch_add_explicit(&vm->mapping_gen, 1, memory_order_release);
    }
    VmemGpuRangeFn on_unmap = any ? vm->gpu_on_unmap : NULL;
    void *hook_udata = vm->gpu_hook_udata;
    unlock_vm(vm);
    if (any) {
        diag_mem_record_vmem(DIAG_VMEM_UNMAP, len);
        if (on_unmap) on_unmap((uintptr_t)start, len, hook_udata);
    }
    return any ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

int32_t hle_mprotect(VmemManager *vm, const void *addr, uint64_t len, uint32_t prot) {
    if (!vm || !vm->initialized || !addr || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!plat_is_aligned((uint64_t)(uintptr_t)addr, MLB17_PS4_PAGE_SIZE) ||
        !plat_is_aligned(len, MLB17_PS4_PAGE_SIZE)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    uint64_t start = (uint64_t)(uintptr_t)addr;
    uint64_t end = start + len;
    if (end < start) return ORBIS_KERNEL_ERROR_EINVAL;

    lock_vm(vm);
    /* Verify [start, end) is completely covered by contiguous mappings. */
    uint64_t check_cur = start;
    for (size_t i = 0; i < vm->mapping_count && check_cur < end; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->end <= check_cur) continue;
        if (m->start > check_cur) break;
        check_cur = m->end;
    }
    if (check_cur < end) {
        unlock_vm(vm);
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    uint32_t new_prot = orbis_prot_to_plat(prot);
    uint64_t cur_pos = start;
    while (cur_pos < end) {
        size_t hit_idx = vm->mapping_count;
        for (size_t i = 0; i < vm->mapping_count; ++i) {
            if (vm->mappings[i].start <= cur_pos && vm->mappings[i].end > cur_pos) {
                hit_idx = i;
                break;
            }
        }
        if (hit_idx == vm->mapping_count) {
            unlock_vm(vm);
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        VmemMapping m = vm->mappings[hit_idx];
        uint64_t ov_start = cur_pos;
        uint64_t ov_end = (end < m.end) ? end : m.end;

#ifdef _WIN32
        size_t s0 = 0, s1 = 0;
        bool prot_locked = vmem_prot_stripe_range(vm, ov_start, ov_end, &s0, &s1);
        if (prot_locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
        if (!vm->demand_paging) {
            if (!plat_vm_protect((void *)(uintptr_t)ov_start, (size_t)(ov_end - ov_start), new_prot)) {
#ifdef _WIN32
                if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
                unlock_vm(vm);
                return ORBIS_KERNEL_ERROR_EACCES;
            }
            vmem_page_flags_update_range(vm, ov_start, ov_end, 0u,
                                         VMEM_PF_GPU_NO_WRITE | VMEM_PF_GPU_NO_READ);
        } else {
            uint64_t cur = ov_start;
            while (cur < ov_end) {
                PlatVmRegionInfo vi;
                if (!plat_vm_query((const void *)(uintptr_t)cur, &vi) || vi.size == 0) {
#ifdef _WIN32
                    if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
                    unlock_vm(vm);
                    return ORBIS_KERNEL_ERROR_EACCES;
                }
                uint64_t reg_end = vi.base + vi.size;
                if (reg_end > ov_end) reg_end = ov_end;
                if (vi.committed) {
                    if (!plat_vm_protect((void *)(uintptr_t)cur,
                                         (size_t)(reg_end - cur), new_prot)) {
#ifdef _WIN32
                        if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
                        unlock_vm(vm);
                        return ORBIS_KERNEL_ERROR_EACCES;
                    }
                    vmem_page_flags_update_range(vm, cur, reg_end, 0u,
                                                 VMEM_PF_GPU_NO_WRITE | VMEM_PF_GPU_NO_READ);
                }
                cur = reg_end;
            }
        }
#ifdef _WIN32
        if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif

        if (ov_start == m.start && ov_end == m.end) {
            vm->mappings[hit_idx].prot = prot;
        } else if (m.prot != prot) {
            /* Replace mapping hit_idx with prefix / middle / suffix as needed. */
            if (ov_start > m.start) {
                vm->mappings[hit_idx].end = ov_start;
                VmemMapping mid = m;
                mid.start = ov_start;
                mid.end = ov_end;
                mid.prot = prot;
                if (m.kind == VMEM_KIND_DIRECT) {
                    mid.direct_offset = m.direct_offset + (ov_start - m.start);
                }
                if (!insert_mapping_sorted_locked(vm, &mid)) {
                    unlock_vm(vm);
                    return ORBIS_KERNEL_ERROR_ENOMEM;
                }
                if (ov_end < m.end) {
                    VmemMapping suf = m;
                    suf.start = ov_end;
                    if (m.kind == VMEM_KIND_DIRECT) {
                        suf.direct_offset = m.direct_offset + (ov_end - m.start);
                    }
                    if (!insert_mapping_sorted_locked(vm, &suf)) {
                        unlock_vm(vm);
                        return ORBIS_KERNEL_ERROR_ENOMEM;
                    }
                }
            } else {
                /* ov_start == m.start && ov_end < m.end */
                vm->mappings[hit_idx].end = ov_end;
                vm->mappings[hit_idx].prot = prot;
                VmemMapping suf = m;
                suf.start = ov_end;
                if (m.kind == VMEM_KIND_DIRECT) {
                    suf.direct_offset = m.direct_offset + (ov_end - m.start);
                }
                if (!insert_mapping_sorted_locked(vm, &suf)) {
                    unlock_vm(vm);
                    return ORBIS_KERNEL_ERROR_ENOMEM;
                }
            }
        }
        cur_pos = ov_end;
    }
    atomic_fetch_add_explicit(&vm->mapping_gen, 1, memory_order_release);
    unlock_vm(vm);
    diag_mem_record_vmem(DIAG_VMEM_MPROTECT, len);
    return ORBIS_OK;
}

int32_t hle_virtual_query_ex(VmemManager *vm, const void *addr, bool find_next, VmemQueryResult *out) {
    if (!vm || !vm->initialized || !out) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(out, 0, sizeof(*out));
    uint64_t q = (uint64_t)(uintptr_t)addr;

    lock_vm(vm);
    for (size_t i = 0; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        bool match = (q >= m->start && q < m->end) || (find_next && m->end > q);
        if (match) {
            out->start = m->start;
            out->end = m->end;
            out->offset = m->direct_offset;
            out->prot = m->prot;
            out->kind = m->kind;
            out->memory_type = 0;
            if (m->kind == VMEM_KIND_DIRECT) {
                for (size_t j = 0; j < vm->direct_count; ++j) {
                    const VmemDirectAlloc *a = &vm->direct_allocs[j];
                    if (a->in_use && m->direct_offset >= a->offset &&
                        m->direct_offset < a->offset + a->size) {
                        out->memory_type = a->memory_type;
                        break;
                    }
                }
            }
            out->is_mapped = true;
            strncpy(out->name, m->name, sizeof(out->name) - 1);
            unlock_vm(vm);
            return ORBIS_OK;
        }
    }
    unlock_vm(vm);
    return ORBIS_KERNEL_ERROR_EACCES;
}

int32_t hle_virtual_query(VmemManager *vm, const void *addr, VmemQueryResult *out) {
    return hle_virtual_query_ex(vm, addr, false, out);
}

int32_t hle_pool_expand(VmemManager *vm, uint64_t delta_bytes) {
    if (!vm || !vm->initialized || delta_bytes == 0 ||
        !plat_is_aligned(delta_bytes, MLB17_PS4_PAGE_SIZE)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    lock_vm(vm);
    vm->pool_capacity += delta_bytes;
    unlock_vm(vm);
    return ORBIS_OK;
}

int32_t hle_pool_commit(VmemManager *vm, void **addr, uint64_t len, uint32_t prot) {
    if (!vm || !vm->initialized || !addr || len == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    lock_vm(vm);
    if (vm->pool_committed + len > vm->pool_capacity) {
        unlock_vm(vm);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    unlock_vm(vm);

    int32_t rc = map_region_internal(vm, addr, len, prot, 0, MLB17_PS4_PAGE_SIZE,
                                     VMEM_KIND_POOL, "pool");
    if (rc == ORBIS_OK) {
        lock_vm(vm);
        vm->pool_committed += len;
        unlock_vm(vm);
    }
    return rc;
}

int32_t hle_pool_decommit(VmemManager *vm, void *addr, uint64_t len) {
    return hle_munmap(vm, addr, len);
}

typedef struct VmemTlsClampEntry {
    const VmemManager *vm;
    uint64_t gen;
    uint64_t run_start;
    uint64_t run_end; /* maximal contiguous mapped run; run_end is a gap boundary */
} VmemTlsClampEntry;

typedef struct VmemTlsRegionEntry {
    const VmemManager *vm;
    uint64_t gen;
    uint64_t start;
    uint64_t end;
    bool mapped;
} VmemTlsRegionEntry;

static _Thread_local VmemTlsClampEntry tl_vmem_clamp_cache[8];
static _Thread_local uint32_t tl_vmem_clamp_next = 0;

static _Thread_local VmemTlsRegionEntry tl_vmem_region_cache[8];
static _Thread_local uint32_t tl_vmem_region_next = 0;

bool hle_vmem_is_mapped(VmemManager *vm, uintptr_t addr, uint64_t size) {
    if (!vm || !vm->initialized || size == 0) return false;
    uint64_t cur = (uint64_t)addr;
    uint64_t end = cur + size;
    if (end < cur) return false;

    const uint32_t readable_mask = ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE |
                                   ORBIS_PROT_GPU_READ | ORBIS_PROT_GPU_WRITE;

    /* Lock-free fast path against generation-guarded TLS cache */
    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 8u; ++i) {
        if (tl_vmem_cache[i].vm == vm && tl_vmem_cache[i].gen == gen &&
            cur >= tl_vmem_cache[i].start && end <= tl_vmem_cache[i].end &&
            (tl_vmem_cache[i].prot & readable_mask) != 0u) {
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_is_mapped_tls_hits, 1u, memory_order_relaxed);
            }
            return true;
        }
    }

    if (diag_is_enabled()) {
        atomic_fetch_add_explicit(&vm->prof_is_mapped_lock_misses, 1u, memory_order_relaxed);
    }

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= cur) lo = mid + 1u;
        else hi = mid;
    }
    bool first = true;
    for (size_t i = lo; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->end <= cur) continue;
        if (m->start > cur) break;
        if ((m->prot & readable_mask) == 0u) break;
        cur = m->end;
        if (cur >= end) {
            if (first) {
                uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
                uint32_t slot = tl_vmem_cache_next & 7u;
                tl_vmem_cache_next++;
                tl_vmem_cache[slot].vm = vm;
                tl_vmem_cache[slot].gen = cur_gen;
                tl_vmem_cache[slot].start = m->start;
                tl_vmem_cache[slot].end = m->end;
                tl_vmem_cache[slot].prot = m->prot;
            }
            unlock_vm(vm);
            return true;
        }
        first = false;
    }
    unlock_vm(vm);
    return false;
}

bool hle_vmem_ensure_committed(VmemManager *vm, const void *addr, uint64_t size, bool is_write) {
    if (!vm || !vm->initialized || !vm->demand_paging || !addr || size == 0) return true;
    uint64_t start = (uint64_t)(uintptr_t)addr;
    uint64_t end = start + size;
    if (end < start) return false;

#ifdef _WIN32
    if (hle_vmem_is_mapped(vm, (uintptr_t)start, size)) {
        PlatVmRegionInfo vi;
        if (plat_vm_query(addr, &vi) && vi.committed &&
            vi.base + vi.size >= end &&
            (!is_write || (vi.prot & PLAT_PROT_WRITE) != 0u)) {
            return true;
        }
    }
#endif

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= start) lo = mid + 1u;
        else hi = mid;
    }
    bool any_overlap = false;
    for (size_t i = lo; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->end <= start) continue;
        if (m->start >= end) break;
        any_overlap = true;

        if (is_write && (m->prot & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) == 0) {
            unlock_vm(vm);
            return false;
        }

        uint64_t ov_start = (start > m->start) ? start : m->start;
        uint64_t ov_end = (end < m->end) ? end : m->end;
        uint64_t cstart = plat_align_down(ov_start, MLB17_HOST_PAGE_SIZE);
        uint64_t cend = plat_align_up(ov_end, MLB17_HOST_PAGE_SIZE);
        if (cstart < m->start) cstart = m->start;
        if (cend > m->end) cend = m->end;

        uint32_t plat_prot = orbis_prot_to_plat(m->prot);
        uint64_t cur = cstart;
        while (cur < cend) {
            PlatVmRegionInfo vi;
            if (!plat_vm_query((const void *)(uintptr_t)cur, &vi) || vi.size == 0) {
                unlock_vm(vm);
                return false;
            }
            uint64_t reg_end = vi.base + vi.size;
            if (reg_end > cend) reg_end = cend;
            if (reg_end <= cur) {
                unlock_vm(vm);
                return false;
            }
            if (!vi.committed && vi.reserved) {
                size_t chunk_sz = (size_t)(reg_end - cur);
                if (!plat_vm_commit((void *)(uintptr_t)cur, chunk_sz, plat_prot)) {
                    unlock_vm(vm);
                    return false;
                }
                vmem_page_flags_update_range(vm, cur, cur + chunk_sz, VMEM_PF_COMMITTED, 0u);
                atomic_fetch_add_explicit(&vm->demand_committed_bytes,
                                          (uint64_t)chunk_sz, memory_order_relaxed);
            }
            cur = reg_end;
        }
    }
    unlock_vm(vm);
    (void)any_overlap;
    return true;
}

typedef struct VmemRangePair {
    uintptr_t start;
    uint64_t size;
} VmemRangePair;

void hle_vmem_set_gpu_hooks(VmemManager *vm,
                            VmemGpuRangeFn on_map,
                            VmemGpuRangeFn on_unmap,
                            VmemGpuRangeFn on_invalidate,
                            void *udata) {
    if (!vm || !vm->initialized) return;
    VmemRangePair *replay = NULL;
    size_t replay_count = 0;

    lock_vm(vm);
    vm->gpu_on_map = on_map;
    vm->gpu_on_unmap = on_unmap;
    vm->gpu_on_invalidate = on_invalidate;
    vm->gpu_hook_udata = udata;
    if (on_map && vm->mapping_count > 0) {
        replay = (VmemRangePair *)malloc(vm->mapping_count * sizeof(VmemRangePair));
        if (replay) {
            replay_count = vm->mapping_count;
            for (size_t i = 0; i < replay_count; ++i) {
                replay[i].start = (uintptr_t)vm->mappings[i].start;
                replay[i].size = vm->mappings[i].end - vm->mappings[i].start;
            }
        }
    }
    unlock_vm(vm);

    if (on_map && replay) {
        for (size_t i = 0; i < replay_count; ++i) {
            on_map(replay[i].start, replay[i].size, udata);
        }
    }
    free(replay);
}

void hle_vmem_gpu_protect(VmemManager *vm, uintptr_t addr, uint64_t size,
                          bool allow_read, bool allow_write) {
    if (!vm || !vm->initialized || size == 0) return;
    uint64_t start = (uint64_t)addr;
    uint64_t end = start + size;
    if (end < start) end = UINT64_MAX;

    uint32_t base_want = PLAT_PROT_NONE;
    if (allow_read) base_want |= PLAT_PROT_READ;
    if (allow_write) base_want |= (PLAT_PROT_READ | PLAT_PROT_WRITE);

    uint32_t pf_set = VMEM_PF_COMMITTED |
                      (!allow_write ? VMEM_PF_GPU_NO_WRITE : 0u) |
                      (!allow_read ? VMEM_PF_GPU_NO_READ : 0u);
    uint32_t pf_clr = (allow_write ? VMEM_PF_GPU_NO_WRITE : 0u) |
                      (allow_read ? VMEM_PF_GPU_NO_READ : 0u);

    /* Lock-free fast path: single cached mapping, single VirtualProtect, no VirtualQuery.
     * Safe against concurrent munmap because VirtualProtect fails on uncommitted pages. */
    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 8u; ++i) {
        if (tl_vmem_cache[i].vm == vm && tl_vmem_cache[i].gen == gen &&
            start >= tl_vmem_cache[i].start && end <= tl_vmem_cache[i].end) {
            uint32_t guest_plat = orbis_prot_to_plat(tl_vmem_cache[i].prot);
            uint32_t want_plat = base_want | (guest_plat & PLAT_PROT_EXEC);
            uint32_t eff_plat = guest_plat & want_plat;
#ifdef _WIN32
            size_t s0 = 0, s1 = 0;
            bool prot_locked = vmem_prot_stripe_range(vm, start, end, &s0, &s1);
            if (prot_locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
            bool ok = plat_vm_protect((void *)(uintptr_t)start, (size_t)(end - start), eff_plat);
            if (ok) {
                vmem_page_flags_update_range(vm, start, end, pf_set, pf_clr);
            }
#ifdef _WIN32
            if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (ok) {
                if (diag_is_enabled()) {
                    atomic_fetch_add_explicit(&vm->prof_gpu_protect_fast_hits, 1u, memory_order_relaxed);
                    atomic_fetch_add_explicit(&vm->prof_gpu_protect_vprot_calls, 1u, memory_order_relaxed);
                }
                return;
            }
            break;
        }
    }

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= start) lo = mid + 1u;
        else hi = mid;
    }
    if (lo < vm->mapping_count && vm->mappings[lo].start <= start && vm->mappings[lo].end >= end) {
        uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
        uint32_t slot = tl_vmem_cache_next & 7u;
        tl_vmem_cache_next++;
        tl_vmem_cache[slot].vm = vm;
        tl_vmem_cache[slot].gen = cur_gen;
        tl_vmem_cache[slot].start = vm->mappings[lo].start;
        tl_vmem_cache[slot].end = vm->mappings[lo].end;
        tl_vmem_cache[slot].prot = vm->mappings[lo].prot;
    }
    for (size_t i = lo; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->start >= end) break;
        if (m->end <= start) continue;

        uint64_t a = (m->start > start) ? m->start : start;
        uint64_t b = (m->end < end) ? m->end : end;
        if (a >= b) continue;

        uint32_t guest_plat = orbis_prot_to_plat(m->prot);
        uint32_t want_plat = base_want | (guest_plat & PLAT_PROT_EXEC);
        uint32_t eff_plat = guest_plat & want_plat;

#ifdef _WIN32
        size_t s0 = 0, s1 = 0;
        bool prot_locked = vmem_prot_stripe_range(vm, a, b, &s0, &s1);
        if (prot_locked) vmem_prot_lock_exclusive(vm, s0, s1);
#endif
        /* Try a single VirtualProtect first (avoids VirtualQuery and split TLB shootdowns
         * when all pages in [a, b) are already committed). */
        if (plat_vm_protect((void *)(uintptr_t)a, (size_t)(b - a), eff_plat)) {
            vmem_page_flags_update_range(vm, a, b, pf_set, pf_clr);
#ifdef _WIN32
            if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_gpu_protect_fast_hits, 1u, memory_order_relaxed);
                atomic_fetch_add_explicit(&vm->prof_gpu_protect_vprot_calls, 1u, memory_order_relaxed);
            }
            continue;
        }
        if (vm->demand_paging) {
            uint64_t cur = a;
            while (cur < b) {
                PlatVmRegionInfo vi;
                if (diag_is_enabled()) {
                    atomic_fetch_add_explicit(&vm->prof_gpu_protect_vquery_calls, 1u, memory_order_relaxed);
                }
                if (!plat_vm_query((const void *)(uintptr_t)cur, &vi) || vi.size == 0) break;
                uint64_t reg_end = vi.base + vi.size;
                if (reg_end > b) reg_end = b;
                if (reg_end <= cur) break;
                size_t chunk = (size_t)(reg_end - cur);
                if (!vi.committed && vi.reserved) {
                    if (!plat_vm_commit((void *)(uintptr_t)cur, chunk, guest_plat)) {
                        cur = reg_end;
                        continue;
                    }
                    vmem_page_flags_update_range(vm, cur, reg_end, VMEM_PF_COMMITTED, 0u);
                    atomic_fetch_add_explicit(&vm->demand_committed_bytes,
                                              (uint64_t)chunk, memory_order_relaxed);
                    if (diag_is_enabled()) {
                        atomic_fetch_add_explicit(&vm->prof_gpu_protect_demand_commits, 1u, memory_order_relaxed);
                    }
                }
                if (plat_vm_protect((void *)(uintptr_t)cur, chunk, eff_plat)) {
                    vmem_page_flags_update_range(vm, cur, reg_end, pf_set, pf_clr);
                }
                if (diag_is_enabled()) {
                    atomic_fetch_add_explicit(&vm->prof_gpu_protect_vprot_calls, 1u, memory_order_relaxed);
                }
                cur = reg_end;
            }
        }
#ifdef _WIN32
        if (prot_locked) vmem_prot_unlock_exclusive(vm, s0, s1);
#endif
    }
    unlock_vm(vm);
}

bool hle_vmem_region(VmemManager *vm, uintptr_t addr,
                     uintptr_t *out_start, uintptr_t *out_end, bool *out_mapped) {
    if (!vm || !vm->initialized || !out_start || !out_end || !out_mapped) return false;
    uint64_t q = (uint64_t)addr;

    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 8u; ++i) {
        const VmemTlsRegionEntry *e = &tl_vmem_region_cache[i];
        if (e->vm == vm && e->gen == gen && q >= e->start && q < e->end) {
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_region_tls_hits, 1u, memory_order_relaxed);
            }
            *out_start = (uintptr_t)e->start;
            *out_end = (uintptr_t)e->end;
            *out_mapped = e->mapped;
            return true;
        }
    }

    if (diag_is_enabled()) {
        atomic_fetch_add_explicit(&vm->prof_region_lock_misses, 1u, memory_order_relaxed);
    }

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= q) lo = mid + 1u;
        else hi = mid;
    }
    if (lo >= vm->mapping_count) {
        unlock_vm(vm);
        return false;
    }
    const VmemMapping *m = &vm->mappings[lo];
    uint64_t rstart, rend;
    bool rmapped;
    if (m->start <= q) {
        rstart = m->start;
        rend = m->end;
        rmapped = true;
    } else {
        rstart = (lo > 0) ? vm->mappings[lo - 1u].end : 0u;
        rend = m->start;
        rmapped = false;
    }
    uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
    uint32_t slot = tl_vmem_region_next & 7u;
    tl_vmem_region_next++;
    tl_vmem_region_cache[slot].vm = vm;
    tl_vmem_region_cache[slot].gen = cur_gen;
    tl_vmem_region_cache[slot].start = rstart;
    tl_vmem_region_cache[slot].end = rend;
    tl_vmem_region_cache[slot].mapped = rmapped;
    unlock_vm(vm);

    *out_start = (uintptr_t)rstart;
    *out_end = (uintptr_t)rend;
    *out_mapped = rmapped;
    return true;
}

uint64_t hle_vmem_clamp(VmemManager *vm, uintptr_t addr, uint64_t size) {
    if (!vm || !vm->initialized || size == 0) return 0u;
    uint64_t start = (uint64_t)addr;

    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 8u; ++i) {
        const VmemTlsClampEntry *e = &tl_vmem_clamp_cache[i];
        if (e->vm == vm && e->gen == gen && start >= e->run_start && start < e->run_end) {
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_clamp_tls_hits, 1u, memory_order_relaxed);
            }
            uint64_t avail = e->run_end - start;
            return (avail < size) ? avail : size;
        }
    }

    if (diag_is_enabled()) {
        atomic_fetch_add_explicit(&vm->prof_clamp_lock_misses, 1u, memory_order_relaxed);
    }

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= start) lo = mid + 1u;
        else hi = mid;
    }
    if (lo >= vm->mapping_count || vm->mappings[lo].start > start) {
        unlock_vm(vm);
        return 0u;
    }
    size_t first = lo;
    while (first > 0u && vm->mappings[first - 1u].end == vm->mappings[first].start) {
        first--;
    }
    size_t last = lo;
    while (last + 1u < vm->mapping_count && vm->mappings[last + 1u].start == vm->mappings[last].end) {
        last++;
    }
    uint64_t run_start = vm->mappings[first].start;
    uint64_t run_end = vm->mappings[last].end;
    uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
    uint32_t slot = tl_vmem_clamp_next & 7u;
    tl_vmem_clamp_next++;
    tl_vmem_clamp_cache[slot].vm = vm;
    tl_vmem_clamp_cache[slot].gen = cur_gen;
    tl_vmem_clamp_cache[slot].run_start = run_start;
    tl_vmem_clamp_cache[slot].run_end = run_end;
    unlock_vm(vm);

    uint64_t avail = run_end - start;
    return (avail < size) ? avail : size;
}

bool hle_vmem_write_backing(VmemManager *vm, uintptr_t addr, const void *data, uint64_t size) {
    if (!vm || !vm->initialized || (!data && size > 0)) return false;
    if (size == 0) return true;
    uint64_t start = (uint64_t)addr;
    uint64_t end = start + size;
    if (end < start) return false;

    if (!hle_vmem_is_mapped(vm, addr, size)) return false;

#ifdef _WIN32
    /* Fast path for small/medium writes (<= 4 KiB) to committed, non-GPU-protected RW pages:
     * avoids VirtualQuery / NtQueryVirtualMemory syscalls under a shared 16 MiB stripe lock. */
    if (size <= 4096u) {
        uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
        bool tls_rw = false;
        for (uint32_t i = 0; i < 8u; ++i) {
            const VmemTlsCacheEntry *e = &tl_vmem_cache[i];
            if (e->vm == vm && e->gen == gen &&
                start >= e->start && end <= e->end &&
                (e->prot & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) != 0u) {
                tls_rw = true;
                break;
            }
        }
        size_t s0 = 0, s1 = 0;
        if (tls_rw && vmem_prot_stripe_range(vm, start, end, &s0, &s1)) {
            vmem_prot_lock_shared(vm, s0, s1);
            bool ok = (atomic_load_explicit(&vm->mapping_gen, memory_order_acquire) == gen);
            if (ok) {
                uint64_t pg = start & ~4095ULL;
                uint64_t pg_end = (end + 4095ULL) & ~4095ULL;
                for (; pg < pg_end; pg += 4096ULL) {
                    uint32_t pf = vmem_page_flags_load(vm, pg);
                    if ((pf & VMEM_PF_COMMITTED) == 0u ||
                        (pf & (VMEM_PF_GPU_NO_WRITE | VMEM_PF_GPU_NO_READ)) != 0u) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                memcpy((void *)(uintptr_t)start, data, (size_t)size);
                vmem_prot_unlock_shared(vm, s0, s1);
                if (diag_is_enabled()) {
                    atomic_fetch_add_explicit(&vm->prof_write_backing_fast_hits, 1u, memory_order_relaxed);
                }
                return true;
            }
            vmem_prot_unlock_shared(vm, s0, s1);
        }
    }

    uint64_t cur = start;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)(uintptr_t)cur, &mbi, sizeof(mbi)) == 0 ||
            mbi.RegionSize == 0) {
            return false;
        }
        if (mbi.State == MEM_RESERVE) {
            if (!hle_vmem_ensure_committed(vm, (const void *)(uintptr_t)cur, end - cur, false)) {
                return false;
            }
            if (VirtualQuery((LPCVOID)(uintptr_t)cur, &mbi, sizeof(mbi)) == 0 ||
                mbi.RegionSize == 0 || mbi.State != MEM_COMMIT) {
                return false;
            }
        } else if (mbi.State != MEM_COMMIT) {
            return false;
        }
        uint64_t reg_end = (uint64_t)(uintptr_t)mbi.BaseAddress + (uint64_t)mbi.RegionSize;
        if (reg_end > end) reg_end = end;
        if (reg_end <= cur) return false;
        size_t chunk = (size_t)(reg_end - cur);
        const uint8_t *src = (const uint8_t *)data + (cur - start);
        DWORD old_prot = 0;
        bool need_restore = ((mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0);
        if (!need_restore) {
            vmem_page_flags_update_range(vm, cur, reg_end, VMEM_PF_COMMITTED, 0u);
        }
        if (need_restore) {
            /* Skip VirtualProtect toggles for small read-only fence/marker writes whose
             * backing bytes already match. */
            if ((mbi.Protect & (PAGE_READONLY | PAGE_EXECUTE_READ)) != 0 &&
                chunk <= 64u &&
                memcmp((const void *)(uintptr_t)cur, src, chunk) == 0) {
                if (diag_is_enabled()) {
                    atomic_fetch_add_explicit(&vm->prof_write_backing_noop_skips, 1u, memory_order_relaxed);
                }
                cur = reg_end;
                continue;
            }
            if (!VirtualProtect((LPVOID)(uintptr_t)cur, chunk, PAGE_READWRITE, &old_prot)) {
                return false;
            }
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_write_backing_vprot_toggles, 1u, memory_order_relaxed);
            }
        }
        memcpy((void *)(uintptr_t)cur, src, chunk);
        if (need_restore) {
            DWORD tmp = 0;
            (void)VirtualProtect((LPVOID)(uintptr_t)cur, chunk, old_prot, &tmp);
            if (diag_is_enabled()) {
                atomic_fetch_add_explicit(&vm->prof_write_backing_vprot_toggles, 1u, memory_order_relaxed);
            }
        }
        cur = reg_end;
    }
    return true;
#else
    if (!hle_vmem_ensure_committed(vm, (const void *)addr, size, false)) return false;
    memcpy((void *)addr, data, (size_t)size);
    return true;
#endif
}

void hle_vmem_get_prof_stats(const VmemManager *vm, VmemProfStats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!vm || !vm->initialized) return;
    out->is_mapped_tls_hits = atomic_load_explicit(&vm->prof_is_mapped_tls_hits, memory_order_relaxed);
    out->is_mapped_lock_misses = atomic_load_explicit(&vm->prof_is_mapped_lock_misses, memory_order_relaxed);
    out->clamp_tls_hits = atomic_load_explicit(&vm->prof_clamp_tls_hits, memory_order_relaxed);
    out->clamp_lock_misses = atomic_load_explicit(&vm->prof_clamp_lock_misses, memory_order_relaxed);
    out->region_tls_hits = atomic_load_explicit(&vm->prof_region_tls_hits, memory_order_relaxed);
    out->region_lock_misses = atomic_load_explicit(&vm->prof_region_lock_misses, memory_order_relaxed);
    out->gpu_protect_fast_hits = atomic_load_explicit(&vm->prof_gpu_protect_fast_hits, memory_order_relaxed);
    out->write_backing_vprot_toggles = atomic_load_explicit(&vm->prof_write_backing_vprot_toggles, memory_order_relaxed);
    out->write_backing_noop_skips = atomic_load_explicit(&vm->prof_write_backing_noop_skips, memory_order_relaxed);
    out->write_backing_fast_hits = atomic_load_explicit(&vm->prof_write_backing_fast_hits, memory_order_relaxed);
    out->fault_gpu_wp_fast_skips = atomic_load_explicit(&vm->prof_fault_gpu_wp_fast_skips, memory_order_relaxed);
    out->gpu_protect_vquery_calls = atomic_load_explicit(&vm->prof_gpu_protect_vquery_calls, memory_order_relaxed);
    out->gpu_protect_vprot_calls = atomic_load_explicit(&vm->prof_gpu_protect_vprot_calls, memory_order_relaxed);
    out->gpu_protect_demand_commits = atomic_load_explicit(&vm->prof_gpu_protect_demand_commits, memory_order_relaxed);
    out->demand_faults = atomic_load_explicit(&vm->demand_faults, memory_order_relaxed);
    out->demand_committed_bytes = atomic_load_explicit(&vm->demand_committed_bytes, memory_order_relaxed);
    out->mapping_count = vm->mapping_count;
}
