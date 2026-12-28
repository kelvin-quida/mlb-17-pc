#include "core/log.h"
#include "core/orbis_error.h"
#include "hle/vmem.h"
#include "test_check.h"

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

    /* Cleanup */
    TEST_CHECK(hle_munmap(&vm, addr1, 2 * 1024 * 1024) == ORBIS_OK);
    TEST_CHECK(!hle_vmem_is_mapped(&vm, (uintptr_t)addr1, 65536));
    TEST_CHECK(hle_release_direct_memory(&vm, off1, 2 * 1024 * 1024) == ORBIS_OK);
    TEST_CHECK(hle_release_direct_memory(&vm, off2, 1 * 1024 * 1024) == ORBIS_OK);
    hle_vmem_destroy(&vm);

    LOG_INFO_MSG(LOG_CAT_VMEM, "test_vmem PASSED");
    return 0;
}
