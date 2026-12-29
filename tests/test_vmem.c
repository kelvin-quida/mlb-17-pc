#include "core/log.h"
#include "core/orbis_error.h"
#include "hle/vmem.h"
#include "test_check.h"

typedef struct GpuHookStats {
    uint32_t map_calls;
    uint32_t unmap_calls;
    uintptr_t last_map_addr;
    uint64_t last_map_size;
    uintptr_t last_unmap_addr;
    uint64_t last_unmap_size;
} GpuHookStats;

static void test_gpu_on_map(uintptr_t addr, uint64_t size, void *udata) {
    GpuHookStats *st = (GpuHookStats *)udata;
    st->map_calls++;
    st->last_map_addr = addr;
    st->last_map_size = size;
}

static void test_gpu_on_unmap(uintptr_t addr, uint64_t size, void *udata) {
    GpuHookStats *st = (GpuHookStats *)udata;
    st->unmap_calls++;
    st->last_unmap_addr = addr;
    st->last_unmap_size = size;
}

int main(void) {
    log_init(LOG_INFO, false);
    VmemManager vm;
    TEST_CHECK(hle_vmem_init(&vm, 64 * 1024 * 1024, 32 * 1024 * 1024) == ORBIS_OK);

    /* Unaligned allocation must fail */
    uint64_t off = 0;
    TEST_CHECK(hle_allocate_direct_memory(&vm, 0, 0, 4096, 65536, 0, &off) == ORBIS_KERNEL_ERROR_EINVAL);

    /* Allocate and map direct memory */
    uint64_t off1 = 0, off2 = 0;
    TEST_CHECK(hle_allocate_direct_memory(&vm, 0, 0, 2 * 1024 * 1024, 65536, 0, &off1) == ORBIS_OK);
    TEST_CHECK(hle_allocate_direct_memory(&vm, 0, 0, 1 * 1024 * 1024, 65536, 0, &off2) == ORBIS_OK);
    TEST_CHECK(off1 != off2);

    void *addr1 = NULL;
    TEST_CHECK(hle_map_direct_memory(&vm, &addr1, 2 * 1024 * 1024,
                                     ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                     off1, 65536, "test_direct") == ORBIS_OK);
    TEST_CHECK(addr1 != NULL);
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)addr1, 2 * 1024 * 1024));

    uint32_t *p = (uint32_t *)addr1;
    p[0] = 0xDEADBEEFu;
    TEST_CHECK(p[0] == 0xDEADBEEFu);

    /* Overlap mapping at same address must fail with EEXIST */
    void *dup = addr1;
    TEST_CHECK(hle_map_flexible_memory(&vm, &dup, 65536,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "overlap") == ORBIS_KERNEL_ERROR_EEXIST);

    /* Query & protect */
    VmemQueryResult q;
    TEST_CHECK(hle_virtual_query(&vm, addr1, &q) == ORBIS_OK);
    TEST_CHECK(q.is_mapped && q.kind == VMEM_KIND_DIRECT);
    TEST_CHECK(hle_mprotect(&vm, addr1, 65536, ORBIS_PROT_CPU_READ) == ORBIS_OK);
    TEST_CHECK(hle_virtual_query(&vm, addr1, &q) == ORBIS_OK);
    TEST_CHECK(q.prot == ORBIS_PROT_CPU_READ);
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)addr1, 65536));

    /* ORBIS_PROT_NONE mapping must fail readable is_mapped check */
    void *none_addr = NULL;
    TEST_CHECK(hle_map_flexible_memory(&vm, &none_addr, 65536, 0u, "prot_none") == ORBIS_OK);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)none_addr, 65536));
    TEST_CHECK(hle_munmap(&vm, none_addr, 65536) == ORBIS_OK);

    /* Unmapped range past addr1 must fail is_mapped check */
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)addr1 + 2 * 1024 * 1024, 65536));
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)addr1, 2 * 1024 * 1024 + 65536));

    /* Memory pool expand/commit bounds */
    void *pool_addr = NULL;
    TEST_CHECK(hle_pool_commit(&vm, &pool_addr, 65536,
                               ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE) == ORBIS_KERNEL_ERROR_ENOMEM);
    TEST_CHECK(hle_pool_expand(&vm, 128 * 1024) == ORBIS_OK);
    TEST_CHECK(hle_pool_commit(&vm, &pool_addr, 65536,
                               ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE) == ORBIS_OK);
    TEST_CHECK(hle_pool_commit(&vm, &pool_addr, 128 * 1024,
                               ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE) == ORBIS_KERNEL_ERROR_ENOMEM);
    TEST_CHECK(hle_pool_decommit(&vm, pool_addr, 65536) == ORBIS_OK);

    /* Partial mprotect must split the mapping without corrupting prefix/suffix. */
    void *split_addr = NULL;
    TEST_CHECK(hle_map_direct_memory(&vm, &split_addr, 2 * 1024 * 1024,
                                     ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                     off1, 65536, "split_test") == ORBIS_OK);
    uint8_t *sb = (uint8_t *)split_addr;
    TEST_CHECK(hle_mprotect(&vm, sb + 65536, 65536, ORBIS_PROT_CPU_READ) == ORBIS_OK);
    TEST_CHECK(hle_virtual_query(&vm, sb, &q) == ORBIS_OK);
    TEST_CHECK(q.prot == (ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE) && q.end == (uint64_t)(uintptr_t)(sb + 65536));
    TEST_CHECK(hle_virtual_query(&vm, sb + 65536, &q) == ORBIS_OK);
    TEST_CHECK(q.prot == ORBIS_PROT_CPU_READ && q.start == (uint64_t)(uintptr_t)(sb + 65536) && q.end == (uint64_t)(uintptr_t)(sb + 131072));
    TEST_CHECK(hle_virtual_query(&vm, sb + 131072, &q) == ORBIS_OK);
    TEST_CHECK(q.prot == (ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE) && q.start == (uint64_t)(uintptr_t)(sb + 131072));

    /* Demand-paging concurrent commit race check */
    hle_vmem_set_demand_paging(&vm, true);
    /* Already-committed RW prefix accepts concurrent race retry up to loop guard (8), then rejects */
    bool race_ok = false;
    for (int k = 0; k < 8; ++k) {
        race_ok = hle_vmem_handle_page_fault(&vm, (uintptr_t)sb, true);
        TEST_CHECK(race_ok);
    }
    TEST_CHECK(!hle_vmem_handle_page_fault(&vm, (uintptr_t)sb, true));
    /* Already-committed RO middle must immediately reject write fault */
    TEST_CHECK(!hle_vmem_handle_page_fault(&vm, (uintptr_t)(sb + 65536), true));
    hle_vmem_set_demand_paging(&vm, false);

    /* Multi-mapping munmap across split 2 MiB range must remove all 3 pieces */
    TEST_CHECK(hle_munmap(&vm, split_addr, 2 * 1024 * 1024) == ORBIS_OK);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)split_addr, 2 * 1024 * 1024));

    /* Step 28E: hle_vmem_is_mapped TLS cache & mapping_gen invalidation */
    void *tls_addr = NULL;
    TEST_CHECK(hle_map_flexible_memory(&vm, &tls_addr, 65536,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "tls_cache_test") == ORBIS_OK);
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));
    uint64_t gen_before_mprot = atomic_load(&vm.mapping_gen);
    TEST_CHECK(hle_mprotect(&vm, tls_addr, 65536, 0u) == ORBIS_OK);
    TEST_CHECK(atomic_load(&vm.mapping_gen) > gen_before_mprot);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));
    TEST_CHECK(hle_mprotect(&vm, tls_addr, 65536, ORBIS_PROT_CPU_READ) == ORBIS_OK);
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));
    TEST_CHECK(hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));
    uint64_t gen_before_unmap = atomic_load(&vm.mapping_gen);
    TEST_CHECK(hle_munmap(&vm, tls_addr, 65536) == ORBIS_OK);
    TEST_CHECK(atomic_load(&vm.mapping_gen) > gen_before_unmap);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)tls_addr, 65536));

    /* GPU page-tracking hooks: replay + map/unmap + region + clamp + gpu_protect + write_backing */
    GpuHookStats ghs = { 0 };
    hle_vmem_set_gpu_hooks(&vm, test_gpu_on_map, test_gpu_on_unmap, NULL, &ghs);
    TEST_CHECK(ghs.map_calls >= 1u);

    uint32_t pre_maps = ghs.map_calls;
    void *gp_addr = NULL;
    TEST_CHECK(hle_map_flexible_memory(&vm, &gp_addr, 131072,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "gpu_hook_test") == ORBIS_OK);
    TEST_CHECK(ghs.map_calls == pre_maps + 1u);
    TEST_CHECK(ghs.last_map_addr == (uintptr_t)gp_addr && ghs.last_map_size == 131072);

    uintptr_t rs = 0, re = 0;
    bool rm = false;
    TEST_CHECK(hle_vmem_region(&vm, (uintptr_t)gp_addr + 4096, &rs, &re, &rm));
    TEST_CHECK(rm && rs == (uintptr_t)gp_addr && re == (uintptr_t)gp_addr + 131072);
    /* Repeat hit exercises TLS cache for region & clamp. */
    TEST_CHECK(hle_vmem_region(&vm, (uintptr_t)gp_addr + 8192, &rs, &re, &rm));
    TEST_CHECK(rm && rs == (uintptr_t)gp_addr && re == (uintptr_t)gp_addr + 131072);
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 65536, 131072) == 65536);
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 65536, 131072) == 65536);
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 4096, 32768) == 32768);

    /* Adjacent contiguous mappings must merge in clamp fast-path. */
    void *adj_addr = (uint8_t *)gp_addr + 131072;
    TEST_CHECK(hle_map_flexible_memory(&vm, &adj_addr, 65536,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "gpu_adj_test") == ORBIS_OK);
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 65536, 262144) == 131072);
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 65536, 262144) == 131072);
    TEST_CHECK(hle_munmap(&vm, adj_addr, 65536) == ORBIS_OK);
    /* After unmap (mapping_gen bumped), clamp/region must reflect old boundary. */
    TEST_CHECK(hle_vmem_clamp(&vm, (uintptr_t)gp_addr + 65536, 262144) == 65536);
    TEST_CHECK(hle_vmem_region(&vm, (uintptr_t)gp_addr + 4096, &rs, &re, &rm));
    TEST_CHECK(rm && rs == (uintptr_t)gp_addr && re == (uintptr_t)gp_addr + 131072);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)gp_addr + 131072, 65536));
    if (hle_vmem_region(&vm, (uintptr_t)gp_addr + 131072, &rs, &re, &rm)) {
        TEST_CHECK(!rm);
        TEST_CHECK(hle_vmem_region(&vm, (uintptr_t)gp_addr + 131072, &rs, &re, &rm));
        TEST_CHECK(!rm);
    }

    /* Fast-path gpu_protect on already committed pages. */
    hle_vmem_gpu_protect(&vm, (uintptr_t)gp_addr, 65536, true, false);
    const uint32_t wb_fast = 0xCAFEBABEu;
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)gp_addr, &wb_fast, sizeof(wb_fast)));
    /* Same value on RO page should succeed via no-op skip without VirtualProtect toggle. */
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)gp_addr, &wb_fast, sizeof(wb_fast)));
    TEST_CHECK(*(const uint32_t *)gp_addr == wb_fast);
    hle_vmem_gpu_protect(&vm, (uintptr_t)gp_addr, 65536, true, true);
    /* P1 #9: write_backing on committed RW page (1st & 2nd write exercise fast path). */
    const uint32_t wb_rw1 = 0x11223344u;
    const uint32_t wb_rw2 = 0x55667788u;
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)gp_addr, &wb_rw1, sizeof(wb_rw1)));
    TEST_CHECK(*(const uint32_t *)gp_addr == wb_rw1);
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)gp_addr, &wb_rw2, sizeof(wb_rw2)));
    TEST_CHECK(*(const uint32_t *)gp_addr == wb_rw2);

    /* P1 #9: write_backing crossing a 4 KiB page boundary (both RW, then 2nd page RO). */
    uint8_t cross_rw[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t cross_mix[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    uint8_t *cross_ptr = (uint8_t *)gp_addr + 4092;
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)cross_ptr, cross_rw, sizeof(cross_rw)));
    TEST_CHECK(cross_ptr[0] == 1 && cross_ptr[3] == 4 && cross_ptr[4] == 5 && cross_ptr[7] == 8);
    hle_vmem_gpu_protect(&vm, (uintptr_t)gp_addr + 4096, 4096, true, false);
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)cross_ptr, cross_mix, sizeof(cross_mix)));
    TEST_CHECK(cross_ptr[0] == 9 && cross_ptr[3] == 12 && cross_ptr[4] == 13 && cross_ptr[7] == 16);
    hle_vmem_gpu_protect(&vm, (uintptr_t)gp_addr + 4096, 4096, true, true);

    /* Demand-paged gpu_protect commits reserved pages safely before VirtualProtect. */
    hle_vmem_set_demand_paging(&vm, true);
    void *dp_gp = NULL;
    TEST_CHECK(hle_map_flexible_memory(&vm, &dp_gp, 65536,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "gpu_dp_test") == ORBIS_OK);
    hle_vmem_gpu_protect(&vm, (uintptr_t)dp_gp, 65536, true, false);
    /* GPU write-watch fault on committed RO page must return false lock-free (page_flags fast skip). */
    TEST_CHECK(!hle_vmem_handle_page_fault(&vm, (uintptr_t)dp_gp, true));
    const uint32_t wb_val = 0x13579BDFu;
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)dp_gp, &wb_val, sizeof(wb_val)));
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)dp_gp, &wb_val, sizeof(wb_val)));
    TEST_CHECK(*(const uint32_t *)dp_gp == wb_val);
    /* Verify page_flags fast skip still returns false without altering page contents. */
    TEST_CHECK(!hle_vmem_handle_page_fault(&vm, (uintptr_t)dp_gp, true));
    TEST_CHECK(*(const uint32_t *)dp_gp == wb_val);
    hle_vmem_gpu_protect(&vm, (uintptr_t)dp_gp, 65536, true, true);
    *(uint32_t *)dp_gp = 0x2468ACE0u;
    TEST_CHECK(*(const uint32_t *)dp_gp == 0x2468ACE0u);
    const uint32_t wb_dp_rw = 0xA1B2C3D4u;
    TEST_CHECK(hle_vmem_write_backing(&vm, (uintptr_t)dp_gp, &wb_dp_rw, sizeof(wb_dp_rw)));
    TEST_CHECK(*(const uint32_t *)dp_gp == wb_dp_rw);

    /* Freshly reserved demand-paged page must commit lock-free in handle_page_fault. */
    void *dp_fault = NULL;
    TEST_CHECK(hle_map_flexible_memory(&vm, &dp_fault, 65536,
                                       ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                       "gpu_dp_fault_test") == ORBIS_OK);
    TEST_CHECK(hle_vmem_handle_page_fault(&vm, (uintptr_t)dp_fault, true));
    *(uint32_t *)dp_fault = 0x55AA55AAu;
    TEST_CHECK(*(const uint32_t *)dp_fault == 0x55AA55AAu);
    TEST_CHECK(hle_munmap(&vm, dp_fault, 65536) == ORBIS_OK);
    hle_vmem_set_demand_paging(&vm, false);

    uint32_t pre_unmaps = ghs.unmap_calls;
    TEST_CHECK(hle_munmap(&vm, dp_gp, 65536) == ORBIS_OK);
    TEST_CHECK(hle_munmap(&vm, gp_addr, 131072) == ORBIS_OK);
    TEST_CHECK(ghs.unmap_calls == pre_unmaps + 2u);
    hle_vmem_set_gpu_hooks(&vm, NULL, NULL, NULL, NULL);

    /* Cleanup */
    TEST_CHECK(hle_munmap(&vm, addr1, 2 * 1024 * 1024) == ORBIS_OK);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)addr1, 65536));
    TEST_CHECK(hle_release_direct_memory(&vm, off1, 2 * 1024 * 1024) == ORBIS_OK);
    TEST_CHECK(hle_release_direct_memory(&vm, off2, 1 * 1024 * 1024) == ORBIS_OK);
    hle_vmem_destroy(&vm);

    LOG_INFO_MSG(LOG_CAT_VMEM, "test_vmem PASSED");
    return 0;
}
