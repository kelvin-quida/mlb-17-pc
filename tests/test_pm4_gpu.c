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

typedef struct AnomalyCapture {
    int count;
    const char *last_reason;
    uint32_t last_hdr;
    size_t last_pos;
} AnomalyCapture;

static void capture_anomaly_cb(void *udata,
                               const char *reason,
                               uint32_t hdr,
                               const uint32_t *dwords,
                               size_t pos,
                               size_t dword_count) {
    (void)dwords;
    (void)dword_count;
    AnomalyCapture *ac = (AnomalyCapture *)udata;
    ac->count++;
    ac->last_reason = reason;
    ac->last_hdr = hdr;
    ac->last_pos = pos;
}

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
    Pm4Callbacks cbs = { capture_draw_cb, NULL, NULL, NULL, &dc };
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

    /* Truncated packet must return PM4_ERR_TRUNCATED and record error diagnostics */
    const uint32_t bad[] = { pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 4), 1u, 2u };
    TEST_CHECK(pm4_process_stream(&proc, bad, sizeof(bad) / sizeof(bad[0])) == PM4_ERR_TRUNCATED);
    TEST_CHECK(proc.stats.stream_errors == 1u);
    TEST_CHECK(proc.last_err == (int32_t)PM4_ERR_TRUNCATED);
    TEST_CHECK(proc.last_err_hdr == bad[0]);
    TEST_CHECK(proc.last_err_pos == 0u);
    TEST_CHECK(proc.last_err_dw == 3u);
    TEST_CHECK(proc.has_first_err);
    TEST_CHECK(proc.first_err.ctx_len == 3u);
    TEST_CHECK(proc.first_err.ctx[0] == bad[0]);
    TEST_CHECK(proc.last_err_rec.rc == (int32_t)PM4_ERR_TRUNCATED);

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

    /* Zero-body Type-3 NOP (count == 0x3FFF, 0xFFFF1000) and IT_RELEASE_MEM (0x49) */
    volatile uint32_t eop_after_nop = 0;
    volatile uint64_t rel_mem64 = 0;
    uint64_t a_ean = (uint64_t)(uintptr_t)&eop_after_nop;
    uint64_t a_rm = (uint64_t)(uintptr_t)&rel_mem64;
    const uint32_t zero_nop_and_rel[] = {
        pm4_make_type3_header(PM4_IT_NOP, 0u), /* 0xFFFF1000: 1 dword total */
        0xFFFF1000u,
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5),
            0x14u, (uint32_t)a_ean, ((uint32_t)(a_ean >> 32) & 0xFFFFu) | (1u << 29), 0x7777u, 0u,
        pm4_make_type3_header(PM4_IT_RELEASE_MEM, 6),
            0x14u, (2u << 29), (uint32_t)a_rm, (uint32_t)(a_rm >> 32) & 0xFFFFu,
            0x88776655u, 0x44332211u
    };
    TEST_CHECK(pm4_process_stream(&mp, zero_nop_and_rel,
                                  sizeof(zero_nop_and_rel) / sizeof(zero_nop_and_rel[0])) == PM4_OK);
    TEST_CHECK(eop_after_nop == 0x7777u);
    TEST_CHECK(rel_mem64 == 0x4433221188776655ULL);
    TEST_CHECK(mp.last_eop_addr == a_rm && mp.last_eop_data == 0x4433221188776655ULL);
    TEST_CHECK(mp.recent_eop_head == 4u);
    TEST_CHECK(mp.recent_eops[2].addr == a_ean && mp.recent_eops[2].data == 0x7777ULL);
    TEST_CHECK(mp.recent_eops[3].addr == a_rm && mp.recent_eops[3].data == 0x4433221188776655ULL);

    /* 11 zero-pad dwords before DMA_DATA + EOP must be skipped cleanly as 1-dword NOPs */
    Pm4Processor zp;
    pm4_init(&zp);
    zp.execute_memory_ops = true;
    AnomalyCapture ac;
    memset(&ac, 0, sizeof(ac));
    pm4_set_anomaly_callback(&zp, capture_anomaly_cb, &ac);

    volatile uint32_t eop_after_zpad = 0;
    uint64_t a_eaz = (uint64_t)(uintptr_t)&eop_after_zpad;
    const uint32_t zpad_stream[] = {
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
            0x60000000u, 0x1db7d400u, 0x00000011u, 0x0003022cu, 0u, 0x28200140u,
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5),
            0x14u, (uint32_t)a_eaz, ((uint32_t)(a_eaz >> 32) & 0xFFFFu) | (1u << 29), 0x55AAu, 0u
    };
    TEST_CHECK(pm4_process_stream(&zp, zpad_stream,
                                  sizeof(zpad_stream) / sizeof(zpad_stream[0])) == PM4_OK);
    TEST_CHECK(pm4_lookup_shader_prefetch(&zp, 0x111db7d400ULL) == 0x140u);
    TEST_CHECK(eop_after_zpad == 0x55AAu);
    TEST_CHECK(zp.stats.zero_pad_dwords == 11u);
    TEST_CHECK(ac.count == 1);
    TEST_CHECK(ac.last_reason && strcmp(ac.last_reason, "ZERO_PAD") == 0);
    TEST_CHECK(ac.last_pos == 0u);

    /* Non-zero Type-0 dword (forbidden in PS4 usermode DCBs) must fail with PM4_ERR_INVALID_TYPE */
    memset(&ac, 0, sizeof(ac));
    const uint32_t nonzero_t0[] = {
        pm4_make_type2_nop(),
        0x2820003cu,
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
            0x60000000u, 0x1db7d400u, 0x00000011u, 0x0003022cu, 0u, 0x28200140u
    };
    TEST_CHECK(pm4_process_stream(&zp, nonzero_t0,
                                  sizeof(nonzero_t0) / sizeof(nonzero_t0[0])) == PM4_ERR_INVALID_TYPE);
    TEST_CHECK(zp.last_err_pos == 1u);
    TEST_CHECK(zp.last_err_hdr == 0x2820003cu);
    TEST_CHECK(ac.count == 1);
    TEST_CHECK(ac.last_reason && strcmp(ac.last_reason, "TYPE0_NONZERO") == 0);
    TEST_CHECK(ac.last_pos == 1u);
    TEST_CHECK(ac.last_hdr == 0x2820003cu);

    /* Valid PS4 GCN opcodes: IT_SET_BASE (0x11) and IT_CLEAR_STATE (0x42) */
    Pm4Processor op_proc;
    pm4_init(&op_proc);
    memset(&ac, 0, sizeof(ac));
    pm4_set_anomaly_callback(&op_proc, capture_anomaly_cb, &ac);
    const uint32_t valid_ops[] = {
        0xc0021102u, 0x00000001u, 0x203459d0u, 0x00000010u,
        0xc0004200u, 0x00000000u
    };
    TEST_CHECK(pm4_process_stream(&op_proc, valid_ops,
                                  sizeof(valid_ops) / sizeof(valid_ops[0])) == PM4_OK);
    TEST_CHECK(op_proc.stats.packets == 2u);
    TEST_CHECK(op_proc.stats.unknown_opcodes == 0u);
    TEST_CHECK(ac.count == 0);

    /* Fidelity: IT_DMA_DATA fill & copy, 8-target CB0..7, DB_DEPTH_CLEAR, blend constants, indirect draw/dispatch */
    Pm4Processor fid;
    pm4_init(&fid);
    fid.execute_memory_ops = true;
    DrawCapture fid_dc;
    memset(&fid_dc, 0, sizeof(fid_dc));
    Pm4Callbacks fid_cbs = { capture_draw_cb, NULL, NULL, NULL, &fid_dc };
    pm4_set_callbacks(&fid, &fid_cbs);

    uint32_t dma_src[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
    uint32_t dma_dst[4] = { 0u, 0u, 0u, 0u };
    uint32_t dma_fill[4] = { 0u, 0u, 0u, 0u };
    uint32_t ind_draw_args[5] = { 36u, 3u, 6u, (uint32_t)-2, 1u };
    uint64_t a_dsrc = (uint64_t)(uintptr_t)dma_src;
    uint64_t a_ddst = (uint64_t)(uintptr_t)dma_dst;
    uint64_t a_dfill = (uint64_t)(uintptr_t)dma_fill;
    uint64_t a_iargs = (uint64_t)(uintptr_t)ind_draw_args;
    uint64_t a_ibase = 0x1012340000ULL;
    float z_clr = 0.25f, b_red = 0.5f;
    uint32_t z_clr_u = 0u, b_red_u = 0u;
    memcpy(&z_clr_u, &z_clr, 4);
    memcpy(&b_red_u, &b_red, 4);

    const uint32_t fid_stream[] = {
        /* DMA fill 16 bytes with 0xA5A5A5A5 (src_sel=2, dst_sel=0) */
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
            (2u << 29), 0xA5A5A5A5u, 0u, (uint32_t)a_dfill, (uint32_t)(a_dfill >> 32) & 0xFFFFu, 16u,
        /* DMA copy 16 bytes dma_src -> dma_dst (src_sel=0, dst_sel=0) */
        pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
            0u, (uint32_t)a_dsrc, (uint32_t)(a_dsrc >> 32) & 0xFFFFu,
            (uint32_t)a_ddst, (uint32_t)(a_ddst >> 32) & 0xFFFFu, 16u,
        /* DB_DEPTH_CLEAR + CB_BLEND_RED + CB_COLOR2 (slot 2 at +2*0x0F) */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CLEAR, z_clr_u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_BLEND_RED, b_red_u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE + 2u * 0x0Fu,
            0x10200000u, 7u, 63u, 0u, (10u << 2), 0u,
        /* SET_BASE(1) + INDEX_BASE + DRAW_INDEX_INDIRECT */
        pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u, (uint32_t)a_iargs, (uint32_t)(a_iargs >> 32) & 0xFFFFu,
        pm4_make_type3_header(PM4_IT_INDEX_BASE, 2), (uint32_t)a_ibase, (uint32_t)(a_ibase >> 32) & 0xFFFFu,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_INDIRECT, 1), 0u
    };
    TEST_CHECK(pm4_process_stream(&fid, fid_stream, sizeof(fid_stream) / sizeof(fid_stream[0])) == PM4_OK);
    TEST_CHECK(dma_fill[0] == 0xA5A5A5A5u && dma_fill[3] == 0xA5A5A5A5u);
    TEST_CHECK(memcmp(dma_dst, dma_src, sizeof(dma_src)) == 0);
    TEST_CHECK(fid_dc.count == 1);
    TEST_CHECK(fid_dc.last.db_depth_clear_valid && fid_dc.last.db_depth_clear == 0.25f);
    TEST_CHECK(fid_dc.last.cb_blend_constants[0] == 0.5f);
    TEST_CHECK(fid_dc.last.cb[2].enabled && fid_dc.last.cb[2].base_addr == 0x1020000000ULL);
    TEST_CHECK(fid_dc.last.kind == PM4_DRAW_INDEX_INDIRECT);
    TEST_CHECK(fid_dc.last.index_addr == a_ibase && fid_dc.last.indirect_addr == a_iargs);
    TEST_CHECK(fid_dc.last.index_count == 36u && fid_dc.last.instance_count == 3u);
    TEST_CHECK(fid_dc.last.first_index == 6u && fid_dc.last.vertex_offset == -2 && fid_dc.last.first_instance == 1u);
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

typedef struct SprintP0Pm4Ctx {
    DrawCapture dc;
    uint32_t disp_count;
    Pm4DispatchInfo last_disp;
    uint32_t wd_count;
    uint64_t wd_addr;
    uint32_t wd_bytes;
} SprintP0Pm4Ctx;

static void p0_draw_cb(void *udata, const Pm4DrawInfo *draw) {
    SprintP0Pm4Ctx *c = (SprintP0Pm4Ctx *)udata;
    c->dc.count++;
    c->dc.last = *draw;
}

static void p0_disp_cb(void *udata, const Pm4DispatchInfo *disp) {
    SprintP0Pm4Ctx *c = (SprintP0Pm4Ctx *)udata;
    c->disp_count++;
    c->last_disp = *disp;
}

static void p0_wd_cb(void *udata, uint64_t addr, uint32_t byte_cnt) {
    SprintP0Pm4Ctx *c = (SprintP0Pm4Ctx *)udata;
    c->wd_count++;
    c->wd_addr = addr;
    c->wd_bytes = byte_cnt;
}

static void test_sprint_p0_pm4(void) {
    SprintP0Pm4Ctx ctx;
    memset(&ctx, 0, sizeof(ctx));

    Pm4Processor proc;
    pm4_init(&proc);
    proc.execute_memory_ops = true;
    Pm4Callbacks cbs = { p0_draw_cb, p0_disp_cb, NULL, p0_wd_cb, &ctx };
    pm4_set_callbacks(&proc, &cbs);

    /* 1. Compute IT_SET_BASE (shaderType=1) must not be clobbered by graphics IT_SET_BASE (shaderType=0) */
    uint32_t comp_args[4] = { 7u, 3u, 2u, 0u };
    uint32_t gfx_args[4] = { 0xBF800000u, 0xC0000000u, 0x42960000u, 0u };
    uint64_t a_comp = (uint64_t)(uintptr_t)comp_args;
    uint64_t a_gfx = (uint64_t)(uintptr_t)gfx_args;
    uint32_t wd_dst[4] = { 0u, 0u, 0u, 0u };
    uint64_t a_wd = (uint64_t)(uintptr_t)wd_dst;

    float po_clamp = 0.25f, po_scale = 1.5f, po_offset = -0.5f;
    uint32_t po_clamp_u = 0u, po_scale_u = 0u, po_offset_u = 0u;
    memcpy(&po_clamp_u, &po_clamp, 4);
    memcpy(&po_scale_u, &po_scale, 4);
    memcpy(&po_offset_u, &po_offset, 4);

    const uint32_t s1[] = {
        /* Compute SET_BASE[1] = a_comp */
        pm4_make_type3_header(PM4_IT_SET_BASE, 3) | 0x2u, 1u,
            (uint32_t)(a_comp & 0xFFFFFFFFu), (uint32_t)((a_comp >> 32) & 0xFFFFu),
        /* Graphics SET_BASE[1] = a_gfx (must NOT clobber compute_set_base_addr[1]!) */
        pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u,
            (uint32_t)(a_gfx & 0xFFFFFFFFu), (uint32_t)((a_gfx >> 32) & 0xFFFFu),
        /* DISPATCH_INDIRECT offset 0 -> must read comp_args (7,3,2), not gfx_args floats */
        pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 1) | 0x2u, 0u,

        /* 2. Stencil, poly offset, window scissor, alpha-to-mask decode into Pm4DrawInfo */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_CONTROL, 0x00123456u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_DB_STENCILREFMASK, 0x00FFAA11u, 0x00EEBB22u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 4), PM4_CTX_PA_SU_POLY_OFFSET_CLAMP,
            po_clamp_u, po_scale_u, po_offset_u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_WINDOW_SCISSOR_TL,
            (10u << 16) | 20u, (200u << 16) | 300u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_ALPHA_TO_MASK, 0x00000001u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,

        /* 3. IT_WRITE_DATA writes memory and invokes on_write_data */
        pm4_make_type3_header(PM4_IT_WRITE_DATA, 5),
            (2u << 8), (uint32_t)(a_wd & 0xFFFFFFFFu), (uint32_t)((a_wd >> 32) & 0xFFFFu),
            0xCAFEBABEu, 0xDEADBEEFu
    };
    TEST_CHECK(pm4_process_stream(&proc, s1, sizeof(s1) / sizeof(s1[0])) == PM4_OK);

    TEST_CHECK(ctx.disp_count == 1u);
    TEST_CHECK(ctx.last_disp.indirect_addr == a_comp);
    TEST_CHECK(ctx.last_disp.group_x == 7u && ctx.last_disp.group_y == 3u && ctx.last_disp.group_z == 2u);

    TEST_CHECK(ctx.dc.count == 1u);
    TEST_CHECK(ctx.dc.last.db_stencil_control == 0x00123456u);
    TEST_CHECK(ctx.dc.last.db_stencil_refmask == 0x00FFAA11u);
    TEST_CHECK(ctx.dc.last.db_stencil_refmask_bf == 0x00EEBB22u);
    TEST_CHECK(ctx.dc.last.poly_offset_clamp == po_clamp);
    TEST_CHECK(ctx.dc.last.poly_offset_front_scale == po_scale);
    TEST_CHECK(ctx.dc.last.poly_offset_front_offset == po_offset);
    TEST_CHECK(ctx.dc.last.window_scissor_valid);
    TEST_CHECK(ctx.dc.last.window_scissor.tl_x == 20 && ctx.dc.last.window_scissor.tl_y == 10);
    TEST_CHECK(ctx.dc.last.window_scissor.br_x == 300 && ctx.dc.last.window_scissor.br_y == 200);
    TEST_CHECK(ctx.dc.last.db_alpha_to_mask == 1u);

    TEST_CHECK(wd_dst[0] == 0xCAFEBABEu && wd_dst[1] == 0xDEADBEEFu);
    TEST_CHECK(ctx.wd_count == 1u);
    TEST_CHECK(ctx.wd_addr == (a_wd & ~3ULL));
    TEST_CHECK(ctx.wd_bytes == 8u);

    /* 4. IT_CLEAR_STATE resets all newly added draw fields */
    const uint32_t s2[] = {
        pm4_make_type3_header(PM4_IT_CLEAR_STATE, 1), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&proc, s2, sizeof(s2) / sizeof(s2[0])) == PM4_OK);
    TEST_CHECK(ctx.dc.count == 2u);
    TEST_CHECK(ctx.dc.last.db_stencil_control == 0u);
    TEST_CHECK(ctx.dc.last.db_stencil_refmask == 0u);
    TEST_CHECK(ctx.dc.last.db_stencil_refmask_bf == 0u);
    TEST_CHECK(ctx.dc.last.poly_offset_clamp == 0.0f);
    TEST_CHECK(ctx.dc.last.poly_offset_front_scale == 0.0f);
    TEST_CHECK(ctx.dc.last.poly_offset_front_offset == 0.0f);
    TEST_CHECK(!ctx.dc.last.window_scissor_valid);
    TEST_CHECK(ctx.dc.last.db_alpha_to_mask == 0u);
    LOG_INFO_MSG(LOG_CAT_VK, "Sprint P0 PM4 tests PASSED");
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
    test_sprint_p0_pm4();

    uint32_t spv[256];
    size_t spv_words = 0;
    test_gcn_decoder_and_spirv(spv, 256, &spv_words);
    test_vulkan_compute_execution(spv, spv_words);

    LOG_INFO_MSG(LOG_CAT_VK, "test_pm4_gpu PASSED");
    return 0;
}
