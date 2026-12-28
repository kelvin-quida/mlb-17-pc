#include "core/log.h"
#include "cpu/cpu_patch.h"
#include "cpu/red_zone.h"
#include "loader/self_elf.h"
#include "test_check.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_cpuid(void) {
    CpuFeatures f;
    cpu_detect_features(&f);
    TEST_CHECK(f.vendor[0] != '\0');
    TEST_CHECK(f.sse4_1 && f.sse4_2);
    LOG_INFO_MSG(LOG_CAT_CORE,
                 "Host CPU: vendor=%s sse4a=%d avx2=%d bmi1=%d movbe=%d popcnt=%d lzcnt=%d",
                 f.vendor, f.sse4a, f.avx2, f.bmi1, f.movbe, f.popcnt, f.lzcnt);
}

static void test_sse4a_evaluators(void) {
    /* EXTRQ imm: extract 8 bits starting at bit 8 */
    uint64_t d1[2] = { 0x1122334455667788ULL, 0xAABBCCDDEEFF0011ULL };
    cpu_eval_extrq_imm(d1, 8, 8);
    TEST_CHECK(d1[0] == 0x77ULL && d1[1] == 0ULL);

    /* EXTRQ imm: length == 0 means 64 bits */
    uint64_t d2[2] = { 0x0123456789ABCDEFULL, 0xFFFFFFFFFFFFFFFFULL };
    cpu_eval_extrq_imm(d2, 0, 0);
    TEST_CHECK(d2[0] == 0x0123456789ABCDEFULL && d2[1] == 0ULL);

    /* EXTRQ reg: src[0] = (index << 8) | length */
    uint64_t d3[2] = { 0x1122334455667788ULL, 0ULL };
    uint64_t s3[2] = { (16u << 8) | 12u, 0ULL };
    cpu_eval_extrq_reg(d3, s3);
    TEST_CHECK(d3[0] == 0x566ULL && d3[1] == 0ULL);

    /* INSERTQ imm: insert low 8 bits of src into dst[15:8] */
    uint64_t d4[2] = { 0x1122334455667788ULL, 0x1234ULL };
    uint64_t s4[2] = { 0x00000000000000AAULL, 0ULL };
    cpu_eval_insertq_imm(d4, s4, 8, 8);
    TEST_CHECK(d4[0] == 0x112233445566AA88ULL && d4[1] == 0ULL);

    /* INSERTQ reg: src[1] = (index << 8) | length */
    uint64_t d5[2] = { 0x00000000FFFF0000ULL, 0ULL };
    uint64_t s5[2] = { 0xBEEFULL, (4u << 8) | 16u };
    cpu_eval_insertq_reg(d5, s5);
    TEST_CHECK(d5[0] == 0x00000000FFFBEEF0ULL && d5[1] == 0ULL);
}

static void test_zydis_scan_and_patch(void) {
    /* Synthetic x86-64 stream:
     *   66 0F 78 C0 08 04   extrq   xmm0, 8, 4
     *   66 0F 79 C1         extrq   xmm0, xmm1
     *   F2 0F 78 C1 08 04   insertq xmm0, xmm1, 8, 4
     *   F2 0F 79 C1         insertq xmm0, xmm1
     *   C4 E2 70 F7 C1      bextr   eax, ecx, ecx
     *   0F 38 F0 C1         movbe   eax, dword ptr [rcx]
     *   C3                  ret */
    uint8_t code[] = {
        0x66, 0x0F, 0x78, 0xC0, 0x08, 0x04,
        0x66, 0x0F, 0x79, 0xC1,
        0xF2, 0x0F, 0x78, 0xC1, 0x08, 0x04,
        0xF2, 0x0F, 0x79, 0xC1,
        0xC4, 0xE2, 0x70, 0xF7, 0xC1,
        0x0F, 0x38, 0xF0, 0x01,
        0xC3
    };

    CpuScanReport rep;
    TEST_CHECK(cpu_scan_x64_code(code, sizeof(code), &rep));
    TEST_CHECK(rep.decoded_instructions == 7);
    TEST_CHECK(rep.invalid_bytes == 0);
    TEST_CHECK(rep.extrq_imm == 1 && rep.extrq_reg == 1);
    TEST_CHECK(rep.insertq_imm == 1 && rep.insertq_reg == 1);
    TEST_CHECK(rep.bextr == 1 && rep.movbe == 1);

    CpuPatchStats st;
    TEST_CHECK(cpu_patch_sse4a_buffer(code, sizeof(code), true, &st));
    TEST_CHECK(st.sites_patched == 4 && st.sites_count == 4);
    TEST_CHECK(st.sites[0].kind == CPU_PATCH_EXTRQ_IMM && st.sites[0].imm_len == 8 && st.sites[0].imm_idx == 4);
    TEST_CHECK(st.sites[1].kind == CPU_PATCH_EXTRQ_REG && st.sites[1].dst_xmm == 0 && st.sites[1].src_xmm == 1);
    TEST_CHECK(st.sites[2].kind == CPU_PATCH_INSERTQ_IMM && st.sites[2].imm_len == 8 && st.sites[2].imm_idx == 4);
    TEST_CHECK(st.sites[3].kind == CPU_PATCH_INSERTQ_REG);
    TEST_CHECK(code[0] == 0xCCu && code[5] == 0x90u);
    TEST_CHECK(code[sizeof(code) - 1] == 0xC3u); /* RET untouched */
    cpu_patch_stats_destroy(&st);
}

static void test_optional_live_eboot_scan(void) {
    const char *game_dir = getenv("MLB17_GAME_DIR");
    if (!game_dir || !*game_dir) return;

    char path[512];
    snprintf(path, sizeof(path), "%s/eboot.bin", game_dir);
    SelfImage img;
    TEST_CHECK(self_load_file(path, &img) == LOADER_OK);
    TEST_CHECK(img.segment_count >= 1 && img.segments[0].data != NULL);

    /* Scan the first 2 MiB of eboot PT_LOAD[0] with Zydis (fast CI-friendly verification) */
    size_t scan_sz = (size_t)img.segments[0].filesz;
    if (scan_sz > 2u * 1024u * 1024u) scan_sz = 2u * 1024u * 1024u;
    CpuScanReport rep;
    TEST_CHECK(cpu_scan_x64_code(img.segments[0].data, scan_sz, &rep));
    LOG_INFO_MSG(LOG_CAT_CORE,
                 "Zydis MLB17 eboot scan (first 2 MiB): ins=%llu invalid=%llu extrq=%llu/%llu insertq=%llu/%llu bextr=%llu movbe=%llu",
                 (unsigned long long)rep.decoded_instructions,
                 (unsigned long long)rep.invalid_bytes,
                 (unsigned long long)rep.extrq_imm, (unsigned long long)rep.extrq_reg,
                 (unsigned long long)rep.insertq_imm, (unsigned long long)rep.insertq_reg,
                 (unsigned long long)rep.bextr, (unsigned long long)rep.movbe);
    self_image_destroy(&img);
}

#ifdef _WIN32
typedef struct RzTestVehState {
    CpuRedZone *rz;
    uint8_t *target_page;
    uint64_t last_fault_rip;
    uint32_t faults_seen;
} RzTestVehState;

static RzTestVehState g_rz_test_state;

static LONG CALLBACK rz_test_veh(EXCEPTION_POINTERS *ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        uint8_t *fault_addr = (uint8_t *)(uintptr_t)er->ExceptionInformation[1];
        if (fault_addr >= g_rz_test_state.target_page &&
            fault_addr < g_rz_test_state.target_page + 4096) {
            DWORD old_prot = 0;
            (void)VirtualProtect(g_rz_test_state.target_page, 4096, PAGE_READWRITE, &old_prot);
            g_rz_test_state.last_fault_rip = (uint64_t)ep->ContextRecord->Rip;
            g_rz_test_state.faults_seen++;
            cpu_red_zone_on_fault_handled(g_rz_test_state.rz, g_rz_test_state.last_fault_rip);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

typedef uint64_t (*RzLeafTestFn)(uint32_t *target);

static void test_red_zone_veh_preservation(void) {
    const uint64_t img_sz = 64u * 1024u;
    uint8_t *img = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)img_sz,
                                           MEM_RESERVE | MEM_COMMIT,
                                           PAGE_EXECUTE_READWRITE);
    uint8_t *target = (uint8_t *)VirtualAlloc(NULL, 4096,
                                              MEM_RESERVE | MEM_COMMIT,
                                              PAGE_READONLY);
    TEST_CHECK(img != NULL && target != NULL);

    /* Leaf function at offset 0x100 (Win64 ABI: rcx = uint32_t *target):
     *   movabs rax, 0x1122334455667788
     *   mov [rsp - 0x18], rax
     *   movabs rdx, 0xCAFEBABEDEADBEEF
     *   mov [rsp - 0x10], rdx
     *   mov dword ptr [rcx], 0x42      ; triggers PAGE_READONLY write fault
     *   mov rax, [rsp - 0x18]
     *   mov rdx, [rsp - 0x10]
     *   xor rax, rdx
     *   ret */
    const uint8_t fn_code[] = {
        0x48, 0xB8, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
        0x48, 0x89, 0x44, 0x24, 0xE8,
        0x48, 0xBA, 0xEF, 0xBE, 0xAD, 0xDE, 0xBE, 0xBA, 0xFE, 0xCA,
        0x48, 0x89, 0x54, 0x24, 0xF0,
        0xC7, 0x01, 0x42, 0x00, 0x00, 0x00,
        0x48, 0x8B, 0x44, 0x24, 0xE8,
        0x48, 0x8B, 0x54, 0x24, 0xF0,
        0x48, 0x31, 0xD0,
        0xC3
    };
    const uint64_t fn_off = 0x100u;
    memcpy(img + fn_off, fn_code, sizeof(fn_code));

    /* Minimal valid .eh_frame (CIE at 0x1000, FDE at 0x1020) and .eh_frame_hdr at 0x1040. */
    const uint64_t cie_off = 0x1000u;
    const uint8_t cie[] = {
        0x10, 0x00, 0x00, 0x00, /* length = 16 */
        0x00, 0x00, 0x00, 0x00, /* CIE id = 0 */
        0x01,                   /* version = 1 */
        'z', 'R', 0x00,         /* augmentation = "zR" */
        0x01,                   /* code alignment = 1 */
        0x78,                   /* data alignment = -8 (SLEB128) */
        0x10,                   /* return address reg = 16 */
        0x01,                   /* augmentation data length = 1 */
        0x1b,                   /* fde_encoding = DW_EH_PE_pcrel | DW_EH_PE_sdata4 */
        0x00, 0x00, 0x00        /* padding */
    };
    memcpy(img + cie_off, cie, sizeof(cie));

    const uint64_t fde_off = 0x1020u;
    int32_t cie_back = (int32_t)((fde_off + 4u) - cie_off);
    int32_t fn_rel = (int32_t)((int64_t)fn_off - (int64_t)(fde_off + 8u));
    int32_t fn_len = (int32_t)sizeof(fn_code);
    uint32_t fde_rec_len = 16u;
    memcpy(img + fde_off + 0, &fde_rec_len, 4);
    memcpy(img + fde_off + 4, &cie_back, 4);
    memcpy(img + fde_off + 8, &fn_rel, 4);
    memcpy(img + fde_off + 12, &fn_len, 4);

    const uint64_t hdr_off = 0x1040u;
    img[hdr_off + 0] = 0x01u; /* version */
    img[hdr_off + 1] = 0x1bu; /* eh_frame_ptr_enc */
    img[hdr_off + 2] = 0x03u; /* fde_count_enc */
    img[hdr_off + 3] = 0x3bu; /* table_enc */
    int32_t eh_ptr_rel = (int32_t)((int64_t)cie_off - (int64_t)(hdr_off + 4u));
    uint32_t fde_count = 1u;
    int32_t tbl_loc = (int32_t)((int64_t)fn_off - (int64_t)hdr_off);
    int32_t tbl_fde = (int32_t)((int64_t)fde_off - (int64_t)hdr_off);
    memcpy(img + hdr_off + 4, &eh_ptr_rel, 4);
    memcpy(img + hdr_off + 8, &fde_count, 4);
    memcpy(img + hdr_off + 12, &tbl_loc, 4);
    memcpy(img + hdr_off + 16, &tbl_fde, 4);

    CpuRedZone rz;
    cpu_red_zone_init(&rz);
    CpuRedZoneSegment segs[2] = {
        { 0x0000u, 0x1000u, 0x1000u, 5u }, /* RX code */
        { 0x1000u, 0x1000u, 0x1000u, 4u }  /* RO .eh_frame / .eh_frame_hdr */
    };
    CpuRedZoneStats st;
    TEST_CHECK(cpu_red_zone_patch_module(&rz, "test_mod", img, img_sz,
                                         segs, 2, hdr_off, 20u, &st));
    TEST_CHECK(st.functions_scanned == 1u);
    TEST_CHECK(st.red_zone_functions == 1u);
    TEST_CHECK(st.accesses_patched == 1u);
    TEST_CHECK(st.jumps_emitted == 1u);

    memset(&g_rz_test_state, 0, sizeof(g_rz_test_state));
    g_rz_test_state.rz = &rz;
    g_rz_test_state.target_page = target;
    PVOID veh = AddVectoredExceptionHandler(1, rz_test_veh);
    TEST_CHECK(veh != NULL);

    RzLeafTestFn fn = (RzLeafTestFn)(uintptr_t)(img + fn_off);
    uint64_t got = fn((uint32_t *)target);

    (void)RemoveVectoredExceptionHandler(veh);

    TEST_CHECK(g_rz_test_state.faults_seen == 1u);
    TEST_CHECK(*(const uint32_t *)target == 0x42u);
    TEST_CHECK(got == (0x1122334455667788ULL ^ 0xCAFEBABEDEADBEEFULL));
    TEST_CHECK(atomic_load(&rz.faults_kept) == 1u);

    const char *lk_mod = NULL;
    uint64_t lk_off = 0;
    TEST_CHECK(cpu_red_zone_lookup_thunk(&rz, g_rz_test_state.last_fault_rip, &lk_mod, &lk_off));
    TEST_CHECK(lk_mod != NULL && strcmp(lk_mod, "test_mod") == 0);
    TEST_CHECK(lk_off == fn_off + 30u);

    cpu_red_zone_destroy(&rz);
    (void)VirtualFree(target, 0, MEM_RELEASE);
    (void)VirtualFree(img, 0, MEM_RELEASE);
}
#endif

int main(void) {
    log_init(LOG_INFO, false);
    test_cpuid();
    test_sse4a_evaluators();
    test_zydis_scan_and_patch();
#ifdef _WIN32
    test_red_zone_veh_preservation();
#endif
    test_optional_live_eboot_scan();
    LOG_INFO_MSG(LOG_CAT_CORE, "test_cpu_patch_zydis PASSED");
    return 0;
}
