#include "core/log.h"
#include "core/profiler.h"
#include "gpu/gcn_decoder.h"
#include "gpu/pm4.h"
#include "gpu/vk_context.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct DrawCapture {
    int count;
    Pm4DrawInfo last;
} DrawCapture;

static void capture_draw_cb(void *udata, const Pm4DrawInfo *draw) {
    DrawCapture *dc = (DrawCapture *)udata;
    dc->count++;
    dc->last = *draw;
}

static void test_pm4_decoder(void) {
    prof_reset();
    Pm4Processor proc;
    pm4_init(&proc);
    DrawCapture dc;
    memset(&dc, 0, sizeof(dc));
    Pm4Callbacks cbs = { capture_draw_cb, NULL, &dc };
    pm4_set_callbacks(&proc, &cbs);

    float vport[6] = { 640.0f, 640.0f, -360.0f, 360.0f, 1.0f, 0.0f };
    uint32_t vport_u[6];
    memcpy(vport_u, vport, sizeof(vport_u));

    const uint32_t stream[] = {
        pm4_make_type2_nop(),
        pm4_make_type3_header(PM4_IT_NOP, 1), 0x12345678u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), 0x0004u, 0xAAAAu, 0xBBBBu,
        /* Scissor 0..1280 x 0..720 */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (720u << 16) | 1280u,
        /* Viewport */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
            vport_u[0], vport_u[1], vport_u[2], vport_u[3], vport_u[4], vport_u[5],
        /* CB_COLOR0 = 0x11139f8000, pitch=1280, fmt=10, num=6, swap=1, tile=10 */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            0x11139F80u, 0x9Fu, 15359u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 10u,
        /* VS & PS shaders + SH user data 0x0c, 0x14, 0x4c */
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0x11223300u, 0x11u, 1u, 2u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0x44556600u, 0x11u, 3u, 4u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
            0x11159E00u, 0x0Cu, 1279u | (719u << 14), 0u, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_8,
            1u, 2u, 3u, 4u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_VS_0,
            0x2B529A60u, 0x11u | (16u << 16), 5u, 0u,
        /* DMA_DATA shader prefetch to dst=0x3022c */
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
            0x60000000u, 0x1DDB7D00u, 0x11u, 0x0003022Cu, 0u, 0x282000A4u,
        /* VGT_PRIMITIVE_TYPE = 0x11 (RECTLIST), INDEX_TYPE = 0, NUM_INSTANCES = 2 */
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x11u,
        pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u,
        pm4_make_type3_header(PM4_IT_NUM_INSTANCES, 1), 2u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 36u, 0u,
        pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 4), 4u, 2u, 1u, 0u,
        pm4_make_type3_header(PM4_IT_GET_LOD_STATS, 3), 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5), 0x14u, 0xDEAD0000u, 0x0001u, 0x42u, 0x0u
    };

    TEST_CHECK(pm4_process_stream(&proc, stream, sizeof(stream) / sizeof(stream[0])) == PM4_OK);
    TEST_CHECK(proc.stats.packets == 19);
    TEST_CHECK(proc.stats.nops == 2);
    TEST_CHECK(proc.context_regs[4] == 0xAAAAu && proc.context_regs[5] == 0xBBBBu);
    TEST_CHECK(proc.stats.index_type_ops == 1 && proc.stats.num_instances_ops == 1);
    TEST_CHECK(proc.stats.sh_ps_0c_writes == 1 && proc.stats.sh_ps_14_writes == 1 && proc.stats.sh_vs_4c_writes == 1);
    TEST_CHECK(proc.stats.vs_binds == 1 && proc.stats.ps_binds == 1);
    TEST_CHECK(proc.stats.dma_shader_prefetches == 1);
    TEST_CHECK(pm4_lookup_shader_prefetch(&proc, 0x111DDB7D00ULL) == 0xA4u);
    TEST_CHECK(proc.stats.draw_calls == 1 && proc.last_draw_verts == 36 && proc.last_draw_instances == 2);
    TEST_CHECK(dc.count == 1 && dc.last.prim_type == 0x11u && dc.last.instance_count == 2u);
    TEST_CHECK(dc.last.cb[0].enabled && dc.last.cb[0].base_addr == 0x11139F8000ULL && dc.last.cb[0].pitch_px == 1280u);
    TEST_CHECK(dc.last.scissor.br_x == 1280 && dc.last.scissor.br_y == 720);
    TEST_CHECK(dc.last.viewport.valid && dc.last.viewport.xscale == 640.0f && dc.last.viewport.yscale == -360.0f);
    TEST_CHECK(dc.last.vs.code_addr == 0x111122330000ULL && dc.last.ps.code_addr == 0x114455660000ULL);
    TEST_CHECK(proc.stats.compute_dispatches == 1 && proc.last_dispatch_x == 4);
    TEST_CHECK(proc.stats.lod_stats_queries == 1);
    TEST_CHECK(proc.stats.eop_events == 1);
    TEST_CHECK(proc.last_eop_addr == 0x0001DEAD0000ULL && proc.last_eop_data == 0x42ULL);

    /* Truncated packet must return PM4_ERR_TRUNCATED */
    const uint32_t bad[] = { pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 4), 1u, 2u };
    TEST_CHECK(pm4_process_stream(&proc, bad, sizeof(bad) / sizeof(bad[0])) == PM4_ERR_TRUNCATED);

    /* Test execute_memory_ops = true on real guest-like addresses */
    Pm4Processor mp;
    pm4_init(&mp);
    mp.execute_memory_ops = true;

    volatile uint32_t fence32 = 0;
    volatile uint64_t fence64 = 0;
    volatile uint32_t eos32 = 0;
    volatile uint32_t wdata[2] = { 0, 0 };

    uint64_t a_f32 = (uint64_t)(uintptr_t)&fence32;
    uint64_t a_f64 = (uint64_t)(uintptr_t)&fence64;
    uint64_t a_eos = (uint64_t)(uintptr_t)&eos32;
    uint64_t a_wd  = (uint64_t)(uintptr_t)&wdata[0];

    const uint32_t ib_body[] = {
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOS, 4),
            0x28u, (uint32_t)a_eos, ((uint32_t)(a_eos >> 32) & 0xFFFFu) | (2u << 29), 0xBEEFu,
        pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 1u,
        pm4_make_type3_header(PM4_IT_NUM_INSTANCES, 1), 5u,
        pm4_make_type3_header(PM4_IT_ACQUIRE_MEM, 6), 0u, 0u, 0u, 0u, 0u, 0u
    };
    uint64_t a_ib = (uint64_t)(uintptr_t)ib_body;
    uint32_t ib_dw = (uint32_t)(sizeof(ib_body) / sizeof(ib_body[0]));

    const uint32_t main_stream[] = {
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5),
            0x14u, (uint32_t)a_f32, ((uint32_t)(a_f32 >> 32) & 0xFFFFu) | (1u << 29), 0x12345678u, 0u,
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5),
            0x14u, (uint32_t)a_f64, ((uint32_t)(a_f64 >> 32) & 0xFFFFu) | (2u << 29), 0xAABBCCDDu, 0x11223344u,
        pm4_make_type3_header(PM4_IT_WRITE_DATA, 5),
            (5u << 8), (uint32_t)a_wd, (uint32_t)(a_wd >> 32) & 0xFFFFu, 0xCAFEu, 0xBABEu,
        pm4_make_type3_header(PM4_IT_INDIRECT_BUFFER, 3),
            (uint32_t)a_ib, (uint32_t)(a_ib >> 32) & 0xFFFFu, ib_dw
    };
    TEST_CHECK(pm4_process_stream(&mp, main_stream, sizeof(main_stream) / sizeof(main_stream[0])) == PM4_OK);
    TEST_CHECK(fence32 == 0x12345678u);
    TEST_CHECK(fence64 == 0x11223344AABBCCDDULL);
    TEST_CHECK(eos32 == 0xBEEFu);
    TEST_CHECK(wdata[0] == 0xCAFEu && wdata[1] == 0xBABEu);
    TEST_CHECK(mp.index_type == 1u && mp.last_draw_instances == 5u);
    TEST_CHECK(mp.stats.eop_events == 2u && mp.stats.eos_events == 1u);
    TEST_CHECK(mp.stats.write_data_ops == 1u && mp.stats.indirect_buffers == 1u);
    TEST_CHECK(mp.stats.acquire_mem_ops == 1u);
}

static void test_gcn_decoder_and_spirv(uint32_t *out_spv, size_t cap, size_t *out_words) {
    /* Mini GCN compute shader:
     *   s_add_u32 s0, s0, 7     (SOP2 opcode=0, dst=0, src0=255 [literal], src1=0)
     *   v_add_i32 v0, v0, 7     (VOP2 opcode=0x25, dst=0, src0=255 [literal], src1=0)
     *   s_endpgm                (SOPP opcode=1) */
    const uint32_t gcn_s_add_lit[] = {
        (0x2u << 30) | (0u << 23) | (0u << 16) | (0u << 8) | 255u,
        7u,
        (0x17Fu << 23) | (1u << 16)
    };
    GcnInstruction ins;
    TEST_CHECK(gcn_decode_instruction(gcn_s_add_lit, 3, &ins));
    TEST_CHECK(ins.format == GCN_FMT_SOP2 && ins.has_literal && ins.literal == 7u && ins.dword_len == 2);

    TEST_CHECK(gcn_decode_instruction(gcn_s_add_lit + 2, 1, &ins));
    TEST_CHECK(ins.format == GCN_FMT_SOPP && ins.is_endpgm);

    /* Also test VOP2, SMRD, MUBUF decoding */
    const uint32_t vop2[] = { (0x25u << 25) | (1u << 17) | (2u << 9) | 255u, 42u };
    TEST_CHECK(gcn_decode_instruction(vop2, 2, &ins));
    TEST_CHECK(ins.format == GCN_FMT_VOP2 && ins.opcode == 0x25u && ins.literal == 42u);

    const uint32_t smrd[] = { (0x30u << 26) | (0u << 22) };
    TEST_CHECK(gcn_decode_instruction(smrd, 1, &ins));
    TEST_CHECK(ins.format == GCN_FMT_SMRD);

    const uint32_t mubuf[] = { (0x38u << 26), 0u };
    TEST_CHECK(gcn_decode_instruction(mubuf, 2, &ins));
    TEST_CHECK(ins.format == GCN_FMT_MUBUF && ins.dword_len == 2);

    /* Emit SPIR-V 1.3 compute shader from the decoded GCN add-literal kernel */
    TEST_CHECK(gcn_translate_simple_add_cs(gcn_s_add_lit, 3, out_spv, cap, out_words));
    TEST_CHECK(*out_words > 20 && out_spv[0] == 0x07230203u);

#ifdef MLB17_SPIRV_VAL_PATH
    const char *spv_path = "test_gcn_add.spv";
    FILE *fp = fopen(spv_path, "wb");
    TEST_CHECK(fp != NULL);
    TEST_CHECK(fwrite(out_spv, sizeof(uint32_t), *out_words, fp) == *out_words);
    fclose(fp);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "\"\"%s\" --target-env vulkan1.3 \"%s\"\"", MLB17_SPIRV_VAL_PATH, spv_path);
    int vrc = system(cmd);
    remove(spv_path);
    TEST_CHECK(vrc == 0);
    LOG_INFO_MSG(LOG_CAT_GCN, "Generated SPIR-V validated cleanly by spirv-val (%zu words)", *out_words);
#endif
}

static void test_vulkan_compute_execution(const uint32_t *spv, size_t spv_words) {
    VkContext ctx;
    TEST_CHECK(vk_ctx_init(&ctx, true, "mlb17_test", 0, 0));

    enum { N = 64 };
    uint32_t data[N];
    for (uint32_t i = 0; i < N; ++i) data[i] = i * 10u;

    double gpu_ms_1 = 0.0, gpu_ms_2 = 0.0;
    TEST_CHECK(vk_ctx_run_compute_u32_buffer(&ctx, spv, spv_words, data, N, 1, &gpu_ms_1));
    for (uint32_t i = 0; i < N; ++i) {
        TEST_CHECK(data[i] == i * 10u + 7u);
    }

    /* Second run exercises the pipeline cache */
    TEST_CHECK(vk_ctx_run_compute_u32_buffer(&ctx, spv, spv_words, data, N, 1, &gpu_ms_2));
    for (uint32_t i = 0; i < N; ++i) {
        TEST_CHECK(data[i] == i * 10u + 14u);
    }

    LOG_INFO_MSG(LOG_CAT_VK, "Headless Vulkan compute PASSED (run1=%.4f ms, run2=%.4f ms)",
                 gpu_ms_1, gpu_ms_2);

    vk_ctx_destroy(&ctx);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_pm4_decoder();

    uint32_t spv[256];
    size_t spv_words = 0;
    test_gcn_decoder_and_spirv(spv, 256, &spv_words);
    test_vulkan_compute_execution(spv, spv_words);

    LOG_INFO_MSG(LOG_CAT_VK, "test_pm4_gpu PASSED");
    return 0;
}
