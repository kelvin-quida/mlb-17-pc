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

static void lock_vm(VmemManager *vm) {
    if (plat_mutex_trylock(&vm->lock)) {
        PROF_ADD_MUTEX(false, 0);
        return;
    }
    uint64_t t0 = PROF_TIME_NOW();
    (void)t0;
    plat_mutex_lock(&vm->lock);
    PROF_ADD_MUTEX(true, PROF_TIME_NOW() - t0);
}

static void unlock_vm(VmemManager *vm) {
    plat_mutex_unlock(&vm->lock);
}

int32_t hle_vmem_init(VmemManager *vm, size_t arena_size, uint64_t direct_total) {
    if (!vm || arena_size < MLB17_PS4_PAGE_SIZE) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(vm, 0, sizeof(*vm));
    arena_size = (size_t)plat_align_up((uint64_t)arena_size, MLB17_PS4_PAGE_SIZE);
    direct_total = plat_align_up(direct_total, MLB17_PS4_PAGE_SIZE);

    if (!plat_mutex_init(&vm->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;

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
    if (!vm->direct_allocs || !vm->mappings) {
        free(vm->direct_allocs);
        free(vm->mappings);
        (void)plat_vm_release(vm->arena_base, vm->arena_size);
        plat_mutex_destroy(&vm->lock);
        memset(vm, 0, sizeof(*vm));
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    atomic_init(&vm->demand_faults, 0);
    atomic_init(&vm->demand_committed_bytes, 0);
    atomic_init(&vm->mapping_gen, 1);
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

    lock_vm(vm);
    const VmemMapping *hit = NULL;
    for (size_t i = 0; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (fault_addr >= m->start && fault_addr < m->end) {
            hit = m;
            break;
        }
        if (m->start > fault_addr) break;
    }
    if (!hit) {
        unlock_vm(vm);
        return false;
    }

    uint32_t p = hit->prot;
    if (is_write) {
        if ((p & (ORBIS_PROT_CPU_WRITE | ORBIS_PROT_GPU_WRITE)) == 0) {
            unlock_vm(vm);
            return false;
        }
    } else {
        if ((p & (ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE |
                  ORBIS_PROT_GPU_READ | ORBIS_PROT_GPU_WRITE)) == 0) {
            unlock_vm(vm);
            return false;
        }
    }

    PlatVmRegionInfo vi;
    if (!plat_vm_query((const void *)fault_addr, &vi)) {
        unlock_vm(vm);
        return false;
    }

    if (vi.committed) {
        bool perm_ok = is_write ? ((vi.prot & PLAT_PROT_WRITE) != 0)
                                : ((vi.prot & PLAT_PROT_READ) != 0);
        if (!perm_ok) {
            unlock_vm(vm);
            return false;
        }
        /* Concurrent demand-commit race: another thread committed this page after
         * our CPU raised the fault. Retry instruction with a loop guard. */
        uintptr_t page = fault_addr & ~(uintptr_t)(MLB17_HOST_PAGE_SIZE - 1u);
        if (page == tl_vmem_race_page) {
            if (++tl_vmem_race_streak > 8u) {
                unlock_vm(vm);
                return false;
            }
        } else {
            tl_vmem_race_page = page;
            tl_vmem_race_streak = 1u;
        }
        unlock_vm(vm);
        return true;
    }
    if (!vi.reserved) {
        unlock_vm(vm);
        return false;
    }

    uint64_t chunk_start = plat_align_down((uint64_t)fault_addr, MLB17_PS4_PAGE_SIZE);
    if (chunk_start < hit->start) chunk_start = hit->start;
    uint64_t chunk_end = chunk_start + MLB17_PS4_PAGE_SIZE;
    if (chunk_end > hit->end) chunk_end = hit->end;
    size_t chunk_sz = (size_t)(chunk_end - chunk_start);

    if (!plat_vm_commit((void *)(uintptr_t)chunk_start, chunk_sz, orbis_prot_to_plat(p))) {
        LOG_ERROR_MSG(LOG_CAT_VMEM,
                      "Demand commit failed at 0x%llx (size=0x%zx, name=%s)",
                      (unsigned long long)chunk_start, chunk_sz, hit->name);
        unlock_vm(vm);
        return false;
    }

    tl_vmem_race_page = 0;
    tl_vmem_race_streak = 0;
    atomic_fetch_add_explicit(&vm->demand_faults, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&vm->demand_committed_bytes, (uint64_t)chunk_sz, memory_order_relaxed);
    unlock_vm(vm);
    return true;
}

void hle_vmem_destroy(VmemManager *vm) {
    if (!vm || !vm->initialized) return;
    lock_vm(vm);
    atomic_fetch_add_explicit(&vm->mapping_gen, 1, memory_order_release);
    free(vm->direct_allocs);
    free(vm->mappings);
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
            (void)plat_vm_decommit((void *)(uintptr_t)m.start, (size_t)seg_len);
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
            (void)plat_vm_decommit((void *)(uintptr_t)start, (size_t)seg_len);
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
            (void)plat_vm_decommit((void *)(uintptr_t)start, (size_t)seg_len);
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
            (void)plat_vm_decommit((void *)(uintptr_t)m.start, (size_t)seg_len);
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

        if (!vm->demand_paging) {
            if (!plat_vm_protect((void *)(uintptr_t)ov_start, (size_t)(ov_end - ov_start), new_prot)) {
                unlock_vm(vm);
                return ORBIS_KERNEL_ERROR_EACCES;
            }
        } else {
            uint64_t cur = ov_start;
            while (cur < ov_end) {
                PlatVmRegionInfo vi;
                if (!plat_vm_query((const void *)(uintptr_t)cur, &vi) || vi.size == 0) {
                    unlock_vm(vm);
                    return ORBIS_KERNEL_ERROR_EACCES;
                }
                uint64_t reg_end = vi.base + vi.size;
                if (reg_end > ov_end) reg_end = ov_end;
                if (vi.committed) {
                    if (!plat_vm_protect((void *)(uintptr_t)cur,
                                         (size_t)(reg_end - cur), new_prot)) {
                        unlock_vm(vm);
                        return ORBIS_KERNEL_ERROR_EACCES;
                    }
                }
                cur = reg_end;
            }
        }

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

typedef struct VmemTlsCacheEntry {
    const VmemManager *vm;
    uint64_t gen;
    uint64_t start;
    uint64_t end;
} VmemTlsCacheEntry;

static _Thread_local VmemTlsCacheEntry tl_vmem_cache[4];
static _Thread_local uint32_t tl_vmem_cache_next = 0;

bool hle_vmem_is_mapped(VmemManager *vm, uintptr_t addr, uint64_t size) {
    if (!vm || !vm->initialized || size == 0) return false;
    uint64_t cur = (uint64_t)addr;
    uint64_t end = cur + size;
    if (end < cur) return false;

    /* Lock-free fast path against generation-guarded TLS cache */
    uint64_t gen = atomic_load_explicit(&vm->mapping_gen, memory_order_acquire);
    for (uint32_t i = 0; i < 4u; ++i) {
        if (tl_vmem_cache[i].vm == vm && tl_vmem_cache[i].gen == gen &&
            cur >= tl_vmem_cache[i].start && end <= tl_vmem_cache[i].end) {
            return true;
        }
    }

    const uint32_t readable_mask = ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE |
                                   ORBIS_PROT_GPU_READ | ORBIS_PROT_GPU_WRITE;
    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= cur) lo = mid + 1u;
        else hi = mid;
    }
    bool first = true;
    uint64_t cache_start = 0, cache_end = 0;
    for (size_t i = lo; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->end <= cur) continue;
        if (m->start > cur) break;
        if ((m->prot & readable_mask) == 0u) break;
        cur = m->end;
        if (cur >= end) {
            if (first) {
                cache_start = m->start;
                cache_end = m->end;
                uint64_t cur_gen = atomic_load_explicit(&vm->mapping_gen, memory_order_relaxed);
                uint32_t slot = tl_vmem_cache_next & 3u;
                tl_vmem_cache_next++;
                tl_vmem_cache[slot].vm = vm;
                tl_vmem_cache[slot].gen = cur_gen;
                tl_vmem_cache[slot].start = cache_start;
                tl_vmem_cache[slot].end = cache_end;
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

    lock_vm(vm);
    bool any_overlap = false;
    for (size_t i = 0; i < vm->mapping_count; ++i) {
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

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= start) lo = mid + 1u;
        else hi = mid;
    }
    for (size_t i = lo; i < vm->mapping_count; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->start >= end) break;
        if (m->end <= start) continue;

        uint64_t a = (m->start > start) ? m->start : start;
        uint64_t b = (m->end < end) ? m->end : end;
        if (a >= b) continue;

        uint32_t guest_plat = orbis_prot_to_plat(m->prot);
        uint32_t want_plat = PLAT_PROT_NONE;
        if (allow_read) want_plat |= PLAT_PROT_READ;
        if (allow_write) want_plat |= (PLAT_PROT_READ | PLAT_PROT_WRITE);
        if (guest_plat & PLAT_PROT_EXEC) want_plat |= PLAT_PROT_EXEC;
        uint32_t eff_plat = guest_plat & want_plat;

        if (!vm->demand_paging) {
            (void)plat_vm_protect((void *)(uintptr_t)a, (size_t)(b - a), eff_plat);
        } else {
            uint64_t cur = a;
            while (cur < b) {
                PlatVmRegionInfo vi;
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
                    atomic_fetch_add_explicit(&vm->demand_committed_bytes,
                                              (uint64_t)chunk, memory_order_relaxed);
                }
                (void)plat_vm_protect((void *)(uintptr_t)cur, chunk, eff_plat);
                cur = reg_end;
            }
        }
    }
    unlock_vm(vm);
}

bool hle_vmem_region(VmemManager *vm, uintptr_t addr,
                     uintptr_t *out_start, uintptr_t *out_end, bool *out_mapped) {
    if (!vm || !vm->initialized || !out_start || !out_end || !out_mapped) return false;
    uint64_t q = (uint64_t)addr;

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
    if (m->start <= q) {
        *out_start = (uintptr_t)m->start;
        *out_end = (uintptr_t)m->end;
        *out_mapped = true;
    } else {
        *out_start = (lo > 0) ? (uintptr_t)vm->mappings[lo - 1u].end : 0u;
        *out_end = (uintptr_t)m->start;
        *out_mapped = false;
    }
    unlock_vm(vm);
    return true;
}

uint64_t hle_vmem_clamp(VmemManager *vm, uintptr_t addr, uint64_t size) {
    if (!vm || !vm->initialized || size == 0) return 0u;
    uint64_t start = (uint64_t)addr;
    uint64_t length = 0u;

    lock_vm(vm);
    size_t lo = 0, hi = vm->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (vm->mappings[mid].end <= start) lo = mid + 1u;
        else hi = mid;
    }
    for (size_t i = lo; i < vm->mapping_count && length < size; ++i) {
        const VmemMapping *m = &vm->mappings[i];
        if (m->start > start + length) break;
        if (m->end <= start) continue;
        length = m->end - start;
    }
    unlock_vm(vm);
    return (length < size) ? length : size;
}

bool hle_vmem_write_backing(VmemManager *vm, uintptr_t addr, const void *data, uint64_t size) {
    if (!vm || !vm->initialized || (!data && size > 0)) return false;
    if (size == 0) return true;
    uint64_t start = (uint64_t)addr;
    uint64_t end = start + size;
    if (end < start) return false;

    if (!hle_vmem_is_mapped(vm, addr, size)) return false;
    if (!hle_vmem_ensure_committed(vm, (const void *)addr, size, false)) return false;

#ifdef _WIN32
    uint64_t cur = start;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)(uintptr_t)cur, &mbi, sizeof(mbi)) == 0 ||
            mbi.RegionSize == 0 || mbi.State != MEM_COMMIT) {
            return false;
        }
        uint64_t reg_end = (uint64_t)(uintptr_t)mbi.BaseAddress + (uint64_t)mbi.RegionSize;
        if (reg_end > end) reg_end = end;
        if (reg_end <= cur) return false;
        size_t chunk = (size_t)(reg_end - cur);
        DWORD old_prot = 0;
        bool need_restore = ((mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0);
        if (need_restore) {
            if (!VirtualProtect((LPVOID)(uintptr_t)cur, chunk, PAGE_READWRITE, &old_prot)) {
                return false;
            }
        }
        memcpy((void *)(uintptr_t)cur, (const uint8_t *)data + (cur - start), chunk);
        if (need_restore) {
            DWORD tmp = 0;
            (void)VirtualProtect((LPVOID)(uintptr_t)cur, chunk, old_prot, &tmp);
        }
        cur = reg_end;
    }
    return true;
#else
    memcpy((void *)addr, data, (size_t)size);
    return true;
#endif
}
