#ifndef MLB17_HLE_VMEM_H
#define MLB17_HLE_VMEM_H

#include "core/platform.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4 Memory protection flags */
#define ORBIS_PROT_CPU_READ   (1u << 0)
#define ORBIS_PROT_CPU_WRITE  (1u << 1)
#define ORBIS_PROT_CPU_EXEC   (1u << 2)
#define ORBIS_PROT_GPU_READ   (1u << 4)
#define ORBIS_PROT_GPU_WRITE  (1u << 5)

typedef enum VmemRegionKind {
    VMEM_KIND_FLEXIBLE = 1,
    VMEM_KIND_DIRECT   = 2,
    VMEM_KIND_POOL     = 3
} VmemRegionKind;

typedef struct VmemDirectAlloc {
    uint64_t offset;
    uint64_t size;
    int32_t memory_type;
    bool in_use;
} VmemDirectAlloc;

typedef struct VmemMapping {
    uint64_t start;
    uint64_t end; /* exclusive */
    uint64_t direct_offset;
    uint32_t prot;
    int32_t memory_type;
    VmemRegionKind kind;
    char name[32];
} VmemMapping;

typedef struct VmemQueryResult {
    uint64_t start;
    uint64_t end;
    uint64_t offset;
    uint32_t prot;
    int32_t memory_type;
    VmemRegionKind kind;
    bool is_mapped;
    char name[32];
} VmemQueryResult;

typedef void (*VmemGpuRangeFn)(uintptr_t addr, uint64_t size, void *udata);

typedef struct VmemManager {
    PlatMutex lock;
    uint8_t *arena_base;
    size_t arena_size;
    uint64_t direct_total;

    VmemDirectAlloc *direct_allocs;
    size_t direct_count;
    size_t direct_cap;

    /* Kept sorted by start address for O(N) sweep free-space search */
    VmemMapping *mappings;
    size_t mapping_count;
    size_t mapping_cap;

    uint64_t pool_capacity;
    uint64_t pool_committed;
    bool demand_paging;
    _Atomic uint64_t demand_faults;
    _Atomic uint64_t demand_committed_bytes;
    _Atomic uint64_t mapping_gen;

    /* Per-4 KiB page protection/commit shadow table (4 bits/page, 8 pages/uint32_t)
     * and striped reader/writer locks (16 MiB stripes, SRWLOCK* on Windows). */
    _Atomic uint32_t *page_flags;
    size_t page_flags_count;
    void *page_prot_locks;
    size_t page_prot_lock_count;

    /* Observational profiling counters (only incremented when diag_is_enabled()) */
    _Atomic uint64_t prof_is_mapped_tls_hits;
    _Atomic uint64_t prof_is_mapped_lock_misses;
    _Atomic uint64_t prof_clamp_tls_hits;
    _Atomic uint64_t prof_clamp_lock_misses;
    _Atomic uint64_t prof_region_tls_hits;
    _Atomic uint64_t prof_region_lock_misses;
    _Atomic uint64_t prof_gpu_protect_fast_hits;
    _Atomic uint64_t prof_write_backing_vprot_toggles;
    _Atomic uint64_t prof_write_backing_noop_skips;
    _Atomic uint64_t prof_write_backing_fast_hits;
    _Atomic uint64_t prof_fault_gpu_wp_fast_skips;
    _Atomic uint64_t prof_gpu_protect_vquery_calls;
    _Atomic uint64_t prof_gpu_protect_vprot_calls;
    _Atomic uint64_t prof_gpu_protect_demand_commits;

    VmemGpuRangeFn gpu_on_map;
    VmemGpuRangeFn gpu_on_unmap;
    VmemGpuRangeFn gpu_on_invalidate;
    void *gpu_hook_udata;

    bool initialized;
} VmemManager;

int32_t hle_vmem_init(VmemManager *vm, size_t arena_size, uint64_t direct_total);
void hle_vmem_destroy(VmemManager *vm);
void hle_vmem_set_demand_paging(VmemManager *vm, bool enabled);
bool hle_vmem_handle_page_fault(VmemManager *vm, uintptr_t fault_addr, bool is_write);
/* Commits any demand-paged (MEM_RESERVE) pages within [addr, addr+size) before
 * passing guest buffers to OS kernel syscalls (e.g. read/pread/write) that bypass VEH.
 * Returns true if the range is committed (or outside demand-paged VMem), false if
 * within a VMem mapping that forbids the requested access or commit failed. */
bool hle_vmem_ensure_committed(VmemManager *vm, const void *addr, uint64_t size, bool is_write);

int32_t hle_allocate_direct_memory(VmemManager *vm,
                                   uint64_t search_start,
                                   uint64_t search_end,
                                   uint64_t len,
                                   uint64_t alignment,
                                   int32_t memory_type,
                                   uint64_t *out_offset);
int32_t hle_release_direct_memory(VmemManager *vm, uint64_t offset, uint64_t len);

int32_t hle_map_direct_memory(VmemManager *vm,
                              void **addr,
                              uint64_t len,
                              uint32_t prot,
                              uint64_t direct_offset,
                              uint64_t alignment,
                              const char *name);

int32_t hle_map_flexible_memory(VmemManager *vm,
                                void **addr,
                                uint64_t len,
                                uint32_t prot,
                                const char *name);

int32_t hle_munmap(VmemManager *vm, void *addr, uint64_t len);
int32_t hle_mprotect(VmemManager *vm, const void *addr, uint64_t len, uint32_t prot);
int32_t hle_virtual_query_ex(VmemManager *vm, const void *addr, bool find_next, VmemQueryResult *out);
int32_t hle_virtual_query(VmemManager *vm, const void *addr, VmemQueryResult *out);

int32_t hle_pool_expand(VmemManager *vm, uint64_t delta_bytes);
int32_t hle_pool_commit(VmemManager *vm, void **addr, uint64_t len, uint32_t prot);
int32_t hle_pool_decommit(VmemManager *vm, void *addr, uint64_t len);

bool hle_vmem_is_mapped(VmemManager *vm, uintptr_t addr, uint64_t size);

/* GPU memory page-tracking hooks (used by bbgpu/shadPS4 backend).
 * Callbacks are ALWAYS invoked outside vm->lock to avoid lock-order inversions. */
void hle_vmem_set_gpu_hooks(VmemManager *vm,
                            VmemGpuRangeFn on_map,
                            VmemGpuRangeFn on_unmap,
                            VmemGpuRangeFn on_invalidate,
                            void *udata);
void hle_vmem_gpu_protect(VmemManager *vm, uintptr_t addr, uint64_t size,
                          bool allow_read, bool allow_write);
bool hle_vmem_region(VmemManager *vm, uintptr_t addr,
                     uintptr_t *out_start, uintptr_t *out_end, bool *out_mapped);
uint64_t hle_vmem_clamp(VmemManager *vm, uintptr_t addr, uint64_t size);
bool hle_vmem_write_backing(VmemManager *vm, uintptr_t addr, const void *data, uint64_t size);

typedef struct VmemProfStats {
    uint64_t is_mapped_tls_hits;
    uint64_t is_mapped_lock_misses;
    uint64_t clamp_tls_hits;
    uint64_t clamp_lock_misses;
    uint64_t region_tls_hits;
    uint64_t region_lock_misses;
    uint64_t gpu_protect_fast_hits;
    uint64_t write_backing_vprot_toggles;
    uint64_t write_backing_noop_skips;
    uint64_t write_backing_fast_hits;
    uint64_t fault_gpu_wp_fast_skips;
    uint64_t gpu_protect_vquery_calls;
    uint64_t gpu_protect_vprot_calls;
    uint64_t gpu_protect_demand_commits;
    uint64_t demand_faults;
    uint64_t demand_committed_bytes;
    size_t mapping_count;
} VmemProfStats;

void hle_vmem_get_prof_stats(const VmemManager *vm, VmemProfStats *out);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_VMEM_H */
