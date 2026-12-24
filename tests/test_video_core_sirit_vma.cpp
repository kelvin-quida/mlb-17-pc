#include "core/log.h"
#include "gpu/gcn_recompiler.h"
#include "gpu/video_core.h"
#include "gpu/vk_context.h"
#include "gpu/vma_allocator.h"
#include "test_check.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static bool always_unmapped(void *ctx, uintptr_t addr, uint64_t size) {
    (void)ctx; (void)addr; (void)size;
    return false;
}

int main() {
    log_init(LOG_INFO, false);

    /* 1. Multi-instruction GCN (GFX7) compute kernel:
     *    data[i] = ((data[i] * 3) + 17) ^ 0x55
     *    v0 = gl_GlobalInvocationID.x (seeded by recompiler)
     *      buffer_load_dword  v1, v0, s[0:3], 0
     *      v_mul_i32_i24      v2, 3, v1
     *      v_add_i32          v3, 17, v2
     *      v_xor_b32          v4, 0x55, v3
     *      buffer_store_dword v4, v0, s[0:3], 0
     *      s_endpgm */
    const uint32_t gcn_kernel[] = {
        (0x38u << 26) | (0x14u << 18), (1u << 8) | 0u,
        (0x09u << 25) | (2u << 17) | (1u << 9) | 131u,
        (0x25u << 25) | (3u << 17) | (2u << 9) | 145u,
        (0x1Du << 25) | (4u << 17) | (3u << 9) | 255u, 0x55u,
        (0x38u << 26) | (0x1Cu << 18), (4u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };

    /* Verify Sirit emits valid SPIR-V 1.3 and passes spirv-val */
    GcnRecompileInput inp{ gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]), 64, 1, 1 };
    GcnRecompileOutput rec{};
    TEST_CHECK(gcn_recompile_cs_sirit(&inp, &rec));
    TEST_CHECK(rec.spv_word_count > 30 && rec.spv_words[0] == 0x07230203u);
    TEST_CHECK(rec.instruction_count == 6u);

#ifdef MLB17_SPIRV_VAL_PATH
    const char *spv_path = "test_sirit_gcn.spv";
    FILE *fp = std::fopen(spv_path, "wb");
    TEST_CHECK(fp != nullptr);
    TEST_CHECK(std::fwrite(rec.spv_words, sizeof(uint32_t), rec.spv_word_count, fp) == rec.spv_word_count);
    std::fclose(fp);
    char cmd[512];
    std::snprintf(cmd, sizeof(cmd), "\"\"%s\" --target-env vulkan1.3 \"%s\"\"", MLB17_SPIRV_VAL_PATH, spv_path);
    int vrc = std::system(cmd);
    std::remove(spv_path);
    TEST_CHECK(vrc == 0);
    LOG_INFO_MSG(LOG_CAT_GCN, "Sirit SPIR-V validated by spirv-val (%zu words, hash=0x%016llx)",
                 rec.spv_word_count, static_cast<unsigned long long>(rec.shader_hash));
#endif
    gcn_recompile_output_destroy(&rec);

    /* 2. Test 64-bit texture size overflow guard */
    uint64_t est = 0;
    TEST_CHECK(mlb_vma_check_image_limits(1920, 1080, 1, 4, &est) && est == 1920ULL * 1080ULL * 4ULL);
    TEST_CHECK(!mlb_vma_check_image_limits(0, 1080, 1, 4, &est));
    TEST_CHECK(!mlb_vma_check_image_limits(16385, 64, 1, 4, &est));
    TEST_CHECK(!mlb_vma_check_image_limits(16384, 16384, 1, 4, &est)); /* 1 GiB > 256 MiB */

    /* 3. Initialize Vulkan + VideoCore + VMA */
    VkContext vk{};
    TEST_CHECK(vk_ctx_init(&vk, true, "vc_test", 0, 0));
    VideoCore *vc = vc_create(&vk);
    TEST_CHECK(vc != nullptr);

    /* Test VMA image creation, rejection, and budget query */
    MlbVmaAllocator *vma = vc_get_vma(vc);
    MlbVmaImage img{};
    TEST_CHECK(mlb_vma_create_image_2d(vma, 256, 256, 4, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                       VK_IMAGE_USAGE_SAMPLED_BIT, &img));
    mlb_vma_destroy_image(vma, &img);
    TEST_CHECK(!mlb_vma_create_image_2d(vma, 16384, 16384, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                        VK_IMAGE_USAGE_SAMPLED_BIT, &img));
    MlbVmaBudget budget{};
    TEST_CHECK(mlb_vma_get_budget(vma, &budget) && budget.budget_bytes > 0);

    /* Test T# guard (valid vs oversized vs unmapped) */
    uint32_t valid_t[8]{ 0x00100000u, 0, (255u) | (255u << 14), 0, 0, 0, 0, 0 };
    uint32_t w = 0, h = 0, m = 0; uint64_t base = 0, bytes = 0;
    TEST_CHECK(vc_validate_tsharp(vc, valid_t, 4, &base, &w, &h, &m, &bytes));
    TEST_CHECK(w == 256 && h == 256 && m == 1 && bytes == 256ULL * 256ULL * 4ULL);

    uint32_t huge_t[8]{ 0x00100000u, 0, (16383u) | (16383u << 14), 0, 0, 0, 0, 0 };
    TEST_CHECK(!vc_validate_tsharp(vc, huge_t, 4, &base, &w, &h, &m, &bytes));

    vc_set_mapping_callback(vc, always_unmapped, nullptr);
    TEST_CHECK(!vc_validate_tsharp(vc, valid_t, 4, &base, &w, &h, &m, &bytes));
    vc_set_mapping_callback(vc, nullptr, nullptr);

    /* 4. End-to-end GPU execution of Sirit-recompiled GCN kernel (twice to verify caches) */
    constexpr size_t N = 64;
    uint32_t data[N];
    for (uint32_t i = 0; i < N; ++i) data[i] = i;

    double ms1 = 0.0, ms2 = 0.0;
    TEST_CHECK(vc_dispatch_gcn_cs(vc, gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]),
                                  64, 1, data, N, &ms1));
    for (uint32_t i = 0; i < N; ++i) {
        uint32_t expected = ((i * 3u) + 17u) ^ 0x55u;
        TEST_CHECK(data[i] == expected);
    }

    TEST_CHECK(vc_dispatch_gcn_cs(vc, gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]),
                                  64, 1, data, N, &ms2));
    for (uint32_t i = 0; i < N; ++i) {
        uint32_t step1 = ((i * 3u) + 17u) ^ 0x55u;
        uint32_t expected = ((step1 * 3u) + 17u) ^ 0x55u;
        TEST_CHECK(data[i] == expected);
    }

    VideoCoreStats st{};
    vc_get_stats(vc, &st);
    TEST_CHECK(st.shader_cache_misses == 1 && st.shader_cache_hits == 1);
    TEST_CHECK(st.pipeline_cache_misses == 1 && st.pipeline_cache_hits == 1);
    TEST_CHECK(st.buffer_cache_misses == 1 && st.buffer_cache_hits == 1);
    TEST_CHECK(st.rejected_tsharps == 2);
    TEST_CHECK(st.dispatches == 2);

    LOG_INFO_MSG(LOG_CAT_VK,
                 "VideoCore Sirit+VMA end-to-end PASSED (run1=%.4f ms, run2=%.4f ms, cache=%llu/%llu)",
                 ms1, ms2,
                 static_cast<unsigned long long>(st.pipeline_cache_hits),
                 static_cast<unsigned long long>(st.pipeline_cache_misses));

    vc_destroy(vc);
    vk_ctx_destroy(&vk);
    return 0;
}
