#include "core/log.h"
#include "cpu/cpu_patch.h"
#include "loader/self_elf.h"
#include "test_check.h"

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

int main(void) {
    log_init(LOG_INFO, false);
    test_cpuid();
    test_sse4a_evaluators();
    test_zydis_scan_and_patch();
    test_optional_live_eboot_scan();
    LOG_INFO_MSG(LOG_CAT_CORE, "test_cpu_patch_zydis PASSED");
    return 0;
}
