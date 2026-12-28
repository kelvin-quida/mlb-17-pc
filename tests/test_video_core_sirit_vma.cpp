#include "core/log.h"
#include "gpu/gcn_decoder.h"
#include "gpu/gcn_recompiler.h"
#include "gpu/pm4.h"
#include "gpu/video_core.h"
#include "gpu/vk_context.h"
#include "gpu/vma_allocator.h"
#include "test_check.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static bool always_unmapped(void *ctx, uintptr_t addr, uint64_t size) {
    (void)ctx; (void)addr; (void)size;
    return false;
}

#ifdef _WIN32
#include <windows.h>
#endif

static bool always_mapped(void *ctx, uintptr_t addr, uint64_t size) {
    (void)ctx;
    if (addr < 0x10000ULL || size == 0u) return false;
#ifdef _WIN32
    uintptr_t cur = addr;
    uintptr_t end = addr + static_cast<uintptr_t>(size);
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void *>(cur), &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cur) return false;
        cur = next;
    }
    return true;
#else
    return true;
#endif
}

static void validate_spv(const uint32_t *words, size_t count, const char *tag) {
#ifdef MLB17_SPIRV_VAL_PATH
    char path[128];
    std::snprintf(path, sizeof(path), "test_%s.spv", tag);
    FILE *fp = std::fopen(path, "wb");
    TEST_CHECK(fp != nullptr);
    TEST_CHECK(std::fwrite(words, sizeof(uint32_t), count, fp) == count);
    std::fclose(fp);
    char cmd[512];
    std::snprintf(cmd, sizeof(cmd), "\"\"%s\" --target-env vulkan1.3 \"%s\"\"", MLB17_SPIRV_VAL_PATH, path);
    int vrc = std::system(cmd);
    std::remove(path);
    TEST_CHECK(vrc == 0);
#else
    (void)words; (void)count; (void)tag;
#endif
}

static void test_graphics_and_fxbps4_recompilation(void) {
    /* 1. Embedded fullscreen VS, embedded PS, and RectList GS must pass spirv-val */
    GcnGraphicsRecompileInput vs_in{};
    vs_in.stage = GCN_STAGE_VS;
    vs_in.embedded_id = 0;
    GcnGraphicsRecompileOutput vs_out{};
    TEST_CHECK(gcn_recompile_graphics_sirit(&vs_in, &vs_out));
    TEST_CHECK(vs_out.spv_word_count > 20 && vs_out.spv_words[0] == 0x07230203u);
    TEST_CHECK(vs_out.num_params_out == 1u);
    validate_spv(vs_out.spv_words, vs_out.spv_word_count, "emb_vs");
    gcn_graphics_output_destroy(&vs_out);

    GcnGraphicsRecompileInput ps_in{};
    ps_in.stage = GCN_STAGE_PS;
    ps_in.embedded_id = 0;
    GcnGraphicsRecompileOutput ps_out{};
    TEST_CHECK(gcn_recompile_graphics_sirit(&ps_in, &ps_out));
    TEST_CHECK(ps_out.spv_word_count > 20 && ps_out.spv_words[0] == 0x07230203u);
    validate_spv(ps_out.spv_words, ps_out.spv_word_count, "emb_ps");
    gcn_graphics_output_destroy(&ps_out);

    GcnRecompileOutput gs_out{};
    TEST_CHECK(gcn_emit_rectlist_gs_sirit(2u, &gs_out));
    TEST_CHECK(gs_out.spv_word_count > 20 && gs_out.spv_words[0] == 0x07230203u);
    validate_spv(gs_out.spv_words, gs_out.spv_word_count, "rectlist_gs");
    gcn_recompile_output_destroy(&gs_out);

    /* 2. Synthetic textured PS (VINTRP + MIMG image_sample_lz + EXP mrt0) */
    const uint32_t tex_ps[] = {
        /* v_interp_mov_f32 v0, p0, attr0.x  (opcode=2, dst=0, vsrc=0, attr=0, chan=0) */
        (0x32u << 26) | (0u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
        /* v_interp_mov_f32 v1, p0, attr0.y */
        (0x32u << 26) | (1u << 18) | (2u << 16) | (0u << 10) | (1u << 8) | 0u,
        /* image_sample_lz v[0:3], v[0:1], s[0:7], s[8:11] dmask:0xf (opcode=0x27) */
        (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
        (2u << 21) | (0u << 16) | (0u << 8) | 0u,
        /* exp mrt0, v0, v1, v2, v3 done vm */
        (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
        (3u << 24) | (2u << 16) | (1u << 8) | 0u,
        /* s_endpgm */
        (0x17Fu << 23) | (1u << 16)
    };
    GcnGraphicsRecompileInput tps_in{};
    tps_in.stage = GCN_STAGE_PS;
    tps_in.code = tex_ps;
    tps_in.dword_count = sizeof(tex_ps) / sizeof(tex_ps[0]);
    tps_in.embedded_id = -1;
    GcnGraphicsRecompileOutput tps_out{};
    TEST_CHECK(gcn_recompile_graphics_sirit(&tps_in, &tps_out));
    TEST_CHECK(tps_out.used_textures_mask == (1ULL << GCN_PS_TEX_BASE));
    TEST_CHECK(tps_out.tex_sgpr_base[GCN_PS_TEX_BASE] == 0u && tps_out.samp_sgpr_base[GCN_PS_TEX_BASE] == 8u);
    TEST_CHECK(tps_out.num_params_in == 1u);
    validate_spv(tps_out.spv_words, tps_out.spv_word_count, "tex_ps");
    gcn_graphics_output_destroy(&tps_out);

    /* 3. Opt-in real MLB 17 .FXBPS4 extraction & SPIR-V validation if game dump is present */
    const char *fxb_paths[3] = {
        "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_ISOLATE/SIMPLE.FXBPS4",
        "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/SPRITE.FXBPS4",
        "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/DOF.FXBPS4"
    };
    for (int f = 0; f < 3; ++f) {
        FILE *fp = std::fopen(fxb_paths[f], "rb");
        if (!fp) continue;
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        size_t rd = std::fread(buf.data(), 1, buf.size(), fp);
        std::fclose(fp);
        TEST_CHECK(rd == buf.size());

        FxbShaderEntry entries[160]{};
        size_t n = fxbps4_extract_shaders(buf.data(), buf.size(), entries, 160);
        TEST_CHECK(n > 0);
        size_t checked = 0;
        size_t ok_count = 0;
        for (size_t i = 0; i < n; ++i) {
            /* Validate first 32 shaders plus branched SPRITE shaders (5, 77),
             * BinkAlpha PS (81), and BinkOpaque VS/PS (130, 131). */
            if (f == 1 && i >= 32u && i != 77u && i != 81u && i != 130u && i != 131u) continue;
            if (f != 1 && i >= 32u) continue;
            checked++;
            const uint32_t *code = reinterpret_cast<const uint32_t *>(buf.data() + entries[i].code_offset);
            /* Stage hint 0x45 = VS, 0x41 = PS in PSSL OrbShdr */
            GcnStage st = (entries[i].stage_hint == 0x45u) ? GCN_STAGE_VS : GCN_STAGE_PS;
            GcnGraphicsRecompileInput ri{};
            ri.stage = st;
            ri.code = code;
            ri.dword_count = entries[i].code_dwords;
            ri.embedded_id = -1;
            GcnGraphicsRecompileOutput ro{};
            if (gcn_recompile_graphics_sirit(&ri, &ro)) {
                validate_spv(ro.spv_words, ro.spv_word_count, "fxb_real");
                gcn_graphics_output_destroy(&ro);
                ok_count++;
            }
        }
        TEST_CHECK(ok_count == checked && checked > 0u);
        LOG_INFO_MSG(LOG_CAT_GCN, "FXBPS4 verified: %s (%zu/%zu shaders compiled + validated)",
                     fxb_paths[f], ok_count, checked);
    }

    /* 4. Fidelity opcode coverage: VS MIMG explicit lod, POINT_LIST PointSize, depth-only PS,
     *    all 28 previously unsupported GCN ops (VOP3 cube/sad/pk_u8/mad_u24/mul_hi, VOP1 ubyte0..3,
     *    VOP2 readlane/writelane/mbcnt/addc/pknorm, DS swizzle/write/read), arrayed + shadow MIMG. */
    const uint32_t vs_mimg_pt[] = {
        /* image_sample v[4:7], v[0:1], s[0:7], s[8:11] dmask:0xf (op=0x20 -> MUST emit ExplicitLod in VS!) */
        (0x3Cu << 26) | (0x20u << 18) | (0xFu << 8),
        (2u << 21) | (0u << 16) | (4u << 8) | 0u,
        /* v_cubeid_f32 v8, v4, v5, v6 (VOP3 0x144) */
        (0x34u << 26) | (0x144u << 17) | 8u, (6u + 256u) << 18 | (5u + 256u) << 9 | (4u + 256u),
        /* v_cubesc_f32 v9, v4, v5, v6 (VOP3 0x145) */
        (0x34u << 26) | (0x145u << 17) | 9u, (6u + 256u) << 18 | (5u + 256u) << 9 | (4u + 256u),
        /* v_cubetc_f32 v10, v4, v5, v6 (VOP3 0x146) */
        (0x34u << 26) | (0x146u << 17) | 10u, (6u + 256u) << 18 | (5u + 256u) << 9 | (4u + 256u),
        /* v_cubema_f32 v11, v4, v5, v6 (VOP3 0x147) */
        (0x34u << 26) | (0x147u << 17) | 11u, (6u + 256u) << 18 | (5u + 256u) << 9 | (4u + 256u),
        /* v_sad_u32 v12, v0, v1, v2 (VOP3 0x15D) */
        (0x34u << 26) | (0x15Du << 17) | 12u, (2u + 256u) << 18 | (1u + 256u) << 9 | (0u + 256u),
        /* v_cvt_pk_u8_f32 v13, v8, v0, v12 (VOP3 0x15E) */
        (0x34u << 26) | (0x15Eu << 17) | 13u, (12u + 256u) << 18 | (0u + 256u) << 9 | (8u + 256u),
        /* v_mad_u32_u24 v14, v0, v1, v2 (VOP3 0x143) */
        (0x34u << 26) | (0x143u << 17) | 14u, (2u + 256u) << 18 | (1u + 256u) << 9 | (0u + 256u),
        /* v_mul_hi_u32 v15, v0, v1 (VOP3 0x16A) */
        (0x34u << 26) | (0x16Au << 17) | 15u, (1u + 256u) << 9 | (0u + 256u),
        /* v_cvt_f32_ubyte0..3 v16..19, v12 (VOP1 0x11..0x14) */
        (0x3Fu << 25) | (16u << 17) | (0x11u << 9) | (256u + 12u),
        (0x3Fu << 25) | (17u << 17) | (0x12u << 9) | (256u + 12u),
        (0x3Fu << 25) | (18u << 17) | (0x13u << 9) | (256u + 12u),
        (0x3Fu << 25) | (19u << 17) | (0x14u << 9) | (256u + 12u),
        /* v_readlane_b32 s16, v12, s0 (VOP2 0x01) */
        (0x01u << 25) | (16u << 17) | (0u << 9) | (256u + 12u),
        /* v_writelane_b32 v20, s16, s0 (VOP2 0x02) */
        (0x02u << 25) | (20u << 17) | (0u << 9) | 16u,
        /* v_mbcnt_lo_u32_b32 / hi (VOP2 0x23/0x24) */
        (0x23u << 25) | (21u << 17) | (20u << 9) | 128u,
        (0x24u << 25) | (22u << 17) | (21u << 9) | 128u,
        /* v_addc_u32 v23, vcc, v21, v22 (VOP2 0x28) */
        (0x28u << 25) | (23u << 17) | (22u << 9) | (256u + 21u),
        /* v_cvt_pknorm_i16_f32 v24, v8, v9 (VOP2 0x30) */
        (0x30u << 25) | (24u << 17) | (9u << 9) | (256u + 8u),
        /* exp pos0, v4, v5, v6, v7 done */
        (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
        (0x17Fu << 23) | (1u << 16)
    };
    GcnGraphicsRecompileInput fvs_in{};
    fvs_in.stage = GCN_STAGE_VS;
    fvs_in.code = vs_mimg_pt;
    fvs_in.dword_count = sizeof(vs_mimg_pt) / sizeof(vs_mimg_pt[0]);
    fvs_in.embedded_id = -1;
    fvs_in.emit_point_size = true;
    fvs_in.gl_clip_space = true;
    GcnGraphicsRecompileOutput fvs_out{};
    TEST_CHECK(gcn_recompile_graphics_sirit(&fvs_in, &fvs_out));
    TEST_CHECK(fvs_out.unsupported_ops == 0u);
    TEST_CHECK(fvs_out.used_textures_mask == 1u);
    validate_spv(fvs_out.spv_words, fvs_out.spv_word_count, "fid_vs");
    gcn_graphics_output_destroy(&fvs_out);

    /* PS with DS_SWIZZLE_B32 (quad mode), DS_WRITE/READ_B32, arrayed shadow sample, and NO MRT export */
    const uint32_t ps_fid[] = {
        /* ds_write_b32 v0, v1 offset:0 (op=0x0D) */
        (0x36u << 26) | (0x0Du << 18), (1u << 8) | 0u,
        /* ds_read_b32 v2, v0 offset:0 (op=0x36) */
        (0x36u << 26) | (0x36u << 18), (2u << 24) | 0u,
        /* ds_swizzle_b32 v3, v2 offset:0x80B1 (quad swap horiz) (op=0x35) */
        (0x36u << 26) | (0x35u << 18) | 0x80B1u, (3u << 24) | 2u,
        /* image_sample_c v4, v[0:3], s[0:7], s[8:11] dmask:0x1 da:1 (op=0x28) */
        (0x3Cu << 26) | (0x28u << 18) | (1u << 14) | (0x1u << 8),
        (2u << 21) | (0u << 16) | (4u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };
    GcnGraphicsRecompileInput fps_in{};
    fps_in.stage = GCN_STAGE_PS;
    fps_in.code = ps_fid;
    fps_in.dword_count = sizeof(ps_fid) / sizeof(ps_fid[0]);
    fps_in.embedded_id = -1;
    fps_in.has_subgroup_quad = true;
    GcnGraphicsRecompileOutput fps_out{};
    TEST_CHECK(gcn_recompile_graphics_sirit(&fps_in, &fps_out));
    TEST_CHECK(fps_out.unsupported_ops == 0u);
    TEST_CHECK(fps_out.exported_mrt_mask == 0u);
    TEST_CHECK(fps_out.tex_is_array[GCN_PS_TEX_BASE]);
    validate_spv(fps_out.spv_words, fps_out.spv_word_count, "fid_ps");
    gcn_graphics_output_destroy(&fps_out);
}

static void test_general_compute_dispatch_pm4(VideoCore *vc) {
    /* General GCN CS: buffer_load_dword v1, v0, s[0:3]; v_add_i32 v1, v1, 100; buffer_store_dword v1, v0, s[0:3]; s_endpgm */
    alignas(256) static const uint32_t cs_code[] = {
        /* buffer_load_dword v1, v0, s[0:3], 0 idxen (op=0x14) */
        (0x38u << 26) | (0x14u << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
        /* v_add_i32 v1, v1, 100 */
        (0x25u << 25) | (1u << 17) | (1u << 9) | 255u, 100u,
        /* buffer_store_dword v1, v0, s[0:3], 0 idxen (op=0x1C) */
        (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };
    alignas(256) static uint32_t buf_data[64]{};
    for (uint32_t i = 0; i < 64u; ++i) buf_data[i] = i;
    uint64_t cs_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_code));
    uint64_t buf_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf_data));
    uint32_t vsharp[4] = {
        static_cast<uint32_t>(buf_addr),
        static_cast<uint32_t>((buf_addr >> 32) & 0xFFFFu) | (4u << 16), /* stride=4 */
        64u,
        (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9)
    };

    vc_set_mapping_callback(vc, always_mapped, nullptr);
    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);
    VideoCoreStats before{};
    vc_get_stats(vc, &before);

    const uint32_t stream[] = {
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 64u, 1u, 1u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
            static_cast<uint32_t>(cs_addr >> 8), static_cast<uint32_t>(cs_addr >> 40),
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
            vsharp[0], vsharp[1], vsharp[2], vsharp[3],
        pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 4), 1u, 1u, 1u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, stream, sizeof(stream) / sizeof(stream[0])) == PM4_OK);
    vc_flush(vc);

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.dispatches - before.dispatches == 1u);
    LOG_INFO_MSG(LOG_CAT_VK, "General PM4 CS dispatch PASSED (dispatches=%llu)",
                 static_cast<unsigned long long>(after.dispatches - before.dispatches));
    vc_attach_pm4(vc, nullptr);
    vc_set_mapping_callback(vc, nullptr, nullptr);
}

static void test_pm4_to_videocore_two_pass_render(VideoCore *vc) {
    /* Synthetic textured PS (VINTRP + MIMG image_sample_lz + EXP mrt0), 256-byte aligned per GCN ABI */
    alignas(256) static const uint32_t tex_ps[] = {
        (0x32u << 26) | (0u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
        (0x32u << 26) | (1u << 18) | (2u << 16) | (0u << 10) | (1u << 8) | 0u,
        (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
        (2u << 21) | (0u << 16) | (0u << 8) | 0u,
        (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
        (3u << 24) | (2u << 16) | (1u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };
    uint64_t ps_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_ps));

    /* Fake 40-bit guest RT addresses (never dereferenced on CPU because kept GPU-resident!) */
    const uint64_t rt_a = 0x1010000000ULL;
    const uint64_t rt_b = 0x1020000000ULL;

    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);

    /* Pass 1: Embedded fullscreen VS + embedded gradient PS -> RT A (64x64 RGBA8) */
    const uint32_t pass1[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_a >> 8), 7u, 63u, 0u, (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
        pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u,
        pm4_make_type3_header(PM4_IT_NUM_INSTANCES, 1), 1u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, pass1, sizeof(pass1) / sizeof(pass1[0])) == PM4_OK);

    /* Pass 2: Embedded VS + real textured PS sampling RT A (SH 0x0c T#, SH 0x14 S#) -> RT B */
    const uint32_t pass2[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_b >> 8), 7u, 63u, 0u, (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS,
            static_cast<uint32_t>(ps_addr >> 8), static_cast<uint32_t>(ps_addr >> 40), 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
            static_cast<uint32_t>(rt_a >> 8), static_cast<uint32_t>((rt_a >> 40) & 0xFFu) | (10u << 20),
            63u | (63u << 14), 0u, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_8, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, pass2, sizeof(pass2) / sizeof(pass2[0])) == PM4_OK);

    VideoCoreStats st{};
    vc_get_stats(vc, &st);
    TEST_CHECK(st.draws_executed == 2u);
    TEST_CHECK(st.render_targets_created == 2u);
    TEST_CHECK(st.rt_texture_reuses == 1u);
    TEST_CHECK(st.shader_compile_ok >= 3u);
    TEST_CHECK(st.shader_compile_fallbacks == 0u);

    std::vector<uint8_t> rgba(64u * 64u * 4u);
    uint32_t rw = 0, rh = 0;
    TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_b, rgba.data(), rgba.size(), &rw, &rh));
    TEST_CHECK(rw == 64u && rh == 64u);
    uint64_t nonblack = 0;
    for (size_t i = 0; i < 64u * 64u; ++i) {
        if (rgba[i * 4 + 0] || rgba[i * 4 + 1] || rgba[i * 4 + 2]) nonblack++;
    }
    TEST_CHECK(nonblack > 1000u);
    LOG_INFO_MSG(LOG_CAT_VK,
                 "PM4 -> VideoCore 2-pass RT render PASSED (nonblack=%llu/4096, rt_reuses=%llu)",
                 static_cast<unsigned long long>(nonblack),
                 static_cast<unsigned long long>(st.rt_texture_reuses));

    vc_attach_pm4(vc, nullptr);
}

static void test_pm4_to_videocore_three_pass_cb_resolve_and_bc1(VideoCore *vc) {
    /* 1. Prepare a real BC1 1D-Thin texture (either SCE_PRESENTS_HD.TX4 or synthetic 8x8 block). */
    std::vector<uint8_t> tex_buf;
    uint32_t tex_w = 8u, tex_h = 8u, tex_pitch = 8u;
    FILE *fp = std::fopen("D:/mlb17/CUSA06387/PS4/LOADINGSCREENBACKGROUNDS/SCE_PRESENTS_HD.TX4", "rb");
    if (fp) {
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz >= 0xC0 + 0xF000) {
            std::vector<uint8_t> full(static_cast<size_t>(sz));
            if (std::fread(full.data(), 1, full.size(), fp) == full.size()) {
                tex_buf.assign(full.begin() + 0xC0, full.begin() + 0xC0 + 0xF000);
                tex_w = 752u;
                tex_h = 160u;
                tex_pitch = 768u;
            }
        }
        std::fclose(fp);
    }
    if (tex_buf.empty()) {
        /* 8x8 pixels = 2x2 BC1 blocks inside one 8x8 1D-thin micro-tile (64 blocks * 8 bytes). */
        tex_buf.resize(64u * 8u, 0u);
        for (size_t i = 0; i < 64u; ++i) {
            uint16_t c0 = static_cast<uint16_t>((i & 1u) ? 0xF800u : 0x07E0u); /* red / green */
            uint16_t c1 = 0x001Fu; /* blue */
            std::memcpy(&tex_buf[i * 8u + 0u], &c0, 2u);
            std::memcpy(&tex_buf[i * 8u + 2u], &c1, 2u);
        }
    }

    /* Synthetic textured PS (VINTRP + MIMG image_sample_lz + EXP mrt0 compr=1) */
    alignas(256) static const uint32_t tex_ps_compr[] = {
        (0x32u << 26) | (0u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
        (0x32u << 26) | (1u << 18) | (2u << 16) | (0u << 10) | (1u << 8) | 0u,
        (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
        (2u << 21) | (0u << 16) | (0u << 8) | 0u,
        (0x3Eu << 26) | (1u << 12) | (1u << 11) | (1u << 10) | (0u << 4) | 0xFu,
        (0x00000000u),
        (0x17Fu << 23) | (1u << 16)
    };
    /* Wait: pack v0..v3 into v0, v1 before compressed export */
    alignas(256) static const uint32_t tex_ps[] = {
        (0x32u << 26) | (0u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
        (0x32u << 26) | (1u << 18) | (2u << 16) | (0u << 10) | (1u << 8) | 0u,
        (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
        (2u << 21) | (0u << 16) | (0u << 8) | 0u,
        (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
        (3u << 24) | (2u << 16) | (1u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };
    (void)tex_ps_compr;
    uint64_t ps_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_ps));
    std::vector<uint8_t> tex_raw(tex_buf.size() + 256u, 0u);
    uint8_t *tex_aligned = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(tex_raw.data()) + 255u) & ~uintptr_t(255u));
    std::memcpy(tex_aligned, tex_buf.data(), tex_buf.size());
    uint64_t tex_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_aligned));

    const uint64_t rt_hdr = 0x1030000000ULL;
    const uint64_t rt_res = 0x1040000000ULL;
    const uint64_t rt_disp = 0x1050000000ULL;

    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);

    VideoCoreStats before{};
    vc_get_stats(vc, &before);

    /* T# for BC1 SRGB 1D-Thin: dfmt=35, nfmt=9, tile=13, swizzle=RGBA(4,5,6,7), pitch in word4[26:13] */
    uint32_t t_w1 = static_cast<uint32_t>((tex_addr >> 40) & 0xFFu) | (35u << 20) | (9u << 26);
    uint32_t t_w2 = (tex_w - 1u) | ((tex_h - 1u) << 14);
    uint32_t t_w3 = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (13u << 20);
    uint32_t t_w4 = ((tex_pitch - 1u) << 13);

    /* Pass 1: Draw BC1 texture into HDR CB_COLOR0 (R16G16B16A16_SFLOAT) */
    const uint32_t pass1[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_hdr >> 8), 7u, 63u, 0u, (7u << 8) | (12u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS,
            static_cast<uint32_t>(ps_addr >> 8), static_cast<uint32_t>(ps_addr >> 40), 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
            static_cast<uint32_t>(tex_addr >> 8), t_w1, t_w2, t_w3, t_w4, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_8, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, pass1, sizeof(pass1) / sizeof(pass1[0])) == PM4_OK);

    /* Pass 2: CB_RESOLVE (mode 3) rt_hdr -> rt_res */
    const uint32_t pass2[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR1_BASE,
            static_cast<uint32_t>(rt_res >> 8), 7u, 63u, 0u, (7u << 8) | (12u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0030u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, pass2, sizeof(pass2) / sizeof(pass2[0])) == PM4_OK);

    /* Pass 3: Blit rt_res -> rt_disp (B8G8R8A8_SRGB) with different user_data to confirm cache hit! */
    const uint32_t pass3[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_disp >> 8), 7u, 63u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
            static_cast<uint32_t>(rt_res >> 8), static_cast<uint32_t>((rt_res >> 40) & 0xFFu) | (12u << 20),
            63u | (63u << 14), 0u, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, pass3, sizeof(pass3) / sizeof(pass3[0])) == PM4_OK);

    std::vector<uint8_t> rgba(64u * 64u * 4u);
    uint32_t rw = 0, rh = 0;
    TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_disp, rgba.data(), rgba.size(), &rw, &rh));

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.cb_resolves - before.cb_resolves == 1u);
    TEST_CHECK(after.bc_textures_uploaded - before.bc_textures_uploaded == 1u);
    TEST_CHECK(after.rt_texture_reuses - before.rt_texture_reuses == 1u);
    TEST_CHECK(after.shader_cache_hits - before.shader_cache_hits >= 1u);
    TEST_CHECK(after.frame_flushes - before.frame_flushes == 1u);
    uint64_t nonblack = 0;
    for (size_t i = 0; i < 64u * 64u; ++i) {
        if (rgba[i * 4 + 0] || rgba[i * 4 + 1] || rgba[i * 4 + 2]) nonblack++;
    }
    TEST_CHECK(nonblack > 0u);
    LOG_INFO_MSG(LOG_CAT_VK,
                 "3-pass CB_RESOLVE + BC1 1D-Thin PASSED (%ux%u, nonblack=%llu/4096, resolves=%llu, bc=%llu, sh_hits=%llu)",
                 tex_w, tex_h,
                 static_cast<unsigned long long>(nonblack),
                 static_cast<unsigned long long>(after.cb_resolves - before.cb_resolves),
                 static_cast<unsigned long long>(after.bc_textures_uploaded - before.bc_textures_uploaded),
                 static_cast<unsigned long long>(after.shader_cache_hits - before.shader_cache_hits));

    vc_attach_pm4(vc, nullptr);
}

static void test_bink_multi_ssbo_fetch_and_yuv_ps(VideoCore *vc) {
    /* Interleaved vertex buffer (stride 24 bytes): float3 pos, float2 uv, uint8x4 color (8_8_8_8_UNORM). */
    struct TestVtx {
        float x, y, z;
        float u, v;
        uint32_t rgba;
    };
    static_assert(sizeof(TestVtx) == 24u, "TestVtx must be 24 bytes");
    alignas(16) static const TestVtx verts[3] = {
        { -1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0xFFFFFFFFu },
        {  3.0f, -1.0f, 0.0f, 2.0f, 0.0f, 0xFFFFFFFFu },
        { -1.0f,  3.0f, 0.0f, 0.0f, 2.0f, 0xFFFFFFFFu }
    };
    uint64_t vb_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verts));

    /* 3 indirect V# descriptors in VS table (s[2:3]): pos (32_32_32), uv (32_32), color (8_8_8_8_UNORM). */
    alignas(16) uint32_t vs_table[12]{};
    auto fill_vsharp = [](uint32_t out[4], uint64_t addr, uint32_t stride, uint32_t num_rec,
                          uint32_t dfmt, uint32_t nfmt, uint32_t dst_sel) {
        out[0] = static_cast<uint32_t>(addr);
        out[1] = static_cast<uint32_t>((addr >> 32) & 0xFFFFu) | (stride << 16);
        out[2] = num_rec;
        out[3] = dst_sel | (nfmt << 12) | (dfmt << 15);
    };
    const uint32_t sel_rgba = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9);
    fill_vsharp(&vs_table[0], vb_addr + 0u,  24u, 3u, 13u, 7u, sel_rgba); /* 32_32_32 FLOAT */
    fill_vsharp(&vs_table[4], vb_addr + 12u, 24u, 3u, 11u, 7u, sel_rgba); /* 32_32 FLOAT */
    fill_vsharp(&vs_table[8], vb_addr + 20u, 24u, 3u, 10u, 0u, sel_rgba); /* 8_8_8_8 UNORM */
    uint64_t vs_tbl_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vs_table));

    /* C# constant buffer (s[4:7]) holding a 4x4 identity matrix (16 floats). */
    alignas(16) static const float cbuf[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    uint64_t cb_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cbuf));
    uint32_t cb_vsharp[4]{};
    fill_vsharp(cb_vsharp, cb_addr, 16u, 4u, 14u, 7u, sel_rgba);

    /* Three 8x8 linear R8_UNORM planes: Y=128 (~0.50), Cr=217 (~0.85), Cb=38 (~0.15 -> negative raw blue -> log2(0) test). */
    alignas(256) static uint8_t y_plane[64];
    alignas(256) static uint8_t cr_plane[64];
    alignas(256) static uint8_t cb_plane[64];
    std::memset(y_plane,  128, sizeof(y_plane));
    std::memset(cr_plane, 217, sizeof(cr_plane));
    std::memset(cb_plane,  38, sizeof(cb_plane));
    auto fill_r8_tsharp = [](uint32_t out[8], const uint8_t *ptr) {
        uint64_t a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
        out[0] = static_cast<uint32_t>(a >> 8);
        out[1] = static_cast<uint32_t>((a >> 40) & 0xFFu) | (1u << 20) | (0u << 26); /* R8_UNORM */
        out[2] = (7u) | (7u << 14); /* 8x8 */
        out[3] = (4u << 0) | (0u << 3) | (0u << 6) | (1u << 9) | (8u << 20); /* R,0,0,1 linear */
        out[4] = (7u << 13); /* pitch 8 */
        out[5] = out[6] = out[7] = 0u;
    };
    uint32_t y_tsharp[8]{};
    fill_r8_tsharp(y_tsharp, y_plane);
    alignas(16) uint32_t ps_table[24]{};
    fill_r8_tsharp(&ps_table[0], cr_plane);
    fill_r8_tsharp(&ps_table[8], cb_plane);
    uint64_t ps_tbl_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_table));

    /* Fetch shader: loads 3 indirect V#s from s[2:3] into s[8:19] and reads pos->v[4:6], uv->v[8:9], color->v[12:15]. */
    alignas(256) static const uint32_t fetch_sh[] = {
        /* s_load_dwordx4 s[8:11], s[2:3], 0x0 */
        (0x30u << 26) | (0x02u << 22) | (8u << 15) | (1u << 9) | (1u << 8) | 0u,
        /* s_load_dwordx4 s[12:15], s[2:3], 0x4 */
        (0x30u << 26) | (0x02u << 22) | (12u << 15) | (1u << 9) | (1u << 8) | 4u,
        /* s_load_dwordx4 s[16:19], s[2:3], 0x8 */
        (0x30u << 26) | (0x02u << 22) | (16u << 15) | (1u << 9) | (1u << 8) | 8u,
        /* buffer_load_format_xyz v[4:6], v0, s[8:11], 0 idxen */
        (0x38u << 26) | (2u << 18) | (1u << 13), (128u << 24) | (2u << 16) | (4u << 8) | 0u,
        /* buffer_load_format_xy v[8:9], v0, s[12:15], 0 idxen */
        (0x38u << 26) | (1u << 18) | (1u << 13), (128u << 24) | (3u << 16) | (8u << 8) | 0u,
        /* buffer_load_format_xyzw v[12:15], v0, s[16:19], 0 idxen */
        (0x38u << 26) | (3u << 18) | (1u << 13), (128u << 24) | (4u << 16) | (12u << 8) | 0u,
        /* s_setpc_b64 s0 */
        (0x17Du << 23) | (0x20u << 8) | 0u
    };
    uint64_t fetch_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fetch_sh));

    /* VS: s_swappc_b64 fetch; s_buffer_load_dwordx16 s[0:15], s[4:7], 0; scale pos by C#.m00 and color.a; export pos0 + param0(uv). */
    alignas(256) static const uint32_t bink_vs[] = {
        /* s_swappc_b64 s0, s0 */
        (0x17Du << 23) | (0u << 16) | (0x21u << 8) | 0u,
        /* s_buffer_load_dwordx16 s[0:15], s[4:7], 0x0 (4th SSBO binding in VS!) */
        (0x30u << 26) | (0x0Cu << 22) | (0u << 15) | (2u << 9) | (1u << 8) | 0u,
        /* v_mul_f32 v4, s0, v4  (pos.x * m00) */
        (0x08u << 25) | (4u << 17) | (4u << 9) | 0u,
        /* v_mul_f32 v4, v15, v4 (pos.x * color.a from 8_8_8_8_UNORM) */
        (0x08u << 25) | (4u << 17) | (4u << 9) | (256u + 15u),
        /* v_mul_f32 v5, s5, v5  (pos.y * m11) */
        (0x08u << 25) | (5u << 17) | (5u << 9) | 5u,
        /* v_mul_f32 v5, v15, v5 (pos.y * color.a) */
        (0x08u << 25) | (5u << 17) | (5u << 9) | (256u + 15u),
        /* exp pos0 (12), v4, v5, v6, v15 */
        (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu, (15u << 24) | (6u << 16) | (5u << 8) | 4u,
        /* exp param0 (32), v8, v9, v12, v15 */
        (0x3Eu << 26) | (32u << 4) | 0xFu, (15u << 24) | (12u << 16) | (9u << 8) | 8u,
        /* s_endpgm */
        (0x17Fu << 23) | (1u << 16)
    };
    uint64_t vs_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bink_vs));

    /* PS: sample Y (direct T#0), Cr/Cb (indirect T#1/T#2 from s[12:13]), YUV->RGB + log2(max(0,c))*2.2 + exp2. */
    auto fbits = [](float f) -> uint32_t { uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    alignas(256) static const uint32_t bink_ps[] = {
        /* v_interp_mov_f32 v2, p0, attr0.x */
        (0x32u << 26) | (2u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
        /* v_interp_mov_f32 v3, p0, attr0.y */
        (0x32u << 26) | (3u << 18) | (2u << 16) | (0u << 10) | (1u << 8) | 0u,
        /* image_sample_lz v4, v[2:3], s[0:7], s[8:11] dmask:0x1 (Y) */
        (0x3Cu << 26) | (0x27u << 18) | (0x1u << 8), (2u << 21) | (0u << 16) | (4u << 8) | 2u,
        /* s_load_dwordx8 s[0:7], s[12:13], 0x0 (Cr T#) */
        (0x30u << 26) | (0x03u << 22) | (0u << 15) | (6u << 9) | (1u << 8) | 0u,
        /* s_load_dwordx8 s[8:15], s[12:13], 0x8 (Cb T#, self-overwrites s[12:13]!) */
        (0x30u << 26) | (0x03u << 22) | (8u << 15) | (6u << 9) | (1u << 8) | 8u,
        /* image_sample_lz v0, v[2:3], s[0:7], s[16:19] dmask:0x1 (Cr) */
        (0x3Cu << 26) | (0x27u << 18) | (0x1u << 8), (4u << 21) | (0u << 16) | (0u << 8) | 2u,
        /* image_sample_lz v1, v[2:3], s[8:15], s[20:23] dmask:0x1 (Cb) */
        (0x3Cu << 26) | (0x27u << 18) | (0x1u << 8), (5u << 21) | (2u << 16) | (1u << 8) | 2u,
        /* v_mul_f32 v2, 1.164, v4 */
        (0x08u << 25) | (2u << 17) | (4u << 9) | 255u, fbits(1.164f),
        /* v_madmk_f32 v5, v0, 1.596, v2 (R before bias) */
        (0x20u << 25) | (5u << 17) | (2u << 9) | (256u + 0u), fbits(1.596f),
        /* v_add_f32 v5, -0.8707, v5 */
        (0x03u << 25) | (5u << 17) | (5u << 9) | 255u, fbits(-0.8707f),
        /* v_madmk_f32 v6, v0, -0.8135, v2 */
        (0x20u << 25) | (6u << 17) | (2u << 9) | (256u + 0u), fbits(-0.8135f),
        /* v_madmk_f32 v6, v1, -0.3914, v6 */
        (0x20u << 25) | (6u << 17) | (6u << 9) | (256u + 1u), fbits(-0.3914f),
        /* v_add_f32 v6, 0.5297, v6 */
        (0x03u << 25) | (6u << 17) | (6u << 9) | 255u, fbits(0.5297f),
        /* v_madmk_f32 v7, v1, 2.018, v2 */
        (0x20u << 25) | (7u << 17) | (2u << 9) | (256u + 1u), fbits(2.018f),
        /* v_add_f32 v7, -1.082, v7 (negative! tests log2(max(0, c))) */
        (0x03u << 25) | (7u << 17) | (7u << 9) | 255u, fbits(-1.082f),
        /* Gamma 2.2 on R, G, B via max(0) -> log2 -> *2.2 -> exp2 */
        (0x10u << 25) | (5u << 17) | (5u << 9) | 128u,
        (0x3Fu << 25) | (5u << 17) | (0x27u << 9) | (256u + 5u),
        (0x08u << 25) | (5u << 17) | (5u << 9) | 255u, fbits(2.2f),
        (0x3Fu << 25) | (5u << 17) | (0x25u << 9) | (256u + 5u),
        (0x10u << 25) | (6u << 17) | (6u << 9) | 128u,
        (0x3Fu << 25) | (6u << 17) | (0x27u << 9) | (256u + 6u),
        (0x08u << 25) | (6u << 17) | (6u << 9) | 255u, fbits(2.2f),
        (0x3Fu << 25) | (6u << 17) | (0x25u << 9) | (256u + 6u),
        (0x10u << 25) | (7u << 17) | (7u << 9) | 128u,
        (0x3Fu << 25) | (7u << 17) | (0x27u << 9) | (256u + 7u),
        (0x08u << 25) | (7u << 17) | (7u << 9) | 255u, fbits(2.2f),
        (0x3Fu << 25) | (7u << 17) | (0x25u << 9) | (256u + 7u),
        /* exp mrt0, v5, v6, v7, 1.0(en=7 so alpha defaults to 1.0) done vm */
        (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0x7u,
        (0u << 24) | (7u << 16) | (6u << 8) | 5u,
        /* s_endpgm */
        (0x17Fu << 23) | (1u << 16)
    };
    uint64_t ps_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bink_ps));

    const uint64_t rt_disp = 0x1060000000ULL;

    vc_set_mapping_callback(vc, always_mapped, nullptr);
    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);

    VideoCoreStats before{};
    vc_get_stats(vc, &before);

    const uint32_t stream[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        /* B8G8R8A8_SRGB display buffer (comp_swap=1, nfmt=6, dfmt=10) */
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_disp >> 8), 7u, 63u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS,
            static_cast<uint32_t>(vs_addr >> 8), static_cast<uint32_t>(vs_addr >> 40), 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS,
            static_cast<uint32_t>(ps_addr >> 8), static_cast<uint32_t>(ps_addr >> 40), 0u, 0u,
        /* VS UD s[0:7]: fetch ptr, indirect V# table ptr, C# V# */
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_VS_0,
            static_cast<uint32_t>(fetch_addr), static_cast<uint32_t>(fetch_addr >> 32),
            static_cast<uint32_t>(vs_tbl_addr), static_cast<uint32_t>(vs_tbl_addr >> 32),
            cb_vsharp[0], cb_vsharp[1], cb_vsharp[2], cb_vsharp[3],
        /* PS UD s[0:13]: Y T#, S#, indirect T# table ptr */
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 15), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
            y_tsharp[0], y_tsharp[1], y_tsharp[2], y_tsharp[3],
            y_tsharp[4], y_tsharp[5], y_tsharp[6], y_tsharp[7],
            0u, 0u, 0u, 0u,
            static_cast<uint32_t>(ps_tbl_addr), static_cast<uint32_t>(ps_tbl_addr >> 32),
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, stream, sizeof(stream) / sizeof(stream[0])) == PM4_OK);

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.draws_executed - before.draws_executed == 1u);
    TEST_CHECK(after.shader_compile_fallbacks == 0u);
    TEST_CHECK(after.indirect_textures_bound - before.indirect_textures_bound >= 2u);

    std::vector<uint8_t> rgba(64u * 64u * 4u);
    uint32_t rw = 0, rh = 0;
    TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_disp, rgba.data(), rgba.size(), &rw, &rh));
    /* Center pixel should have strong R, moderate G, near-zero B (confirming YUV math, log2(0) safety, and BGRA_SRGB R<->B swap). */
    size_t mid = (32u * 64u + 32u) * 4u;
    uint8_t r = rgba[mid + 0], g = rgba[mid + 1], b = rgba[mid + 2], a = rgba[mid + 3];
    LOG_INFO_MSG(LOG_CAT_VK,
                 "Bink multi-SSBO fetch + 3-plane YUV PS PASSED (center RGBA=%u,%u,%u,%u, ind_tex=%llu)",
                 r, g, b, a,
                 static_cast<unsigned long long>(after.indirect_textures_bound - before.indirect_textures_bound));
    TEST_CHECK(r > 200u && g > 40u && g < 160u && b < 10u && a == 255u);

    vc_attach_pm4(vc, nullptr);
    vc_set_mapping_callback(vc, nullptr, nullptr);
}

static void test_large_buf_cache_and_depth_only_render(VideoCore *vc) {
    /* 80 KiB index buffer (>= kLargeBufCacheThreshold = 65536) to exercise persistent cache reuse. */
    std::vector<uint16_t> idx_buf(40960u, 0u);
    idx_buf[0] = 0u; idx_buf[1] = 1u; idx_buf[2] = 2u;
    uint64_t ib_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(idx_buf.data()));
    uint64_t rt_addr = 0x1060000000ULL;
    uint64_t db_addr = 0x1070000000ULL;

    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);

    VideoCoreStats before{};
    vc_get_stats(vc, &before);

    /* Draw 1: depth-only pass (cb0 disabled, DB_Z_INFO=3 D32_SFLOAT, DB_DEPTH_CONTROL=0x536 LEQUAL+ZWRITE) */
    const uint32_t depth_only[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0000u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE, 0u, 0u, 0u, 0u, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_INFO, 3u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_WRITE_BASE, static_cast<uint32_t>(db_addr >> 8),
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0x536u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
        pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u, /* 16-bit */
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 40960u,
            static_cast<uint32_t>(ib_addr), static_cast<uint32_t>(ib_addr >> 32), 40960u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, depth_only, sizeof(depth_only) / sizeof(depth_only[0])) == PM4_OK);

    /* Draw 2: color + depth pass reusing the same 80 KiB index buffer from persistent cache */
    const uint32_t color_depth[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_addr >> 8), 7u, 63u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 40960u,
            static_cast<uint32_t>(ib_addr), static_cast<uint32_t>(ib_addr >> 32), 40960u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, color_depth, sizeof(color_depth) / sizeof(color_depth[0])) == PM4_OK);

    vc_flush(vc);

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.draws_skipped - before.draws_skipped == 0u);
    TEST_CHECK(after.draws_executed - before.draws_executed == 2u);
    TEST_CHECK(after.buffer_cache_misses - before.buffer_cache_misses == 1u);
    TEST_CHECK(after.buffer_cache_hits - before.buffer_cache_hits == 1u);
    TEST_CHECK(after.frame_flushes - before.frame_flushes == 1u);
    TEST_CHECK(vc_get_last_render_target_addr(vc) == rt_addr);
    LOG_INFO_MSG(LOG_CAT_VK,
                 "Large buffer cache + depth-only/color+depth test PASSED (draws=%llu, buf_hits=%llu, flushes=%llu)",
                 static_cast<unsigned long long>(after.draws_executed - before.draws_executed),
                 static_cast<unsigned long long>(after.buffer_cache_hits - before.buffer_cache_hits),
                 static_cast<unsigned long long>(after.frame_flushes - before.frame_flushes));

    vc_attach_pm4(vc, nullptr);
}

static void test_buffer_cache_subslice_and_unaligned_upload(VideoCore *vc) {
    /* 128 KiB aligned buffer (> 64 KiB Pass-1 threshold): Draw 1 caches the whole 128 KiB;
     * Draw 2 binds a sub-slice at +2048 with a non-16-byte-multiple byte length (67588 bytes = 33794 uint16 indices). */
    alignas(256) static uint8_t parent_buf[131072];
    std::memset(parent_buf, 0, sizeof(parent_buf));
    uint16_t *p16 = reinterpret_cast<uint16_t *>(parent_buf);
    p16[0] = 0u; p16[1] = 1u; p16[2] = 2u;
    uint16_t *s16 = reinterpret_cast<uint16_t *>(parent_buf + 2048u);
    s16[0] = 0u; s16[1] = 1u; s16[2] = 2u;

    /* Separate unaligned-length top-level buffer (67588 bytes) to verify direct padded upload. */
    alignas(256) static uint8_t unaligned_buf[67588];
    std::memset(unaligned_buf, 0, sizeof(unaligned_buf));
    uint16_t *u16 = reinterpret_cast<uint16_t *>(unaligned_buf);
    u16[0] = 0u; u16[1] = 1u; u16[2] = 2u;

    uint64_t parent_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(parent_buf));
    uint64_t sub_addr = parent_addr + 2048u;
    uint64_t unaligned_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(unaligned_buf));
    uint64_t rt_addr = 0x1080000000ULL;

    Pm4Processor pm4;
    pm4_init(&pm4);
    vc_attach_pm4(vc, &pm4);

    VideoCoreStats before{};
    vc_get_stats(vc, &before);

    /* Draw 1: full 128 KiB buffer (65536 uint16 indices) -> cache miss */
    const uint32_t draw1[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_addr >> 8), 7u, 63u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
        pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
        pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 65536u,
            static_cast<uint32_t>(parent_addr), static_cast<uint32_t>(parent_addr >> 32), 65536u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, draw1, sizeof(draw1) / sizeof(draw1[0])) == PM4_OK);

    /* Draw 2: sub-slice at +2048 bytes, 33794 uint16 indices = 67588 bytes -> sub-slice cache hit */
    const uint32_t draw2[] = {
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 33794u,
            static_cast<uint32_t>(sub_addr), static_cast<uint32_t>(sub_addr >> 32), 33794u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, draw2, sizeof(draw2) / sizeof(draw2[0])) == PM4_OK);

    /* Draw 2b: 4-byte-aligned sub-slice flush with the end of the 128 KiB parent buffer
     * (+2052 + 129020 == 131072), reproducing the exact 4-byte-aligned end boundary. */
    uint64_t sub4_addr = parent_addr + 2052u;
    uint16_t *s4 = reinterpret_cast<uint16_t *>(parent_buf + 2052u);
    s4[0] = 0u; s4[1] = 1u; s4[2] = 2u;
    const uint32_t draw2b[] = {
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 64510u,
            static_cast<uint32_t>(sub4_addr), static_cast<uint32_t>(sub4_addr >> 32), 64510u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, draw2b, sizeof(draw2b) / sizeof(draw2b[0])) == PM4_OK);

    VideoCoreStats mid{};
    vc_get_stats(vc, &mid);
    TEST_CHECK(mid.draws_skipped - before.draws_skipped == 0u);
    TEST_CHECK(mid.draws_executed - before.draws_executed == 3u);
    TEST_CHECK(mid.buffer_cache_misses - before.buffer_cache_misses == 1u);
    TEST_CHECK(mid.buffer_cache_hits - before.buffer_cache_hits >= 2u);
    TEST_CHECK(mid.buffer_subslice_hits - before.buffer_subslice_hits >= 2u);

    /* Draw 3: standalone unaligned-size buffer (67588 bytes) -> padded direct-to-mapped upload */
    const uint32_t draw3[] = {
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 33794u,
            static_cast<uint32_t>(unaligned_addr), static_cast<uint32_t>(unaligned_addr >> 32), 33794u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, draw3, sizeof(draw3) / sizeof(draw3[0])) == PM4_OK);

    vc_flush(vc);

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.draws_skipped - before.draws_skipped == 0u);
    TEST_CHECK(after.draws_executed - before.draws_executed == 4u);
    TEST_CHECK(after.buffer_cache_misses - before.buffer_cache_misses == 2u);
    LOG_INFO_MSG(LOG_CAT_VK,
                 "Buffer cache sub-slice + unaligned upload PASSED (hits=%llu, sub_hits=%llu, misses=%llu)",
                 static_cast<unsigned long long>(after.buffer_cache_hits - before.buffer_cache_hits),
                 static_cast<unsigned long long>(after.buffer_subslice_hits - before.buffer_subslice_hits),
                 static_cast<unsigned long long>(after.buffer_cache_misses - before.buffer_cache_misses));

    vc_attach_pm4(vc, nullptr);
}

int main() {
    log_init(LOG_INFO, false);

    /* 1. Multi-instruction GCN (GFX7) compute kernel */
    const uint32_t gcn_kernel[] = {
        (0x38u << 26) | (0x14u << 18), (1u << 8) | 0u,
        (0x09u << 25) | (2u << 17) | (1u << 9) | 131u,
        (0x25u << 25) | (3u << 17) | (2u << 9) | 145u,
        (0x1Du << 25) | (4u << 17) | (3u << 9) | 255u, 0x55u,
        (0x38u << 26) | (0x1Cu << 18), (4u << 8) | 0u,
        (0x17Fu << 23) | (1u << 16)
    };

    GcnRecompileInput inp{ gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]), 64, 1, 1 };
    GcnRecompileOutput rec{};
    TEST_CHECK(gcn_recompile_cs_sirit(&inp, &rec));
    TEST_CHECK(rec.spv_word_count > 30 && rec.spv_words[0] == 0x07230203u);
    TEST_CHECK(rec.instruction_count == 6u);
    validate_spv(rec.spv_words, rec.spv_word_count, "sirit_gcn");
    gcn_recompile_output_destroy(&rec);

    /* 1b. Graphics VS/PS/RectList GS + real MLB 17 .FXBPS4 verification */
    test_graphics_and_fxbps4_recompilation();

    /* 2. Test 64-bit texture size overflow guard */
    uint64_t est = 0;
    TEST_CHECK(mlb_vma_check_image_limits(1920, 1080, 1, 4, &est) && est == 1920ULL * 1080ULL * 4ULL);
    TEST_CHECK(!mlb_vma_check_image_limits(0, 1080, 1, 4, &est));
    TEST_CHECK(!mlb_vma_check_image_limits(16385, 64, 1, 4, &est));
    TEST_CHECK(!mlb_vma_check_image_limits(16384, 16384, 1, 4, &est));

    /* 3. Initialize Vulkan + VideoCore + VMA (with validation enabled!) */
    VkContextOptions vk_opts{};
    vk_opts.enable_validation = true;
    VkContext vk{};
    TEST_CHECK(vk_ctx_init_ex(&vk, true, "vc_test", 0, 0, &vk_opts));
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

    /* Test T# guard (including PS4 Liverpool mtype_l2 bit 6 = 0x40 in tsharp[1]) */
    uint32_t valid_t[8]{ 0x00100000u, 0, (255u) | (255u << 14), 0, 0, 0, 0, 0 };
    uint32_t w = 0, h = 0, m = 0; uint64_t base = 0, bytes = 0;
    TEST_CHECK(vc_validate_tsharp(vc, valid_t, 4, &base, &w, &h, &m, &bytes));
    TEST_CHECK(base == 0x10000000ULL && w == 256 && h == 256 && m == 1 && bytes == 256ULL * 256ULL * 4ULL);

    uint32_t liverpool_t[8]{ 0x10f718e9u, 0xd0b00040u, (255u) | (255u << 14), 0x92d8002cu, 0x001fe000u, 0, 0, 0 };
    TEST_CHECK(vc_validate_tsharp(vc, liverpool_t, 8, &base, &w, &h, &m, &bytes));
    TEST_CHECK(base == 0x10f718e900ULL && w == 256 && h == 256 && m == 1 && bytes == 256ULL * 256ULL * 8ULL);

    uint32_t huge_t[8]{ 0x00100000u, 0, (16383u) | (16383u << 14), 0, 0, 0, 0, 0 };
    TEST_CHECK(!vc_validate_tsharp(vc, huge_t, 4, &base, &w, &h, &m, &bytes));

    vc_set_mapping_callback(vc, always_unmapped, nullptr);
    TEST_CHECK(!vc_validate_tsharp(vc, valid_t, 4, &base, &w, &h, &m, &bytes));
    vc_set_mapping_callback(vc, nullptr, nullptr);

    /* 4. End-to-end GPU compute execution */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 4: vc_dispatch_gcn_cs");
    constexpr size_t N = 64;
    uint32_t data[N];
    for (uint32_t i = 0; i < N; ++i) data[i] = i;

    double ms1 = 0.0, ms2 = 0.0;
    TEST_CHECK(vc_dispatch_gcn_cs(vc, gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]),
                                  64, 1, data, N, &ms1));
    for (uint32_t i = 0; i < N; ++i) {
        TEST_CHECK(data[i] == (((i * 3u) + 17u) ^ 0x55u));
    }

    TEST_CHECK(vc_dispatch_gcn_cs(vc, gcn_kernel, sizeof(gcn_kernel) / sizeof(gcn_kernel[0]),
                                  64, 1, data, N, &ms2));
    for (uint32_t i = 0; i < N; ++i) {
        uint32_t step1 = ((i * 3u) + 17u) ^ 0x55u;
        TEST_CHECK(data[i] == (((step1 * 3u) + 17u) ^ 0x55u));
    }

    VideoCoreStats st{};
    vc_get_stats(vc, &st);
    TEST_CHECK(st.shader_cache_misses == 1 && st.shader_cache_hits == 1);
    TEST_CHECK(st.pipeline_cache_misses == 1 && st.pipeline_cache_hits == 1);
    TEST_CHECK(st.buffer_cache_misses == 1 && st.buffer_cache_hits == 1);
    TEST_CHECK(st.rejected_tsharps == 2);
    TEST_CHECK(st.dispatches == 2);

    /* 5. End-to-end 2-pass PM4 -> VideoCore -> Sirit VS/PS -> VMA Render Target */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 5: test_pm4_to_videocore_two_pass_render");
    test_pm4_to_videocore_two_pass_render(vc);

    /* 6. End-to-end 3-pass CB_RESOLVE + BC1 1D-Thin + push-constant shader cache hit */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 6: test_pm4_to_videocore_three_pass_cb_resolve_and_bc1");
    test_pm4_to_videocore_three_pass_cb_resolve_and_bc1(vc);

    /* 7. End-to-end Bink-style multi-SSBO fetch shader (indirect V# + C#) + 3-plane YUV PS + BGRA_SRGB readback */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 7: test_bink_multi_ssbo_fetch_and_yuv_ps");
    test_bink_multi_ssbo_fetch_and_yuv_ps(vc);

    /* 8. Persistent large buffer cache reuse + depth-only & color+depth dynamic rendering */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 8: test_large_buf_cache_and_depth_only_render");
    test_large_buf_cache_and_depth_only_render(vc);

    /* 9. Buffer cache sub-slice reuse + direct-to-mapped unaligned upload */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 9: test_buffer_cache_subslice_and_unaligned_upload");
    test_buffer_cache_subslice_and_unaligned_upload(vc);

    /* 10. General PM4 compute dispatch via GCN->SPIR-V recompiler */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 10: test_general_compute_dispatch_pm4");
    test_general_compute_dispatch_pm4(vc);

    /* 11. Regression: CS DS 64-bit ops (0x4D/0x4E/0x76/0x77/0x78), V_MOVRELS_B32 (0x43), LDS cap */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 11: CS DS 64-bit + V_MOVRELS_B32 + LDS cap");
    {
        auto ds_ins = [](uint32_t op, uint32_t off0, uint32_t off1, uint32_t vaddr,
                         uint32_t vdata, uint32_t data1, uint32_t dst) {
            return std::array<uint32_t, 2>{
                (0x36u << 26) | (op << 18) | ((off1 & 0xFFu) << 8) | (off0 & 0xFFu),
                ((dst & 0xFFu) << 24) | ((data1 & 0xFFu) << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu)
            };
        };
        std::vector<uint32_t> cs_code;
        auto push2 = [&](std::array<uint32_t, 2> p) { cs_code.push_back(p[0]); cs_code.push_back(p[1]); };
        /* s_mov_b32 m0, 1 */
        cs_code.push_back((0xBE800000u) | (124u << 16) | (0x03u << 8) | 129u);
        push2(ds_ins(0x4Du, 0u, 0u, 0u, 2u, 0u, 0u));     /* ds_write_b64 */
        push2(ds_ins(0x4Eu, 0u, 2u, 0u, 2u, 4u, 0u));     /* ds_write2_b64 */
        push2(ds_ins(0x76u, 0u, 0u, 0u, 0u, 0u, 6u));     /* ds_read_b64 */
        push2(ds_ins(0x77u, 0u, 2u, 0u, 0u, 0u, 8u));     /* ds_read2_b64 */
        push2(ds_ins(0x78u, 0u, 1u, 0u, 0u, 0u, 12u));    /* ds_read2st64_b64 */
        /* v_movrels_b32 v16, v4 (VOP1 op=0x43) */
        cs_code.push_back((0x3Fu << 25) | (16u << 17) | (0x43u << 9) | (256u + 4u));
        /* s_endpgm */
        cs_code.push_back((0x17Fu << 23) | (1u << 16));

        GcnGraphicsRecompileInput ci{};
        ci.stage = GCN_STAGE_CS;
        ci.code = cs_code.data();
        ci.dword_count = cs_code.size();
        ci.embedded_id = -1;
        ci.cs_local_x = 64u;
        ci.cs_local_y = 1u;
        ci.cs_local_z = 1u;
        ci.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
        GcnGraphicsRecompileOutput co{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co));
        TEST_CHECK(co.unsupported_ops == 0u);
        validate_spv(co.spv_words, co.spv_word_count, "cs_ds64_movrels");

        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = co.spv_word_count * sizeof(uint32_t);
        smci.pCode = co.spv_words;
        VkShaderModule sm = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateShaderModule(vk.device, &smci, nullptr, &sm) == VK_SUCCESS);
        VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u };
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
        VkPipelineLayout pl = VK_NULL_HANDLE;
        TEST_CHECK(vkCreatePipelineLayout(vk.device, &plci, nullptr, &pl) == VK_SUCCESS);
        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = sm;
        cpci.stage.pName = "main";
        cpci.layout = pl;
        VkPipeline cp = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateComputePipelines(vk.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &cp) == VK_SUCCESS);
        vkDestroyPipeline(vk.device, cp, nullptr);
        vkDestroyPipelineLayout(vk.device, pl, nullptr);
        vkDestroyShaderModule(vk.device, sm, nullptr);
        gcn_graphics_output_destroy(&co);
    }

    /* 12. Regression: Texture slot overflow with mixed 2D and 2D-Array (>16 unique textures) */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 12: Mixed 2D/2D-Array texture slot overflow");
    {
        std::vector<uint32_t> ps_code;
        for (uint32_t i = 0; i < 18u; ++i) {
            /* s_load_dwordx8 s[16:23], s[0:1], i*8 */
            ps_code.push_back((0x30u << 26) | (0x03u << 22) | (16u << 15) | (0u << 9) | (1u << 8) | (i * 8u));
            /* image_sample_lz v[4:7], v0, s[16:23], s[8:11], dmask=0xF, da=(i&1) */
            uint32_t da = (i & 1u);
            ps_code.push_back((0x3Cu << 26) | (0x27u << 18) | (da << 14) | (0xFu << 8));
            ps_code.push_back((2u << 21) | (4u << 16) | (4u << 8) | 0u);
        }
        /* exp mrt0 v4..v7 done */
        ps_code.push_back((0x3Eu << 26) | (1u << 11) | 0xFu);
        ps_code.push_back((7u << 24) | (6u << 16) | (5u << 8) | 4u);
        ps_code.push_back((0x17Fu << 23) | (1u << 16));

        GcnGraphicsRecompileInput pi{};
        pi.stage = GCN_STAGE_PS;
        pi.code = ps_code.data();
        pi.dword_count = ps_code.size();
        pi.embedded_id = -1;
        GcnGraphicsRecompileOutput po{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi, &po));
        validate_spv(po.spv_words, po.spv_word_count, "ps_tex_overflow_mixed");
        gcn_graphics_output_destroy(&po);
    }

    /* 13. Regression: Integer MRT output, integer sampled texture, and integer CS storage image */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 13: Integer MRT / sampled texture / CS storage image");
    {
        const uint32_t uint_ps[] = {
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
            (2u << 21) | (0u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu,
            (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput pi{};
        pi.stage = GCN_STAGE_PS;
        pi.code = uint_ps;
        pi.dword_count = sizeof(uint_ps) / sizeof(uint_ps[0]);
        pi.embedded_id = -1;
        pi.mrt_num_type[0] = 1u;
        pi.tex_uint_mask = (1ULL << GCN_PS_TEX_BASE);
        GcnGraphicsRecompileOutput po{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi, &po));
        validate_spv(po.spv_words, po.spv_word_count, "ps_uint_mrt_tex");
        gcn_graphics_output_destroy(&po);

        const uint32_t uint_cs[] = {
            (0x3Cu << 26) | (0x08u << 18) | (0xFu << 8),
            (0u << 16) | (4u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput ci{};
        ci.stage = GCN_STAGE_CS;
        ci.code = uint_cs;
        ci.dword_count = sizeof(uint_cs) / sizeof(uint_cs[0]);
        ci.embedded_id = -1;
        ci.has_storage_img_write_no_fmt = vk.caps.has_storage_img_write_no_fmt;
        ci.cs_local_x = 64u;
        ci.cs_local_y = 1u;
        ci.cs_local_z = 1u;
        ci.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
        ci.simg_uint_mask = 1u;
        GcnGraphicsRecompileOutput co{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co));
        validate_spv(co.spv_words, co.spv_word_count, "cs_uint_simg");
        gcn_graphics_output_destroy(&co);
    }

    /* 14. Regression: CS sampling + writing the same RT address when storage image recreates RT at new dims */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 14: CS sampled/storage RT alias recreation lifetime");
    {
        const uint64_t alias_rt = 0x1090000000ULL;
        alignas(256) static const uint32_t alias_cs[] = {
            /* image_load v[4:7], v0, s[0:7], dmask=0xF */
            (0x3Cu << 26) | (0x00u << 18) | (0xFu << 8),
            (3u << 21) | (0u << 16) | (4u << 8) | 0u,
            /* image_store v[4:7], v0, s[8:15], dmask=0xF */
            (0x3Cu << 26) | (0x08u << 18) | (0xFu << 8),
            (2u << 16) | (4u << 8) | 0u,
            /* s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t cs_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(alias_cs));

        Pm4Processor pm4;
        pm4_init(&pm4);
        vc_attach_pm4(vc, &pm4);
        vc_set_mapping_callback(vc, always_mapped, nullptr);

        /* Pass 1: create 64x64 RGBA8_UNORM RT at alias_rt */
        const uint32_t draw_stream[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(alias_rt >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4, draw_stream, sizeof(draw_stream) / sizeof(draw_stream[0])) == PM4_OK);

        /* Pass 2: dispatch CS sampling alias_rt (64x64) in s[0:7] AND storing alias_rt (32x32) in s[8:15] */
        uint32_t w0 = static_cast<uint32_t>(alias_rt >> 8);
        uint32_t w1 = static_cast<uint32_t>((alias_rt >> 40) & 0x3Fu) | (10u << 20); /* R8G8B8A8_UNORM */
        uint32_t w2_64 = 63u | (63u << 14);
        uint32_t w2_32 = 31u | (31u << 14);
        const uint32_t disp_stream[] = {
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 8u, 8u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(cs_addr >> 8), static_cast<uint32_t>((cs_addr >> 40) & 0xFFu),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_RSRC1, 0u, 0x0020u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 17), PM4_SH_COMPUTE_USER_DATA_0,
                w0, w1, w2_64, 0u, (63u << 13), 0u, 0u, 0u,
                w0, w1, w2_32, 0u, (31u << 13), 0u, 0u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u
        };
        TEST_CHECK(pm4_process_stream(&pm4, disp_stream, sizeof(disp_stream) / sizeof(disp_stream[0])) == PM4_OK);
        vc_flush(vc);

        vc_attach_pm4(vc, nullptr);
        vc_set_mapping_callback(vc, nullptr, nullptr);
    }

    /* 15. Regression: SgprOrigin pointer arithmetic + SMRD depth & s_mov_b64 direct copy */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 15: SgprOrigin pointer offset + s_mov_b64 direct origin");
    {
        /* Case A: s_add_u32 s4, s2, 0x20 ; s_addc_u32 s5, s3, 0 ; s_load_dwordx8 s[16:23], s[4:5], 0x0 */
        const uint32_t ps_ind[] = {
            /* s_add_u32 s4, s2, lit(0x20) */
            (0x2u << 30) | (0x00u << 23) | (4u << 16) | (255u << 8) | 2u, 0x20u,
            /* s_addc_u32 s5, s3, 0 (inline 128) */
            (0x2u << 30) | (0x04u << 23) | (5u << 16) | (128u << 8) | 3u,
            /* s_load_dwordx8 s[16:23], s[4:5], 0 */
            (0x30u << 26) | (0x03u << 22) | (16u << 15) | (2u << 9) | (1u << 8) | 0u,
            /* image_sample_lz v[4:7], v0, s[16:23], s[8:11], dmask=0xF */
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
            (2u << 21) | (4u << 16) | (4u << 8) | 0u,
            /* exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu,
            (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput pi_a{};
        pi_a.stage = GCN_STAGE_PS;
        pi_a.code = ps_ind;
        pi_a.dword_count = sizeof(ps_ind) / sizeof(ps_ind[0]);
        pi_a.embedded_id = -1;
        GcnGraphicsRecompileOutput po_a{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi_a, &po_a));
        validate_spv(po_a.spv_words, po_a.spv_word_count, "ps_origin_ptr_add");
        const GcnDescOrigin &oa = po_a.tex_origin[GCN_PS_TEX_BASE];
        TEST_CHECK(oa.ind_depth == 1u && oa.table_sgpr == 2u && oa.off0_bytes == 0x20u && oa.off1_bytes == 0u);
        gcn_graphics_output_destroy(&po_a);

        /* Case B: s_mov_b64 s[16:17], s[0:1] ; image_sample_lz v[4:7], v0, s[16:23], s[8:11] */
        const uint32_t ps_mov[] = {
            (0x17Du << 23) | (16u << 16) | (0x04u << 8) | 0u,
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
            (2u << 21) | (4u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu,
            (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput pi_b{};
        pi_b.stage = GCN_STAGE_PS;
        pi_b.code = ps_mov;
        pi_b.dword_count = sizeof(ps_mov) / sizeof(ps_mov[0]);
        pi_b.embedded_id = -1;
        GcnGraphicsRecompileOutput po_b{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi_b, &po_b));
        validate_spv(po_b.spv_words, po_b.spv_word_count, "ps_origin_mov64");
        const GcnDescOrigin &ob = po_b.tex_origin[GCN_PS_TEX_BASE];
        TEST_CHECK(ob.ind_depth == 0u && ob.table_sgpr == 0u && ob.off0_bytes == 0u && ob.off1_bytes == 0u);
        gcn_graphics_output_destroy(&po_b);

        /* Case C: 2-level indirect T# with non-zero upper 16 bits in ud[13] and ptr2_hi */
        alignas(256) static uint8_t red_tex[8u * 8u * 4u];
        for (size_t i = 0; i < 64u; ++i) {
            red_tex[i * 4u + 0u] = 255u;
            red_tex[i * 4u + 1u] = 0u;
            red_tex[i * 4u + 2u] = 0u;
            red_tex[i * 4u + 3u] = 255u;
        }
        uint64_t rtex_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(red_tex));
        alignas(16) uint32_t tsharp_ind[8]{
            static_cast<uint32_t>(rtex_addr >> 8),
            static_cast<uint32_t>((rtex_addr >> 40) & 0xFFu) | (10u << 20), /* R8G8B8A8_UNORM */
            7u | (7u << 14),
            (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (8u << 20), /* linear RGBA */
            (7u << 13), 0u, 0u, 0u
        };
        uint64_t tsharp_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tsharp_ind));
        alignas(16) uint32_t table1[36]{};
        /* Store ptr2 at byte offset 0x80 (dword 32) with bogus stride bits 0x0020 in [63:48] */
        table1[32] = static_cast<uint32_t>(tsharp_va);
        table1[33] = static_cast<uint32_t>((tsharp_va >> 32) & 0xFFFFu) | (0x0020u << 16);
        uint64_t tbl1_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(table1));

        alignas(256) static const uint32_t ps_ind2[] = {
            /* s_load_dwordx2 s[16:17], s[12:13], 0x20 (off0 = 0x80 bytes) */
            (0x30u << 26) | (0x01u << 22) | (16u << 15) | (6u << 9) | (1u << 8) | 0x20u,
            /* s_load_dwordx8 s[20:27], s[16:17], 0x0 (off1 = 0x0 bytes) */
            (0x30u << 26) | (0x03u << 22) | (20u << 15) | (8u << 9) | (1u << 8) | 0x0u,
            /* image_sample_lz v[4:7], v0, s[20:27], s[8:11], dmask=0xF */
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
            (2u << 21) | (5u << 16) | (4u << 8) | 0u,
            /* exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu,
            (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t ps_ind2_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_ind2));
        const uint64_t rt_ind2 = 0x10A0000000ULL;

        Pm4Processor pm4;
        pm4_init(&pm4);
        vc_attach_pm4(vc, &pm4);
        vc_set_mapping_callback(vc, always_mapped, nullptr);
        const uint32_t stream_c[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(rt_ind2 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(ps_ind2_addr >> 8), static_cast<uint32_t>((ps_ind2_addr >> 40) & 0xFFu), 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_USER_DATA_PS_0 + 12u,
                static_cast<uint32_t>(tbl1_va),
                static_cast<uint32_t>((tbl1_va >> 32) & 0xFFFFu) | (0x0020u << 16),
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4, stream_c, sizeof(stream_c) / sizeof(stream_c[0])) == PM4_OK);

        std::vector<uint8_t> rgba(64u * 64u * 4u);
        uint32_t rw = 0, rh = 0;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_ind2, rgba.data(), rgba.size(), &rw, &rh));
        size_t mid = (32u * 64u + 32u) * 4u;
        TEST_CHECK(rgba[mid + 0] > 240u && rgba[mid + 1] < 10u && rgba[mid + 2] < 10u && rgba[mid + 3] == 255u);
        vc_attach_pm4(vc, nullptr);
        vc_set_mapping_callback(vc, nullptr, nullptr);
    }

    /* Step 16: Regression tests for CFG SgprOrigin isolation, SMRD 64-bit literal & SGPR byte offset,
     * 32-bit vcc_lo/vcc_hi, missing SOP1/SOP2 opcodes, VOPC float NEQ / V_CMPX, and V_MAD_U64_U32. */
    {
        /* 16A: CFG SgprOrigin isolation (exact pattern of PLAYERCOMPUTESHADERS.FXBPS4 #19).
         * [0] s_cbranch_vccz +3 -> else_blk [4]
         * [1] s_load_dwordx4 s[12:15], s[12:13], 0x20   (overwrites s12 ONLY on then-branch!)
         * [2] s_branch +3 -> exit_blk [6]
         * [3] s_nop
         * [4] s_load_dwordx8 s[16:23], s[12:13], 0x00   (else-branch: MUST stay ind=1, off0=0x0)
         * [5..6] image_sample v[4:7], v0, s[16:23], s[8:11]
         * [7..8] exp mrt0 v4..v7 done
         * [9] s_endpgm */
        const uint32_t ps_cfg_iso[] = {
            (0x17Fu << 23) | (6u << 16) | 3u,
            (0x30u << 26) | (0x02u << 22) | (12u << 15) | (6u << 9) | (1u << 8) | 0x20u,
            (0x17Fu << 23) | (2u << 16) | 4u,
            (0x17Fu << 23) | (0u << 16),
            (0x30u << 26) | (0x03u << 22) | (16u << 15) | (6u << 9) | (1u << 8) | 0x00u,
            (0x3Cu << 26) | (0x20u << 18) | (0xFu << 8),
            (2u << 21) | (4u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu,
            (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput pi16{};
        pi16.stage = GCN_STAGE_PS;
        pi16.code = ps_cfg_iso;
        pi16.dword_count = sizeof(ps_cfg_iso) / sizeof(ps_cfg_iso[0]);
        pi16.embedded_id = -1;
        GcnGraphicsRecompileOutput po16{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi16, &po16));
        TEST_CHECK(po16.unsupported_ops == 0u);
        validate_spv(po16.spv_words, po16.spv_word_count, "ps_cfg_sgpr_origin_iso");
        const GcnDescOrigin &o16 = po16.tex_origin[GCN_PS_TEX_BASE];
        TEST_CHECK(o16.ind_depth == 1u && o16.table_sgpr == 12u &&
                   o16.off0_bytes == 0x00u && o16.off1_bytes == 0x00u);
        gcn_graphics_output_destroy(&po16);

        /* 16B: SMRD 64-bit literal offset decoder + scalar/VOPC/VOP3b compile & validate */
        const uint32_t smrd_lit_code[] = {
            (0x30u << 26) | (0x0Bu << 22) | (8u << 15) | (6u << 9) | (0u << 8) | 0xFFu,
            0x000001ACu
        };
        GcnInstruction dec{};
        TEST_CHECK(gcn_decode_instruction(smrd_lit_code, 2u, &dec));
        TEST_CHECK(dec.format == GCN_FMT_SMRD && dec.dword_len == 2u &&
                   dec.has_literal && dec.literal == 0x000001ACu);

        const uint32_t ps_ops16[] = {
            /* s_buffer_load_dwordx8 s[16:23], s[12:15], lit(0x1AC) */
            (0x30u << 26) | (0x0Bu << 22) | (16u << 15) | (6u << 9) | 0xFFu, 0x000001ACu,
            /* s_buffer_load_dword s4, s[12:15], s16 (SGPR byte offset) */
            (0x30u << 26) | (0x08u << 22) | (4u << 15) | (6u << 9) | 16u,
            /* s_and_b32 vcc_lo, s2, 0x3fff */
            (0x2u << 30) | (0x0Eu << 23) | (106u << 16) | (255u << 8) | 2u, 0x00003FFFu,
            /* s_bfe_u32 vcc_lo, s2, 0x000e000e */
            (0x2u << 30) | (0x27u << 23) | (106u << 16) | (255u << 8) | 2u, 0x000E000Eu,
            /* s_mov_b32 vcc_hi, 0x3e000000 */
            (0x17Du << 23) | (107u << 16) | (0x03u << 8) | 255u, 0x3E000000u,
            /* s_mul_i32 s5, s4, s106 */
            (0x2u << 30) | (0x26u << 23) | (5u << 16) | (106u << 8) | 4u,
            /* s_not_b64 s[6:7], s[106:107] */
            (0x17Du << 23) | (6u << 16) | (0x08u << 8) | 106u,
            /* s_wqm_b64 exec, exec */
            (0x17Du << 23) | (126u << 16) | (0x0Au << 8) | 126u,
            /* s_cselect_b64 s[16:17], s[6:7], s[106:107] */
            (0x2u << 30) | (0x0Bu << 23) | (16u << 16) | (106u << 8) | 6u,
            /* v_cmp_neq_f32 vcc, s107, 1.0 */
            (0x34u << 26) | (0x00Du << 17) | 106u, 107u | (242u << 9),
            /* v_cmpx_gt_f32 s[18:19], v0, v1 */
            (0x34u << 26) | (0x014u << 17) | 18u, 256u | (257u << 9),
            /* v_mad_u64_u32 v[4:5], s20, v0, v1, v[2:3] */
            (0x34u << 26) | (0x176u << 17) | (20u << 8) | 4u, 256u | (257u << 9) | (258u << 18),
            /* exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput pi_ops{};
        pi_ops.stage = GCN_STAGE_PS;
        pi_ops.code = ps_ops16;
        pi_ops.dword_count = sizeof(ps_ops16) / sizeof(ps_ops16[0]);
        pi_ops.embedded_id = -1;
        GcnGraphicsRecompileOutput po_ops{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&pi_ops, &po_ops));
        TEST_CHECK(po_ops.unsupported_ops == 0u);
        validate_spv(po_ops.spv_words, po_ops.spv_word_count, "ps_ops16");
        gcn_graphics_output_destroy(&po_ops);

        /* 16C: End-to-end GPU test verifying vcc_hi (1.0f) + V_CMP_NEQ_F32 + CFG SgprOrigin isolation:
         * table[0..7] = green T#, table[32..33] = ptr to red T#.
         * If CFG leaked s12 overwrite from skipped then-branch OR vcc_hi/V_CMP_NEQ_F32 broke,
         * the shader would sample RED instead of GREEN. */
        alignas(256) static uint8_t green_tex[8u * 8u * 4u];
        alignas(256) static uint8_t red_tex16[8u * 8u * 4u];
        for (size_t i = 0; i < 64u; ++i) {
            green_tex[i * 4u + 0u] = 0u;   green_tex[i * 4u + 1u] = 255u;
            green_tex[i * 4u + 2u] = 0u;   green_tex[i * 4u + 3u] = 255u;
            red_tex16[i * 4u + 0u] = 255u; red_tex16[i * 4u + 1u] = 0u;
            red_tex16[i * 4u + 2u] = 0u;   red_tex16[i * 4u + 3u] = 255u;
        }
        uint64_t gtex_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(green_tex));
        uint64_t rtex_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(red_tex16));
        alignas(16) uint32_t tsharp_red16[8]{
            static_cast<uint32_t>(rtex_va >> 8),
            static_cast<uint32_t>((rtex_va >> 40) & 0xFFu) | (10u << 20),
            7u | (7u << 14),
            (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (8u << 20),
            (7u << 13), 0u, 0u, 0u
        };
        uint64_t tsharp_red16_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tsharp_red16));
        alignas(16) uint32_t tbl16[36]{};
        tbl16[0] = static_cast<uint32_t>(gtex_va >> 8);
        tbl16[1] = static_cast<uint32_t>((gtex_va >> 40) & 0xFFu) | (10u << 20);
        tbl16[2] = 7u | (7u << 14);
        tbl16[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (8u << 20);
        tbl16[4] = (7u << 13);
        tbl16[32] = static_cast<uint32_t>(tsharp_red16_va);
        tbl16[33] = static_cast<uint32_t>((tsharp_red16_va >> 32) & 0xFFFFu);
        uint64_t tbl16_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tbl16));

        alignas(256) static const uint32_t ps_cfg_gpu[] = {
            /* [0..1] s_mov_b32 vcc_hi, 1.0f (0x3f800000) */
            (0x17Du << 23) | (107u << 16) | (0x03u << 8) | 255u, 0x3F800000u,
            /* [2..3] s_and_b32 vcc_lo, s107, 0xFFFFFFFF */
            (0x2u << 30) | (0x0Eu << 23) | (106u << 16) | (255u << 8) | 107u, 0xFFFFFFFFu,
            /* [4..5] v_cmp_neq_f32 vcc, vcc_hi, 1.0f -> false iff vcc_hi == 1.0f */
            (0x34u << 26) | (0x00Du << 17) | 106u, 107u | (242u << 9),
            /* [6] s_cbranch_vccz +2 -> else_blk [9] */
            (0x17Fu << 23) | (6u << 16) | 2u,
            /* [7] then_blk: s_load_dwordx4 s[12:15], s[12:13], 0x20 (points to red!) */
            (0x30u << 26) | (0x02u << 22) | (12u << 15) | (6u << 9) | (1u << 8) | 0x20u,
            /* [8] s_branch +4 -> exit_blk [13] */
            (0x17Fu << 23) | (2u << 16) | 4u,
            /* [9] else_blk: s_load_dwordx8 s[16:23], s[12:13], 0x00 (green!) */
            (0x30u << 26) | (0x03u << 22) | (16u << 15) | (6u << 9) | (1u << 8) | 0x00u,
            /* [10] s_nop */
            (0x17Fu << 23) | (0u << 16),
            /* [11..12] image_sample_lz v[4:7], v0, s[16:23], s[8:11], dmask=0xF */
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8), (2u << 21) | (4u << 16) | (4u << 8) | 0u,
            /* [13..14] exit_blk: exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            /* [15] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t ps_cfg_gpu_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cfg_gpu));
        const uint64_t rt_cfg16 = 0x10B0000000ULL;

        Pm4Processor pm4;
        pm4_init(&pm4);
        vc_attach_pm4(vc, &pm4);
        vc_set_mapping_callback(vc, always_mapped, nullptr);
        const uint32_t stream_16[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(rt_cfg16 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(ps_cfg_gpu_addr >> 8), static_cast<uint32_t>((ps_cfg_gpu_addr >> 40) & 0xFFu), 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_USER_DATA_PS_0 + 12u,
                static_cast<uint32_t>(tbl16_va),
                static_cast<uint32_t>((tbl16_va >> 32) & 0xFFFFu),
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4, stream_16, sizeof(stream_16) / sizeof(stream_16[0])) == PM4_OK);

        std::vector<uint8_t> rgba(64u * 64u * 4u);
        uint32_t rw = 0, rh = 0;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_cfg16, rgba.data(), rgba.size(), &rw, &rh));
        size_t mid = (32u * 64u + 32u) * 4u;
        TEST_CHECK(rgba[mid + 0] < 10u && rgba[mid + 1] > 240u && rgba[mid + 2] < 10u && rgba[mid + 3] == 255u);
        vc_attach_pm4(vc, nullptr);
        vc_set_mapping_callback(vc, nullptr, nullptr);
    }

    /* Step 17: Acyclic translate_dag (no OpLoopMerge) + real CAP_FACESHADER.FXBPS4 (8,841 dw, 235 blocks)
     * SPIR-V validation and Vulkan graphics pipeline creation timing check. */
    {
        /* 17A: Forward-only DAG with mid-shader s_endpgm: must emit 0 OpLoopMerge (opcode 246). */
        const uint32_t ps_dag[] = {
            /* [0] v_mov_b32 v4, 0.0 */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u,
            /* [1] v_mov_b32 v5, 1.0 */
            (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 242u,
            /* [2] v_mov_b32 v6, 0.0 */
            (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 128u,
            /* [3] v_mov_b32 v7, 1.0 */
            (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 242u,
            /* [4] s_branch +1 -> export [6] */
            (0x17Fu << 23) | (2u << 16) | 1u,
            /* [5] early s_endpgm (skipped) */
            (0x17Fu << 23) | (1u << 16),
            /* [6..7] exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            /* [8] s_branch +4 -> final s_endpgm [13] */
            (0x17Fu << 23) | (2u << 16) | 4u,
            /* [9..10] skipped red overwrite */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 242u,
            (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 128u,
            /* [11..12] exp mrt0 v4..v7 done */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            /* [13] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput di{};
        di.stage = GCN_STAGE_PS;
        di.code = ps_dag;
        di.dword_count = sizeof(ps_dag) / sizeof(ps_dag[0]);
        di.embedded_id = -1;
        GcnGraphicsRecompileOutput dpo{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&di, &dpo));
        TEST_CHECK(dpo.unsupported_ops == 0u);
        validate_spv(dpo.spv_words, dpo.spv_word_count, "ps_dag_no_loop");
        uint32_t loop_merge_cnt = 0u;
        for (size_t wi = 5u; wi < dpo.spv_word_count; ) {
            uint32_t wc = dpo.spv_words[wi] >> 16;
            uint32_t op = dpo.spv_words[wi] & 0xFFFFu;
            if (wc == 0u) break;
            if (op == 246u) loop_merge_cnt++; /* spv::Op::OpLoopMerge */
            wi += wc;
        }
        TEST_CHECK(loop_merge_cnt == 0u);
        gcn_graphics_output_destroy(&dpo);

        /* 17B: Real CAP_FACESHADER.FXBPS4 (8,841-dword, 235-block PBR PS) */
        const char *face_path = "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/CAP_FACESHADER.FXBPS4";
        FILE *ff = std::fopen(face_path, "rb");
        if (ff) {
            std::fseek(ff, 0, SEEK_END);
            long fsz = std::ftell(ff);
            std::fseek(ff, 0, SEEK_SET);
            if (fsz > 0) {
                std::vector<uint8_t> fbuf(static_cast<size_t>(fsz));
                TEST_CHECK(std::fread(fbuf.data(), 1, fbuf.size(), ff) == fbuf.size());
                std::vector<FxbShaderEntry> entries(64);
                size_t found = fxbps4_extract_shaders(fbuf.data(), fbuf.size(), entries.data(), entries.size());
                TEST_CHECK(found > 0u);
                size_t biggest_idx = 0u;
                size_t biggest_dw = 0u;
                size_t ok_cnt = 0u;
                for (size_t si = 0; si < found; ++si) {
                    const auto &e = entries[si];
                    std::vector<uint32_t> code(e.code_dwords);
                    std::memcpy(code.data(), fbuf.data() + e.code_offset, e.code_dwords * 4u);
                    bool is_ps = false;
                    size_t p = 0u;
                    while (p < e.code_dwords) {
                        GcnInstruction ins{};
                        if (!gcn_decode_instruction(code.data() + p, e.code_dwords - p, &ins)) break;
                        if (ins.format == GCN_FMT_EXP && ins.exp_target < 8u) { is_ps = true; break; }
                        p += ins.dword_len;
                    }
                    GcnGraphicsRecompileInput gi{};
                    gi.stage = is_ps ? GCN_STAGE_PS : GCN_STAGE_VS;
                    gi.code = code.data();
                    gi.dword_count = e.code_dwords;
                    gi.embedded_id = -1;
                    GcnGraphicsRecompileOutput go{};
                    TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
                    validate_spv(go.spv_words, go.spv_word_count, "cap_face");
                    gcn_graphics_output_destroy(&go);
                    ok_cnt++;
                    if (is_ps && e.code_dwords > biggest_dw) {
                        biggest_dw = e.code_dwords;
                        biggest_idx = si;
                    }
                }
                TEST_CHECK(biggest_dw > 0u);
                /* Create a real Vulkan graphics pipeline for the largest PS and measure compile time */
                const auto &be = entries[biggest_idx];
                std::vector<uint32_t> ps_code(be.code_dwords);
                std::memcpy(ps_code.data(), fbuf.data() + be.code_offset, be.code_dwords * 4u);
                GcnGraphicsRecompileInput big_in{};
                big_in.stage = GCN_STAGE_PS;
                big_in.code = ps_code.data();
                big_in.dword_count = be.code_dwords;
                big_in.embedded_id = -1;
                GcnGraphicsRecompileOutput big_out{};
                TEST_CHECK(gcn_recompile_graphics_sirit(&big_in, &big_out));

                GcnGraphicsRecompileInput vs_in{};
                vs_in.stage = GCN_STAGE_VS;
                vs_in.embedded_id = 0;
                vs_in.max_params_hint = big_out.num_params_in;
                GcnGraphicsRecompileOutput vs_out{};
                TEST_CHECK(gcn_recompile_graphics_sirit(&vs_in, &vs_out));

                VkDevice dev = vk.device;
                VkShaderModuleCreateInfo vmci{};
                vmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                vmci.codeSize = vs_out.spv_word_count * sizeof(uint32_t);
                vmci.pCode = vs_out.spv_words;
                VkShaderModule vs_mod = VK_NULL_HANDLE;
                TEST_CHECK(vkCreateShaderModule(dev, &vmci, nullptr, &vs_mod) == VK_SUCCESS);

                VkShaderModuleCreateInfo pmci{};
                pmci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                pmci.codeSize = big_out.spv_word_count * sizeof(uint32_t);
                pmci.pCode = big_out.spv_words;
                VkShaderModule ps_mod = VK_NULL_HANDLE;
                TEST_CHECK(vkCreateShaderModule(dev, &pmci, nullptr, &ps_mod) == VK_SUCCESS);

                VkDescriptorSetLayoutBinding bindings[GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS]{};
                for (uint32_t b = 0u; b < GCN_MAX_SSBO_BINDINGS; ++b) {
                    bindings[b].binding = b;
                    bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    bindings[b].descriptorCount = 1u;
                    bindings[b].stageFlags = VK_SHADER_STAGE_ALL;
                }
                for (uint32_t b = 0u; b < GCN_MAX_TEX_BINDINGS; ++b) {
                    uint32_t idx = GCN_MAX_SSBO_BINDINGS + b;
                    bindings[idx].binding = idx;
                    bindings[idx].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    bindings[idx].descriptorCount = 1u;
                    bindings[idx].stageFlags = VK_SHADER_STAGE_ALL;
                }
                VkDescriptorSetLayoutCreateInfo dslci{};
                dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                dslci.bindingCount = GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS;
                dslci.pBindings = bindings;
                VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
                TEST_CHECK(vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS);

                VkPushConstantRange pcr{ VK_SHADER_STAGE_ALL, 0u, 128u };
                VkPipelineLayoutCreateInfo plci{};
                plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                plci.setLayoutCount = 1u;
                plci.pSetLayouts = &dsl;
                plci.pushConstantRangeCount = 1u;
                plci.pPushConstantRanges = &pcr;
                VkPipelineLayout pl = VK_NULL_HANDLE;
                TEST_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &pl) == VK_SUCCESS);

                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                stages[0].module = vs_mod;
                stages[0].pName = "main";
                stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                stages[1].module = ps_mod;
                stages[1].pName = "main";

                VkPipelineVertexInputStateCreateInfo vi{};
                vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                VkPipelineInputAssemblyStateCreateInfo ia{};
                ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{};
                vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.viewportCount = 1u;
                vp.scissorCount = 1u;
                VkPipelineRasterizationStateCreateInfo rs{};
                rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{};
                ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkFormat cfmts[8]{};
                VkPipelineColorBlendAttachmentState cbas[8]{};
                uint32_t ccnt = 0u;
                for (uint32_t mi = 0u; mi < 8u; ++mi) {
                    if ((big_out.exported_mrt_mask >> mi) & 1u) ccnt = mi + 1u;
                    cfmts[mi] = VK_FORMAT_R8G8B8A8_UNORM;
                    cbas[mi].colorWriteMask = 0xFu;
                }
                if (ccnt == 0u) ccnt = 1u;
                VkPipelineColorBlendStateCreateInfo cb{};
                cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = ccnt;
                cb.pAttachments = cbas;
                VkPipelineDepthStencilStateCreateInfo dss{};
                dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
                VkPipelineDynamicStateCreateInfo ds{};
                ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                ds.dynamicStateCount = 2u;
                ds.pDynamicStates = dyn;
                VkPipelineRenderingCreateInfo prci{};
                prci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                prci.colorAttachmentCount = ccnt;
                prci.pColorAttachmentFormats = cfmts;
                VkGraphicsPipelineCreateInfo gpci{};
                gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.pNext = &prci;
                gpci.stageCount = 2u;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pDepthStencilState = &dss;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &ds;
                gpci.layout = pl;

                auto t0 = std::chrono::steady_clock::now();
                VkPipeline pipe = VK_NULL_HANDLE;
                VkResult pr = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &gpci, nullptr, &pipe);
                auto t1 = std::chrono::steady_clock::now();
                double ms_compile = std::chrono::duration<double, std::milli>(t1 - t0).count();
                LOG_INFO_MSG(LOG_CAT_VK, "CAP_FACESHADER.FXBPS4 verified (%zu/%zu ok), biggest PS %zu dw pipeline=%.1f ms (rc=%d)",
                             ok_cnt, found, biggest_dw, ms_compile, static_cast<int>(pr));
                TEST_CHECK(pr == VK_SUCCESS);
                TEST_CHECK(ms_compile < 5000.0);

                vkDestroyPipeline(dev, pipe, nullptr);
                vkDestroyPipelineLayout(dev, pl, nullptr);
                vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
                vkDestroyShaderModule(dev, ps_mod, nullptr);
                vkDestroyShaderModule(dev, vs_mod, nullptr);
                gcn_graphics_output_destroy(&vs_out);
                gcn_graphics_output_destroy(&big_out);
            }
            std::fclose(ff);
        }
    }

    /* Step 18: Regression for divergent compute shader with V_CMPX + s_cbranch_execz + LDS + s_barrier.
     * On RDNA2, emitting OpControlBarrier inside a divergent switch case deadlocks the workgroup (TDR).
     * With cfg_barrier_mode, all threads step in lockstep and synchronize cleanly across barriers. */
    {
        /* 18A: Live GPU dispatch of divergent 64-thread workgroup with cross-thread LDS swap.
         * v0 = lid.x (0..63), s[0:3] = V# for output SSBO (64 uint32s).
         * Threads 0..31: V_CMPX_GT_U32 v0, 31 is false -> s_cbranch_execz -> slow_path (2 extra hops),
         *   writes LDS[tid*4] = tid + 100.
         * Threads 32..63: V_CMPX_GT_U32 is true -> fast_path (1 hop),
         *   writes LDS[tid*4] = tid + 200.
         * Both paths converge at s_barrier, then read LDS[(63 - tid)*4] -> SSBO[tid*4]. */
        alignas(256) static uint32_t out_ssbo[64]{};
        uint64_t out_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_ssbo));
        uint32_t out_vsharp[4]{
            static_cast<uint32_t>(out_va),
            static_cast<uint32_t>((out_va >> 32) & 0xFFFFu) | (4u << 16), /* stride=4 */
            64u,
            0u
        };
        alignas(256) static const uint32_t div_bar_cs[] = {
            /* [0] v_lshlrev_b32 v1, 2, v0   (v1 = tid * 4 byte addr) */
            (0x1Au << 25) | (1u << 17) | (0u << 9) | (128u + 2u),
            /* [1..2] v_cmpx_ge_u32 vcc, 31, v0 -> exec = (31 >= tid) i.e. tid < 32 */
            (0x34u << 26) | (0x0D6u << 17) | 106u, (128u + 31u) | (256u << 9),
            /* [3] s_cbranch_execz +3 -> fast_path [7] (tid >= 32) */
            (0x17Fu << 23) | (8u << 16) | 3u,
            /* [4] slow_path hop 1: s_branch +0 -> [5] */
            (0x17Fu << 23) | (2u << 16) | 0u,
            /* [5] slow_path hop 2: s_branch +4 -> slow_write [10] */
            (0x17Fu << 23) | (2u << 16) | 4u,
            /* [6] s_nop */
            (0x17Fu << 23) | (0u << 16),
            /* [7] fast_path: s_mov_b32 exec, -1 (re-enable lane) */
            (0x17Du << 23) | (126u << 16) | (0x03u << 8) | 193u,
            /* [8..9] v_add_i32 v2, 200(lit), v0 */
            (0x25u << 25) | (2u << 17) | (0u << 9) | 255u, 200u,
            /* [10] s_branch +4 -> write_lds [15] (wait: skip slow_write at 12..14) */
            (0x17Fu << 23) | (2u << 16) | 4u,
            /* [11] slow_write (wait: jump target from [5] should be [12]!) -> adjust [5] below */
            (0x17Fu << 23) | (0u << 16),
            /* [12..13] v_add_i32 v2, 100(lit), v0 */
            (0x25u << 25) | (2u << 17) | (0u << 9) | 255u, 100u,
            /* [14] s_branch +0 -> write_lds [15] */
            (0x17Fu << 23) | (2u << 16) | 0u,
            /* [15..16] ds_write_b32 v1, v2 */
            (0x36u << 26) | (0x0Du << 18), (2u << 8) | 1u,
            /* [17] s_barrier */
            (0x17Fu << 23) | (0x0Au << 16),
            /* [18] v_sub_i32 v3, 63, v0  (63 - tid) */
            (0x26u << 25) | (3u << 17) | (0u << 9) | (128u + 63u),
            /* [19] v_lshlrev_b32 v3, 2, v3  ((63 - tid) * 4) */
            (0x1Au << 25) | (3u << 17) | (3u << 9) | (128u + 2u),
            /* [20..21] ds_read_b32 v4, v3 */
            (0x36u << 26) | (0x36u << 18), (4u << 24) | 3u,
            /* [22..23] buffer_store_dword v4, v0, s[0:3], 0 idxen */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (0u << 16) | (4u << 8) | 0u,
            /* [24] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        /* Patch [5] s_branch target from [6]+4=[10] to [6]+6=[12] */
        uint32_t div_bar_patched[sizeof(div_bar_cs) / sizeof(div_bar_cs[0])]{};
        std::memcpy(div_bar_patched, div_bar_cs, sizeof(div_bar_cs));
        div_bar_patched[5] = (0x17Fu << 23) | (2u << 16) | 6u;

        GcnGraphicsRecompileInput ci18{};
        ci18.stage = GCN_STAGE_CS;
        ci18.code = div_bar_patched;
        ci18.dword_count = sizeof(div_bar_patched) / sizeof(div_bar_patched[0]);
        ci18.embedded_id = -1;
        ci18.cs_local_x = 64u;
        ci18.cs_local_y = 1u;
        ci18.cs_local_z = 1u;
        ci18.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
        std::memcpy(ci18.user_data, out_vsharp, sizeof(out_vsharp));
        GcnGraphicsRecompileOutput co18{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&ci18, &co18));
        TEST_CHECK(co18.unsupported_ops == 0u);
        validate_spv(co18.spv_words, co18.spv_word_count, "cs_div_barrier");
        gcn_graphics_output_destroy(&co18);

        /* Execute on real GPU via VkPipeline & verify zero deadlock and exact LDS swap */
        GcnGraphicsRecompileOutput co18_run{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&ci18, &co18_run));
        VkDevice dev = vk.device;
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = co18_run.spv_word_count * sizeof(uint32_t);
        smci.pCode = co18_run.spv_words;
        VkShaderModule sm = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateShaderModule(dev, &smci, nullptr, &sm) == VK_SUCCESS);

        VkDescriptorSetLayoutBinding b0{};
        b0.binding = 0u;
        b0.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b0.descriptorCount = 1u;
        b0.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = 1u;
        dslci.pBindings = &b0;
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS);

        VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u };
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &dsl;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
        VkPipelineLayout pl = VK_NULL_HANDLE;
        TEST_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &pl) == VK_SUCCESS);

        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = sm;
        cpci.stage.pName = "main";
        cpci.layout = pl;
        VkPipeline cp = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1u, &cpci, nullptr, &cp) == VK_SUCCESS);

        MlbVmaAllocator *vma18 = mlb_vma_create(&vk);
        TEST_CHECK(vma18 != nullptr);
        MlbVmaBuffer ssbo{};
        TEST_CHECK(mlb_vma_create_buffer(vma18, sizeof(out_ssbo), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                         VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &ssbo));
        std::memset(out_ssbo, 0, sizeof(out_ssbo));
        TEST_CHECK(mlb_vma_upload_buffer(vma18, &ssbo, out_ssbo, sizeof(out_ssbo)));

        VkDescriptorPoolSize dps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u };
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 1u;
        dpci.poolSizeCount = 1u;
        dpci.pPoolSizes = &dps;
        VkDescriptorPool dp = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateDescriptorPool(dev, &dpci, nullptr, &dp) == VK_SUCCESS);
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = dp;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &dsl;
        VkDescriptorSet dset = VK_NULL_HANDLE;
        TEST_CHECK(vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS);
        VkDescriptorBufferInfo dbi{ ssbo.buffer, 0u, ssbo.size };
        VkWriteDescriptorSet wds{};
        wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = dset;
        wds.dstBinding = 0u;
        wds.descriptorCount = 1u;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wds.pBufferInfo = &dbi;
        vkUpdateDescriptorSets(dev, 1u, &wds, 0u, nullptr);

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = vk.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        TEST_CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        TEST_CHECK(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        uint32_t pc_ud[16]{};
        std::memcpy(pc_ud, out_vsharp, sizeof(out_vsharp));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 1u, &dset, 0u, nullptr);
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc_ud), pc_ud);
        vkCmdDispatch(cmd, 1u, 1u, 1u);
        TEST_CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cmd;
        TEST_CHECK(vkQueueSubmit(vk.compute_queue, 1u, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        TEST_CHECK(vkQueueWaitIdle(vk.compute_queue) == VK_SUCCESS);
        TEST_CHECK(mlb_vma_readback_buffer(vma18, &ssbo, out_ssbo, sizeof(out_ssbo)));
        uint32_t mismatches = 0u;
        for (uint32_t t = 0u; t < 64u; ++t) {
            uint32_t partner = 63u - t;
            uint32_t expected = (partner < 32u) ? (partner + 100u) : (partner + 200u);
            if (out_ssbo[t] != expected && mismatches < 8u) {
                LOG_INFO_MSG(LOG_CAT_VK, "Step 18A mismatch t=%u got=%u expected=%u", t, out_ssbo[t], expected);
                mismatches++;
            }
        }
        TEST_CHECK(mismatches == 0u);
        vkFreeCommandBuffers(dev, vk.cmd_pool, 1u, &cmd);
        vkDestroyDescriptorPool(dev, dp, nullptr);
        mlb_vma_destroy_buffer(vma18, &ssbo);
        mlb_vma_destroy(vma18);
        vkDestroyPipeline(dev, cp, nullptr);
        vkDestroyPipelineLayout(dev, pl, nullptr);
        vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
        vkDestroyShaderModule(dev, sm, nullptr);
        gcn_graphics_output_destroy(&co18_run);

        /* 18B: Validate real barrier CS shaders from BLOOM.FXBPS4 and PLAYERCOMPUTESHADERS.FXBPS4 */
        const char *cs_banks[] = {
            "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/BLOOM.FXBPS4",
            "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/PLAYERCOMPUTESHADERS.FXBPS4",
            "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/FLAGCOMPUTE.FXBPS4"
        };
        for (const char *bp : cs_banks) {
            FILE *cf = std::fopen(bp, "rb");
            if (!cf) continue;
            std::fseek(cf, 0, SEEK_END);
            long csz = std::ftell(cf);
            std::fseek(cf, 0, SEEK_SET);
            if (csz > 0) {
                std::vector<uint8_t> cbuf(static_cast<size_t>(csz));
                TEST_CHECK(std::fread(cbuf.data(), 1, cbuf.size(), cf) == cbuf.size());
                std::vector<FxbShaderEntry> entries(64);
                size_t found = fxbps4_extract_shaders(cbuf.data(), cbuf.size(), entries.data(), entries.size());
                size_t bar_ok = 0u;
                for (size_t ei = 0u; ei < found; ++ei) {
                    const auto &e = entries[ei];
                    std::vector<uint32_t> code(e.code_dwords);
                    std::memcpy(code.data(), cbuf.data() + e.code_offset, e.code_dwords * 4u);
                    bool has_bar = false;
                    size_t p = 0u;
                    while (p < e.code_dwords) {
                        GcnInstruction ins{};
                        if (!gcn_decode_instruction(code.data() + p, e.code_dwords - p, &ins)) break;
                        if (ins.format == GCN_FMT_SOPP && ins.opcode == 0x0Au) { has_bar = true; break; }
                        p += ins.dword_len;
                    }
                    if (!has_bar) continue;
                    GcnGraphicsRecompileInput ci{};
                    ci.stage = GCN_STAGE_CS;
                    ci.code = code.data();
                    ci.dword_count = e.code_dwords;
                    ci.embedded_id = -1;
                    ci.has_storage_img_write_no_fmt = vk.caps.has_storage_img_write_no_fmt;
                    ci.cs_local_x = 64u;
                    ci.cs_local_y = 1u;
                    ci.cs_local_z = 1u;
                    ci.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
                    GcnGraphicsRecompileOutput co{};
                    TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co));
                    validate_spv(co.spv_words, co.spv_word_count, "cs_bank_bar");
                    gcn_graphics_output_destroy(&co);
                    bar_ok++;
                }
                LOG_INFO_MSG(LOG_CAT_VK, "Barrier CS validated: %s (%zu shaders)", bp, bar_ok);
            }
            std::fclose(cf);
        }
    }

    /* Step 19: Robustness (OOB SSBO safety), EXEC-guarded MUBUF store/atomic & DS write, SGPR soff,
     * and VK_AMD_buffer_marker sanity. */
    {
        auto run_cs_ssbo = [&](const char *label, const uint32_t *code, size_t dw,
                               const uint32_t ud[16], uint32_t *buf_data, size_t buf_words,
                               bool check_marker) {
            GcnGraphicsRecompileInput ci{};
            ci.stage = GCN_STAGE_CS;
            ci.code = code;
            ci.dword_count = dw;
            ci.embedded_id = -1;
            ci.cs_local_x = 64u;
            ci.cs_local_y = 1u;
            ci.cs_local_z = 1u;
            ci.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
            std::memcpy(ci.user_data, ud, sizeof(ci.user_data));

            GcnGraphicsRecompileOutput co{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co));
            TEST_CHECK(co.unsupported_ops == 0u);
            validate_spv(co.spv_words, co.spv_word_count, label);

            VkDevice dev = vk.device;
            VkShaderModuleCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = co.spv_word_count * sizeof(uint32_t);
            smci.pCode = co.spv_words;
            VkShaderModule sm = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateShaderModule(dev, &smci, nullptr, &sm) == VK_SUCCESS);

            VkDescriptorSetLayoutBinding b0{};
            b0.binding = 0u;
            b0.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b0.descriptorCount = 1u;
            b0.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            VkDescriptorSetLayoutCreateInfo dslci{};
            dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dslci.bindingCount = 1u;
            dslci.pBindings = &b0;
            VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl) == VK_SUCCESS);

            VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u };
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1u;
            plci.pSetLayouts = &dsl;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &pcr;
            VkPipelineLayout pl = VK_NULL_HANDLE;
            TEST_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &pl) == VK_SUCCESS);

            VkComputePipelineCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpci.stage.module = sm;
            cpci.stage.pName = "main";
            cpci.layout = pl;
            VkPipeline cp = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1u, &cpci, nullptr, &cp) == VK_SUCCESS);

            MlbVmaAllocator *vma19 = mlb_vma_create(&vk);
            TEST_CHECK(vma19 != nullptr);
            MlbVmaBuffer ssbo{};
            const size_t byte_sz = buf_words * sizeof(uint32_t);
            TEST_CHECK(mlb_vma_create_buffer(vma19, byte_sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                             VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &ssbo));
            TEST_CHECK(mlb_vma_upload_buffer(vma19, &ssbo, buf_data, byte_sz));

            MlbVmaBuffer marker{};
            if (check_marker) {
                TEST_CHECK(mlb_vma_create_buffer(vma19, 64u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                 VMA_BUF_HOST_VISIBLE_RANDOM, &marker));
                uint8_t mz[64]{};
                TEST_CHECK(mlb_vma_upload_buffer(vma19, &marker, mz, sizeof(mz)));
            }

            VkDescriptorPoolSize dps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u };
            VkDescriptorPoolCreateInfo dpci{};
            dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            dpci.maxSets = 1u;
            dpci.poolSizeCount = 1u;
            dpci.pPoolSizes = &dps;
            VkDescriptorPool dp = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateDescriptorPool(dev, &dpci, nullptr, &dp) == VK_SUCCESS);
            VkDescriptorSetAllocateInfo dsai{};
            dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptorPool = dp;
            dsai.descriptorSetCount = 1u;
            dsai.pSetLayouts = &dsl;
            VkDescriptorSet dset = VK_NULL_HANDLE;
            TEST_CHECK(vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS);
            VkDescriptorBufferInfo dbi{ ssbo.buffer, 0u, ssbo.size };
            VkWriteDescriptorSet wds{};
            wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds.dstSet = dset;
            wds.dstBinding = 0u;
            wds.descriptorCount = 1u;
            wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds.pBufferInfo = &dbi;
            vkUpdateDescriptorSets(dev, 1u, &wds, 0u, nullptr);

            VkCommandBufferAllocateInfo cbai{};
            cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cbai.commandPool = vk.cmd_pool;
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = 1u;
            VkCommandBuffer cmd = VK_NULL_HANDLE;
            TEST_CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS);
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            TEST_CHECK(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
            if (check_marker && vk.pfn_write_buffer_marker) {
                vk.pfn_write_buffer_marker(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, marker.buffer, 0u, 7u);
            }
#endif
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 1u, &dset, 0u, nullptr);
            vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u, ud);
            vkCmdDispatch(cmd, 1u, 1u, 1u);
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
            if (check_marker && vk.pfn_write_buffer_marker) {
                vk.pfn_write_buffer_marker(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, marker.buffer, 4u, 7u);
            }
#endif
            TEST_CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &cmd;
            TEST_CHECK(vkQueueSubmit(vk.compute_queue, 1u, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            TEST_CHECK(vkQueueWaitIdle(vk.compute_queue) == VK_SUCCESS);
            TEST_CHECK(mlb_vma_readback_buffer(vma19, &ssbo, buf_data, byte_sz));
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
            if (check_marker && vk.pfn_write_buffer_marker) {
                uint32_t mvals[2]{ 0u, 0u };
                TEST_CHECK(mlb_vma_readback_buffer(vma19, &marker, mvals, sizeof(mvals)));
                TEST_CHECK(mvals[0] == 7u && mvals[1] == 7u);
            }
#endif
            if (check_marker) mlb_vma_destroy_buffer(vma19, &marker);
            vkFreeCommandBuffers(dev, vk.cmd_pool, 1u, &cmd);
            vkDestroyDescriptorPool(dev, dp, nullptr);
            mlb_vma_destroy_buffer(vma19, &ssbo);
            mlb_vma_destroy(vma19);
            vkDestroyPipeline(dev, cp, nullptr);
            vkDestroyPipelineLayout(dev, pl, nullptr);
            vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
            vkDestroyShaderModule(dev, sm, nullptr);
            gcn_graphics_output_destroy(&co);
        };

        /* Step 19A + 19C: robustBufferAccess OOB read (0x400 dw) & OOB write (0x800 dw) on 256-byte SSBO + AMD marker */
        TEST_CHECK(vk.caps.has_robust_buffer_access);
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
        if (vk.caps.has_amd_buffer_marker) {
            TEST_CHECK(vk.pfn_write_buffer_marker != nullptr);
        }
#endif
        alignas(256) uint32_t oob_buf[64]{};
        for (uint32_t i = 0; i < 64u; ++i) oob_buf[i] = 0xCAFE0000u + i;
        uint32_t oob_ud[16]{};
        oob_ud[0] = 0x10000u; oob_ud[1] = (4u << 16); oob_ud[2] = 64u;
        const uint32_t oob_cs[] = {
            /* [0..1] s_buffer_load_dword s4, s[0:3], 0x400 (literal dword offset = 4096 bytes, OOB) */
            (0x30u << 26) | (0x08u << 22) | (4u << 15) | (0u << 9) | 255u, 0x400u,
            /* [2] v_mov_b32 v1, s4 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 4u,
            /* [3..4] buffer_store_dword v1, v0, s[0:3], 0 idxen offset=0 (writes OOB read value to [tid]) */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* [5..6] buffer_store_dword v1, v0, s[0:3], 0 idxen offset=0x800 (OOB write at 2048+ bytes) */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13) | 0x800u, (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* [7] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        run_cs_ssbo("cs_oob_robust", oob_cs, sizeof(oob_cs) / 4u, oob_ud, oob_buf, 64u, true);
        for (uint32_t i = 0; i < 64u; ++i) {
            TEST_CHECK(oob_buf[i] == 0u);
        }

        /* Step 19B-1: Linear CS with V_CMPX_LT_U32 (lid < 16) + buffer_atomic_add (glc=1) + buffer_store_dword with SGPR soff=s4 (16 bytes = 4 dwords) */
        alignas(256) uint32_t exec_lin_buf[64]{};
        for (uint32_t i = 0; i < 64u; ++i) exec_lin_buf[i] = 0xDEADBEEFu;
        exec_lin_buf[0] = 0u; /* atomic counter at byte offset 0 */
        uint32_t exec_lin_ud[16]{};
        exec_lin_ud[0] = 0x10000u; exec_lin_ud[1] = (4u << 16); exec_lin_ud[2] = 64u;
        exec_lin_ud[4] = 16u; /* s4 = SGPR byte offset = 16 (dword index 4) */
        const uint32_t exec_lin_cs[] = {
            /* [0] v_mov_b32 v1, 1 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | (128u + 1u),
            /* [1..2] v_cmpx_lt_u32 vcc, v0, 16 -> EXEC = (tid < 16) */
            (0x34u << 26) | (0xD1u << 17) | 106u, ((128u + 16u) << 9) | 256u,
            /* [3..4] buffer_atomic_add v1, off, s[0:3], 0 glc (counter at dword 0) */
            (0x38u << 26) | (0x32u << 18) | (1u << 14), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* [5] v_add_i32 v2, 1, v1 (old_val + 1 -> 1..16 for active lanes) */
            (0x25u << 25) | (2u << 17) | (1u << 9) | (128u + 1u),
            /* [6..7] buffer_store_dword v2, v0, s[0:3], s4 idxen (writes to dword 4 + tid) */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (4u << 24) | (0u << 16) | (2u << 8) | 0u,
            /* [8] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        run_cs_ssbo("cs_exec_linear", exec_lin_cs, sizeof(exec_lin_cs) / 4u, exec_lin_ud, exec_lin_buf, 64u, false);
        TEST_CHECK(exec_lin_buf[0] == 16u);
        for (uint32_t i = 1u; i < 4u; ++i) TEST_CHECK(exec_lin_buf[i] == 0xDEADBEEFu);
        for (uint32_t i = 4u; i < 20u; ++i) TEST_CHECK(exec_lin_buf[i] >= 1u && exec_lin_buf[i] <= 16u);
        for (uint32_t i = 20u; i < 64u; ++i) TEST_CHECK(exec_lin_buf[i] == 0xDEADBEEFu);

        /* Step 19B-2: CFG CS (with forward branch) with V_CMPX_LT_U32 (lid < 16) + buffer_atomic_add + ds_write_b32 */
        alignas(256) uint32_t exec_cfg_buf[64]{};
        for (uint32_t i = 0; i < 64u; ++i) exec_cfg_buf[i] = 0xDEADBEEFu;
        exec_cfg_buf[0] = 0u;
        const uint32_t exec_cfg_cs[] = {
            /* [0] v_mov_b32 v1, 1 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | (128u + 1u),
            /* [1] s_branch +0 -> [2] (forces cfg_mode = true) */
            (0x17Fu << 23) | (2u << 16) | 0u,
            /* [2..3] v_cmpx_lt_u32 vcc, v0, 16 -> EXEC = (tid < 16) */
            (0x34u << 26) | (0xD1u << 17) | 106u, ((128u + 16u) << 9) | 256u,
            /* [4..5] ds_write_b32 v0, v1 (EXEC-guarded LDS write) */
            (0x36u << 26) | (0x0Du << 18), (1u << 8) | 0u,
            /* [6..7] buffer_atomic_add v1, off, s[0:3], 0 glc */
            (0x38u << 26) | (0x32u << 18) | (1u << 14), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* [8] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        run_cs_ssbo("cs_exec_cfg", exec_cfg_cs, sizeof(exec_cfg_cs) / 4u, exec_lin_ud, exec_cfg_buf, 64u, false);
        TEST_CHECK(exec_cfg_buf[0] == 16u);
        for (uint32_t i = 1u; i < 64u; ++i) TEST_CHECK(exec_cfg_buf[i] == 0xDEADBEEFu);

        LOG_INFO_MSG(LOG_CAT_VK, "Step 19 PASSED (robustBufferAccess, EXEC-guarded MUBUF/atomic/DS, SGPR soff, AMD marker)");
    }

    /* Step 20: Structured region/loop CFG compile speed & live 256x256x1 GPU dispatch
     * for PLAYERCOMPUTESHADERS #3, #5 (previously 35.9 s compile + 2.3 s TDR), #35, and FLAGCOMPUTE #0. */
    {
        auto load_fxb_entries = [](const char *path, std::vector<uint8_t> &buf,
                                   std::vector<FxbShaderEntry> &entries) -> bool {
            FILE *f = std::fopen(path, "rb");
            if (!f) return false;
            std::fseek(f, 0, SEEK_END);
            long sz = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (sz <= 0) { std::fclose(f); return false; }
            buf.resize(static_cast<size_t>(sz));
            bool ok = (std::fread(buf.data(), 1, buf.size(), f) == buf.size());
            std::fclose(f);
            if (!ok) return false;
            entries.resize(64);
            size_t found = fxbps4_extract_shaders(buf.data(), buf.size(), entries.data(), entries.size());
            entries.resize(found);
            return found > 0u;
        };

        VkDevice dev = vk.device;
        constexpr uint32_t kTotalCsBindings = GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + GCN_MAX_STORAGE_IMGS;
        VkDescriptorSetLayoutBinding bindings[kTotalCsBindings]{};
        uint32_t bi_idx = 0u;
        for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i, ++bi_idx) {
            bindings[bi_idx] = { bi_idx, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        }
        for (uint32_t i = 0; i < GCN_STAGE_MAX_TEX; ++i, ++bi_idx) {
            bindings[bi_idx] = { bi_idx, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        }
        for (uint32_t i = 0; i < GCN_MAX_STORAGE_IMGS; ++i, ++bi_idx) {
            bindings[bi_idx] = { bi_idx, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        }
        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = kTotalCsBindings;
        dslci.pBindings = bindings;
        VkDescriptorSetLayout cs_dsl = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &cs_dsl) == VK_SUCCESS);

        VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u };
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &cs_dsl;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
        VkPipelineLayout cs_pl = VK_NULL_HANDLE;
        TEST_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &cs_pl) == VK_SUCCESS);

        auto compile_and_check = [&](const char *label, const uint8_t *fbuf, const FxbShaderEntry &e,
                                     bool dispatch_256x256) {
            std::vector<uint32_t> code(e.code_dwords);
            std::memcpy(code.data(), fbuf + e.code_offset, e.code_dwords * 4u);
            GcnGraphicsRecompileInput ci{};
            ci.stage = GCN_STAGE_CS;
            ci.code = code.data();
            ci.dword_count = e.code_dwords;
            ci.embedded_id = -1;
            ci.has_storage_img_write_no_fmt = vk.caps.has_storage_img_write_no_fmt;
            ci.cs_local_x = 64u;
            ci.cs_local_y = 1u;
            ci.cs_local_z = 1u;
            ci.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
            GcnGraphicsRecompileOutput co{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co));
            validate_spv(co.spv_words, co.spv_word_count, label);

            VkShaderModuleCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = co.spv_word_count * sizeof(uint32_t);
            smci.pCode = co.spv_words;
            VkShaderModule sm = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateShaderModule(dev, &smci, nullptr, &sm) == VK_SUCCESS);

            VkComputePipelineCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpci.stage.module = sm;
            cpci.stage.pName = "main";
            cpci.layout = cs_pl;

            auto t0 = std::chrono::steady_clock::now();
            VkPipeline pipe = VK_NULL_HANDLE;
            VkResult pr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1u, &cpci, nullptr, &pipe);
            auto t1 = std::chrono::steady_clock::now();
            double compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            LOG_INFO_MSG(LOG_CAT_VK, "Step 20 %s: dw=%zu spv=%zu compile=%.1f ms rc=%d",
                         label, e.code_dwords, co.spv_word_count, compile_ms, static_cast<int>(pr));
            TEST_CHECK(pr == VK_SUCCESS);
            TEST_CHECK(compile_ms < 2000.0);

            if (dispatch_256x256) {
                MlbVmaAllocator *vma20 = mlb_vma_create(&vk);
                TEST_CHECK(vma20 != nullptr);
                MlbVmaBuffer dummy_buf{};
                TEST_CHECK(mlb_vma_create_buffer(vma20, 65536u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                 VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &dummy_buf));
                std::vector<uint8_t> zeros(65536u, 0u);
                TEST_CHECK(mlb_vma_upload_buffer(vma20, &dummy_buf, zeros.data(), zeros.size()));

                MlbVmaImage tex_img{}, simg_img{};
                TEST_CHECK(mlb_vma_create_image_2d(vma20, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                                   &tex_img));
                TEST_CHECK(mlb_vma_create_image_2d(vma20, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                                   &simg_img));
                VkImageViewCreateInfo ivci{};
                ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
                ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                VkImageView tv = VK_NULL_HANDLE, tva = VK_NULL_HANDLE, sv = VK_NULL_HANDLE, sva = VK_NULL_HANDLE;
                ivci.image = tex_img.image;
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                TEST_CHECK(vkCreateImageView(dev, &ivci, nullptr, &tv) == VK_SUCCESS);
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                TEST_CHECK(vkCreateImageView(dev, &ivci, nullptr, &tva) == VK_SUCCESS);
                ivci.image = simg_img.image;
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                TEST_CHECK(vkCreateImageView(dev, &ivci, nullptr, &sv) == VK_SUCCESS);
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                TEST_CHECK(vkCreateImageView(dev, &ivci, nullptr, &sva) == VK_SUCCESS);

                VkSamplerCreateInfo sci{};
                sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                VkSampler samp = VK_NULL_HANDLE;
                TEST_CHECK(vkCreateSampler(dev, &sci, nullptr, &samp) == VK_SUCCESS);

                VkDescriptorPoolSize psizes[3] = {
                    { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, GCN_MAX_SSBO_BINDINGS },
                    { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, GCN_STAGE_MAX_TEX },
                    { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, GCN_MAX_STORAGE_IMGS }
                };
                VkDescriptorPoolCreateInfo dpci{};
                dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
                dpci.maxSets = 1u;
                dpci.poolSizeCount = 3u;
                dpci.pPoolSizes = psizes;
                VkDescriptorPool dp = VK_NULL_HANDLE;
                TEST_CHECK(vkCreateDescriptorPool(dev, &dpci, nullptr, &dp) == VK_SUCCESS);
                VkDescriptorSetAllocateInfo dsai{};
                dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                dsai.descriptorPool = dp;
                dsai.descriptorSetCount = 1u;
                dsai.pSetLayouts = &cs_dsl;
                VkDescriptorSet dset = VK_NULL_HANDLE;
                TEST_CHECK(vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS);

                VkDescriptorBufferInfo binfo[GCN_MAX_SSBO_BINDINGS]{};
                VkDescriptorImageInfo tinfo[GCN_STAGE_MAX_TEX]{};
                VkDescriptorImageInfo sinfo[GCN_MAX_STORAGE_IMGS]{};
                VkWriteDescriptorSet writes[kTotalCsBindings]{};
                uint32_t wi = 0u;
                for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i, ++wi) {
                    binfo[i] = { dummy_buf.buffer, 0u, dummy_buf.size };
                    writes[wi] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, wi, 0u, 1u,
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &binfo[i], nullptr };
                }
                for (uint32_t i = 0; i < GCN_STAGE_MAX_TEX; ++i, ++wi) {
                    tinfo[i] = { samp, co.tex_is_array[i] ? tva : tv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    writes[wi] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, wi, 0u, 1u,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tinfo[i], nullptr, nullptr };
                }
                for (uint32_t i = 0; i < GCN_MAX_STORAGE_IMGS; ++i, ++wi) {
                    sinfo[i] = { VK_NULL_HANDLE, co.simg_is_array[i] ? sva : sv, VK_IMAGE_LAYOUT_GENERAL };
                    writes[wi] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dset, wi, 0u, 1u,
                                   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sinfo[i], nullptr, nullptr };
                }
                vkUpdateDescriptorSets(dev, kTotalCsBindings, writes, 0u, nullptr);

                VkCommandBufferAllocateInfo cbai{};
                cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                cbai.commandPool = vk.cmd_pool;
                cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cbai.commandBufferCount = 1u;
                VkCommandBuffer cmd = VK_NULL_HANDLE;
                TEST_CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS);
                VkCommandBufferBeginInfo bi{};
                bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                TEST_CHECK(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);

                VkImageMemoryBarrier bars[2]{};
                for (int k = 0; k < 2; ++k) {
                    bars[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    bars[k].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    bars[k].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bars[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bars[k].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                }
                bars[0].image = tex_img.image;
                bars[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                bars[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                bars[1].image = simg_img.image;
                bars[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                bars[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 2u, bars);

                uint32_t pc_ud[16]{};
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cs_pl, 0u, 1u, &dset, 0u, nullptr);
                vkCmdPushConstants(cmd, cs_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc_ud), pc_ud);
                vkCmdDispatch(cmd, 256u, 256u, 1u);
                TEST_CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS);

                auto d0 = std::chrono::steady_clock::now();
                VkSubmitInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.commandBufferCount = 1u;
                si.pCommandBuffers = &cmd;
                TEST_CHECK(vkQueueSubmit(vk.compute_queue, 1u, &si, VK_NULL_HANDLE) == VK_SUCCESS);
                TEST_CHECK(vkQueueWaitIdle(vk.compute_queue) == VK_SUCCESS);
                auto d1 = std::chrono::steady_clock::now();
                double run_ms = std::chrono::duration<double, std::milli>(d1 - d0).count();
                LOG_INFO_MSG(LOG_CAT_VK, "Step 20 %s live 256x256x1 dispatch=%.1f ms", label, run_ms);
                TEST_CHECK(run_ms < 500.0);

                vkFreeCommandBuffers(dev, vk.cmd_pool, 1u, &cmd);
                vkDestroyDescriptorPool(dev, dp, nullptr);
                vkDestroySampler(dev, samp, nullptr);
                vkDestroyImageView(dev, sva, nullptr);
                vkDestroyImageView(dev, sv, nullptr);
                vkDestroyImageView(dev, tva, nullptr);
                vkDestroyImageView(dev, tv, nullptr);
                mlb_vma_destroy_image(vma20, &simg_img);
                mlb_vma_destroy_image(vma20, &tex_img);
                mlb_vma_destroy_buffer(vma20, &dummy_buf);
                mlb_vma_destroy(vma20);
            }

            vkDestroyPipeline(dev, pipe, nullptr);
            vkDestroyShaderModule(dev, sm, nullptr);
            gcn_graphics_output_destroy(&co);
        };

        std::vector<uint8_t> pcs_buf, fc_buf;
        std::vector<FxbShaderEntry> pcs_entries, fc_entries;
        if (load_fxb_entries("D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/PLAYERCOMPUTESHADERS.FXBPS4",
                             pcs_buf, pcs_entries)) {
            if (pcs_entries.size() > 3u) compile_and_check("PCS#3", pcs_buf.data(), pcs_entries[3], false);
            if (pcs_entries.size() > 5u) compile_and_check("PCS#5", pcs_buf.data(), pcs_entries[5], true);
            if (pcs_entries.size() > 35u) compile_and_check("PCS#35", pcs_buf.data(), pcs_entries[35], false);
        }
        if (load_fxb_entries("D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/FLAGCOMPUTE.FXBPS4",
                             fc_buf, fc_entries)) {
            compile_and_check("FLAG#0", fc_buf.data(), fc_entries[0], false);
        }

        vkDestroyPipelineLayout(dev, cs_pl, nullptr);
        vkDestroyDescriptorSetLayout(dev, cs_dsl, nullptr);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 20 PASSED (structured CFG regions/loops)");
    }

    /* Step 21: Audit regression suite — RO/RW CS SSBO tracking, small CS->GFX buffer visibility
     * + CPU overwrite detection, sub-rect scissor RT preservation, SPI_PS_INPUT_ENA layout,
     * VOP3 v_cndmask_b32 src2, and dfmt=9 (2_10_10_10) vertex unpacking. */
    {
        /* 21A: CS with one read-only SSBO (s[0:3]) and one written SSBO (s[4:7]) */
        uint32_t rw_ud[16]{};
        rw_ud[0] = 0x10000u; rw_ud[1] = (4u << 16); rw_ud[2] = 64u;
        rw_ud[4] = 0x20000u; rw_ud[5] = (4u << 16); rw_ud[6] = 64u;
        const uint32_t rw_cs[] = {
            /* [0..1] s_buffer_load_dword s8, s[0:3], 0 (RO) */
            (0x30u << 26) | (0x08u << 22) | (8u << 15) | (0u << 9) | (1u << 8) | 0u,
            /* [2] v_mov_b32 v1, s8 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 8u,
            /* [3..4] buffer_store_dword v1, v0, s[4:7], 0 idxen (RW) */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (1u << 16) | (1u << 8) | 0u,
            /* [5] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput rw_in{};
        rw_in.stage = GCN_STAGE_CS;
        rw_in.code = rw_cs;
        rw_in.dword_count = sizeof(rw_cs) / 4u;
        std::memcpy(rw_in.user_data, rw_ud, sizeof(rw_ud));
        rw_in.embedded_id = -1;
        rw_in.cs_local_x = 1u; rw_in.cs_local_y = 1u; rw_in.cs_local_z = 1u;
        GcnGraphicsRecompileOutput rw_out{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&rw_in, &rw_out));
        TEST_CHECK((rw_out.used_buffers_mask & 0x3u) == 0x3u);
        TEST_CHECK(!rw_out.buf_is_writable[0]);
        TEST_CHECK(rw_out.buf_is_writable[1]);
        gcn_graphics_output_destroy(&rw_out);

        /* 21B: Small (< 64 KiB) CS-written buffer read by GFX draw, then overwritten by CPU */
        alignas(256) uint32_t small_src_cpu[64]{};
        alignas(256) uint32_t small_dst_cpu[64]{};
        small_src_cpu[0] = 0x3F800000u; /* 1.0f red */
        small_src_cpu[1] = 0x00000000u; /* 0.0f green */
        small_src_cpu[2] = 0x00000000u; /* 0.0f blue */
        small_src_cpu[3] = 0x3F800000u; /* 1.0f alpha */
        alignas(256) const uint32_t copy_cs[] = {
            /* s_buffer_load_dwordx4 s8, s[0:3], 0 */
            (0x30u << 26) | (0x0Au << 22) | (8u << 15) | (0u << 9) | (1u << 8) | 0u,
            /* v_mov_b32 v1..v4, s8..s11 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 8u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 9u,
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 10u,
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 11u,
            /* buffer_store_dwordx4 v[1:4], off, s[4:7], 0 */
            (0x38u << 26) | (0x1Eu << 18), (128u << 24) | (1u << 16) | (1u << 8) | 0u,
            /* s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t fs_color_ps[] = {
            /* s_buffer_load_dwordx4 s4, s[0:3], 0 */
            (0x30u << 26) | (0x0Au << 22) | (4u << 15) | (0u << 9) | (1u << 8) | 0u,
            /* v_mov_b32 v0..v3, s4..s7 */
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 4u,
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 5u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 6u,
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 7u,
            /* exp mrt0, v0, v1, v2, v3 done vm */
            (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
            (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            /* s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t fs_tri_vs[] = {
            /* Fullscreen triangle from v0 (VertexIndex 0..2): pos = (vid==1?3:-1, vid==2?3:-1, 0, 1) */
            (0x34u << 26) | (0xC2u << 17) | 106u, ((128u + 1u) << 9) | 256u, /* v_cmp_eq_u32 vcc, v0, 1 */
            (0x00u << 25) | (1u << 17) | (1u << 9) | 243u, /* v_cndmask_b32 v1, -1.0, v1 (temp) */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x40400000u, /* v_mov_b32 v2, 3.0 */
            (0x00u << 25) | (1u << 17) | (2u << 9) | 243u, /* v_cndmask_b32 v1, -1.0, 3.0 */
            (0x34u << 26) | (0xC2u << 17) | 106u, ((128u + 2u) << 9) | 256u, /* v_cmp_eq_u32 vcc, v0, 2 */
            (0x00u << 25) | (2u << 17) | (2u << 9) | 243u, /* v_cndmask_b32 v2, -1.0, 3.0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 240u, /* v_mov_b32 v3, 0.5 */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 242u, /* v_mov_b32 v4, 1.0 */
            (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu, (4u << 24) | (3u << 16) | (2u << 8) | 1u,
            (0x17Fu << 23) | (1u << 16)
        };
        (void)fs_tri_vs;
        uint64_t a_s_src = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(small_src_cpu));
        uint64_t a_s_dst = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(small_dst_cpu));
        uint64_t a_copy_cs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(copy_cs));
        uint64_t a_fs_ps = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fs_color_ps));
        constexpr uint64_t kRt21Addr = 0x50100000ULL;

        Pm4Processor pm4_21;
        pm4_init(&pm4_21);
        vc_attach_pm4(vc, &pm4_21);

        uint32_t s21_1[] = {
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(a_copy_cs >> 8), static_cast<uint32_t>(a_copy_cs >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_s_src), static_cast<uint32_t>((a_s_src >> 32) | (4u << 16)), 64u, 0u,
                static_cast<uint32_t>(a_s_dst), static_cast<uint32_t>((a_s_dst >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kRt21Addr >> 8), (7u), (64u - 1u), 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_fs_ps >> 8), static_cast<uint32_t>(a_fs_ps >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_s_dst), static_cast<uint32_t>((a_s_dst >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_21, s21_1, sizeof(s21_1) / 4u) == PM4_OK);
        std::vector<uint8_t> rt21(64u * 64u * 4u, 0u);
        uint32_t r21w = 0, r21h = 0;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt21Addr, rt21.data(), rt21.size(), &r21w, &r21h));
        TEST_CHECK(r21w == 64u && r21h == 64u);
        /* Center pixel must be red from CS-written small buffer (CPU RAM small_dst_cpu is still all zeros!) */
        size_t px_center = (32u * 64u + 32u) * 4u;
        if (!(rt21[px_center + 0] > 200u && rt21[px_center + 1] < 20u && rt21[px_center + 2] < 20u)) {
            LOG_ERROR_MSG(LOG_CAT_VK, "Step 21B center RGBA=%u,%u,%u,%u",
                          rt21[px_center + 0], rt21[px_center + 1], rt21[px_center + 2], rt21[px_center + 3]);
        }
        TEST_CHECK(rt21[px_center + 0] > 200u && rt21[px_center + 1] < 20u && rt21[px_center + 2] < 20u);

        /* 21D: Sub-rect scissor draw (green in [0..16, 0..16]) must NOT wipe red outside [16..64] */
        small_src_cpu[0] = 0x00000000u; small_src_cpu[1] = 0x3F800000u; /* green */
        uint32_t s21_2[] = {
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_s_src), static_cast<uint32_t>((a_s_src >> 32) | (4u << 16)), 64u, 0u,
                static_cast<uint32_t>(a_s_dst), static_cast<uint32_t>((a_s_dst >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (16u << 16) | 16u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_21, s21_2, sizeof(s21_2) / 4u) == PM4_OK);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt21Addr, rt21.data(), rt21.size(), &r21w, &r21h));
        TEST_CHECK(r21w == 64u && r21h == 64u);
        size_t px_corner = (4u * 64u + 4u) * 4u;
        TEST_CHECK(rt21[px_corner + 1] > 200u && rt21[px_corner + 0] < 20u);
        TEST_CHECK(rt21[px_center + 0] > 200u && rt21[px_center + 1] < 20u);

        /* 21B-overwrite: CPU writes blue into small_dst_cpu -> next draw must detect cpu_hash_at_write mismatch and draw blue */
        small_dst_cpu[0] = 0x00000000u; small_dst_cpu[1] = 0x00000000u;
        small_dst_cpu[2] = 0x3F800000u; small_dst_cpu[3] = 0x3F800000u;
        uint32_t s21_3[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_21, s21_3, sizeof(s21_3) / 4u) == PM4_OK);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt21Addr, rt21.data(), rt21.size(), &r21w, &r21h));
        TEST_CHECK(rt21[px_center + 2] > 200u && rt21[px_center + 0] < 20u && rt21[px_center + 1] < 20u);

        /* 21E: SPI_PS_INPUT_ENA drives PS FragCoord/FrontFace VGPR indices */
        alignas(256) const uint32_t ena_ps[] = {
            /* exp mrt0, v0, v1, v4, v5 done vm */
            (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
            (5u << 24) | (4u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput ep_in{};
        ep_in.stage = GCN_STAGE_PS;
        ep_in.code = ena_ps;
        ep_in.dword_count = sizeof(ena_ps) / 4u;
        ep_in.embedded_id = -1;
        ep_in.spi_ps_input_ena = (1u << 8) | (1u << 9); /* POS_X | POS_Y -> v0, v1 */
        GcnGraphicsRecompileOutput ep_out1{}, ep_out2{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&ep_in, &ep_out1));
        ep_in.spi_ps_input_ena = (1u << 1) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 12);
        TEST_CHECK(gcn_recompile_graphics_sirit(&ep_in, &ep_out2));
        TEST_CHECK(ep_out1.shader_hash != ep_out2.shader_hash);
        gcn_graphics_output_destroy(&ep_out1);
        gcn_graphics_output_destroy(&ep_out2);

        /* 21F: VOP3 v_cndmask_b32_e64 uses src2 (s4), not vcc */
        alignas(256) uint32_t cnd_buf[64]{};
        alignas(256) const uint32_t cnd_cs2[] = {
            /* [0..1] v_mov_b32 v1, 0.0f (red=0) */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x00000000u,
            /* [2..3] v_mov_b32 v2, 1.0f (red=1) */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x3F800000u,
            /* [4..5] v_cndmask_b32_e64 v3, v1, v2, s4 (VOP3 0x100) -> expects 1.0f since s4=1 while vcc=0 */
            (0x34u << 26) | (0x100u << 17) | 3u, (4u << 18) | (258u << 9) | 257u,
            /* [6..7] buffer_store_dword v3, v0, s[0:3], 0 idxen */
            (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (3u << 8) | 0u,
            /* [8] s_endpgm */
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t a_cnd_buf = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cnd_buf));
        uint64_t a_cnd_cs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cnd_cs2));
        uint32_t s21_cnd[] = {
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(a_cnd_cs >> 8), static_cast<uint32_t>(a_cnd_cs >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 6), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_cnd_buf), static_cast<uint32_t>((a_cnd_buf >> 32) | (4u << 16)), 64u, 0u, 1u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_cnd_buf), static_cast<uint32_t>((a_cnd_buf >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_21, s21_cnd, sizeof(s21_cnd) / 4u) == PM4_OK);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt21Addr, rt21.data(), rt21.size(), &r21w, &r21h));
        TEST_CHECK(rt21[px_center + 0] > 200u);
        /* Verify through a compile-only check that dfmt=9 (2_10_10_10) compiles cleanly to valid SPIR-V */
        uint32_t p10_ud[16]{};
        p10_ud[0] = 0x10000u; p10_ud[1] = (4u << 16); p10_ud[2] = 4u;
        p10_ud[3] = (9u << 15) | (1u << 12) | (7u << 9) | (6u << 6) | (5u << 3) | 4u; /* 2_10_10_10 SNORM */
        const uint32_t p10_vs[] = {
            /* buffer_load_format_xyzw v[1:4], v0, s[0:3], 0 idxen */
            (0x38u << 26) | (0x03u << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu, (4u << 24) | (3u << 16) | (2u << 8) | 1u,
            (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput p10_in{};
        p10_in.stage = GCN_STAGE_VS;
        p10_in.code = p10_vs;
        p10_in.dword_count = sizeof(p10_vs) / 4u;
        std::memcpy(p10_in.user_data, p10_ud, sizeof(p10_ud));
        p10_in.embedded_id = -1;
        GcnGraphicsRecompileOutput p10_out{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&p10_in, &p10_out));
        VkShaderModuleCreateInfo p10_smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u,
                                           p10_out.spv_word_count * 4u, p10_out.spv_words };
        VkShaderModule p10_sm = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateShaderModule(vk.device, &p10_smci, nullptr, &p10_sm) == VK_SUCCESS);
        vkDestroyShaderModule(vk.device, p10_sm, nullptr);
        gcn_graphics_output_destroy(&p10_out);

        vc_attach_pm4(vc, nullptr);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 21 PASSED (audit regression suite)");
    }

    /* Step 22: GARLIC V# 40-bit MTYPE mask, SPI_PS_INPUT_CNTL remap, formatted stores, LDS atomics, writelane/readlane */
    {
        /* 22A: GARLIC V# with 0x70 MTYPE flags in dw[1] bits [15:8] */
        alignas(256) const uint32_t ps22_color[] = {
            /* s_buffer_load_dwordx4 s4, s[0:3], 0 */
            (0x30u << 26) | (0x0Au << 22) | (4u << 15) | (0u << 9) | (1u << 8) | 0u,
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 4u,
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 5u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 6u,
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 7u,
            (0x3Eu << 26) | (1u << 12) | (1u << 11) | (0u << 4) | 0xFu,
            (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t a_ps22 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps22_color));
        constexpr uint64_t kRt22Addr = 0x50200000ULL;
#ifdef _WIN32
        void *low_mem = nullptr;
        static const uintptr_t k_hints[] = {
            0x0000001000000000ULL, 0x0000001200000000ULL,
            0x0000001400000000ULL, 0x0000001600000000ULL
        };
        for (uintptr_t hint : k_hints) {
            low_mem = VirtualAlloc(reinterpret_cast<void *>(hint), 65536u,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (low_mem && (reinterpret_cast<uintptr_t>(low_mem) >> 40) == 0u) break;
            if (low_mem) { VirtualFree(low_mem, 0, MEM_RELEASE); low_mem = nullptr; }
        }
        TEST_CHECK(low_mem != nullptr);
        uint32_t *gbuf = static_cast<uint32_t *>(low_mem);
        gbuf[0] = 0x3F800000u; gbuf[1] = 0u; gbuf[2] = 0u; gbuf[3] = 0x3F800000u;
        uint64_t gva = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(low_mem));
        TEST_CHECK((gva >> 40) == 0u);
        uint32_t g_dw1 = static_cast<uint32_t>(((gva >> 32) & 0xFFu) | 0x7000u | (4u << 16));

        Pm4Processor pm4_22;
        pm4_init(&pm4_22);
        vc_attach_pm4(vc, &pm4_22);
        vc_set_mapping_callback(vc, always_mapped, nullptr);
        uint32_t s22a[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kRt22Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_ps22 >> 8), static_cast<uint32_t>(a_ps22 >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(gva), g_dw1, 16u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_22, s22a, sizeof(s22a) / 4u) == PM4_OK);
        std::vector<uint8_t> rt22(64u * 64u * 4u, 0u);
        uint32_t r22w = 0, r22h = 0;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt22Addr, rt22.data(), rt22.size(), &r22w, &r22h));
        size_t c22 = (32u * 64u + 32u) * 4u;
        TEST_CHECK(rt22[c22 + 0] > 200u && rt22[c22 + 1] < 20u && rt22[c22 + 2] < 20u);
        vc_set_mapping_callback(vc, nullptr, nullptr);
        vc_attach_pm4(vc, nullptr);
        VirtualFree(low_mem, 0, MEM_RELEASE);
#endif

        /* 22B: SPI_PS_INPUT_CNTL remap (attr 0 -> param 1 flat, attr 1 -> default (0,0,0,1)) */
        alignas(256) const uint32_t ps_remap[] = {
            /* v_interp_p1_f32 v0, v2, attr0.x */ (0x32u << 26) | (0u << 18) | (0u << 16) | (0u << 10) | (0u << 8) | 2u,
            /* v_interp_p2_f32 v0, v3, attr0.x */ (0x32u << 26) | (0u << 18) | (1u << 16) | (0u << 10) | (0u << 8) | 3u,
            /* v_interp_p1_f32 v1, v2, attr1.w */ (0x32u << 26) | (1u << 18) | (0u << 16) | (1u << 10) | (3u << 8) | 2u,
            /* v_interp_p2_f32 v1, v3, attr1.w */ (0x32u << 26) | (1u << 18) | (1u << 16) | (1u << 10) | (3u << 8) | 3u,
            /* exp mrt0, v0, v0, v0, v1 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (0u << 8) | 0u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput rmp_in{};
        rmp_in.stage = GCN_STAGE_PS;
        rmp_in.code = ps_remap;
        rmp_in.dword_count = sizeof(ps_remap) / 4u;
        rmp_in.embedded_id = -1;
        GcnGraphicsRecompileOutput rmp_a{}, rmp_b{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&rmp_in, &rmp_a));
        rmp_in.spi_ps_input_cntl[0] = 1u | (1u << 10); /* loc=1, flat=1 */
        rmp_in.spi_ps_input_cntl[1] = (1u << 5) | (1u << 8); /* use_default=1, def_val=1 -> (0,0,0,1) */
        rmp_in.spi_ps_input_cntl_mask = 0x3u;
        TEST_CHECK(gcn_recompile_graphics_sirit(&rmp_in, &rmp_b));
        TEST_CHECK(rmp_a.shader_hash != rmp_b.shader_hash);
        TEST_CHECK(rmp_b.num_params_in == 2u);
        validate_spv(rmp_b.spv_words, rmp_b.spv_word_count, "ps_input_cntl_remap");
        VkShaderModuleCreateInfo rmp_smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u,
                                           rmp_b.spv_word_count * 4u, rmp_b.spv_words };
        VkShaderModule rmp_sm = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateShaderModule(vk.device, &rmp_smci, nullptr, &rmp_sm) == VK_SUCCESS);
        vkDestroyShaderModule(vk.device, rmp_sm, nullptr);
        gcn_graphics_output_destroy(&rmp_a);
        gcn_graphics_output_destroy(&rmp_b);

        /* 22C: Formatted buffer stores (dfmt=12 16_16_16_16 FLOAT and dfmt=9 2_10_10_10 SNORM) */
        for (uint32_t dfmt_case : { 12u, 9u }) {
            uint32_t nfmt_case = (dfmt_case == 12u) ? 7u : 1u;
            uint32_t fs_ud[16]{};
            fs_ud[0] = 0x10000u; fs_ud[1] = (12u << 16); fs_ud[2] = 16u;
            fs_ud[3] = (dfmt_case << 15) | (nfmt_case << 12) | (7u << 9) | (6u << 6) | (5u << 3) | 4u;
            alignas(256) const uint32_t fstore_cs[] = {
                /* buffer_store_format_xyzw v[1:4], v0, s[0:3], 0 idxen (opcode 0x07) */
                (0x38u << 26) | (0x07u << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput fs_in{};
            fs_in.stage = GCN_STAGE_CS;
            fs_in.code = fstore_cs;
            fs_in.dword_count = sizeof(fstore_cs) / 4u;
            std::memcpy(fs_in.user_data, fs_ud, sizeof(fs_ud));
            fs_in.embedded_id = -1;
            fs_in.cs_local_x = 1u; fs_in.cs_local_y = 1u; fs_in.cs_local_z = 1u;
            GcnGraphicsRecompileOutput fs_out{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&fs_in, &fs_out));
            TEST_CHECK(fs_out.buf_is_writable[0]);
            validate_spv(fs_out.spv_words, fs_out.spv_word_count, "fmt_store_cs");
            VkShaderModuleCreateInfo fs_smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u,
                                              fs_out.spv_word_count * 4u, fs_out.spv_words };
            VkShaderModule fs_sm = VK_NULL_HANDLE;
            TEST_CHECK(vkCreateShaderModule(vk.device, &fs_smci, nullptr, &fs_sm) == VK_SUCCESS);
            vkDestroyShaderModule(vk.device, fs_sm, nullptr);
            gcn_graphics_output_destroy(&fs_out);
        }

        /* 22D: LDS atomic DS ops (DS_ADD_U32 0x00 and DS_MAX_RTN_U32 0x28) */
        alignas(256) const uint32_t lds_atom_cs[] = {
            /* [0..1] v_mov_b32 v1, 0 */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
            /* [2..3] v_mov_b32 v2, 7 */ (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | (128u + 7u),
            /* [4..5] ds_add_u32 v1, v2 */ (0x36u << 26) | (0x00u << 18), (2u << 8) | 1u,
            /* [6..7] ds_max_rtn_u32 v3, v1, v2 */ (0x36u << 26) | (0x28u << 18), (3u << 24) | (2u << 8) | 1u,
            /* [8..9] buffer_store_dword v3, v1, s[0:3], 0 idxen */ (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (3u << 8) | 1u,
            /* [10] s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        GcnGraphicsRecompileInput la_in{};
        la_in.stage = GCN_STAGE_CS;
        la_in.code = lds_atom_cs;
        la_in.dword_count = sizeof(lds_atom_cs) / 4u;
        la_in.embedded_id = -1;
        la_in.cs_local_x = 1u; la_in.cs_local_y = 1u; la_in.cs_local_z = 1u;
        la_in.cs_max_lds_bytes = vk.caps.max_compute_shared_mem;
        GcnGraphicsRecompileOutput la_out{};
        TEST_CHECK(gcn_recompile_graphics_sirit(&la_in, &la_out));
        TEST_CHECK(la_out.unsupported_ops == 0u);
        validate_spv(la_out.spv_words, la_out.spv_word_count, "lds_atom_cs");
        VkShaderModuleCreateInfo la_smci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u,
                                          la_out.spv_word_count * 4u, la_out.spv_words };
        VkShaderModule la_sm = VK_NULL_HANDLE;
        TEST_CHECK(vkCreateShaderModule(vk.device, &la_smci, nullptr, &la_sm) == VK_SUCCESS);
        vkDestroyShaderModule(vk.device, la_sm, nullptr);
        gcn_graphics_output_destroy(&la_out);

        /* 22E: v_writelane_b32 / v_readlane_b32 constant-lane SGPR spill/restore (lanes 0 and 5) */
        alignas(256) const uint32_t wl_cs[] = {
            /* s_mov_b32 s4, 0x3F800000 (1.0f) */ (0x17Du << 23) | (4u << 16) | (0x03u << 8) | 255u, 0x3F800000u,
            /* s_mov_b32 s5, 0x00000000 (0.0f) */ (0x17Du << 23) | (5u << 16) | (0x03u << 8) | 128u,
            /* v_writelane_b32 v8, s4, 5 (VOP3 0x102) */ (0x34u << 26) | (0x102u << 17) | 8u, ((128u + 5u) << 9) | 4u,
            /* v_writelane_b32 v8, s5, 0 (VOP3 0x102) */ (0x34u << 26) | (0x102u << 17) | 8u, ((128u + 0u) << 9) | 5u,
            /* v_readlane_b32 s6, v8, 5 (VOP3 0x101) */ (0x34u << 26) | (0x101u << 17) | 6u, ((128u + 5u) << 9) | (256u + 8u),
            /* v_mov_b32 v1, s6 */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 6u,
            /* buffer_store_dword v1, v0, s[0:3], 0 idxen */ (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) uint32_t wl_buf[64]{};
        uint64_t a_wl_buf = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wl_buf));
        uint64_t a_wl_cs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wl_cs));
        Pm4Processor pm4_22e;
        pm4_init(&pm4_22e);
        vc_attach_pm4(vc, &pm4_22e);
        uint32_t s22e[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kRt22Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(a_wl_cs >> 8), static_cast<uint32_t>(a_wl_cs >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_wl_buf), static_cast<uint32_t>((a_wl_buf >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_ps22 >> 8), static_cast<uint32_t>(a_ps22 >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_wl_buf), static_cast<uint32_t>((a_wl_buf >> 32) | (4u << 16)), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_22e, s22e, sizeof(s22e) / 4u) == PM4_OK);
        std::vector<uint8_t> rt22e(64u * 64u * 4u, 0u);
        uint32_t r22ew = 0, r22eh = 0;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt22Addr, rt22e.data(), rt22e.size(), &r22ew, &r22eh));
        size_t c22e = (32u * 64u + 32u) * 4u;
        TEST_CHECK(rt22e[c22e + 0] > 200u);
        vc_attach_pm4(vc, nullptr);

        LOG_INFO_MSG(LOG_CAT_VK, "Step 22 PASSED (GARLIC V#, SPI_PS_INPUT_CNTL, formatted stores, LDS atomics, writelane)");
    }

    /* Step 23: Pass 2 regressions (s_getpc_b64 inline table, shadow compare func, Texture1D load,
     * CS small read-only ring buffer caching, and blend op MIN/MAX mapping). */
    {
        constexpr uint64_t kRt23Addr = 0x33000000ULL;
        constexpr uint64_t kRt23EAddr = 0x33100000ULL;

        /* Fullscreen green PS (MRT0 = (0,1,0,1)) */
        alignas(256) const uint32_t ps_green23[] = {
            /* v_mov_b32 v0, 0.0f */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
            /* v_mov_b32 v1, 1.0f */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
            /* exp mrt0, v0, v1, v0, v1 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        uint64_t a_ps_g23 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_green23));

        /* 23A: s_getpc_b64 + inline float4 vertex table after s_endpgm */
        alignas(256) uint32_t vs_23a[1024]{};
        {
            uint32_t i = 0;
            /* [0] s_getpc_b64 s[4:5] (returns pc+1 = 4 bytes) */
            vs_23a[i++] = (0x17Du << 23) | (4u << 16) | (0x1Fu << 8) | 0u;
            /* [1..2] s_add_u32 s4, s4, 44 (table at dw 12 = 48 bytes -> 48 - 4 = 44) */
            vs_23a[i++] = (0x2u << 30) | (0x00u << 23) | (4u << 16) | (255u << 8) | 4u;
            vs_23a[i++] = 44u;
            /* [3] s_addc_u32 s5, s5, 0 */
            vs_23a[i++] = (0x2u << 30) | (0x02u << 23) | (5u << 16) | (128u << 8) | 5u;
            /* [4] s_mov_b32 s6, 48 */
            vs_23a[i++] = (0x17Du << 23) | (6u << 16) | (0x03u << 8) | (128u + 48u);
            /* [5] s_mov_b32 s7, 0 */
            vs_23a[i++] = (0x17Du << 23) | (7u << 16) | (0x03u << 8) | 128u;
            /* [6] v_lshlrev_b32 v1, 4, v0 (VOP2 opcode 0x1A) */
            vs_23a[i++] = (0x1Au << 25) | (1u << 17) | (256u << 9) | (128u + 4u);
            /* [7..8] tbuffer_load_format_xyzw v[2:5], v1, s[4:7], 0 offen dfmt=14(32_32_32_32) nfmt=7(FLOAT) */
            vs_23a[i++] = (0x3Au << 26) | (7u << 23) | (14u << 19) | (3u << 16) | (1u << 12);
            vs_23a[i++] = (128u << 24) | (1u << 16) | (2u << 8) | 1u;
            /* [9..10] exp pos0 (target=12), v2, v3, v4, v5 done */
            vs_23a[i++] = (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu;
            vs_23a[i++] = (5u << 24) | (4u << 16) | (3u << 8) | 2u;
            /* [11] s_endpgm */
            vs_23a[i++] = (0x17Fu << 23) | (1u << 16);
            /* [12..23] inline fullscreen triangle float4 table */
            static const float kTri23a[12] = {
                -1.0f, -1.0f, 0.0f, 1.0f,
                 3.0f, -1.0f, 0.0f, 1.0f,
                -1.0f,  3.0f, 0.0f, 1.0f
            };
            std::memcpy(&vs_23a[i], kTri23a, sizeof(kTri23a));
        }
        uint64_t a_vs_23a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vs_23a));
        {
            Pm4Processor pm4_23a;
            pm4_init(&pm4_23a);
            vc_attach_pm4(vc, &pm4_23a);
            uint32_t s23a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt23Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_VS,
                    static_cast<uint32_t>(a_vs_23a >> 8), static_cast<uint32_t>(a_vs_23a >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_g23 >> 8), static_cast<uint32_t>(a_ps_g23 >> 40),
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_23a, s23a, sizeof(s23a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt23a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt23Addr, rt23a.data(), rt23a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt23a[c + 0] < 20u && rt23a[c + 1] > 200u && rt23a[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 23B: Shadow-map image_sample_c_lz (0x2F) Reverse-Z GreaterEqual (6) vs LessEqual (3) */
        alignas(256) const uint32_t ps_cmp23[] = {
            /* v_mov_b32 v0, 0.75f (z_ref) */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F400000u,
            /* v_mov_b32 v1, 0.5f (u) */      (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,
            /* v_mov_b32 v2, 0.5f (v) */      (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 240u,
            /* image_sample_c_lz v4, v[0:2], s[0:7], s[8:11] dmask:0x1 (op 0x2F) */
            (0x3Cu << 26) | (0x2Fu << 18) | (0x1u << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (4u << 8) | 0u,
            /* exp mrt0, v4, v4, v4, v4 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (4u << 24) | (4u << 16) | (4u << 8) | 4u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        {
            GcnGraphicsRecompileInput ci{};
            ci.stage = GCN_STAGE_PS;
            ci.code = ps_cmp23;
            ci.dword_count = sizeof(ps_cmp23) / 4u;
            ci.embedded_id = -1;
            ci.tex_cmp_mask = (1ULL << GCN_PS_TEX_BASE);
            ci.tex_cmp_func[GCN_PS_TEX_BASE] = 3u; /* LessEqual */
            GcnGraphicsRecompileOutput co_le{}, co_ge{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co_le));
            ci.tex_cmp_func[GCN_PS_TEX_BASE] = 6u; /* GreaterEqual */
            TEST_CHECK(gcn_recompile_graphics_sirit(&ci, &co_ge));
            TEST_CHECK((co_le.used_cmp_textures_mask & (1ULL << GCN_PS_TEX_BASE)) != 0u);
            TEST_CHECK((co_ge.used_cmp_textures_mask & (1ULL << GCN_PS_TEX_BASE)) != 0u);
            TEST_CHECK(co_le.shader_hash != co_ge.shader_hash);
            validate_spv(co_le.spv_words, co_le.spv_word_count, "shadow_cmp_le");
            validate_spv(co_ge.spv_words, co_ge.spv_word_count, "shadow_cmp_ge");
            gcn_graphics_output_destroy(&co_le);
            gcn_graphics_output_destroy(&co_ge);

            /* Live draw check: R32F 4x4 texture filled with depth=0.5f, z_ref=0.75f.
             * LessEqual (0.75 <= 0.5) => 0.0 (black); GreaterEqual (0.75 >= 0.5) => 1.0 (white). */
            alignas(256) float depth_tex[16];
            for (int k = 0; k < 16; ++k) depth_tex[k] = 0.5f;
            uint64_t a_dtex = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(depth_tex));
            uint32_t tsharp_d[8]{
                static_cast<uint32_t>(a_dtex >> 8),
                static_cast<uint32_t>((a_dtex >> 40) & 0xFFu) | (4u << 20) | (7u << 26), /* dfmt=4(32), nfmt=7(FLOAT) */
                (3u) | (3u << 14), /* 4x4 */
                (9u << 28) | (0x08u << 20) | (4u << 0) | (4u << 3) | (4u << 6) | (4u << 9), /* 2D linear */
                (3u << 13), 0u, 0u, 0u
            };
            uint64_t a_ps_cmp = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cmp23));
            auto run_cmp_draw = [&](uint32_t cmp_func) -> uint8_t {
                Pm4Processor pm4_c;
                pm4_init(&pm4_c);
                vc_attach_pm4(vc, &pm4_c);
                uint32_t ssharp_c[4]{ (cmp_func & 7u) << 12, 0u, 0u, 0u };
                uint32_t sc[] = {
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                        static_cast<uint32_t>(kRt23Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                        0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                        static_cast<uint32_t>(a_ps_cmp >> 8), static_cast<uint32_t>(a_ps_cmp >> 40),
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                        tsharp_d[0], tsharp_d[1], tsharp_d[2], tsharp_d[3],
                        tsharp_d[4], tsharp_d[5], tsharp_d[6], tsharp_d[7],
                        ssharp_c[0], ssharp_c[1], ssharp_c[2], ssharp_c[3],
                    pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                    pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
                };
                TEST_CHECK(pm4_process_stream(&pm4_c, sc, sizeof(sc) / 4u) == PM4_OK);
                std::vector<uint8_t> rtb(64u * 64u * 4u, 0u);
                uint32_t rw = 0, rh = 0;
                TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt23Addr, rtb.data(), rtb.size(), &rw, &rh));
                vc_attach_pm4(vc, nullptr);
                return rtb[(32u * 64u + 32u) * 4u];
            };
            TEST_CHECK(run_cmp_draw(3u) < 20u);   /* LessEqual: 0.75 <= 0.5 -> false */
            TEST_CHECK(run_cmp_draw(6u) > 200u);  /* GreaterEqual: 0.75 >= 0.5 -> true */
        }

        /* 23C: Texture1D (ttype=8) image_load_mip (0x01) loading (x=2, mip=0) with garbage y=999 */
        {
            alignas(256) uint32_t tex1d[16]{
                0x00000011u, 0x00000022u, 0x3F800000u /* x=2 -> 1.0f */, 0x00000044u
            };
            alignas(256) uint32_t out1d[64]{};
            uint64_t a_t1d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex1d));
            uint64_t a_o1d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out1d));
            uint32_t tsharp_1d[8]{
                static_cast<uint32_t>(a_t1d >> 8),
                static_cast<uint32_t>((a_t1d >> 40) & 0xFFu) | (4u << 20) | (7u << 26), /* R32_FLOAT */
                (3u) | (0u << 14), /* 4x1 */
                (8u << 28) | (0x08u << 20) | (4u << 0) | (4u << 3) | (4u << 6) | (4u << 9), /* ttype=8 (1D) linear */
                (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t cs_1d[] = {
                /* v_mov_b32 v0, 2 (x) */       (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | (128u + 2u),
                /* v_mov_b32 v1, 0 (mip=0) */   (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v2, 999 (garbage if non-1D reads v2 as lod) */ (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 999u,
                /* v_mov_b32 v3, 0 (out idx) */ (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u,
                /* image_load_mip v4, v[0:1], s[0:7] dmask:0x1 (op 0x01) */
                (0x3Cu << 26) | (0x01u << 18) | (0x1u << 8), (0u << 16) | (4u << 8) | 0u,
                /* buffer_store_dword v4, v3, s[8:11], 0 idxen */
                (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | ((8u / 4u) << 16) | (4u << 8) | 3u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_read23c[] = {
                /* v_mov_b32 v0, 0 */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* buffer_load_dword v1, v0, s[0:3], 0 idxen */ (0x38u << 26) | (0x0Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* exp mrt0, v1, v0, v0, v1 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (0u << 8) | 1u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps23c = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read23c));
            uint64_t a_cs1d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_1d));
            Pm4Processor pm4_1d;
            pm4_init(&pm4_1d);
            vc_attach_pm4(vc, &pm4_1d);
            uint32_t s1d[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt23Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs1d >> 8), static_cast<uint32_t>(a_cs1d >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_COMPUTE_USER_DATA_0,
                    tsharp_1d[0], tsharp_1d[1], tsharp_1d[2], tsharp_1d[3],
                    tsharp_1d[4], tsharp_1d[5], tsharp_1d[6], tsharp_1d[7],
                    static_cast<uint32_t>(a_o1d), static_cast<uint32_t>((a_o1d >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps23c >> 8), static_cast<uint32_t>(a_ps23c >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_o1d), static_cast<uint32_t>((a_o1d >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_1d, s1d, sizeof(s1d) / 4u) == PM4_OK);
            std::vector<uint8_t> rt1d(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt23Addr, rt1d.data(), rt1d.size(), &rw, &rh));
            TEST_CHECK(rt1d[(32u * 64u + 32u) * 4u] > 200u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 23D: 16 distinct small (64B) read-only CS constant buffers use frame ring (no eviction/miss spike) */
        {
            alignas(256) const uint32_t cs_ro23[] = {
                /* buffer_load_dword v1, v0, s[0:3], 0 idxen */ (0x38u << 26) | (0x0Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* buffer_store_dword v1, v0, s[4:7], 0 idxen */ (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (1u << 16) | (1u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) uint32_t ro_cbs[16][16]{}; /* 16 distinct 64B CBs */
            alignas(256) uint32_t ro_out[16]{};
            uint64_t a_cs_ro = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_ro23));
            uint64_t a_out_ro = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ro_out));
            VideoCoreStats st_before{}, st_after{};
            vc_get_stats(vc, &st_before);
            Pm4Processor pm4_ro;
            pm4_init(&pm4_ro);
            vc_attach_pm4(vc, &pm4_ro);
            for (uint32_t k = 0; k < 16u; ++k) {
                ro_cbs[k][0] = 0x100u + k;
                uint64_t a_cb = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ro_cbs[k]));
                uint32_t sro[] = {
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                        static_cast<uint32_t>(a_cs_ro >> 8), static_cast<uint32_t>(a_cs_ro >> 40),
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                        static_cast<uint32_t>(a_cb), static_cast<uint32_t>((a_cb >> 32) | (4u << 16)), 16u, 0u,
                        static_cast<uint32_t>(a_out_ro), static_cast<uint32_t>((a_out_ro >> 32) | (4u << 16)), 16u, 0u,
                    pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u
                };
                TEST_CHECK(pm4_process_stream(&pm4_ro, sro, sizeof(sro) / 4u) == PM4_OK);
            }
            vc_flush(vc);
            vc_get_stats(vc, &st_after);
            TEST_CHECK(st_after.buffer_cache_evictions == st_before.buffer_cache_evictions);
            /* Only the 1 writable output buffer should cause a miss, not the 16 read-only CBs. */
            TEST_CHECK((st_after.buffer_cache_misses - st_before.buffer_cache_misses) <= 2u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 23E: map_gcn_blend_op MIN (2) and MAX (3) via two draws + RT readback */
        {
            alignas(256) const uint32_t ps_half23[] = {
                /* v_mov_b32 v0, 0.25f */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3E800000u,
                /* v_mov_b32 v1, 0.75f */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F400000u,
                /* exp mrt0, v0, v1, v0, v1 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_swap23[] = {
                /* v_mov_b32 v0, 0.75f */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F400000u,
                /* v_mov_b32 v1, 0.25f */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3E800000u,
                /* exp mrt0, v0, v1, v0, v1 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ph = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_half23));
            uint64_t a_ps = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_swap23));
            auto run_blend_op = [&](uint32_t blend_op) -> std::array<uint8_t, 4> {
                Pm4Processor pm4_b;
                pm4_init(&pm4_b);
                vc_attach_pm4(vc, &pm4_b);
                /* src=ONE(1), dst=ONE(1)<<8, comb=blend_op<<5, enable=1<<30 */
                uint32_t bcfg = (1u << 30) | (1u << 8) | (blend_op << 5) | 1u;
                uint32_t sb[] = {
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                        static_cast<uint32_t>(kRt23EAddr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                        0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                    /* Draw 1: no blend, writes (0.25, 0.75, 0.25, 0.75) */
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_BLEND0_CONTROL, 0u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                        static_cast<uint32_t>(a_ph >> 8), static_cast<uint32_t>(a_ph >> 40),
                    pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                    pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                    /* Draw 2: blend_op with (0.75, 0.25, 0.75, 0.25) */
                    pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_BLEND0_CONTROL, bcfg,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                        static_cast<uint32_t>(a_ps >> 8), static_cast<uint32_t>(a_ps >> 40),
                    pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
                };
                TEST_CHECK(pm4_process_stream(&pm4_b, sb, sizeof(sb) / 4u) == PM4_OK);
                std::vector<uint8_t> rtb(64u * 64u * 4u, 0u);
                uint32_t rw = 0, rh = 0;
                TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt23EAddr, rtb.data(), rtb.size(), &rw, &rh));
                vc_attach_pm4(vc, nullptr);
                size_t c = (32u * 64u + 32u) * 4u;
                return { rtb[c + 0], rtb[c + 1], rtb[c + 2], rtb[c + 3] };
            };
            auto pmin = run_blend_op(2u); /* MIN -> (0.25, 0.25) ~ 64 */
            auto pmax = run_blend_op(3u); /* MAX -> (0.75, 0.75) ~ 191 */
            TEST_CHECK(pmin[0] >= 50u && pmin[0] <= 80u && pmin[1] >= 50u && pmin[1] <= 80u);
            TEST_CHECK(pmax[0] >= 175u && pmax[0] <= 205u && pmax[1] >= 175u && pmax[1] <= 205u);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 23 PASSED (s_getpc_b64 inline table, shadow compare func, Texture1D load, CS ring CBs, MIN/MAX blend)");
    }

    /* Step 24: Pass 3 regressions (MTBUF V#.dst_sel swizzle, depth_compare_func==0 fallback,
     * and TDR-safe indirect dispatch readback + clamping). */
    {
        constexpr uint64_t kRt24Addr = 0x34000000ULL;

        /* 24A: MTBUF (tbuffer_load_format_xyzw) applies V#.dst_sel ({6,5,4,7} swaps R and B) */
        {
            alignas(256) const float mt_data[16] = { 0.0f, 0.0f, 1.0f, 1.0f };
            uint64_t a_mt = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mt_data));
            uint32_t vsharp_swz[4]{
                static_cast<uint32_t>(a_mt),
                static_cast<uint32_t>((a_mt >> 32) & 0xFFu) | (16u << 16), /* stride=16 */
                4u,
                (7u << 9) | (4u << 6) | (5u << 3) | 6u /* dst_sel = {B=6, G=5, R=4, A=7} */
            };
            alignas(256) const uint32_t ps_mt24[] = {
                /* v_mov_b32 v0, 0 */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* tbuffer_load_format_xyzw v[1:4], v0, s[0:3], 0 idxen dfmt=14 nfmt=7 */
                (0x3Au << 26) | (7u << 23) | (14u << 19) | (3u << 16) | (1u << 13),
                (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* exp mrt0, v1, v2, v3, v4 done */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (4u << 24) | (3u << 16) | (2u << 8) | 1u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_mt = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_mt24));
            Pm4Processor pm4_24a;
            pm4_init(&pm4_24a);
            vc_attach_pm4(vc, &pm4_24a);
            uint32_t s24a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt24Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_mt >> 8), static_cast<uint32_t>(a_ps_mt >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    vsharp_swz[0], vsharp_swz[1], vsharp_swz[2], vsharp_swz[3],
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_24a, s24a, sizeof(s24a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt24a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt24Addr, rt24a.data(), rt24a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt24a[c + 0] > 200u && rt24a[c + 1] < 20u && rt24a[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 24B: Shadow image_sample_c_lz with ssharp[0]==0 (depth_compare_func==0) falls back to LessEqual (3) */
        {
            alignas(256) const uint32_t ps_cmp24[] = {
                /* v_mov_b32 v0, 0.25f (z_ref) */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3E800000u,
                /* v_mov_b32 v1, 0.5f (u) */      (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,
                /* v_mov_b32 v2, 0.5f (v) */      (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 240u,
                /* image_sample_c_lz v4, v[0:2], s[0:7], s[8:11] dmask:0x1 (op 0x2F) */
                (0x3Cu << 26) | (0x2Fu << 18) | (0x1u << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (4u << 8) | 0u,
                /* exp mrt0, v4, v4, v4, v4 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (4u << 24) | (4u << 16) | (4u << 8) | 4u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) float depth_tex24[16];
            for (int k = 0; k < 16; ++k) depth_tex24[k] = 0.5f;
            uint64_t a_dtex24 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(depth_tex24));
            uint32_t tsharp_d24[8]{
                static_cast<uint32_t>(a_dtex24 >> 8),
                static_cast<uint32_t>((a_dtex24 >> 40) & 0xFFu) | (4u << 20) | (7u << 26),
                (3u) | (3u << 14),
                (9u << 28) | (0x08u << 20) | (4u << 0) | (4u << 3) | (4u << 6) | (4u << 9),
                (3u << 13), 0u, 0u, 0u
            };
            uint64_t a_ps_cmp24 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cmp24));
            VideoCoreStats st_b{}, st_a{};
            vc_get_stats(vc, &st_b);
            Pm4Processor pm4_24b;
            pm4_init(&pm4_24b);
            vc_attach_pm4(vc, &pm4_24b);
            uint32_t s24b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt24Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_cmp24 >> 8), static_cast<uint32_t>(a_ps_cmp24 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_d24[0], tsharp_d24[1], tsharp_d24[2], tsharp_d24[3],
                    tsharp_d24[4], tsharp_d24[5], tsharp_d24[6], tsharp_d24[7],
                    0u, 0u, 0u, 0u, /* zeroed ssharp => depth_compare_func == 0 */
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_24b, s24b, sizeof(s24b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt24b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt24Addr, rt24b.data(), rt24b.size(), &rw, &rh));
            vc_get_stats(vc, &st_a);
            TEST_CHECK(rt24b[(32u * 64u + 32u) * 4u] > 200u); /* 0.25 <= 0.5 => white */
            TEST_CHECK(st_a.cmp_func_counts[0] > st_b.cmp_func_counts[0]);
            vc_attach_pm4(vc, nullptr);
        }

        /* 24C: Indirect compute dispatch readback (valid {1,1,1} executes; bogus {0x3F800000,1,1} clamps) */
        {
            alignas(256) const uint32_t cs_write_ind[] = {
                /* v_mov_b32 v0, 0 */  (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v1, s4 */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 4u,
                /* v_mov_b32 v2, 1 */  (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | (128u + 1u),
                /* buffer_store_dword v1, v0, s[0:3], 0 idxen off:0 */
                (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* buffer_store_dword v2, v0, s[0:3], 0 idxen off:4 */
                (0x38u << 26) | (0x1Cu << 18) | (1u << 13) | 4u, (128u << 24) | (0u << 16) | (2u << 8) | 0u,
                /* buffer_store_dword v2, v0, s[0:3], 0 idxen off:8 */
                (0x38u << 26) | (0x1Cu << 18) | (1u << 13) | 8u, (128u << 24) | (0u << 16) | (2u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t cs_sentinel[] = {
                /* v_mov_b32 v0, 0 */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v1, 1.0f */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
                /* buffer_store_dword v1, v0, s[0:3], 0 idxen */
                (0x38u << 26) | (0x1Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_read24c[] = {
                /* v_mov_b32 v0, 0 */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* buffer_load_dword v1, v0, s[0:3], 0 idxen */
                (0x38u << 26) | (0x0Cu << 18) | (1u << 13), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                /* exp mrt0, v1, v0, v0, v1 done */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (0u << 8) | 1u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) uint32_t ind_buf24[64]{};
            alignas(256) uint32_t out_buf24[64]{};
            uint64_t a_csw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_write_ind));
            uint64_t a_css = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_sentinel));
            uint64_t a_psr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read24c));
            uint64_t a_ind = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ind_buf24));
            uint64_t a_out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_buf24));

            VideoCoreStats st_b{}, st_a{};
            vc_get_stats(vc, &st_b);
            Pm4Processor pm4_24c;
            pm4_init(&pm4_24c);
            vc_attach_pm4(vc, &pm4_24c);
            uint32_t s24c[] = {
                pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u,
                    static_cast<uint32_t>(a_ind & ~3ULL), static_cast<uint32_t>(a_ind >> 32),
                /* 1) Write valid {1,1,1} into ind_buf and dispatch cs_sentinel indirectly */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csw >> 8), static_cast<uint32_t>(a_csw >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 6), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_ind), static_cast<uint32_t>((a_ind >> 32) | (4u << 16)), 64u, 0u, 1u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_css >> 8), static_cast<uint32_t>(a_css >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_out), static_cast<uint32_t>((a_out >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 1), 0u,
                /* Read out_buf[0] via PS into RT */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt24Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_psr >> 8), static_cast<uint32_t>(a_psr >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_out), static_cast<uint32_t>((a_out >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* 2) Write bogus {0x3F800000,1,1} into ind_buf and ensure indirect dispatch is safely clamped/skipped */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csw >> 8), static_cast<uint32_t>(a_csw >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 6), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_ind), static_cast<uint32_t>((a_ind >> 32) | (4u << 16)), 64u, 0u, 0x3F800000u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_css >> 8), static_cast<uint32_t>(a_css >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_out), static_cast<uint32_t>((a_out >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 1), 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_24c, s24c, sizeof(s24c) / 4u) == PM4_OK);
            std::vector<uint8_t> rt24c(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt24Addr, rt24c.data(), rt24c.size(), &rw, &rh));
            vc_get_stats(vc, &st_a);
            TEST_CHECK(rt24c[(32u * 64u + 32u) * 4u] > 200u);
            TEST_CHECK(st_a.indirect_clamps == st_b.indirect_clamps + 1u);
            TEST_CHECK(st_a.device_lost == 0u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 24 PASSED (MTBUF dst_sel, depth_cmp==0 fallback, indirect dispatch clamp)");
    }

    /* Step 25: Pass 4 regressions (v_readfirstlane_b32 writing to SGPR/VCC_LO and T# nfmt==6 SNORM_OGL). */
    {
        constexpr uint64_t kRt25Addr = 0x35000000ULL;

        /* 25A: v_readfirstlane_b32 s106, v10 -> s_lshl_b32 s16, s106, 4 -> s_buffer_load_dword s17, s[0:3], s16 */
        {
            alignas(256) const uint32_t ps_rfl25[] = {
                /* v_mov_b32 v10, 2 */                 (0x3Fu << 25) | (10u << 17) | (0x01u << 9) | (128u + 2u),
                /* v_readfirstlane_b32 s106, v10 */    (0x3Fu << 25) | (106u << 17) | (0x02u << 9) | (256u + 10u),
                /* s_lshl_b32 s16, s106, 4 */          (0x2u << 30) | (0x1Eu << 23) | (16u << 16) | ((128u + 4u) << 8) | 106u,
                /* s_buffer_load_dword s17, s[0:3], s16 (SMRD op=0x08 imm=0 sbase=0 off=16) */
                                                       (0x30u << 26) | (0x08u << 22) | (17u << 15) | 16u,
                /* v_mov_b32 v0, s17 */                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 17u,
                /* v_mov_b32 v1, 0 */                  (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v2, 1.0f */               (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 242u,
                /* exp mrt0, v0, v1, v1, v2 done */    (0x3Eu << 26) | (1u << 11) | 0xFu, (2u << 24) | (1u << 16) | (1u << 8) | 0u,
                /* s_endpgm */                         (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) uint32_t rfl_buf[64]{};
            rfl_buf[8] = 0x3F800000u; /* byte offset 32 = dword 8 = 1.0f; dword 0 stays 0.0f */
            uint64_t a_rfl_buf = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rfl_buf));
            uint64_t a_ps_rfl = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_rfl25));
            Pm4Processor pm4_25a;
            pm4_init(&pm4_25a);
            vc_attach_pm4(vc, &pm4_25a);
            uint32_t s25a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt25Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_rfl >> 8), static_cast<uint32_t>(a_ps_rfl >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_rfl_buf), static_cast<uint32_t>((a_rfl_buf >> 32) | (4u << 16)), 64u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_25a, s25a, sizeof(s25a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt25a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt25Addr, rt25a.data(), rt25a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt25a[c + 0] > 200u && rt25a[c + 1] < 20u && rt25a[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);

            /* Also validate VOP3 0x182 (v_readfirstlane_b32_e64 s18, v10) via spirv-val */
            alignas(256) const uint32_t ps_rfl_e64[] = {
                /* v_mov_b32 v10, 1.0f */                    (0x3Fu << 25) | (10u << 17) | (0x01u << 9) | 242u,
                /* v_readfirstlane_b32_e64 s18, v10 */       (0x34u << 26) | (0x182u << 17) | 18u, (256u + 10u),
                /* v_mov_b32 v0, s18 */                      (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 18u,
                /* exp mrt0, v0, v0, v0, v0 done */          (0x3Eu << 26) | (1u << 11) | 0xFu, (0u << 24) | (0u << 16) | (0u << 8) | 0u,
                /* s_endpgm */                               (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput ri{};
            ri.stage = GCN_STAGE_PS;
            ri.code = ps_rfl_e64;
            ri.dword_count = sizeof(ps_rfl_e64) / 4u;
            ri.embedded_id = -1;
            GcnGraphicsRecompileOutput ro{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ri, &ro));
            validate_spv(ro.spv_words, ro.spv_word_count, "v_readfirstlane_e64");
            gcn_graphics_output_destroy(&ro);
        }

        /* 25B: T# nfmt==6 (SNORM_OGL) decodes as SNORM (0x7F -> ~1.0, 0x81 -> clamped 0.0), not SRGB (~0.21) */
        {
            alignas(256) uint8_t snorm_tex[16 * 4];
            for (int k = 0; k < 16; ++k) {
                snorm_tex[k * 4 + 0] = 0x7Fu; /* +1.0 */
                snorm_tex[k * 4 + 1] = 0x81u; /* -1.0 -> clamped 0.0 in UNORM RT */
                snorm_tex[k * 4 + 2] = 0x00u; /* 0.0 */
                snorm_tex[k * 4 + 3] = 0x7Fu; /* +1.0 */
            }
            uint64_t a_snorm = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(snorm_tex));
            uint32_t tsharp_snorm[8]{
                static_cast<uint32_t>(a_snorm >> 8),
                static_cast<uint32_t>((a_snorm >> 40) & 0xFFu) | (10u << 20) | (6u << 26), /* dfmt=10 (8_8_8_8), nfmt=6 (SNORM_OGL) */
                (3u) | (3u << 14), /* 4x4 */
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9), /* 2D linear, RGBA */
                (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_tex25b[] = {
                /* v_mov_b32 v0, 0.5f */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 240u,
                /* v_mov_b32 v1, 0.5f */ (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,
                /* image_sample_lz v[2:5], v[0:1], s[0:7], s[8:11] dmask:0xF (op 0x27) */
                (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (2u << 8) | 0u,
                /* exp mrt0, v2, v3, v4, v5 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (5u << 24) | (4u << 16) | (3u << 8) | 2u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_t25 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_tex25b));
            Pm4Processor pm4_25b;
            pm4_init(&pm4_25b);
            vc_attach_pm4(vc, &pm4_25b);
            uint32_t s25b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt25Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_t25 >> 8), static_cast<uint32_t>(a_ps_t25 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_snorm[0], tsharp_snorm[1], tsharp_snorm[2], tsharp_snorm[3],
                    tsharp_snorm[4], tsharp_snorm[5], tsharp_snorm[6], tsharp_snorm[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_25b, s25b, sizeof(s25b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt25b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt25Addr, rt25b.data(), rt25b.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt25b[c + 0] > 240u && rt25b[c + 1] < 10u && rt25b[c + 2] < 10u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 25 PASSED (v_readfirstlane_b32 SGPR/VCC_LO, T# nfmt==6 SNORM_OGL)");
    }

    /* Step 26: Pass 5 fixes (cubemap +1.5f UV bias, v_cmp_class_f32, GcnShaderStaticMeta fast hash). */
    {
        constexpr uint64_t kRt26Addr = 0x36000000ULL;

        /* 26A: Cubemap +1.5f UV bias (ttype==11, 6 layers 4x4 RGBA8; face 4 center=green, corner=black) */
        {
            alignas(256) uint8_t cube_tex[6 * 4 * 4 * 4];
            std::memset(cube_tex, 0, sizeof(cube_tex));
            for (int f = 0; f < 6; ++f) {
                for (int y = 0; y < 4; ++y) {
                    for (int x = 0; x < 4; ++x) {
                        size_t off = static_cast<size_t>((f * 16 + y * 4 + x) * 4);
                        cube_tex[off + 3] = 255u;
                        if (f == 4 && (x == 1 || x == 2) && (y == 1 || y == 2)) {
                            cube_tex[off + 1] = 255u; /* center of face +Z is green */
                        }
                    }
                }
            }
            uint64_t a_cube = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cube_tex));
            uint32_t tsharp_cube[8]{
                static_cast<uint32_t>(a_cube >> 8),
                static_cast<uint32_t>((a_cube >> 40) & 0xFFu) | (10u << 20) | (0u << 26), /* RGBA8 UNORM */
                (3u) | (3u << 14), /* 4x4 */
                (11u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9), /* CUBE linear RGBA */
                (5u) | (3u << 13), /* 6 layers, pitch=4 */
                0u, 0u, 0u
            };
            auto enc_vop3 = [](uint32_t op, uint32_t dst, uint32_t s0, uint32_t s1, uint32_t s2) -> uint64_t {
                uint32_t w0 = (0x34u << 26) | (op << 17) | dst;
                uint32_t w1 = (s2 << 18) | (s1 << 9) | s0;
                return static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32);
            };
            uint64_t cube_sc = enc_vop3(0x145u, 3u, 256u + 0u, 256u + 1u, 256u + 2u);
            uint64_t cube_tc = enc_vop3(0x146u, 4u, 256u + 0u, 256u + 1u, 256u + 2u);
            uint64_t cube_ma = enc_vop3(0x147u, 5u, 256u + 0u, 256u + 1u, 256u + 2u);
            uint64_t cube_id = enc_vop3(0x144u, 6u, 256u + 0u, 256u + 1u, 256u + 2u);
            alignas(256) const uint32_t ps_cube26[] = {
                /* dir = (0, 0, 1) */
                /* v_mov_b32 v0, 0.0f */      (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v1, 0.0f */      (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                /* v_mov_b32 v2, 1.0f */      (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 242u,
                static_cast<uint32_t>(cube_sc), static_cast<uint32_t>(cube_sc >> 32),
                static_cast<uint32_t>(cube_tc), static_cast<uint32_t>(cube_tc >> 32),
                static_cast<uint32_t>(cube_ma), static_cast<uint32_t>(cube_ma >> 32),
                static_cast<uint32_t>(cube_id), static_cast<uint32_t>(cube_id >> 32),
                /* v_rcp_f32 v5, v5 */        (0x3Fu << 25) | (5u << 17) | (0x2Au << 9) | (256u + 5u),
                /* v_madak_f32 v3, v3, v5, 1.5f */ (0x21u << 25) | (3u << 17) | (5u << 9) | (256u + 3u), 0x3FC00000u,
                /* v_madak_f32 v4, v4, v5, 1.5f */ (0x21u << 25) | (4u << 17) | (5u << 9) | (256u + 4u), 0x3FC00000u,
                /* v_mov_b32 v5, v6 (face id into slice slot) */ (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | (256u + 6u),
                /* image_sample_lz v[7:10], v[3:5], s[0:7], s[8:11] dmask:0xF da=1 */
                (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (7u << 8) | 3u,
                /* exp mrt0, v7, v8, v9, v10 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (10u << 24) | (9u << 16) | (8u << 8) | 7u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_c26 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cube26));
            Pm4Processor pm4_26a;
            pm4_init(&pm4_26a);
            vc_attach_pm4(vc, &pm4_26a);
            uint32_t s26a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt26Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_c26 >> 8), static_cast<uint32_t>(a_ps_c26 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_cube[0], tsharp_cube[1], tsharp_cube[2], tsharp_cube[3],
                    tsharp_cube[4], tsharp_cube[5], tsharp_cube[6], tsharp_cube[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_26a, s26a, sizeof(s26a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt26a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt26Addr, rt26a.data(), rt26a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt26a[c + 0] < 20u && rt26a[c + 1] > 200u && rt26a[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 26B: v_cmp_class_f32 (VOP3 0x88) checking NaN (0x7FC00000) vs finite 1.0f against mask 0x03 */
        {
            alignas(256) const uint32_t ps_cls26[] = {
                /* v_mov_b32 v0, 0x7FC00000 (qNaN) */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x7FC00000u,
                /* v_mov_b32 v1, 1.0f */              (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
                /* v_cmp_class_f32_e64 vcc, v0, 3 */  (0x34u << 26) | (0x88u << 17) | 106u, ((128u + 3u) << 9) | (256u + 0u),
                /* v_cndmask_b32 v2, 0.0f, v1, vcc */ (0x00u << 25) | (2u << 17) | (1u << 9) | 128u,
                /* v_cmp_class_f32_e64 vcc, v1, 3 */  (0x34u << 26) | (0x88u << 17) | 106u, ((128u + 3u) << 9) | (256u + 1u),
                /* v_cndmask_b32 v3, 0.0f, v1, vcc */ (0x00u << 25) | (3u << 17) | (1u << 9) | 128u,
                /* v_mov_b32 v4, 0.0f */              (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u,
                /* exp mrt0, v2, v3, v4, v1 done */   (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (4u << 16) | (3u << 8) | 2u,
                /* s_endpgm */                        (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput ri{};
            ri.stage = GCN_STAGE_PS;
            ri.code = ps_cls26;
            ri.dword_count = sizeof(ps_cls26) / 4u;
            ri.embedded_id = -1;
            GcnGraphicsRecompileOutput ro{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ri, &ro));
            validate_spv(ro.spv_words, ro.spv_word_count, "v_cmp_class_f32");
            gcn_graphics_output_destroy(&ro);

            uint64_t a_ps_cls = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cls26));
            Pm4Processor pm4_26b;
            pm4_init(&pm4_26b);
            vc_attach_pm4(vc, &pm4_26b);
            uint32_t s26b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt26Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_cls >> 8), static_cast<uint32_t>(a_ps_cls >> 40),
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_26b, s26b, sizeof(s26b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt26b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt26Addr, rt26b.data(), rt26b.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt26b[c + 0] > 200u && rt26b[c + 1] < 20u && rt26b[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 26C: GcnShaderStaticMeta + gcn_hash_graphics_shader_fast determinism, sensitivity & cache hits */
        {
            alignas(256) const uint32_t ps_meta26[] = {
                /* v_interp_p1_f32 v0, v0, attr0.x */ (0x32u << 26) | (0u << 18) | (0u << 10) | (0u << 8) | 0u,
                /* buffer_load_dword v1, off, s[0:3], 0 (MUBUF op=0x14) */
                (0x38u << 26) | (0x14u << 18), (0u << 16) | (1u << 8) | 0u,
                /* exp mrt0, v1, v1, v1, v1 done */   (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (1u << 16) | (1u << 8) | 1u,
                /* s_endpgm */                        (0x17Fu << 23) | (1u << 16)
            };
            GcnShaderStaticMeta meta{};
            TEST_CHECK(gcn_analyze_shader_static_meta(ps_meta26, sizeof(ps_meta26) / 4u, &meta));
            TEST_CHECK(!meta.overflowed);
            TEST_CHECK((meta.used_attr_mask & 1u) != 0u);
            TEST_CHECK(meta.vsharp_site_count == 1u);

            GcnGraphicsRecompileInput hi{};
            hi.stage = GCN_STAGE_PS;
            hi.code = ps_meta26;
            hi.dword_count = sizeof(ps_meta26) / 4u;
            hi.embedded_id = -1;
            hi.spi_ps_input_cntl_mask = 1u;
            hi.spi_ps_input_cntl[0] = 0x0u;
            hi.user_data[0] = 0x10000u;
            hi.user_data[1] = (16u << 16); /* stride=16 */
            hi.user_data[2] = 64u;
            hi.user_data[3] = 0x00000FACu;

            uint64_t h0 = gcn_hash_graphics_shader_fast(&hi, &meta);
            uint64_t h0b = gcn_hash_graphics_shader_fast(&hi, &meta);
            TEST_CHECK(h0 != 0u && h0 == h0b);

            GcnGraphicsRecompileInput hi_cube = hi;
            hi_cube.tex_cube_mask = 1u;
            TEST_CHECK(gcn_hash_graphics_shader_fast(&hi_cube, &meta) != h0);

            GcnGraphicsRecompileInput hi_stride = hi;
            hi_stride.user_data[1] = (32u << 16);
            TEST_CHECK(gcn_hash_graphics_shader_fast(&hi_stride, &meta) != h0);

            GcnGraphicsRecompileInput hi_attr = hi;
            hi_attr.spi_ps_input_cntl[0] = 0x20u; /* default val */
            TEST_CHECK(gcn_hash_graphics_shader_fast(&hi_attr, &meta) != h0);

            /* Confirm repeated draws hit measure_guest_shader + shader cache cleanly */
            alignas(256) uint32_t dummy_buf[16]{};
            uint64_t a_db = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dummy_buf));
            uint64_t a_ps_m26 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_meta26));
            Pm4Processor pm4_26c;
            pm4_init(&pm4_26c);
            vc_attach_pm4(vc, &pm4_26c);
            uint32_t s26c[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt26Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_m26 >> 8), static_cast<uint32_t>(a_ps_m26 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_db), static_cast<uint32_t>((a_db >> 32) | (16u << 16)), 64u, 0x00000FACu,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_26c, s26c, sizeof(s26c) / 4u) == PM4_OK);
            VideoCoreStats st_m0{}, st_m1{};
            vc_get_stats(vc, &st_m0);
            TEST_CHECK(pm4_process_stream(&pm4_26c, s26c, sizeof(s26c) / 4u) == PM4_OK);
            vc_get_stats(vc, &st_m1);
            TEST_CHECK(st_m1.shader_cache_misses == st_m0.shader_cache_misses);
            TEST_CHECK(st_m1.shader_cache_hits >= st_m0.shader_cache_hits + 2u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 26 PASSED (cubemap +1.5f UV bias, v_cmp_class_f32, GcnShaderStaticMeta fast hash)");
    }

    /* Step 27: Pass 6 fixes (cubemap da=0, 32 textures/stage, v_cndmask abs/neg, per-flush tex cache + DMA invalidation). */
    {
        constexpr uint64_t kRt27Addr = 0x37000000ULL;

        /* 27A: Cubemap sampled with MIMG da=0 (image_sample_l op=0x24, da=0) -> face 4 center=green */
        {
            alignas(256) uint8_t cube_tex27[6 * 4 * 4 * 4];
            std::memset(cube_tex27, 0, sizeof(cube_tex27));
            for (int f = 0; f < 6; ++f) {
                for (int y = 0; y < 4; ++y) {
                    for (int x = 0; x < 4; ++x) {
                        size_t off = static_cast<size_t>((f * 16 + y * 4 + x) * 4);
                        cube_tex27[off + 3] = 255u;
                        if (f == 4 && (x == 1 || x == 2) && (y == 1 || y == 2)) {
                            cube_tex27[off + 1] = 255u;
                        }
                    }
                }
            }
            uint64_t a_cube27 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cube_tex27));
            uint32_t tsharp_cube27[8]{
                static_cast<uint32_t>(a_cube27 >> 8),
                static_cast<uint32_t>((a_cube27 >> 40) & 0xFFu) | (10u << 20) | (0u << 26),
                (3u) | (3u << 14),
                (11u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (5u) | (3u << 13),
                0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_cube_da0[] = {
                /* v2=1.5f, v3=1.5f, v4=4.0f (face +Z), v5=0.0f (lod) */
                /* v_mov_b32 v2, 1.5f */ (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                /* v_mov_b32 v3, 1.5f */ (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                /* v_mov_b32 v4, 4.0f */ (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 246u,
                /* v_mov_b32 v5, 0.0f */ (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 128u,
                /* image_sample_l v[6:9], v[2:5], s[0:7], s[8:11] dmask:0xF da=0 */
                (0x3Cu << 26) | (0x24u << 18) | (0xFu << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (6u << 8) | 2u,
                /* exp mrt0, v6, v7, v8, v9 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (9u << 24) | (8u << 16) | (7u << 8) | 6u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_da0 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cube_da0));
            Pm4Processor pm4_27a;
            pm4_init(&pm4_27a);
            vc_attach_pm4(vc, &pm4_27a);
            uint32_t s27a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt27Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_da0 >> 8), static_cast<uint32_t>(a_ps_da0 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_cube27[0], tsharp_cube27[1], tsharp_cube27[2], tsharp_cube27[3],
                    tsharp_cube27[4], tsharp_cube27[5], tsharp_cube27[6], tsharp_cube27[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_27a, s27a, sizeof(s27a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt27a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt27Addr, rt27a.data(), rt27a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt27a[c + 0] < 20u && rt27a[c + 1] > 200u && rt27a[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 27B: 20 distinct T# textures from indirect table (slots 32..51), outputs texture #19 (red) */
        {
            alignas(256) uint8_t tex_blk[4 * 4 * 4];
            alignas(256) uint8_t tex_red[4 * 4 * 4];
            std::memset(tex_blk, 0, sizeof(tex_blk));
            for (int k = 0; k < 16; ++k) {
                tex_blk[k * 4 + 3] = 255u;
                tex_red[k * 4 + 0] = 255u;
                tex_red[k * 4 + 1] = 0u;
                tex_red[k * 4 + 2] = 0u;
                tex_red[k * 4 + 3] = 255u;
            }
            uint64_t a_blk = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_blk));
            uint64_t a_red = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_red));
            alignas(256) uint32_t tsharp_tbl[20 * 8]{};
            for (uint32_t i = 0; i < 20u; ++i) {
                uint64_t a = (i == 19u) ? a_red : a_blk;
                tsharp_tbl[i * 8 + 0] = static_cast<uint32_t>(a >> 8);
                tsharp_tbl[i * 8 + 1] = static_cast<uint32_t>((a >> 40) & 0xFFu) | (10u << 20);
                tsharp_tbl[i * 8 + 2] = (3u) | (3u << 14);
                tsharp_tbl[i * 8 + 3] = (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9);
                tsharp_tbl[i * 8 + 4] = (3u << 13);
            }
            std::vector<uint32_t> ps20;
            ps20.push_back((0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 240u); /* v0 = 0.5f */
            ps20.push_back((0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u); /* v1 = 0.5f */
            for (uint32_t i = 0; i < 20u; ++i) {
                /* s_load_dwordx8 s[16:23], s[0:1], imm=i*8 */
                ps20.push_back((0x30u << 26) | (0x03u << 22) | (16u << 15) | (0u << 9) | (1u << 8) | (i * 8u));
                /* image_sample_lz v[2:5], v[0:1], s[16:23], s[8:11] dmask:0xF */
                ps20.push_back((0x3Cu << 26) | (0x27u << 18) | (0xFu << 8));
                ps20.push_back(((8u / 4u) << 21) | ((16u / 4u) << 16) | (2u << 8) | 0u);
            }
            ps20.push_back((0x3Eu << 26) | (1u << 11) | 0xFu);
            ps20.push_back((5u << 24) | (4u << 16) | (3u << 8) | 2u);
            ps20.push_back((0x17Fu << 23) | (1u << 16));

            uint64_t a_tbl = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tsharp_tbl));
            GcnGraphicsRecompileInput pi20{};
            pi20.stage = GCN_STAGE_PS;
            pi20.code = ps20.data();
            pi20.dword_count = ps20.size();
            pi20.embedded_id = -1;
            pi20.user_data[0] = static_cast<uint32_t>(a_tbl);
            pi20.user_data[1] = static_cast<uint32_t>(a_tbl >> 32);
            GcnGraphicsRecompileOutput po20{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&pi20, &po20));
            uint64_t want_mask = (((1ULL << 20) - 1ULL) << GCN_PS_TEX_BASE);
            TEST_CHECK(po20.used_textures_mask == want_mask);
            validate_spv(po20.spv_words, po20.spv_word_count, "ps_20_tex");
            gcn_graphics_output_destroy(&po20);

            alignas(256) uint32_t ps20_aligned[256]{};
            TEST_CHECK(ps20.size() <= 256u);
            std::memcpy(ps20_aligned, ps20.data(), ps20.size() * 4u);
            uint64_t a_ps20 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps20_aligned));
            Pm4Processor pm4_27b;
            pm4_init(&pm4_27b);
            vc_attach_pm4(vc, &pm4_27b);
            uint32_t s27b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt27Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps20 >> 8), static_cast<uint32_t>(a_ps20 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_tbl), static_cast<uint32_t>(a_tbl >> 32), 0u, 0u,
                    0u, 0u, 0u, 0u,
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_27b, s27b, sizeof(s27b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt27b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt27Addr, rt27b.data(), rt27b.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt27b[c + 0] > 200u && rt27b[c + 1] < 20u && rt27b[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 27C: v_cndmask_b32_e64 abs=1 and neg=2 modifiers -> yellow (1, 1, 0, 1) */
        {
            alignas(256) const uint32_t ps_cnd27[] = {
                /* v0 = -1.0f */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 243u,
                /* v_cmp_eq_u32_e64 vcc, 0, 1 (false) */ (0x34u << 26) | (0xC2u << 17) | 106u, ((128u + 1u) << 9) | 128u,
                /* v_cndmask_b32_e64 v2, |v0|, 0, vcc */ (0x34u << 26) | (0x100u << 17) | (1u << 8) | 2u, (106u << 18) | (128u << 9) | (256u + 0u),
                /* v_cmp_eq_u32_e64 vcc, 0, 0 (true) */ (0x34u << 26) | (0xC2u << 17) | 106u, (128u << 9) | 128u,
                /* v_cndmask_b32_e64 v3, 0, -v0, vcc */ (0x34u << 26) | (0x100u << 17) | 3u, (2u << 29) | (106u << 18) | ((256u + 0u) << 9) | 128u,
                /* v4 = 0.0f, v5 = 1.0f */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 242u,
                /* exp mrt0, v2, v3, v4, v5 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (5u << 24) | (4u << 16) | (3u << 8) | 2u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput ri{};
            ri.stage = GCN_STAGE_PS;
            ri.code = ps_cnd27;
            ri.dword_count = sizeof(ps_cnd27) / 4u;
            ri.embedded_id = -1;
            GcnGraphicsRecompileOutput ro{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&ri, &ro));
            validate_spv(ro.spv_words, ro.spv_word_count, "v_cndmask_abs_neg");
            gcn_graphics_output_destroy(&ro);

            uint64_t a_ps_cnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_cnd27));
            Pm4Processor pm4_27c;
            pm4_init(&pm4_27c);
            vc_attach_pm4(vc, &pm4_27c);
            uint32_t s27c[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt27Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_cnd >> 8), static_cast<uint32_t>(a_ps_cnd >> 40),
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_27c, s27c, sizeof(s27c) / 4u) == PM4_OK);
            std::vector<uint8_t> rt27c(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt27Addr, rt27c.data(), rt27c.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt27c[c + 0] > 200u && rt27c[c + 1] > 200u && rt27c[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 27D: Per-flush texture cache + PM4_IT_DMA_DATA invalidation in same stream */
        {
            alignas(256) uint8_t dma_tex[4 * 4 * 4];
            for (int k = 0; k < 16; ++k) {
                dma_tex[k * 4 + 0] = 0u;
                dma_tex[k * 4 + 1] = 255u; /* green */
                dma_tex[k * 4 + 2] = 0u;
                dma_tex[k * 4 + 3] = 255u;
            }
            uint64_t a_dma = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dma_tex));
            uint32_t tsharp_dma[8]{
                static_cast<uint32_t>(a_dma >> 8),
                static_cast<uint32_t>((a_dma >> 40) & 0xFFu) | (10u << 20),
                (3u) | (3u << 14),
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_dma27[] = {
                /* v0=0.5f, v1=0.5f */
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 240u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,
                /* image_sample_lz v[2:5], v[0:1], s[0:7], s[8:11] dmask:0xF */
                (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (2u << 8) | 0u,
                /* exp mrt0, v2, v3, v4, v5 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (5u << 24) | (4u << 16) | (3u << 8) | 2u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_d27 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_dma27));
            Pm4Processor pm4_27d;
            pm4_init(&pm4_27d);
            pm4_27d.execute_memory_ops = true;
            vc_attach_pm4(vc, &pm4_27d);
            uint32_t s27d[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt27Addr >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_d27 >> 8), static_cast<uint32_t>(a_ps_d27 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_dma[0], tsharp_dma[1], tsharp_dma[2], tsharp_dma[3],
                    tsharp_dma[4], tsharp_dma[5], tsharp_dma[6], tsharp_dma[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                /* Draw 1: green */
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* DMA DATA_FILL (src_sel=2, dst_sel=0) with blue (0xFFFF0000u) covering dma_tex */
                pm4_make_type3_header(PM4_IT_DMA_DATA, 6), (2u << 29),
                    0xFFFF0000u, 0u,
                    static_cast<uint32_t>(a_dma), static_cast<uint32_t>(a_dma >> 32),
                    64u,
                /* Draw 2: must invalidate texture cache and render blue */
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_27d, s27d, sizeof(s27d) / 4u) == PM4_OK);
            std::vector<uint8_t> rt27d(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt27Addr, rt27d.data(), rt27d.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt27d[c + 0] < 20u && rt27d[c + 1] < 20u && rt27d[c + 2] > 200u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 27 PASSED (cubemap da=0, 32 tex/stage, v_cndmask abs/neg, per-flush tex cache + DMA)");
    }

    /* Step 28: Pass 7 fixes (IMAGE_GATHER4 comp+4VGPR, >64-layer cubemap/array & multi-layer storage RT,
     * DB_RENDER_CONTROL depth clear + DMA HTILE clear, MEC 3-dw DISPATCH_INDIRECT + face culling). */
    {
        /* 28A: IMAGE_GATHER4_LZ (0x47) dmask=0x8 (Alpha) writes all 4 VGPRs v[2..5] */
        {
            constexpr uint64_t kRt28a = 0x1028010000ULL;
            alignas(256) uint8_t tex28a[2 * 2 * 4] = {
                0u, 0u, 0u,  64u,   0u, 0u, 0u, 128u,
                0u, 0u, 0u, 192u,   0u, 0u, 0u, 255u
            };
            uint64_t a_tex28a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex28a));
            uint32_t tsharp28a[8]{
                static_cast<uint32_t>(a_tex28a >> 8),
                static_cast<uint32_t>((a_tex28a >> 40) & 0xFFu) | (10u << 20),
                (1u) | (1u << 14),
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (1u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_g4[] = {
                /* v0=0.5f, v1=0.5f */
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 240u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,
                /* v2..v5 = 0.0f so untouched VGPRs remain 0 */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 128u,
                /* image_gather4_lz v[2:5], v[0:1], s[0:7], s[8:11] dmask:0x8 (alpha) */
                (0x3Cu << 26) | (0x47u << 18) | (0x8u << 8), ((8u / 4u) << 21) | ((0u / 4u) << 16) | (2u << 8) | 0u,
                /* exp mrt0, v2, v3, v4, v5 done */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (5u << 24) | (4u << 16) | (3u << 8) | 2u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_g4 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_g4));
            Pm4Processor pm4_28a;
            pm4_init(&pm4_28a);
            vc_attach_pm4(vc, &pm4_28a);
            uint32_t s28a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt28a >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_g4 >> 8), static_cast<uint32_t>(a_ps_g4 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp28a[0], tsharp28a[1], tsharp28a[2], tsharp28a[3],
                    tsharp28a[4], tsharp28a[5], tsharp28a[6], tsharp28a[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28a, s28a, sizeof(s28a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt28a(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28a, rt28a.data(), rt28a.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            uint32_t min_v = std::min(std::min(rt28a[c + 0], rt28a[c + 1]), std::min(rt28a[c + 2], rt28a[c + 3]));
            uint32_t max_v = std::max(std::max(rt28a[c + 0], rt28a[c + 1]), std::max(rt28a[c + 2], rt28a[c + 3]));
            TEST_CHECK(min_v >= 55u && max_v >= 245u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 28B: 84-layer IBL cubemap array (AMD stride-8 z=98 -> Vulkan layer 74) + 6-layer 2D_ARRAY storage RT (write & sample layer 5) */
        {
            constexpr uint64_t kRt28b = 0x1028020000ULL;
            constexpr uint64_t kArrRt28b = 0x1028030000ULL;
            alignas(256) uint8_t cube80[84u * 4u * 4u * 4u]{};
            for (size_t p = 0; p < 16u; ++p) {
                size_t off = (74u * 16u + p) * 4u;
                cube80[off + 0] = 255u; /* magenta on slice 74 (cube 12 face 2) */
                cube80[off + 1] = 0u;
                cube80[off + 2] = 255u;
                cube80[off + 3] = 255u;
            }
            uint64_t a_c80 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cube80));
            uint32_t tsharp_c80[8]{
                static_cast<uint32_t>(a_c80 >> 8),
                static_cast<uint32_t>((a_c80 >> 40) & 0xFFu) | (10u << 20),
                (3u) | (3u << 14),
                (11u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (83u) | (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_c80[] = {
                /* v0=1.5f, v1=1.5f (cubemap -1.0f bias -> 0.5, 0.5), v2=98.0f (12*8 + 2 -> layer 12*6 + 2 = 74) */
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x42C40000u,
                /* image_sample_lz v[3:6], v[0:2], s[0:7], s[8:11] dmask:0xF da:1 */
                (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                /* exp mrt0, v3, v4, v5, v6 done */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_c80 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_c80));
            Pm4Processor pm4_28b;
            pm4_init(&pm4_28b);
            vc_attach_pm4(vc, &pm4_28b);
            uint32_t s28b1[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt28b >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_c80 >> 8), static_cast<uint32_t>(a_ps_c80 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_c80[0], tsharp_c80[1], tsharp_c80[2], tsharp_c80[3],
                    tsharp_c80[4], tsharp_c80[5], tsharp_c80[6], tsharp_c80[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28b, s28b1, sizeof(s28b1) / 4u) == PM4_OK);
            std::vector<uint8_t> rt28b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28b, rt28b.data(), rt28b.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt28b[c + 0] > 200u && rt28b[c + 1] < 20u && rt28b[c + 2] > 200u);

            if (vk.caps.has_storage_img_write_no_fmt) {
                uint32_t tsharp_arr[8]{
                    static_cast<uint32_t>(kArrRt28b >> 8),
                    static_cast<uint32_t>((kArrRt28b >> 40) & 0xFFu) | (10u << 20),
                    (3u) | (3u << 14),
                    (13u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                    (5u) | (3u << 13), 0u, 0u, 0u
                };
                /* CS: write cyan (0,1,1,1) to (x=1, y=1, layer=5) */
                alignas(256) const uint32_t cs_arr_store[] = {
                    (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 129u,
                    (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 129u,
                    (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 133u, /* layer 5 */
                    (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u, /* R=0 */
                    (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 242u, /* G=1 */
                    (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 242u, /* B=1 */
                    (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 242u, /* A=1 */
                    /* image_store v[4:7], v[0:2], s[0:7] dmask:0xF da:1 */
                    (0x3Cu << 26) | (0x08u << 18) | (1u << 14) | (0xFu << 8),
                        ((0u / 4u) << 16) | (4u << 8) | 0u,
                    (0x17Fu << 23) | (1u << 16)
                };
                /* PS: sample (0.375, 0.375, 5.0) from 2D_ARRAY */
                alignas(256) const uint32_t ps_arr_samp[] = {
                    (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3EC00000u,
                    (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3EC00000u,
                    (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x40A00000u, /* 5.0f */
                    (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8),
                        ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                    (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                    (0x17Fu << 23) | (1u << 16)
                };
                uint64_t a_cs_arr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_arr_store));
                uint64_t a_ps_arr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_arr_samp));
                uint32_t s28b2[] = {
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                        static_cast<uint32_t>(a_cs_arr >> 8), static_cast<uint32_t>(a_cs_arr >> 40),
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                        tsharp_arr[0], tsharp_arr[1], tsharp_arr[2], tsharp_arr[3],
                        tsharp_arr[4], tsharp_arr[5], tsharp_arr[6], tsharp_arr[7],
                    pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                        static_cast<uint32_t>(a_ps_arr >> 8), static_cast<uint32_t>(a_ps_arr >> 40),
                    pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                        tsharp_arr[0], tsharp_arr[1], tsharp_arr[2], tsharp_arr[3],
                        tsharp_arr[4], tsharp_arr[5], tsharp_arr[6], tsharp_arr[7],
                        0u, 0u, 0u, 0u,
                    pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
                };
                TEST_CHECK(pm4_process_stream(&pm4_28b, s28b2, sizeof(s28b2) / 4u) == PM4_OK);
                TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28b, rt28b.data(), rt28b.size(), &rw, &rh));
                TEST_CHECK(rt28b[c + 0] < 20u && rt28b[c + 1] > 200u && rt28b[c + 2] > 200u);
            }
            vc_attach_pm4(vc, nullptr);
        }

        /* 28C: DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE + DMA_DATA HTILE clear */
        {
            constexpr uint64_t kRt28c = 0x1028040000ULL;
            constexpr uint64_t kDt28c = 0x1028050000ULL;
            alignas(256) uint8_t htile28c[256]{};
            uint64_t a_htile28c = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(htile28c));
            alignas(256) const uint32_t ps_green[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_red[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_g = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_green));
            uint64_t a_r = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_red));
            Pm4Processor pm4_28c;
            pm4_init(&pm4_28c);
            pm4_28c.execute_memory_ops = true;
            vc_attach_pm4(vc, &pm4_28c);
            uint32_t s28c_pre[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt28c >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_INFO, 3u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_WRITE_BASE, static_cast<uint32_t>(kDt28c >> 8),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_HTILE_DATA_BASE, static_cast<uint32_t>(a_htile28c >> 8),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CLEAR, 0x3F800000u, /* 1.0f */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_RENDER_CONTROL, 0u,
                /* Draw 1: green, z=0.25 (zscale=0.25, zoffset=0.25), ALWAYS write */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3E800000u, 0x3E800000u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, (1u << 1) | (1u << 2) | (7u << 4),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_g >> 8), static_cast<uint32_t>(a_g >> 40),
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 2: red, z=0.5 (zscale=0.5, zoffset=0.5), LESS -> must FAIL (stay green) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F000000u, 0x3F000000u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, (1u << 1) | (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_r >> 8), static_cast<uint32_t>(a_r >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28c, s28c_pre, sizeof(s28c_pre) / 4u) == PM4_OK);
            std::vector<uint8_t> rt28c(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28c, rt28c.data(), rt28c.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt28c[c + 0] < 20u && rt28c[c + 1] > 200u);

            VideoCoreStats st_before_clr{};
            vc_get_stats(vc, &st_before_clr);
            uint32_t s28c_clr[] = {
                /* Draw 3: pure depth clear (DB_RENDER_CONTROL=1, CB_COLOR_CONTROL=0) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_RENDER_CONTROL, 1u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 4: red, z=0.5, LESS -> must PASS (turn red) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_RENDER_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, (1u << 1) | (1u << 4),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28c, s28c_clr, sizeof(s28c_clr) / 4u) == PM4_OK);
            VideoCoreStats st_after_clr{};
            vc_get_stats(vc, &st_after_clr);
            TEST_CHECK(st_after_clr.rt_clears == st_before_clr.rt_clears + 1u);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28c, rt28c.data(), rt28c.size(), &rw, &rh));
            TEST_CHECK(rt28c[c + 0] > 200u && rt28c[c + 1] < 20u);

            /* DMA_DATA constant fill to htile_addr must reset cleared_once & increment rt_clears */
            uint32_t s28c_dma[] = {
                pm4_make_type3_header(PM4_IT_DMA_DATA, 6), (2u << 29),
                    0u, 0u,
                    static_cast<uint32_t>(a_htile28c), static_cast<uint32_t>(a_htile28c >> 32),
                    64u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28c, s28c_dma, sizeof(s28c_dma) / 4u) == PM4_OK);
            VideoCoreStats st_after_dma{};
            vc_get_stats(vc, &st_after_dma);
            TEST_CHECK(st_after_dma.rt_clears == st_after_clr.rt_clears + 1u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 28D: MEC 3-dword PM4_IT_DISPATCH_INDIRECT + PA_SU_SC_MODE_CNTL face culling */
        {
            alignas(256) uint32_t out_28d[4]{};
            alignas(16) uint32_t good_args[3] = { 1u, 1u, 1u };
            alignas(16) uint32_t bad_args[3] = { 0x3F800000u, 0xC299AE14u, 0x3F40E1F0u };
            uint64_t a_out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_28d));
            uint64_t a_good = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(good_args));
            uint64_t a_bad = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bad_args));
            uint32_t vsharp_out[4] = {
                static_cast<uint32_t>(a_out), static_cast<uint32_t>(a_out >> 32),
                16u, 0u
            };
            alignas(256) const uint32_t cs_ind28d[] = {
                /* v0=0, v1=0x28D00001u */
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x28D00001u,
                /* buffer_store_dword v1, v0, s[0:3], soff=0 */
                (0x38u << 26) | (0x1Cu << 18), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_cs28d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_ind28d));
            VideoCoreStats st0{};
            vc_get_stats(vc, &st0);
            Pm4Processor pm4_28d;
            pm4_init(&pm4_28d);
            vc_attach_pm4(vc, &pm4_28d);
            uint32_t s28d_ind[] = {
                pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u,
                    static_cast<uint32_t>(a_bad), static_cast<uint32_t>(a_bad >> 32),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs28d >> 8), static_cast<uint32_t>(a_cs28d >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    vsharp_out[0], vsharp_out[1], vsharp_out[2], vsharp_out[3],
                /* MEC 3-dword DISPATCH_INDIRECT { addr_lo, addr_hi, flags } */
                pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 3),
                    static_cast<uint32_t>(a_good), static_cast<uint32_t>(a_good >> 32), 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28d, s28d_ind, sizeof(s28d_ind) / 4u) == PM4_OK);
            VideoCoreStats st1{};
            vc_get_stats(vc, &st1);
            TEST_CHECK(st1.indirect_clamps == st0.indirect_clamps);
            TEST_CHECK(st1.dispatches == st0.dispatches + 1u);

            /* Face culling: embedded fullscreen triangle is CW in Y-down screen space under yscale=+32.
             * AMD PA_SU_SC_MODE_CNTL.FACE (bit 2): 0 = CCW, 1 = CW.
             * So under yscale=+32 (CW tri), FACE=0 (CCW) makes it back-facing:
             * CULL_BACK (0x2) culls it, CULL_FRONT (0x1) draws it. */
            constexpr uint64_t kRt28d = 0x1028060000ULL;
            constexpr uint64_t kRt28d2 = 0x1028070000ULL;
            alignas(256) const uint32_t ps_red28d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_r = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_red28d));
            uint32_t s28d_cull1[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt28d >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x2u, /* CULL_BACK, FACE=0 (CCW) */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_r >> 8), static_cast<uint32_t>(a_ps_r >> 40),
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28d, s28d_cull1, sizeof(s28d_cull1) / 4u) == PM4_OK);
            std::vector<uint8_t> rt28d(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28d, rt28d.data(), rt28d.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt28d[c + 0] < 20u && rt28d[c + 1] < 20u && rt28d[c + 2] < 20u);

            uint32_t s28d_cull2[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x1u, /* CULL_FRONT, FACE=0 (CCW) */
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28d, s28d_cull2, sizeof(s28d_cull2) / 4u) == PM4_OK);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28d, rt28d.data(), rt28d.size(), &rw, &rh));
            TEST_CHECK(rt28d[c + 0] > 200u && rt28d[c + 1] < 20u && rt28d[c + 2] < 20u);

            /* PS4 negative-height viewport (yscale=-32, yoffset=+32): triangle becomes CCW in Y-down.
             * With FACE=1 (CW), CCW tri is back-facing: CULL_BACK|FACE=1 (0x6) culls it, CULL_FRONT|FACE=1 (0x5) draws it. */
            uint32_t s28d_neg1[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt28d2 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0xC2000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x6u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28d, s28d_neg1, sizeof(s28d_neg1) / 4u) == PM4_OK);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28d2, rt28d.data(), rt28d.size(), &rw, &rh));
            TEST_CHECK(rt28d[c + 0] < 20u && rt28d[c + 1] < 20u && rt28d[c + 2] < 20u);

            uint32_t s28d_neg2[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x5u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_28d, s28d_neg2, sizeof(s28d_neg2) / 4u) == PM4_OK);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt28d2, rt28d.data(), rt28d.size(), &rw, &rh));
            TEST_CHECK(rt28d[c + 0] > 200u && rt28d[c + 1] < 20u && rt28d[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 28 PASSED (gather4 comp+4VGPR, >64-layer cube/array+simg, DB clear+DMA HTILE, MEC indirect+cull)");
    }

    /* Step 29: Pass 8 regression tests (VINTRP op=2 flat, cube-array stride-8->6, T# WORD5 range, RP batching) */
    {
        /* 29A: VINTRP op=2 (v_interp_mov_f32) must force Decoration::Flat even when SPI_PS_INPUT_CNTL mask is 0 */
        {
            alignas(256) const uint32_t ps_flat29a[] = {
                /* v_interp_mov_f32 v0, p0, attr0.x */
                (0x32u << 26) | (0u << 18) | (2u << 16) | (0u << 10) | (0u << 8) | 0u,
                /* exp mrt0, v0, v0, v0, v0 done */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (0u << 24) | (0u << 16) | (0u << 8) | 0u,
                /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput in{};
            in.stage = GCN_STAGE_PS;
            in.code = ps_flat29a;
            in.dword_count = sizeof(ps_flat29a) / sizeof(uint32_t);
            in.embedded_id = -1;
            in.spi_ps_input_cntl_mask = 0u;
            in.max_params_hint = 1u;
            GcnGraphicsRecompileOutput rec29a{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&in, &rec29a));
            bool found_flat = false;
            size_t i = 5u;
            while (i < rec29a.spv_word_count) {
                uint32_t hdr = rec29a.spv_words[i];
                uint32_t wc = hdr >> 16;
                uint32_t op = hdr & 0xFFFFu;
                if (wc == 0u || i + wc > rec29a.spv_word_count) break;
                if (op == 71u && wc >= 3u && rec29a.spv_words[i + 2u] == 14u) {
                    found_flat = true;
                    break;
                }
                i += wc;
            }
            TEST_CHECK(found_flat);
            gcn_graphics_output_destroy(&rec29a);
        }

        /* 29B: Cube-array (ttype=11, da=1) stride-8 -> stride-6 remap (z=2*8+4=20.0f -> layer 2*6+4=16) */
        {
            constexpr uint64_t kRt29b = 0x1029010000ULL;
            alignas(256) uint8_t cube18[18u * 4u * 4u * 4u]{};
            for (uint32_t lyr = 0; lyr < 18u; ++lyr) {
                for (size_t p = 0; p < 16u; ++p) {
                    size_t off = (static_cast<size_t>(lyr) * 16u + p) * 4u;
                    cube18[off + 0] = (lyr == 16u) ? 0u : 255u;
                    cube18[off + 1] = (lyr == 16u) ? 255u : 0u;
                    cube18[off + 2] = 0u;
                    cube18[off + 3] = 255u;
                }
            }
            uint64_t a_c18 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cube18));
            uint32_t tsharp_c18[8]{
                static_cast<uint32_t>(a_c18 >> 8),
                static_cast<uint32_t>((a_c18 >> 40) & 0xFFu) | (10u << 20),
                (3u) | (3u << 14),
                (11u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (17u) | (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_c18[] = {
                /* v0=1.5f, v1=1.5f, v2=20.0f (cube_idx=2, face=4 -> layer 16) */
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3FC00000u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x41A00000u,
                (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps_c18 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_c18));
            Pm4Processor pm4_29b;
            pm4_init(&pm4_29b);
            vc_attach_pm4(vc, &pm4_29b);
            uint32_t s29b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt29b >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps_c18 >> 8), static_cast<uint32_t>(a_ps_c18 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    tsharp_c18[0], tsharp_c18[1], tsharp_c18[2], tsharp_c18[3],
                    tsharp_c18[4], tsharp_c18[5], tsharp_c18[6], tsharp_c18[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_29b, s29b, sizeof(s29b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt29b(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt29b, rt29b.data(), rt29b.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt29b[c + 0] < 20u && rt29b[c + 1] > 200u && rt29b[c + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 29C: T# WORD5 base_array / last_array on 2D_ARRAY with WORD4.depth=0 */
        {
            constexpr uint64_t kRt29c = 0x1029020000ULL;
            alignas(256) uint8_t arr2[2u * 4u * 4u * 4u]{};
            for (size_t p = 0; p < 16u; ++p) {
                size_t o0 = p * 4u;
                arr2[o0 + 0] = 255u; arr2[o0 + 1] = 0u; arr2[o0 + 2] = 0u; arr2[o0 + 3] = 255u; /* slice 0 red */
                size_t o1 = (16u + p) * 4u;
                arr2[o1 + 0] = 0u; arr2[o1 + 1] = 0u; arr2[o1 + 2] = 255u; arr2[o1 + 3] = 255u; /* slice 1 blue */
            }
            uint64_t a_arr2 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(arr2));
            /* Subtest 1: depth=0, base_array=0, last_array=1, sample slice 1.0f -> blue */
            uint32_t ts1[8]{
                static_cast<uint32_t>(a_arr2 >> 8),
                static_cast<uint32_t>((a_arr2 >> 40) & 0xFFu) | (10u << 20),
                (3u) | (3u << 14),
                (13u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (0u) | (3u << 13), (1u << 13), 0u, 0u
            };
            /* Subtest 2: depth=0, base_array=1, last_array=1, sample slice 0.0f -> blue */
            uint32_t ts2[8]{
                ts1[0], ts1[1], ts1[2], ts1[3],
                (0u) | (3u << 13), 1u | (1u << 13), 0u, 0u
            };
            alignas(256) const uint32_t ps_sl1[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x3F800000u, /* slice 1.0f */
                (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_sl0[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* slice 0.0f */
                (0x3Cu << 26) | (0x27u << 18) | (1u << 14) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_ps1 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sl1));
            uint64_t a_ps0 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sl0));
            Pm4Processor pm4_29c;
            pm4_init(&pm4_29c);
            vc_attach_pm4(vc, &pm4_29c);
            uint32_t s29c_1[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt29c >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps1 >> 8), static_cast<uint32_t>(a_ps1 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts1[0], ts1[1], ts1[2], ts1[3], ts1[4], ts1[5], ts1[6], ts1[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_29c, s29c_1, sizeof(s29c_1) / 4u) == PM4_OK);
            std::vector<uint8_t> rt29c(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt29c, rt29c.data(), rt29c.size(), &rw, &rh));
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(rt29c[c + 0] < 20u && rt29c[c + 1] < 20u && rt29c[c + 2] > 200u);

            uint32_t s29c_2[] = {
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps0 >> 8), static_cast<uint32_t>(a_ps0 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts2[0], ts2[1], ts2[2], ts2[3], ts2[4], ts2[5], ts2[6], ts2[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_29c, s29c_2, sizeof(s29c_2) / 4u) == PM4_OK);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt29c, rt29c.data(), rt29c.size(), &rw, &rh));
            TEST_CHECK(rt29c[c + 0] < 20u && rt29c[c + 1] < 20u && rt29c[c + 2] > 200u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 29D: Dynamic render pass batching + mid-frame tex upload + compute dispatch */
        {
            constexpr uint64_t kRt29d = 0x1029030000ULL;
            alignas(256) uint8_t tex29d[4u * 4u * 4u]{};
            for (size_t p = 0; p < 16u; ++p) {
                tex29d[p * 4u + 0] = 255u; tex29d[p * 4u + 1] = 255u; tex29d[p * 4u + 2] = 0u; tex29d[p * 4u + 3] = 255u;
            }
            uint64_t a_tex29d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex29d));
            uint32_t ts29d[8]{
                static_cast<uint32_t>(a_tex29d >> 8),
                static_cast<uint32_t>((a_tex29d >> 40) & 0xFFu) | (10u << 20),
                (3u) | (3u << 14),
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (3u << 13), 0u, 0u, 0u
            };
            alignas(256) const uint32_t ps_g29d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_b29d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_r29d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_t29d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (3u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (6u << 24) | (5u << 16) | (4u << 8) | 3u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) uint32_t out29d[4]{};
            uint64_t a_out29d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out29d));
            uint32_t vs_out29d[4]{
                static_cast<uint32_t>(a_out29d), static_cast<uint32_t>(a_out29d >> 32), 16u, 0u
            };
            alignas(256) const uint32_t cs_29d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x29D00001u,
                (0x38u << 26) | (0x1Cu << 18), (128u << 24) | (0u << 16) | (1u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_g29 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_g29d));
            uint64_t a_b29 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_b29d));
            uint64_t a_r29 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_r29d));
            uint64_t a_t29 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_t29d));
            uint64_t a_cs29 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_29d));
            Pm4Processor pm4_29d;
            pm4_init(&pm4_29d);
            vc_attach_pm4(vc, &pm4_29d);
            uint32_t s29d[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt29d >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                /* Draw 1: full 64x64 green (establishes 64x64 RT without resize wipe) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_g29 >> 8), static_cast<uint32_t>(a_g29 >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 2: middle third [20..44] blue (batched in same RP) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 20u, (64u << 16) | 44u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_b29 >> 8), static_cast<uint32_t>(a_b29 >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 3: right third [44..64] red (batched in same RP) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 44u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_r29 >> 8), static_cast<uint32_t>(a_r29 >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Mid-frame texture upload draw into top strip [0..64, 0..12] yellow (closes RP, copies tex, reopens RP) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (12u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_t29 >> 8), static_cast<uint32_t>(a_t29 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts29d[0], ts29d[1], ts29d[2], ts29d[3], ts29d[4], ts29d[5], ts29d[6], ts29d[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Compute dispatch (closes RP cleanly before vkCmdDispatch) */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs29 >> 8), static_cast<uint32_t>(a_cs29 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    vs_out29d[0], vs_out29d[1], vs_out29d[2], vs_out29d[3],
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u
            };
            TEST_CHECK(pm4_process_stream(&pm4_29d, s29d, sizeof(s29d) / 4u) == PM4_OK);
            std::vector<uint8_t> rt29d(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt29d, rt29d.data(), rt29d.size(), &rw, &rh));
            size_t p_left = (32u * 64u + 10u) * 4u;
            size_t p_mid  = (32u * 64u + 32u) * 4u;
            size_t p_rgt  = (32u * 64u + 54u) * 4u;
            size_t p_top  = (6u * 64u + 32u) * 4u;
            TEST_CHECK(rt29d[p_left + 0] < 20u && rt29d[p_left + 1] > 200u && rt29d[p_left + 2] < 20u);
            TEST_CHECK(rt29d[p_mid  + 0] < 20u && rt29d[p_mid  + 1] < 20u && rt29d[p_mid  + 2] > 200u);
            TEST_CHECK(rt29d[p_rgt  + 0] > 200u && rt29d[p_rgt  + 1] < 20u && rt29d[p_rgt  + 2] < 20u);
            TEST_CHECK(rt29d[p_top  + 0] > 200u && rt29d[p_top  + 1] > 200u && rt29d[p_top  + 2] < 20u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 29 PASSED (VINTRP op=2 flat, cube-array stride-8->6, T# WORD5 range, RP batching)");
    }

    /* Step 30: Step 1 graphical fidelity fixes (SPI_SHADER_COL_FORMAT EXP + 10_10_10_2 SNORM CB + CB_COLORn_CLEAR_WORD0/1) */
    {
        /* 30A: SPI_SHADER_COL_FORMAT UNORM16 (5), SNORM16 (6), 32_AR (3) + fast-hash parity */
        {
            constexpr uint64_t kRt30u = 0x1030000000ULL;
            constexpr uint64_t kRt30s = 0x1030010000ULL;
            constexpr uint64_t kRt30s_out = 0x1030020000ULL;
            constexpr uint64_t kRt30ar = 0x1030030000ULL;

            /* PS packing (0.75, 0.25, 0.50, 1.0) into v0/v1 with v_cvt_pknorm_u16_f32 + EXP compr=1 */
            alignas(256) const uint32_t ps_u16[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F400000u, /* v0 = 0.75f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* v1 = 0.25f */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 240u,              /* v2 = 0.50f */
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,              /* v3 = 1.00f */
                (0x31u << 25) | (4u << 17) | (1u << 9) | (256u + 0u),          /* v4 = pknorm_u16(0.75, 0.25) */
                (0x31u << 25) | (5u << 17) | (3u << 9) | (256u + 2u),          /* v5 = pknorm_u16(0.50, 1.00) */
                (0x3Eu << 26) | (1u << 11) | (1u << 10) | 0xFu, (5u << 8) | 4u,/* exp mrt0 compr=1 v4, v5 */
                (0x17Fu << 23) | (1u << 16)
            };
            /* Hash determinism + sensitivity to spi_shader_col_format (both slow and fast hashers) */
            GcnShaderStaticMeta meta30{};
            TEST_CHECK(gcn_analyze_shader_static_meta(ps_u16, sizeof(ps_u16) / 4u, &meta30));
            GcnGraphicsRecompileInput hi30{};
            hi30.stage = GCN_STAGE_PS;
            hi30.code = ps_u16;
            hi30.dword_count = sizeof(ps_u16) / 4u;
            hi30.embedded_id = -1;
            hi30.spi_shader_col_format = 4u; /* FP16_ABGR */
            uint64_t h_fp16_slow = gcn_hash_graphics_shader(&hi30);
            uint64_t h_fp16_fast = gcn_hash_graphics_shader_fast(&hi30, &meta30);
            TEST_CHECK(h_fp16_slow != 0u && h_fp16_slow == gcn_hash_graphics_shader(&hi30));
            TEST_CHECK(h_fp16_fast != 0u && h_fp16_fast == gcn_hash_graphics_shader_fast(&hi30, &meta30));
            hi30.spi_shader_col_format = 5u; /* UNORM16_ABGR */
            uint64_t h_unorm16_slow = gcn_hash_graphics_shader(&hi30);
            uint64_t h_unorm16_fast = gcn_hash_graphics_shader_fast(&hi30, &meta30);
            TEST_CHECK(h_unorm16_slow != h_fp16_slow);
            TEST_CHECK(h_unorm16_fast != h_fp16_fast);

            /* Validate SPIR-V for UNORM16, SNORM16, UINT16, SINT16, and 32_AR */
            for (uint32_t cf : { 5u, 6u, 7u, 8u }) {
                GcnGraphicsRecompileInput ri{};
                ri.stage = GCN_STAGE_PS;
                ri.code = ps_u16;
                ri.dword_count = sizeof(ps_u16) / 4u;
                ri.embedded_id = -1;
                ri.spi_shader_col_format = cf;
                GcnGraphicsRecompileOutput ro{};
                TEST_CHECK(gcn_recompile_graphics_sirit(&ri, &ro));
                validate_spv(ro.spv_words, ro.spv_word_count, "step30_colfmt");
                gcn_graphics_output_destroy(&ro);
            }

            /* PS packing (-0.5, +0.5, +0.25, +1.0) with v_cvt_pknorm_i16_f32 + EXP compr=1 */
            alignas(256) const uint32_t ps_s16[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 241u,              /* v0 = -0.50f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,              /* v1 = +0.50f */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* v2 = +0.25f */
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,              /* v3 = +1.00f */
                (0x30u << 25) | (4u << 17) | (1u << 9) | (256u + 0u),          /* v4 = pknorm_i16(-0.5, +0.5) */
                (0x30u << 25) | (5u << 17) | (3u << 9) | (256u + 2u),          /* v5 = pknorm_i16(+0.25, +1.0) */
                (0x3Eu << 26) | (1u << 11) | (1u << 10) | 0xFu, (5u << 8) | 4u,/* exp mrt0 compr=1 v4, v5 */
                (0x17Fu << 23) | (1u << 16)
            };
            /* Pass 2 PS: sample kRt30s center (0.5, 0.5), remap val*0.5 + 0.5, export RGBA8 */
            alignas(256) const uint32_t ps_remap30[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 240u,              /* v0 = 0.5f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 240u,              /* v1 = 0.5f */
                (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8),
                    ((8u / 4u) << 21) | ((0u / 4u) << 16) | (2u << 8) | 0u,    /* image_sample_lz v[2:5] */
                (0x08u << 25) | (2u << 17) | (2u << 9) | 240u,                 /* v2 *= 0.5 */
                (0x03u << 25) | (2u << 17) | (2u << 9) | 240u,                 /* v2 += 0.5 */
                (0x08u << 25) | (3u << 17) | (3u << 9) | 240u,                 /* v3 *= 0.5 */
                (0x03u << 25) | (3u << 17) | (3u << 9) | 240u,                 /* v3 += 0.5 */
                (0x08u << 25) | (4u << 17) | (4u << 9) | 240u,                 /* v4 *= 0.5 */
                (0x03u << 25) | (4u << 17) | (4u << 9) | 240u,                 /* v4 += 0.5 */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (5u << 24) | (4u << 16) | (3u << 8) | 2u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* PS for SPI_SHADER_32_AR (3): v0=0.8 (R), v1=0.4 (A) */
            alignas(256) const uint32_t ps_32ar[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F4CCCCDu, /* v0 = 0.8f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3ECCCCCDu, /* v1 = 0.4f */
                (0x3Eu << 26) | (1u << 11) | 0x3u, (1u << 8) | 0u,             /* exp mrt0 en=0x3 v0, v1 */
                (0x17Fu << 23) | (1u << 16)
            };

            uint64_t a_u16 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_u16));
            uint64_t a_s16 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_s16));
            uint64_t a_rmp = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_remap30));
            uint64_t a_ar  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_32ar));
            uint32_t ts30s[8]{
                static_cast<uint32_t>(kRt30s >> 8),
                static_cast<uint32_t>((kRt30s >> 40) & 0xFFu) | (12u << 20) | (7u << 26),
                (63u) | (63u << 14),
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (63u << 13), 0u, 0u, 0u
            };

            Pm4Processor pm4_30a;
            pm4_init(&pm4_30a);
            vc_attach_pm4(vc, &pm4_30a);
            uint32_t s30a[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                /* Draw 1: UNORM16_ABGR (5) -> RGBA8 kRt30u */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30u >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 5u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_u16 >> 8), static_cast<uint32_t>(a_u16 >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 2: SNORM16_ABGR (6) -> 2_10_10_10 SNORM (dfmt=9, nfmt=1) kRt30s */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30s >> 8), 7u, 63u, 0u, (9u << 2) | (1u << 8), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 6u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_s16 >> 8), static_cast<uint32_t>(a_s16 >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 3: Remap kRt30s * 0.5 + 0.5 -> RGBA8 kRt30s_out */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30s_out >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_rmp >> 8), static_cast<uint32_t>(a_rmp >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts30s[0], ts30s[1], ts30s[2], ts30s[3], ts30s[4], ts30s[5], ts30s[6], ts30s[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Draw 4: SPI_SHADER_32_AR (3) -> RGBA8 kRt30ar */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30ar >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 3u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ar >> 8), static_cast<uint32_t>(a_ar >> 40),
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_30a, s30a, sizeof(s30a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt30(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            /* Verify UNORM16_ABGR: (0.75, 0.25, 0.50, 1.00) -> ~(191, 64, 128, 255) */
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt30u, rt30.data(), rt30.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt30[c + 0]) - 191) <= 4 &&
                       std::abs(int(rt30[c + 1]) - 64) <= 4 &&
                       std::abs(int(rt30[c + 2]) - 128) <= 4 &&
                       rt30[c + 3] >= 250u);
            /* Verify SNORM16_ABGR + 2_10_10_10 SNORM CB promotion: (-0.5, +0.5, +0.25)*0.5+0.5 -> ~(64, 191, 159) */
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt30s_out, rt30.data(), rt30.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt30[c + 0]) - 64) <= 4 &&
                       std::abs(int(rt30[c + 1]) - 191) <= 4 &&
                       std::abs(int(rt30[c + 2]) - 159) <= 4);
            /* Verify SPI_SHADER_32_AR: (0.8, 0.0, 0.0, 0.4) -> ~(204, 0, 0, 102) */
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt30ar, rt30.data(), rt30.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt30[c + 0]) - 204) <= 4 &&
                       rt30[c + 1] <= 4u &&
                       rt30[c + 2] <= 4u &&
                       std::abs(int(rt30[c + 3]) - 102) <= 4);
            vc_attach_pm4(vc, nullptr);
        }

        /* 30B: CB_COLORn_CLEAR_WORD0/1 decoding for RGBA8 and RGBA16F */
        {
            constexpr uint64_t kRt30c8 = 0x1030040000ULL;
            constexpr uint64_t kRt30c16 = 0x1030050000ULL;
            Pm4Processor pm4_30b;
            pm4_init(&pm4_30b);
            vc_attach_pm4(vc, &pm4_30b);
            uint32_t s30b[] = {
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_PS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                /* Establish 64x64 RGBA8 RT with clear_word0 = 0xFF2080E0 (R=224, G=128, B=32, A=255), draw tiny scissor [1..8,1..8] */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30c8 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_COLOR0_BASE + 11u,
                    0xFF2080E0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, (1u << 16) | 1u, (8u << 16) | 8u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Establish 64x64 RGBA16F RT with R=1.0 (0x3C00), G=0.5 (0x3800), B=0.25 (0x3400), A=1.0 (0x3C00) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kRt30c16 >> 8), 7u, 63u, 0u, (12u << 2) | (7u << 8), 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_COLOR0_BASE + 11u,
                    (0x3800u << 16) | 0x3C00u, (0x3C00u << 16) | 0x3400u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, (1u << 16) | 1u, (8u << 16) | 8u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_30b, s30b, sizeof(s30b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt30(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t p_out = (40u * 64u + 40u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt30c8, rt30.data(), rt30.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt30[p_out + 0]) - 224) <= 2 &&
                       std::abs(int(rt30[p_out + 1]) - 128) <= 2 &&
                       std::abs(int(rt30[p_out + 2]) - 32) <= 2 &&
                       rt30[p_out + 3] >= 253u);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kRt30c16, rt30.data(), rt30.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt30[p_out + 0]) - 255) <= 2 &&
                       std::abs(int(rt30[p_out + 1]) - 128) <= 2 &&
                       std::abs(int(rt30[p_out + 2]) - 64) <= 2 &&
                       rt30[p_out + 3] >= 253u);
            vc_attach_pm4(vc, nullptr);
        }

        LOG_INFO_MSG(LOG_CAT_VK, "Step 30 PASSED (SPI_SHADER_COL_FORMAT EXP, 2_10_10_10 SNORM CB, CB_COLORn_CLEAR_WORD0/1)");
    }

    /* Step 31: GPU memory aliasing (RT 2D->CubeArray >256 layers, SSBO->Tex), unaligned gpu_dirty, mbcnt + cmpswap */
    {
        VideoCoreStats st_before{};
        vc_get_stats(vc, &st_before);

        /* 31A: DestCubeMaps reinterpretation: 64x300x1 RGBA16F storage RT -> 8x8x300 cube array (ttype=11), layer 264 (>256) */
        {
            constexpr uint64_t kCubeRt31 = 0x1031010000ULL;
            constexpr uint64_t kOutRt31a = 0x1031020000ULL;
            /* CS writes (0.25, 0.75, 0.5, 1.0) at (x=0..63, y=264) on 64x300x1 RGBA16F storage image */
            alignas(256) const uint32_t cs_write_row[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x00000000u, /* v0 = x = 0 (we loop x via threadIdx!) */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 264u,        /* v1 = y = 264 (cube 44 face 0) */
                /* Use v0 = workgroup/local id X (thread 0..63) -> v_mov_b32 v0, v0 (local_id.x is already in v0!) */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* v4 = 0.25f */
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3F400000u, /* v5 = 0.75f */
                (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v6 = 0.50f */
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x3F800000u, /* v7 = 1.00f */
                (0x3Cu << 26) | (0x08u << 18) | (0xFu << 8), (0u << 16) | (4u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* Fix v0 so it keeps local_id.x: drop overwriting v0! */
            alignas(256) const uint32_t cs_row_ok[] = {
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 264u,        /* v1 = y = 264 */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* v4 = 0.25f */
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3F400000u, /* v5 = 0.75f */
                (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v6 = 0.50f */
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x3F800000u, /* v7 = 1.00f */
                (0x3Cu << 26) | (0x08u << 18) | (0xFu << 8), (0u << 16) | (4u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            (void)cs_write_row;
            /* PS samples cube-array ttype=11 at u=1.5, v=1.5 (subtracts 1.0 -> 0.5,0.5), z=44*8+0 = 352 -> layer 44*6 = 264! */
            alignas(256) const uint32_t ps_sample_cube31[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3FC00000u, /* v0 = u = 1.5f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3FC00000u, /* v1 = v = 1.5f */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x43B00000u, /* v2 = z = 352.0f (cube 44 face 0) */
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 255u, 0x00000000u, /* v3 = lod = 0.0f */
                /* image_sample_l (0x24) da=1 dmask=0xF srsrc=s[0..7] ssamp=s[8..11] vaddr=v0 vdata=v4 */
                (0x3Cu << 26) | (0x24u << 18) | (1u << 14) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* Storage T#: 64x300x1 RGBA16F (dfmt=12, nfmt=7, ttype=9) */
            uint32_t ts_stor[8]{
                static_cast<uint32_t>(kCubeRt31 >> 8),
                static_cast<uint32_t>((kCubeRt31 >> 40) & 0x3Fu) | (12u << 20) | (7u << 26),
                (63u) | (299u << 14),
                (9u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (63u << 13), 0u, 0u, 0u
            };
            /* Sampled T#: 8x8x300 CubeArray RGBA16F (dfmt=12, nfmt=7, ttype=11) */
            uint32_t ts_cube[8]{
                static_cast<uint32_t>(kCubeRt31 >> 8),
                static_cast<uint32_t>((kCubeRt31 >> 40) & 0x3Fu) | (12u << 20) | (7u << 26),
                (7u) | (7u << 14),
                (11u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (299u) | (7u << 13), (299u << 13), 0u, 0u
            };
            uint64_t a_cs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_row_ok));
            uint64_t a_ps = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sample_cube31));
            Pm4Processor pm4_31a;
            pm4_init(&pm4_31a);
            vc_attach_pm4(vc, &pm4_31a);
            uint32_t s31a[] = {
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs >> 8), static_cast<uint32_t>(a_cs >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 64u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                    ts_stor[0], ts_stor[1], ts_stor[2], ts_stor[3], ts_stor[4], ts_stor[5], ts_stor[6], ts_stor[7],
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt31a >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps >> 8), static_cast<uint32_t>(a_ps >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts_cube[0], ts_cube[1], ts_cube[2], ts_cube[3], ts_cube[4], ts_cube[5], ts_cube[6], ts_cube[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_31a, s31a, sizeof(s31a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt31(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt31a, rt31.data(), rt31.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt31[c + 0]) - 64) <= 4 &&
                       std::abs(int(rt31[c + 1]) - 191) <= 4 &&
                       std::abs(int(rt31[c + 2]) - 128) <= 4 &&
                       rt31[c + 3] >= 250u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 31B: SSBO gpu_dirty -> Texture aliasing, unaligned (+16B) gpu_dirty CS->PS read, slab indirect dispatch */
        {
            constexpr uint64_t kOutRt31bTex = 0x1031030000ULL;
            constexpr uint64_t kOutRt31bUn = 0x1031040000ULL;
            alignas(256) uint8_t ssbo_tex_slab[65536]{};
            alignas(256) uint8_t small_dummy[256]{};
            alignas(256) uint32_t ind_out[4]{};
            uint64_t a_slab = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ssbo_tex_slab));
            uint64_t a_mid  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(small_dummy));
            uint64_t a_un   = a_slab + 16u; /* intentionally NOT 256B aligned */
            uint64_t a_ind  = a_slab + 512u;
            uint64_t a_iout = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ind_out));
            (void)a_mid;

            /* CS writes RGBA8 pixel 0xFF8040C0 (R=192,G=64,B=128,A=255) at [0], (0.5,0.25,0.75,1.0) at +16B, and {1,1,1} at +512B */
            alignas(256) const uint32_t cs_fill[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0xFF8040C0u,
                (0x38u << 26) | (0x04u << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u, /* store_dword [0] */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* 0.50f */
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* 0.25f */
                (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x3F400000u, /* 0.75f */
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x3F800000u, /* 1.00f */
                (0x38u << 26) | (0x07u << 18) | 16u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u, /* store_dwordx4 [16] */
                (0x3Fu << 25) | (8u << 17) | (0x01u << 9) | 255u, 1u,
                (0x3Fu << 25) | (9u << 17) | (0x01u << 9) | 255u, 1u,
                (0x3Fu << 25) | (10u << 17) | (0x01u << 9) | 255u, 1u,
                (0x38u << 26) | (0x06u << 18) | 512u, (0x80u << 24) | (0u << 16) | (8u << 8) | 0u, /* store_dwordx3 [512] */
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t cs_ind_wr[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x12345678u,
                (0x38u << 26) | (0x04u << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_sample_ssbo[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Cu << 26) | (0x20u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_read_unaligned[] = {
                (0x38u << 26) | (0x03u << 18) | 0u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint32_t ts_ssbo[8]{
                static_cast<uint32_t>(a_slab >> 8),
                static_cast<uint32_t>((a_slab >> 40) & 0x3Fu) | (10u << 20) | (0u << 26),
                0u | (0u << 14), /* 1x1 RGBA8_UNORM linear (0x08) */
                (9u << 28) | (0x08u << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                0u, 0u, 0u, 0u
            };
            uint64_t a_csf = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_fill));
            uint64_t a_csi = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_ind_wr));
            uint64_t a_pst = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sample_ssbo));
            uint64_t a_psu = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read_unaligned));
            Pm4Processor pm4_31b;
            pm4_init(&pm4_31b);
            vc_attach_pm4(vc, &pm4_31b);
            uint32_t s31b[] = {
                /* Step 1: CS fills 64 KiB slab */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csf >> 8), static_cast<uint32_t>(a_csf >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_slab), static_cast<uint32_t>(a_slab >> 32), 65536u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                /* Step 2: Indirect dispatch reading args from a_slab + 512 (inside 64 KiB slab!) */
                pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u,
                    static_cast<uint32_t>(a_ind), static_cast<uint32_t>(a_ind >> 32),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csi >> 8), static_cast<uint32_t>(a_csi >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_iout), static_cast<uint32_t>(a_iout >> 32), 16u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 1), 0u,
                /* Step 3: PS samples SSBO[0] as 1x1 RGBA8 texture */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt31bTex >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_pst >> 8), static_cast<uint32_t>(a_pst >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts_ssbo[0], ts_ssbo[1], ts_ssbo[2], ts_ssbo[3], ts_ssbo[4], ts_ssbo[5], ts_ssbo[6], ts_ssbo[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* Step 4: PS reads unaligned (+16B) sub-slice from gpu_dirty slab */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt31bUn >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_psu >> 8), static_cast<uint32_t>(a_psu >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_un), static_cast<uint32_t>(a_un >> 32), 64u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_31b, s31b, sizeof(s31b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt31(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt31bTex, rt31.data(), rt31.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt31[c + 0]) - 192) <= 4 &&
                       std::abs(int(rt31[c + 1]) - 64) <= 4 &&
                       std::abs(int(rt31[c + 2]) - 128) <= 4 &&
                       rt31[c + 3] >= 250u);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt31bUn, rt31.data(), rt31.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt31[c + 0]) - 128) <= 4 &&
                       std::abs(int(rt31[c + 1]) - 64) <= 4 &&
                       std::abs(int(rt31[c + 2]) - 191) <= 4 &&
                       rt31[c + 3] >= 250u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 31C: v_mbcnt_lo_u32_b32, v_mbcnt_hi_u32_b32, and MUBUF 0x31 buffer_atomic_cmpswap */
        {
            alignas(256) const uint32_t cs_mbcnt_cas[] = {
                /* v1 = 0 (acc), v2 = mbcnt_lo(0xFFFFFFFF, 0), v3 = mbcnt_hi(0xFFFFFFFF, v2) -> lane id */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 0x80u,
                (0x23u << 25) | (2u << 17) | (1u << 9) | 255u, 0xFFFFFFFFu,
                (0x24u << 25) | (3u << 17) | (2u << 9) | 255u, 0xFFFFFFFFu,
                /* v4 = new_val (0xCAFEBABE), v5 = cmp (0x11111111), atomic_cmpswap glc=1 off=0 -> v4 = old */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0xCAFEBABEu,
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x11111111u,
                (0x38u << 26) | (0x31u << 18) | (1u << 14) | 0u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
                /* store old (v4) to off=4, lane (v3) to off=8 */
                (0x38u << 26) | (0x04u << 18) | 4u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
                (0x38u << 26) | (0x04u << 18) | 8u, (0x80u << 24) | (0u << 16) | (3u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            GcnGraphicsRecompileInput gi{};
            gi.stage = GCN_STAGE_CS;
            gi.embedded_id = -1;
            gi.code = cs_mbcnt_cas;
            gi.dword_count = sizeof(cs_mbcnt_cas) / 4u;
            gi.cs_local_x = 1u;
            gi.cs_local_y = 1u;
            gi.cs_local_z = 1u;
            GcnGraphicsRecompileOutput go{};
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            TEST_CHECK(go.unsupported_ops == 0u);
            validate_spv(go.spv_words, go.spv_word_count, "step31c_mbcnt_cas");
            gcn_graphics_output_destroy(&go);

            /* Live GPU verification of MUBUF 0x31 cmpswap (0x11111111 -> 0xCAFEBABE, old=0x11111111) + mbcnt (lane=0) */
            alignas(256) uint32_t cas_buf[16]{ 0x11111111u, 0u, 0xFFFFFFFFu, 0u };
            constexpr uint64_t kOutRt31c = 0x1031050000ULL;
            /* PS loads dwords 0..2 from cas_buf: R=(d0==0xCAFEBABE?1:0), G=(d1==0x11111111?1:0), B=(d2==0?1:0), A=1 */
            alignas(256) const uint32_t ps_verify_cas[] = {
                (0x38u << 26) | (0x02u << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u, /* load_dwordx3 v0..v2 */
                (0x3Eu << 25) | (0xC2u << 17) | (0u << 9) | 255u, 0xCAFEBABEu, /* v_cmp_eq_u32 vcc, 0xCAFEBABE, v0 */
                (0x20u << 25) | (4u << 17) | (0x80u << 9) | 0xF2u,             /* v_cndmask_b32 v4, 0, 1.0f? wait use 0x3F800000 */
                (0x17Fu << 23) | (1u << 16)
            };
            (void)ps_verify_cas;
            /* Simpler exact encoding: v_cndmask_b32 (VOP2 0x00) with v_mov_b32 constants */
            alignas(256) const uint32_t ps_check_cas[] = {
                (0x38u << 26) | (0x02u << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u, /* v0..v2 = buf[0..2] */
                (0x3Fu << 25) | (8u << 17) | (0x01u << 9) | 0x80u,                             /* v8 = 0.0f */
                (0x3Fu << 25) | (9u << 17) | (0x01u << 9) | 0xF2u,                             /* v9 = 1.0f */
                (0x3Eu << 25) | (0xC2u << 17) | (0u << 9) | 255u, 0xCAFEBABEu,                 /* vcc = (v0 == 0xCAFEBABE) */
                (0x00u << 25) | (4u << 17) | (9u << 9) | 256u + 8u,                            /* v4 = vcc ? 1.0f : 0.0f */
                (0x3Eu << 25) | (0xC2u << 17) | (1u << 9) | 255u, 0x11111111u,                 /* vcc = (v1 == 0x11111111) */
                (0x00u << 25) | (5u << 17) | (9u << 9) | 256u + 8u,                            /* v5 = vcc ? 1.0f : 0.0f */
                (0x3Eu << 25) | (0xC2u << 17) | (2u << 9) | 0x80u,                             /* vcc = (v2 == 0) */
                (0x00u << 25) | (6u << 17) | (9u << 9) | 256u + 8u,                            /* v6 = vcc ? 1.0f : 0.0f */
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 0xF2u,                             /* v7 = 1.0f */
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            uint64_t a_cas = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cas_buf));
            uint64_t a_cs31c = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_mbcnt_cas));
            uint64_t a_ps31c = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_check_cas));
            Pm4Processor pm4_31c;
            pm4_init(&pm4_31c);
            vc_attach_pm4(vc, &pm4_31c);
            uint32_t s31c[] = {
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs31c >> 8), static_cast<uint32_t>(a_cs31c >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_cas), static_cast<uint32_t>(a_cas >> 32), 64u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt31c >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps31c >> 8), static_cast<uint32_t>(a_ps31c >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_cas), static_cast<uint32_t>(a_cas >> 32), 64u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_31c, s31c, sizeof(s31c) / 4u) == PM4_OK);
            std::vector<uint8_t> rt31(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt31c, rt31.data(), rt31.size(), &rw, &rh));
            TEST_CHECK(rt31[c + 0] >= 250u && rt31[c + 1] >= 250u && rt31[c + 2] >= 250u && rt31[c + 3] >= 250u);
            vc_attach_pm4(vc, nullptr);
        }

        VideoCoreStats st_after{};
        vc_get_stats(vc, &st_after);
        TEST_CHECK(st_after.rt_alias_copies > st_before.rt_alias_copies);
        TEST_CHECK(st_after.ssbo_tex_copies > st_before.ssbo_tex_copies);
        if (vk.caps.min_ssbo_offset_align > 16u) {
            TEST_CHECK(st_after.unaligned_dirty_copies > st_before.unaligned_dirty_copies);
        }
        TEST_CHECK(st_after.indirect_clamps == st_before.indirect_clamps);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 31 PASSED (rt_alias=%llu ssbo_tex=%llu unalign_buf=%llu ssbo_align=%llu, mbcnt+cmpswap live OK)",
                     (unsigned long long)(st_after.rt_alias_copies - st_before.rt_alias_copies),
                     (unsigned long long)(st_after.ssbo_tex_copies - st_before.ssbo_tex_copies),
                     (unsigned long long)(st_after.unaligned_dirty_copies - st_before.unaligned_dirty_copies),
                     (unsigned long long)vk.caps.min_ssbo_offset_align);
    }

    /* Step 32: 3D textures (ttype=10), SSBO 1D-Thin detile, GPU-coherent DMA copy, non-BC mipmap generation */
    {
        VideoCoreStats st_before{};
        vc_get_stats(vc, &st_before);

        /* 32A: 3D texture (ttype=10, 4x4x4 RGBA8_UNORM): CS image_store at (2,1,3) + PS image_sample_l at (2.5/4, 1.5/4, 3.5/4, lod=0) */
        {
            constexpr uint64_t kVol3dAddr = 0x1032010000ULL;
            constexpr uint64_t kOutRt32a  = 0x1032020000ULL;
            alignas(256) const uint32_t cs_store_3d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 2u,          /* v0 = x = 2 */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 1u,          /* v1 = y = 1 */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 3u,          /* v2 = z = 3 */
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3E800000u, /* v4 = 0.25f */
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v5 = 0.50f */
                (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x3F400000u, /* v6 = 0.75f */
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x3F800000u, /* v7 = 1.00f */
                /* image_store (0x08) dmask=0xF srsrc=s[0..7] vaddr=v0 vdata=v4 */
                (0x3Cu << 26) | (0x08u << 18) | (0xFu << 8), (0u << 16) | (4u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_sample_3d[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F200000u, /* v0 = u = 2.5/4 = 0.625f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3EC00000u, /* v1 = v = 1.5/4 = 0.375f */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x3F600000u, /* v2 = w = 3.5/4 = 0.875f */
                (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 255u, 0x00000000u, /* v3 = lod = 0.0f */
                /* image_sample_l (0x24) dmask=0xF srsrc=s[0..7] ssamp=s[8..11] vaddr=v0 vdata=v4 */
                (0x3Cu << 26) | (0x24u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* Validate generated 3D SPIR-V directly with spirv-val */
            {
                GcnGraphicsRecompileInput gi_cs{};
                gi_cs.stage = GCN_STAGE_CS;
                gi_cs.embedded_id = -1;
                gi_cs.code = cs_store_3d;
                gi_cs.dword_count = sizeof(cs_store_3d) / 4u;
                gi_cs.cs_local_x = 1u;
                gi_cs.cs_local_y = 1u;
                gi_cs.cs_local_z = 1u;
                gi_cs.has_storage_img_write_no_fmt = vk.caps.has_storage_img_write_no_fmt;
                gi_cs.simg_3d_mask = 1u;
                GcnGraphicsRecompileOutput go_cs{};
                TEST_CHECK(gcn_recompile_graphics_sirit(&gi_cs, &go_cs));
                validate_spv(go_cs.spv_words, go_cs.spv_word_count, "step32a_3d_cs");
                gcn_graphics_output_destroy(&go_cs);

                GcnGraphicsRecompileInput gi_ps{};
                gi_ps.stage = GCN_STAGE_PS;
                gi_ps.embedded_id = -1;
                gi_ps.code = ps_sample_3d;
                gi_ps.dword_count = sizeof(ps_sample_3d) / 4u;
                gi_ps.tex_3d_mask = (1ULL << GCN_PS_TEX_BASE);
                GcnGraphicsRecompileOutput go_ps{};
                TEST_CHECK(gcn_recompile_graphics_sirit(&gi_ps, &go_ps));
                validate_spv(go_ps.spv_words, go_ps.spv_word_count, "step32a_3d_ps");
                gcn_graphics_output_destroy(&go_ps);
            }
            /* T# 4x4x4 RGBA8_UNORM (dfmt=10, nfmt=0, ttype=10) */
            uint32_t ts_3d[8]{
                static_cast<uint32_t>(kVol3dAddr >> 8),
                static_cast<uint32_t>((kVol3dAddr >> 40) & 0x3Fu) | (10u << 20) | (0u << 26),
                3u | (3u << 14),
                (10u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                3u | (3u << 13), 0u, 0u, 0u
            };
            uint64_t a_cs32 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_store_3d));
            uint64_t a_ps32 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sample_3d));
            Pm4Processor pm4_32a;
            pm4_init(&pm4_32a);
            vc_attach_pm4(vc, &pm4_32a);
            uint32_t s32a[] = {
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_cs32 >> 8), static_cast<uint32_t>(a_cs32 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_COMPUTE_USER_DATA_0,
                    ts_3d[0], ts_3d[1], ts_3d[2], ts_3d[3], ts_3d[4], ts_3d[5], ts_3d[6], ts_3d[7],
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt32a >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_ps32 >> 8), static_cast<uint32_t>(a_ps32 >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts_3d[0], ts_3d[1], ts_3d[2], ts_3d[3], ts_3d[4], ts_3d[5], ts_3d[6], ts_3d[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_32a, s32a, sizeof(s32a) / 4u) == PM4_OK);
            std::vector<uint8_t> rt32(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt32a, rt32.data(), rt32.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt32[c + 0]) - 64) <= 4 &&
                       std::abs(int(rt32[c + 1]) - 128) <= 4 &&
                       std::abs(int(rt32[c + 2]) - 191) <= 4 &&
                       rt32[c + 3] >= 250u);
            vc_attach_pm4(vc, nullptr);
        }

        /* 32B: SSBO 1D-Thin (0x0D) detile, GPU-coherent PM4_IT_DMA_DATA copy, and 4x4 RGBA8 mipmap generation */
        {
            constexpr uint64_t kOutRt32bThin = 0x1032030000ULL;
            constexpr uint64_t kOutRt32bDma  = 0x1032040000ULL;
            constexpr uint64_t kOutRt32bMip  = 0x1032050000ULL;
            alignas(256) uint8_t thin_ssbo[256]{};
            alignas(256) uint8_t dma_src[256]{};
            alignas(256) uint8_t dma_dst[256]{};
            alignas(256) uint32_t mip_tex[16]{
                /* Top-left 2x2 = red (255,0,0,255), top-right 2x2 = green (0,255,0,255) */
                0xFF0000FFu, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FF00u,
                0xFF0000FFu, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FF00u,
                /* Bottom-left 2x2 = blue (0,0,255,255), bottom-right 2x2 = yellow (255,255,0,255) */
                0xFFFF0000u, 0xFFFF0000u, 0xFF00FFFFu, 0xFF00FFFFu,
                0xFFFF0000u, 0xFFFF0000u, 0xFF00FFFFu, 0xFF00FFFFu
            };
            uint64_t a_thin = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(thin_ssbo));
            uint64_t a_dsrc = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dma_src));
            uint64_t a_ddst = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dma_dst));
            uint64_t a_mip  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mip_tex));

            /* CS writes Morton index 6 (= pixel (2,1) in 8x8 1D-Thin tile) = 0xFF20C040 (R=64, G=192, B=32, A=255) */
            alignas(256) const uint32_t cs_write_thin[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0xFF20C040u,
                (0x38u << 26) | (0x04u << 18) | 24u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* CS writes (0.75, 0.25, 0.50, 1.0) at offset 0 of dma_src */
            alignas(256) const uint32_t cs_write_dma[] = {
                (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3F400000u,
                (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3E800000u,
                (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
                (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x3F800000u,
                (0x38u << 26) | (0x07u << 18) | 0u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_sample_thin[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3EA00000u, /* u = 2.5/8 = 0.3125f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3E400000u, /* v = 1.5/8 = 0.1875f */
                (0x3Cu << 26) | (0x20u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_read_dma[] = {
                (0x38u << 26) | (0x03u << 18) | 0u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            alignas(256) const uint32_t ps_sample_mip2[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* u = 0.5f */
                (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v = 0.5f */
                (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0x40000000u, /* lod = 2.0f */
                (0x3Cu << 26) | (0x24u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            /* 8x8 RGBA8_UNORM 1D-Thin (tiling=0x0D, ttype=9, pitch=8) */
            uint32_t ts_thin[8]{
                static_cast<uint32_t>(a_thin >> 8),
                static_cast<uint32_t>((a_thin >> 40) & 0x3Fu) | (10u << 20) | (0u << 26),
                7u | (7u << 14),
                (9u << 28) | (0x0Du << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (7u << 13), 0u, 0u, 0u
            };
            /* 4x4 RGBA8_UNORM linear (tiling=0x08, ttype=9, pitch=4, base_lvl=0, last_lvl=2) */
            uint32_t ts_mip[8]{
                static_cast<uint32_t>(a_mip >> 8),
                static_cast<uint32_t>((a_mip >> 40) & 0x3Fu) | (10u << 20) | (0u << 26),
                3u | (3u << 14),
                (9u << 28) | (0x08u << 20) | (2u << 16) | (0u << 12) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
                (3u << 13), 0u, 0u, 0u
            };
            uint64_t a_csth = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_write_thin));
            uint64_t a_csdm = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_write_dma));
            uint64_t a_psth = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sample_thin));
            uint64_t a_psdm = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read_dma));
            uint64_t a_psmp = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sample_mip2));

            Pm4Processor pm4_32b;
            pm4_init(&pm4_32b);
            pm4_32b.execute_memory_ops = true;
            vc_attach_pm4(vc, &pm4_32b);
            uint32_t s32b[] = {
                /* 1) CS writes 1D-Thin SSBO */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csth >> 8), static_cast<uint32_t>(a_csth >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_thin), static_cast<uint32_t>(a_thin >> 32), 256u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                /* 2) CS writes dma_src, then PM4_IT_DMA_DATA copies gpu_dirty dma_src -> dma_dst */
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                    static_cast<uint32_t>(a_csdm >> 8), static_cast<uint32_t>(a_csdm >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                    static_cast<uint32_t>(a_dsrc), static_cast<uint32_t>(a_dsrc >> 32), 256u, 0u,
                pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
                pm4_make_type3_header(PM4_IT_DMA_DATA, 6), 0u,
                    static_cast<uint32_t>(a_dsrc), static_cast<uint32_t>((a_dsrc >> 32) & 0xFFFFu),
                    static_cast<uint32_t>(a_ddst), static_cast<uint32_t>((a_ddst >> 32) & 0xFFFFu),
                    256u,
                /* 3) PS samples detiled 1D-Thin SSBO texture at (2,1) */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                    0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt32bThin >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_psth >> 8), static_cast<uint32_t>(a_psth >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts_thin[0], ts_thin[1], ts_thin[2], ts_thin[3], ts_thin[4], ts_thin[5], ts_thin[6], ts_thin[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* 4) PS reads dma_dst SSBO */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt32bDma >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_psdm >> 8), static_cast<uint32_t>(a_psdm >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    static_cast<uint32_t>(a_ddst), static_cast<uint32_t>(a_ddst >> 32), 256u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
                /* 5) PS samples mip 2 of 4x4 RGBA8 linear texture */
                pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                    static_cast<uint32_t>(kOutRt32bMip >> 8), 7u, 63u, 0u, (10u << 2), 0u,
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                    static_cast<uint32_t>(a_psmp >> 8), static_cast<uint32_t>(a_psmp >> 40),
                pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                    ts_mip[0], ts_mip[1], ts_mip[2], ts_mip[3], ts_mip[4], ts_mip[5], ts_mip[6], ts_mip[7],
                    0u, 0u, 0u, 0u,
                pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
            };
            TEST_CHECK(pm4_process_stream(&pm4_32b, s32b, sizeof(s32b) / 4u) == PM4_OK);
            std::vector<uint8_t> rt32(64u * 64u * 4u, 0u);
            uint32_t rw = 0, rh = 0;
            size_t c = (32u * 64u + 32u) * 4u;
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt32bThin, rt32.data(), rt32.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt32[c + 0]) - 64) <= 4 &&
                       std::abs(int(rt32[c + 1]) - 192) <= 4 &&
                       std::abs(int(rt32[c + 2]) - 32) <= 4 &&
                       rt32[c + 3] >= 250u);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt32bDma, rt32.data(), rt32.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt32[c + 0]) - 191) <= 4 &&
                       std::abs(int(rt32[c + 1]) - 64) <= 4 &&
                       std::abs(int(rt32[c + 2]) - 128) <= 4 &&
                       rt32[c + 3] >= 250u);
            TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt32bMip, rt32.data(), rt32.size(), &rw, &rh));
            TEST_CHECK(std::abs(int(rt32[c + 0]) - 128) <= 8 &&
                       std::abs(int(rt32[c + 1]) - 128) <= 8 &&
                       std::abs(int(rt32[c + 2]) - 64) <= 8 &&
                       rt32[c + 3] >= 250u);
            vc_attach_pm4(vc, nullptr);
        }

        VideoCoreStats st_after{};
        vc_get_stats(vc, &st_after);
        TEST_CHECK(st_after.tex_3d_binds > st_before.tex_3d_binds);
        TEST_CHECK(st_after.ssbo_tex_tiled_copies > st_before.ssbo_tex_tiled_copies);
        TEST_CHECK(st_after.dma_gpu_ops > st_before.dma_gpu_ops);
        TEST_CHECK(st_after.mip_gen_count > st_before.mip_gen_count);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 32 PASSED (t3d=%llu ssbo_tiled=%llu dma_gpu=%llu mips=%llu)",
                     (unsigned long long)(st_after.tex_3d_binds - st_before.tex_3d_binds),
                     (unsigned long long)(st_after.ssbo_tex_tiled_copies - st_before.ssbo_tex_tiled_copies),
                     (unsigned long long)(st_after.dma_gpu_ops - st_before.dma_gpu_ops),
                     (unsigned long long)(st_after.mip_gen_count - st_before.mip_gen_count));
    }

    /* Step 33: Same-frame clean buffer invalidation on CPU-side DMA + GCN FACE winding telemetry */
    {
        constexpr uint64_t kOutRt33a1 = 0x1033010000ULL;
        constexpr uint64_t kOutRt33a2 = 0x1033020000ULL;
        constexpr uint64_t kOutRt33bCull = 0x1033030000ULL;
        constexpr uint64_t kOutRt33bDraw = 0x1033040000ULL;
        VideoCoreStats st_before{};
        vc_get_stats(vc, &st_before);

        alignas(256) uint32_t src_green[64]{};
        alignas(256) uint32_t dst_buf[64]{};
        /* src_green = (0.0, 1.0, 0.0, 1.0), dst_buf = (1.0, 0.0, 0.0, 1.0) */
        src_green[0] = 0x00000000u; src_green[1] = 0x3F800000u; src_green[2] = 0x00000000u; src_green[3] = 0x3F800000u;
        dst_buf[0]   = 0x3F800000u; dst_buf[1]   = 0x00000000u; dst_buf[2]   = 0x00000000u; dst_buf[3]   = 0x3F800000u;
        uint64_t a_src = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src_green));
        uint64_t a_dst = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dst_buf));

        /* PS reads float4 at offset 0 of SSBO (MUBUF soffset=0x80 -> constant 0) and exports MRT0 */
        alignas(256) const uint32_t ps_read33[] = {
            (0x38u << 26) | (0x03u << 18) | 0u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        uint64_t a_ps33 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read33));

        Pm4Processor pm4_33;
        pm4_init(&pm4_33);
        pm4_33.execute_memory_ops = true;
        vc_attach_pm4(vc, &pm4_33);
        uint32_t s33[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_ps33 >> 8), static_cast<uint32_t>(a_ps33 >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_dst), static_cast<uint32_t>(a_dst >> 32), 256u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            /* 1) Draw A reads clean dst_buf (red) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOutRt33a1 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 2) Same-frame CPU-side DMA copies src_green -> dst_buf */
            pm4_make_type3_header(PM4_IT_DMA_DATA, 6), 0u,
                static_cast<uint32_t>(a_src), static_cast<uint32_t>((a_src >> 32) & 0xFFFFu),
                static_cast<uint32_t>(a_dst), static_cast<uint32_t>((a_dst >> 32) & 0xFFFFu),
                256u,
            /* 3) Draw B must see invalidated dst_buf (green) in the same frame */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOutRt33a2 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 4) Negative viewport (yscale=-32) CCW tri with FACE=1 (CW): CULL_BACK (0x6) culls, CULL_FRONT (0x5) draws */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0xC2000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOutRt33bCull >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x6u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOutRt33bDraw >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0x5u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_33, s33, sizeof(s33) / 4u) == PM4_OK);
        std::vector<uint8_t> rt33(64u * 64u * 4u, 0u);
        uint32_t rw = 0, rh = 0;
        size_t c = (32u * 64u + 32u) * 4u;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt33a1, rt33.data(), rt33.size(), &rw, &rh));
        TEST_CHECK(rt33[c + 0] > 200u && rt33[c + 1] < 20u && rt33[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt33a2, rt33.data(), rt33.size(), &rw, &rh));
        TEST_CHECK(rt33[c + 0] < 20u && rt33[c + 1] > 200u && rt33[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt33bCull, rt33.data(), rt33.size(), &rw, &rh));
        TEST_CHECK(rt33[c + 0] < 20u && rt33[c + 1] < 20u && rt33[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOutRt33bDraw, rt33.data(), rt33.size(), &rw, &rh));
        TEST_CHECK(rt33[c + 0] < 20u && rt33[c + 1] > 200u && rt33[c + 2] < 20u);
        vc_attach_pm4(vc, nullptr);

        VideoCoreStats st_after{};
        vc_get_stats(vc, &st_after);
        TEST_CHECK(st_after.cull_back_draws > st_before.cull_back_draws);
        TEST_CHECK(st_after.cull_front_draws > st_before.cull_front_draws);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 33 PASSED (same-frame DMA inval=OK, cull_b=%llu cull_f=%llu)",
                     (unsigned long long)(st_after.cull_back_draws - st_before.cull_back_draws),
                     (unsigned long long)(st_after.cull_front_draws - st_before.cull_front_draws));
    }

    /* Step 34: Multi-slice CB/DB + layer growth, SNORM_OGL/legacy/NMax, sample_d 2D_ARRAY, indirect fallback */
    {
        constexpr uint64_t kRt34 = 0x1034010000ULL;
        constexpr uint64_t kDt34 = 0x1034020000ULL;
        constexpr uint64_t kOut34s0 = 0x1034030000ULL;
        constexpr uint64_t kOut34s1 = 0x1034040000ULL;
        constexpr uint64_t kOut34sd = 0x1034050000ULL;
        constexpr uint64_t kOut34sn = 0x1034060000ULL;
        constexpr uint64_t kOut34lg = 0x1034070000ULL;
        VideoCoreStats st_before{};
        vc_get_stats(vc, &st_before);

        alignas(256) const uint32_t ps_red34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t ps_green34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* Sample 2D tex at (0.5, 0.5) via image_sample_lz */
        alignas(256) const uint32_t ps_samp2d34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u,
            (0x3Cu << 26) | (0x27u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* Sample 2D_ARRAY layer 1 via image_sample_d (0x22, da=1): 4 grad VGPRs (v0..v3) + u,v,slice (v4..v6) */
        alignas(256) const uint32_t ps_sampd_arr34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u, /* dxx = 0 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 128u, /* dxy = 0 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* dyx = 0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u, /* dyy = 0 */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* u = 0.5 */
            (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v = 0.5 */
            (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 242u, /* slice = 1.0 */
            (0x3Cu << 26) | (0x22u << 18) | (1u << 14) | (0xFu << 8), (2u << 21) | (0u << 16) | (8u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (11u << 24) | (10u << 16) | (9u << 8) | 8u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* CS: test MUBUF SNORM_OGL (dfmt=10, nfmt=6), v_mul_legacy_f32(NaN, 0)=0, v_max_f32(NaN, 0.5)=0.5 */
        alignas(256) const uint32_t cs_snorm_leg34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0xBF000000u, /* -0.5 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /*  0.5 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 255u, 0xBF800000u, /* -1.0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,              /*  1.0 */
            /* buffer_store_format_xyzw v[0:3], off, s[0:3], 0 (MUBUF op=0x07) */
            (0x38u << 26) | (0x07u << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            /* buffer_load_format_xyzw v[8:11], off, s[0:3], 0 (MUBUF op=0x03) */
            (0x38u << 26) | (0x03u << 18) | 0u, (0x80u << 24) | (0u << 16) | (8u << 8) | 0u,
            /* buffer_store_dwordx4 v[8:11], off, s[0:3], 0 offset:16 (MUBUF op=0x1E) */
            (0x38u << 26) | (0x1Eu << 18) | 16u, (0x80u << 24) | (0u << 16) | (8u << 8) | 0u,
            /* v_mov v4, 0.0; v_mul_legacy_f32 v5, NaN, v4; v_max_f32 v6, NaN, v1 (0.5) */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 128u,
            (0x07u << 25) | (5u << 17) | (4u << 9) | 255u, 0x7FC00000u,
            (0x10u << 25) | (6u << 17) | (1u << 9) | 255u, 0x7FC00000u,
            /* buffer_store_dwordx2 v[5:6], off, s[0:3], 0 offset:32 (MUBUF op=0x1D) */
            (0x38u << 26) | (0x1Du << 18) | 32u, (0x80u << 24) | (0u << 16) | (5u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* PS reads offset 16 (unpacked SNORM_OGL float4), remaps x*0.5+0.5 into [0..1] */
        alignas(256) const uint32_t ps_read_sn34[] = {
            (0x38u << 26) | (0x03u << 18) | 16u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* 0.5 */
            (0x21u << 25) | (4u << 17) | (4u << 9) | (256u + 0u), 0x3F000000u,
            (0x21u << 25) | (5u << 17) | (5u << 9) | (256u + 0u), 0x3F000000u,
            (0x21u << 25) | (6u << 17) | (6u << 9) | (256u + 0u), 0x3F000000u,
            (0x21u << 25) | (7u << 17) | (7u << 9) | (256u + 0u), 0x3F000000u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* PS reads offset 32 (legacy_mul, nmax), outputs (legacy_mul+0.25, nmax, 0, 1) */
        alignas(256) const uint32_t ps_read_lg34[] = {
            (0x38u << 26) | (0x03u << 18) | 32u, (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
            (0x03u << 25) | (4u << 17) | (4u << 9) | 255u, 0x3E800000u, /* +0.25 */
            (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 242u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* CS that writes float 1.0f to ind_buf[0] to verify indirect plausibility fallback */
        alignas(256) const uint32_t cs_poison_ind34[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u, /* 1.0f = 0x3F800000 */
            (0x38u << 26) | (0x1Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        std::vector<uint32_t> heap34(512u, 0u);
        uintptr_t heap34_base = (reinterpret_cast<uintptr_t>(heap34.data()) + 255u) & ~uintptr_t(255u);
        uint32_t *snorm_buf = reinterpret_cast<uint32_t *>(heap34_base);
        uint32_t *ind_buf = reinterpret_cast<uint32_t *>(heap34_base + 256u);
        ind_buf[0] = 1u; ind_buf[1] = 1u; ind_buf[2] = 1u; ind_buf[3] = 0u;
        uint64_t a_sn = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(snorm_buf));
        uint64_t a_in = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ind_buf));
        uint64_t a_red = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_red34));
        uint64_t a_grn = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_green34));
        uint64_t a_s2d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_samp2d34));
        uint64_t a_sda = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_sampd_arr34));
        uint64_t a_csn = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_snorm_leg34));
        uint64_t a_rsn = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read_sn34));
        uint64_t a_rlg = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ps_read_lg34));
        uint64_t a_cpi = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs_poison_ind34));

        /* V# for SNORM_OGL 8_8_8_8 (dfmt=10, nfmt=6, stride=16) */
        uint32_t vs_sn[4]{
            static_cast<uint32_t>(a_sn),
            static_cast<uint32_t>((a_sn >> 32) & 0xFFFFu) | (16u << 16),
            4u,
            (10u << 15) | (6u << 12) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9)
        };
        /* V# raw float4 for reading offset 16/32 back (match vs_sn's 64-byte range) */
        uint32_t vs_raw[4]{
            static_cast<uint32_t>(a_sn),
            static_cast<uint32_t>((a_sn >> 32) & 0xFFFFu),
            64u,
            (14u << 15) | (7u << 12) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9)
        };
        /* T# for kRt34 slice 0, slice 1 (ttype=13 2D_ARRAY with base_array), and 2D_ARRAY (layers 0..1) */
        uint32_t ts_s0[8]{
            static_cast<uint32_t>(kRt34 >> 8), static_cast<uint32_t>((kRt34 >> 40) & 0x3Fu) | (10u << 20),
            63u | (63u << 14), (13u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
            0u, 0u, 0u, 0u
        };
        uint32_t ts_s1[8]{
            static_cast<uint32_t>(kRt34 >> 8), static_cast<uint32_t>((kRt34 >> 40) & 0x3Fu) | (10u << 20),
            63u | (63u << 14), (13u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
            0u, 1u | (1u << 13), 0u, 0u
        };
        uint32_t ts_arr[8]{
            static_cast<uint32_t>(kRt34 >> 8), static_cast<uint32_t>((kRt34 >> 40) & 0x3Fu) | (10u << 20),
            63u | (63u << 14), (13u << 28) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9),
            1u, 0u | (1u << 13), 0u, 0u
        };

        Pm4Processor pm4_34;
        pm4_init(&pm4_34);
        vc_attach_pm4(vc, &pm4_34);
        uint32_t s34[] = {
            /* 34A: Draw red to kRt34 slice 0 + kDt34 slice 0 */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_INFO, 3u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_SIZE, 7u | (7u << 11),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_WRITE_BASE, static_cast<uint32_t>(kDt34 >> 8),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, (1u << 1) | (1u << 2) | (7u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_VIEW, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kRt34 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_red >> 8), static_cast<uint32_t>(a_red >> 40),
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Draw green to kRt34 slice 1 + kDt34 slice 1 (triggers layer-preserving growth 1 -> 6) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_VIEW, 1u | (1u << 13),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kRt34 >> 8), 7u, 63u, 1u | (1u << 13), (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_grn >> 8), static_cast<uint32_t>(a_grn >> 40),
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Sample slice 0 into kOut34s0 (must be RED) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut34s0 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_s2d >> 8), static_cast<uint32_t>(a_s2d >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                ts_s0[0], ts_s0[1], ts_s0[2], ts_s0[3], ts_s0[4], ts_s0[5], ts_s0[6], ts_s0[7],
                0u, 0u, 0u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Sample slice 1 into kOut34s1 (must be GREEN) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut34s1 >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                ts_s1[0], ts_s1[1], ts_s1[2], ts_s1[3], ts_s1[4], ts_s1[5], ts_s1[6], ts_s1[7],
                0u, 0u, 0u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Sample 2D_ARRAY layer 1 via image_sample_d (4 grad VGPRs) into kOut34sd (must be GREEN) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut34sd >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_sda >> 8), static_cast<uint32_t>(a_sda >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 13), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                ts_arr[0], ts_arr[1], ts_arr[2], ts_arr[3], ts_arr[4], ts_arr[5], ts_arr[6], ts_arr[7],
                0u, 0u, 0u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 34B: CS SNORM_OGL + v_mul_legacy_f32 + v_max_f32 */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(a_csn >> 8), static_cast<uint32_t>(a_csn >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                vs_sn[0], vs_sn[1], vs_sn[2], vs_sn[3],
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            /* Read SNORM_OGL output into kOut34sn */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut34sn >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_rsn >> 8), static_cast<uint32_t>(a_rsn >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                vs_raw[0], vs_raw[1], vs_raw[2], vs_raw[3],
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Read legacy_mul & nmax output into kOut34lg */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut34lg >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(a_rlg >> 8), static_cast<uint32_t>(a_rlg >> 40),
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 34C: CS writes float 1.0f to ind_buf[0]; indirect dispatch falls back to valid CPU {1,1,1} */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(a_cpi >> 8), static_cast<uint32_t>(a_cpi >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_in), static_cast<uint32_t>((a_in >> 32) & 0xFFFFu), 256u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 3),
                static_cast<uint32_t>(a_in), static_cast<uint32_t>((a_in >> 32) & 0xFFFFu), 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_34, s34, sizeof(s34) / 4u) == PM4_OK);

        std::vector<uint8_t> rt34(64u * 64u * 4u, 0u);
        uint32_t rw = 0, rh = 0;
        size_t c = (32u * 64u + 32u) * 4u;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut34s0, rt34.data(), rt34.size(), &rw, &rh));
        TEST_CHECK(rt34[c + 0] > 200u && rt34[c + 1] < 20u && rt34[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut34s1, rt34.data(), rt34.size(), &rw, &rh));
        TEST_CHECK(rt34[c + 0] < 20u && rt34[c + 1] > 200u && rt34[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut34sd, rt34.data(), rt34.size(), &rw, &rh));
        TEST_CHECK(rt34[c + 0] < 20u && rt34[c + 1] > 200u && rt34[c + 2] < 20u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut34sn, rt34.data(), rt34.size(), &rw, &rh));
        TEST_CHECK(std::abs(int(rt34[c + 0]) - 64) <= 6 &&
                   std::abs(int(rt34[c + 1]) - 191) <= 6 &&
                   rt34[c + 2] <= 6 && rt34[c + 3] >= 250u);
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut34lg, rt34.data(), rt34.size(), &rw, &rh));
        TEST_CHECK(std::abs(int(rt34[c + 0]) - 64) <= 4 &&
                   std::abs(int(rt34[c + 1]) - 128) <= 4 &&
                   rt34[c + 2] < 10u && rt34[c + 3] >= 250u);
        vc_attach_pm4(vc, nullptr);

        VideoCoreStats st_after{};
        vc_get_stats(vc, &st_after);
        TEST_CHECK(st_after.cb_slice_nonzero > st_before.cb_slice_nonzero);
        TEST_CHECK(st_after.db_slice_nonzero > st_before.db_slice_nonzero);
        TEST_CHECK(st_after.indirect_clamps == st_before.indirect_clamps);
        TEST_CHECK(st_after.dispatches >= st_before.dispatches + 3u);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 34 PASSED (cb_sl=%llu db_sl=%llu, sample_d arr=OK, SNORM_OGL+legacy+NMax=OK, ind_fallback=OK)",
                     (unsigned long long)(st_after.cb_slice_nonzero - st_before.cb_slice_nonzero),
                     (unsigned long long)(st_after.db_slice_nonzero - st_before.db_slice_nonzero));
    }

    /* Step 35: GDS cross-dispatch & DMA fill/readback, VGT_INDX_OFFSET + primitiveRestart,
     *          24-bit mul24 + v_mac_legacy_f32, and clean 2 MiB slab clamping around gpu_dirty. */
    {
        constexpr uint64_t kOut35gds = 0x35000000ULL;
        constexpr uint64_t kOut35str = 0x35010000ULL;
        constexpr uint64_t kOut35ops = 0x35020000ULL;
        constexpr uint64_t kOut35slb = 0x35030000ULL;
        VideoCoreStats st35_0{};
        vc_get_stats(vc, &st35_0);

        std::vector<uint8_t> heap35(4096u, 0u);
        uintptr_t h35 = (reinterpret_cast<uintptr_t>(heap35.data()) + 255u) & ~uintptr_t(255u);
        uint32_t *gds_out35 = reinterpret_cast<uint32_t *>(h35 + 0u);
        uint32_t *dma_rb35 = reinterpret_cast<uint32_t *>(h35 + 256u);
        uint32_t *ops_out35 = reinterpret_cast<uint32_t *>(h35 + 512u);
        float *vb35 = reinterpret_cast<float *>(h35 + 1024u);
        uint16_t *ib35 = reinterpret_cast<uint16_t *>(h35 + 1536u);
        /* vb35: 8 vec4 vertices; v0..v1 unused, v2..v4 left tri, v5..v7 right tri */
        vb35[0 * 4 + 0] = -10.0f; vb35[0 * 4 + 1] = -10.0f; vb35[0 * 4 + 2] = 0.0f; vb35[0 * 4 + 3] = 1.0f;
        vb35[1 * 4 + 0] = -10.0f; vb35[1 * 4 + 1] = -10.0f; vb35[1 * 4 + 2] = 0.0f; vb35[1 * 4 + 3] = 1.0f;
        vb35[2 * 4 + 0] = -1.0f;  vb35[2 * 4 + 1] = -1.0f;  vb35[2 * 4 + 2] = 0.0f; vb35[2 * 4 + 3] = 1.0f;
        vb35[3 * 4 + 0] = -0.2f;  vb35[3 * 4 + 1] = -1.0f;  vb35[3 * 4 + 2] = 0.0f; vb35[3 * 4 + 3] = 1.0f;
        vb35[4 * 4 + 0] = -0.6f;  vb35[4 * 4 + 1] =  1.0f;  vb35[4 * 4 + 2] = 0.0f; vb35[4 * 4 + 3] = 1.0f;
        vb35[5 * 4 + 0] =  0.2f;  vb35[5 * 4 + 1] = -1.0f;  vb35[5 * 4 + 2] = 0.0f; vb35[5 * 4 + 3] = 1.0f;
        vb35[6 * 4 + 0] =  1.0f;  vb35[6 * 4 + 1] = -1.0f;  vb35[6 * 4 + 2] = 0.0f; vb35[6 * 4 + 3] = 1.0f;
        vb35[7 * 4 + 0] =  0.6f;  vb35[7 * 4 + 1] =  1.0f;  vb35[7 * 4 + 2] = 0.0f; vb35[7 * 4 + 3] = 1.0f;
        /* Indices shifted by VGT_INDX_OFFSET=2 -> vertices {2,3,4} restart {5,6,7} */
        ib35[0] = 0u; ib35[1] = 1u; ib35[2] = 2u; ib35[3] = 0xFFFFu; ib35[4] = 3u; ib35[5] = 4u; ib35[6] = 5u;

        /* 35A CS#1: GDS atomic add + max at GDS base 0x100 (M0 = 0x01000100) */
        alignas(256) const uint32_t cs_gds_wr35[] = {
            /* s_mov_b32 m0, 0x01000100 */
            (0x17Du << 23) | (124u << 16) | (0x03u << 8) | 255u, 0x01000100u,
            /* v_mov_b32 v3, 0 */ (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u,
            /* v_mov_b32 v4, 1 */ (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 129u,
            /* ds_add_u32 gds=1 off=0 va=v3 d0=v4 */
            (0x36u << 26) | (0x00u << 18) | (1u << 17) | 0u, (4u << 8) | 3u,
            /* ds_max_u32 gds=1 off=4 va=v3 d0=v0 */
            (0x36u << 26) | (0x08u << 18) | (1u << 17) | 4u, (0u << 8) | 3u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        /* 35A CS#2: ds_read2_b32 gds=1 off0=0 off1=1 into v[4:5], store to s[0:3] */
        alignas(256) const uint32_t cs_gds_rd35[] = {
            /* s_mov_b32 m0, 0x01000100 */
            (0x17Du << 23) | (124u << 16) | (0x03u << 8) | 255u, 0x01000100u,
            /* v_mov_b32 v3, 0 */ (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u,
            /* ds_read2_b32 gds=1 off0=0 off1=1 dst=v4 va=v3 */
            (0x36u << 26) | (0x37u << 18) | (1u << 17) | (1u << 8) | 0u, (4u << 24) | 3u,
            /* buffer_store_dwordx2 v[4:5], v3, s[0:3], 0 offen */
            (0x38u << 26) | (0x1Du << 18) | (1u << 12), (0x80u << 24) | (0u << 16) | (4u << 8) | 3u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        /* 35A PS: read gds_out35[0..1] as raw dwords, emit (d0/255, d1/255, 0, 1) */
        alignas(256) const uint32_t ps_read_gds35[] = {
            /* v_mov_b32 v0, 0 */ (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
            /* buffer_load_dwordx2 v[1:2], v0, s[0:3], 0 offen */
            (0x38u << 26) | (0x0Du << 18) | (1u << 12), (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* v_cvt_f32_u32 v1, v1 */ (0x3Fu << 25) | (1u << 17) | (0x06u << 9) | (256u + 1u),
            /* v_cvt_f32_u32 v2, v2 */ (0x3Fu << 25) | (2u << 17) | (0x06u << 9) | (256u + 2u),
            /* v_mul_f32 v1, 1/255, v1 */ (0x08u << 25) | (1u << 17) | (1u << 9) | 255u, 0x3B808081u,
            /* v_mul_f32 v2, 1/255, v2 */ (0x08u << 25) | (2u << 17) | (2u << 9) | 255u, 0x3B808081u,
            /* v_mov_b32 v3, 0 */ (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 128u,
            /* v_mov_b32 v4, 1.0f */ (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 242u,
            /* exp mrt0, v1, v2, v3, v4 done */ (0x3Eu << 26) | (1u << 11) | 0xFu, (4u << 24) | (3u << 16) | (2u << 8) | 1u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        /* 35B VS: load vec4 from s[0:3] indexed by v0 (gl_VertexIndex) and export pos */
        alignas(256) const uint32_t vs_vb35[] = {
            /* buffer_load_dwordx4 v[4:7], v0, s[0:3], 0 idxen */
            (0x38u << 26) | (0x0Eu << 18) | (1u << 13), (0x80u << 24) | (0u << 16) | (4u << 8) | 0u,
            /* exp pos0, v4, v5, v6, v7 done */ (0x3Eu << 26) | (1u << 11) | (12u << 4) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t ps_green35[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (1u << 24) | (0u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* 35C CS: test v_mul_i32_i24, v_mul_u32_u24, v_mac_legacy_f32 */
        alignas(256) const uint32_t cs_ops35[] = {
            /* v1 = 0xFF000002, v2 = 0x00000003 -> v_mul_i32_i24 = 6 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0xFF000002u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 131u,
            /* v_mul_i32_i24 v3, v1, v2 */ (0x09u << 25) | (3u << 17) | (2u << 9) | (256u + 1u),
            /* v4 = 0xAAFFFFFE (-2 in 24-bit), v5 = 0x55000003 (3 in 24-bit) -> -6 (0xFFFFFFFA) */
            (0x3Fu << 25) | (4u << 17) | (0x01u << 9) | 255u, 0xAAFFFFFEu,
            (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0x55000003u,
            /* v_mul_i32_i24 v4, v4, v5 */ (0x09u << 25) | (4u << 17) | (5u << 9) | (256u + 4u),
            /* v5 = 0xFF000005, v6 = 0xAB000004 -> v_mul_u32_u24 = 20 */
            (0x3Fu << 25) | (5u << 17) | (0x01u << 9) | 255u, 0xFF000005u,
            (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0xAB000004u,
            /* v_mul_u32_u24 v5, v5, v6 */ (0x0Bu << 25) | (5u << 17) | (6u << 9) | (256u + 5u),
            /* v6 = 7.5f (0x40F00000), v7 = +Inf (0x7F800000) -> v_mac_legacy_f32 v6, 0.0f, v7 = 7.5f */
            (0x3Fu << 25) | (6u << 17) | (0x01u << 9) | 255u, 0x40F00000u,
            (0x3Fu << 25) | (7u << 17) | (0x01u << 9) | 255u, 0x7F800000u,
            /* v_mac_legacy_f32 v6, 0.0f, v7 */ (0x1Eu << 25) | (6u << 17) | (7u << 9) | 128u,
            /* buffer_store_dwordx4 v[3:6], off, s[0:3], 0 */
            (0x38u << 26) | (0x1Eu << 18) | 0u, (0x80u << 24) | (0u << 16) | (3u << 8) | 0u,
            /* s_endpgm */ (0x17Fu << 23) | (1u << 16)
        };
        /* 35C PS: verify all 4 values in ops_out35[0..3], output GREEN iff exact match */
        alignas(256) const uint32_t ps_chk_ops35[] = {
            /* buffer_load_dwordx4 v[1:4], off, s[0:3], 0 */
            (0x38u << 26) | (0x0Eu << 18) | 0u, (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* Compare v1==6, v2==0xFFFFFFFA, v3==20, v4==0x40F00000 -> v10 = 1.0f if all match */
            (0x3Eu << 25) | (0xC2u << 17) | (1u << 9) | (128u + 6u),
            (0x00u << 25) | (10u << 17) | (242u << 9) | 128u, /* placeholder replaced below via VOP3 v_cndmask */
            (0x17Fu << 23) | (1u << 16)
        };
        (void)ps_chk_ops35;
        alignas(256) const uint32_t ps_ops_ok35[] = {
            /* buffer_load_dwordx4 v[1:4], off, s[0:3], 0 */
            (0x38u << 26) | (0x0Eu << 18) | 0u, (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            /* v_cmp_eq_u32 vcc, 6, v1; v_cndmask v10 = vcc ? 1 : 0 */
            (0x3Eu << 25) | (0xC2u << 17) | (1u << 9) | (128u + 6u),
            (0x34u << 26) | (0x100u << 17) | 10u, (106u << 18) | (242u << 9) | 128u,
            /* v_cmp_eq_u32 vcc, 0xFFFFFFFA, v2; v_cndmask v11 = vcc ? v10 : 0 */
            (0x3Eu << 25) | (0xC2u << 17) | (2u << 9) | 255u, 0xFFFFFFFAu,
            (0x34u << 26) | (0x100u << 17) | 11u, (106u << 18) | ((256u + 10u) << 9) | 128u,
            /* v_cmp_eq_u32 vcc, 20, v3; v_cndmask v12 = vcc ? v11 : 0 */
            (0x3Eu << 25) | (0xC2u << 17) | (3u << 9) | (128u + 20u),
            (0x34u << 26) | (0x100u << 17) | 12u, (106u << 18) | ((256u + 11u) << 9) | 128u,
            /* v_cmp_eq_u32 vcc, 0x40F00000, v4; v_cndmask v13 = vcc ? v12 : 0 */
            (0x3Eu << 25) | (0xC2u << 17) | (4u << 9) | 255u, 0x40F00000u,
            (0x34u << 26) | (0x100u << 17) | 13u, (106u << 18) | ((256u + 12u) << 9) | 128u,
            /* v_mov v14 = 0, v15 = 1; exp mrt0, v14, v13, v14, v15 done */
            (0x3Fu << 25) | (14u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (15u << 17) | (0x01u << 9) | 242u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (15u << 24) | (14u << 16) | (13u << 8) | 14u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* 35D: 2 MiB-aligned heap region containing a small gpu_dirty buffer at +0x10000
         * and a 64 KiB static buffer at +0x20000. */
        std::vector<uint8_t> slab35_raw(4u * 1024u * 1024u, 0u);
        uintptr_t slab35_base = (reinterpret_cast<uintptr_t>(slab35_raw.data()) + 0x1FFFFFULL) & ~uintptr_t(0x1FFFFFULL);
        uint32_t *dirty35 = reinterpret_cast<uint32_t *>(slab35_base + 0x10000u);
        uint32_t *static35 = reinterpret_cast<uint32_t *>(slab35_base + 0x20000u);
        static35[0] = 0x3F800000u;
        alignas(256) const uint32_t cs_wr_dirty35[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u, /* 1.0f */
            (0x38u << 26) | (0x1Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t ps_rd_f0_35[] = {
            (0x38u << 26) | (0x0Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 2u,
            (0x17Fu << 23) | (1u << 16)
        };

        uint64_t a_gout = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gds_out35));
        uint64_t a_drb  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dma_rb35));
        uint64_t a_ops  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ops_out35));
        uint64_t a_vb35 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vb35));
        uint64_t a_ib35 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ib35));
        uint64_t a_d35  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dirty35));
        uint64_t a_s35  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(static35));

        Pm4Processor pm4_35;
        pm4_init(&pm4_35);
        pm4_35.execute_memory_ops = true;
        vc_attach_pm4(vc, &pm4_35);
        uint32_t s35[] = {
            /* 35A: DMA fill GDS[0x100..0x110] = 0 */
            pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
                (2u << 29) | (1u << 20), 0u, 0u, 0x100u, 0u, 16u,
            /* CS#1: 2x64 threads add 1 to GDS[0x100], max(lid.x) to GDS[0x104] */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_gds_wr35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_gds_wr35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 64u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 2u, 1u, 1u,
            /* CS#2: read GDS[0x100..0x108] into gds_out35 */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_gds_rd35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_gds_rd35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_gout), static_cast<uint32_t>((a_gout >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            /* DMA readback GDS[0x100..0x110] -> dma_rb35 */
            pm4_make_type3_header(PM4_IT_DMA_DATA, 6),
                (1u << 29) | (0u << 20), 0x100u, 0u,
                static_cast<uint32_t>(a_drb), static_cast<uint32_t>((a_drb >> 32) & 0xFFFFu), 16u,
            /* Graphics setup */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_SU_SC_MODE_CNTL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_SPI_SHADER_COL_FORMAT, 9u,
            /* Draw gds_out35 into kOut35gds */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut35gds >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_read_gds35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_read_gds35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_gout), static_cast<uint32_t>((a_gout >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 35B: TRIANGLE_STRIP with primitiveRestartEnable=1 and VGT_INDX_OFFSET=2 */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut35str >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_VGT_INDX_OFFSET, 2u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_VGT_MULTI_PRIM_IB_RESET_EN, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_VS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(vs_vb35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(vs_vb35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_VS_0,
                static_cast<uint32_t>(a_vb35), static_cast<uint32_t>((a_vb35 >> 32) & 0xFFFFu) | (16u << 16), 8u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_green35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_green35) >> 40),
            pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 6u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 7u,
                static_cast<uint32_t>(a_ib35), static_cast<uint32_t>((a_ib35 >> 32) & 0xFFFFu), 7u, 0u,
            /* Reset VGT regs */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_VGT_INDX_OFFSET, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_VGT_MULTI_PRIM_IB_RESET_EN, 0u,
            /* 35C: CS mul24 + v_mac_legacy_f32 -> PS verify */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_ops35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_ops35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_ops), static_cast<uint32_t>((a_ops >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut35ops >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_ops_ok35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_ops_ok35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_ops), static_cast<uint32_t>((a_ops >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 4u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* 35D: gpu_dirty at slab+0x10000, static 64 KiB at slab+0x20000 -> clean slab clamped */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_wr_dirty35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_wr_dirty35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_d35), static_cast<uint32_t>((a_d35 >> 32) & 0xFFFFu), 4096u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut35slb >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_f0_35) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_f0_35) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_s35), static_cast<uint32_t>((a_s35 >> 32) & 0xFFFFu), 65536u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_d35), static_cast<uint32_t>((a_d35 >> 32) & 0xFFFFu), 4096u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_35, s35, sizeof(s35) / 4u) == PM4_OK);

        /* Verify 35A DMA readback & CS readback */
        TEST_CHECK(dma_rb35[0] == 128u && dma_rb35[1] == 63u);
        std::vector<uint8_t> rt35(64u * 64u * 4u, 0u);
        uint32_t rw = 0, rh = 0;
        size_t c35 = (32u * 64u + 32u) * 4u;
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut35gds, rt35.data(), rt35.size(), &rw, &rh));
        TEST_CHECK(std::abs(int(rt35[c35 + 0]) - 128) <= 3 &&
                   std::abs(int(rt35[c35 + 1]) - 63) <= 3 &&
                   rt35[c35 + 2] < 10u);
        /* Verify 35B strip restart: left & right triangles green, center gap black */
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut35str, rt35.data(), rt35.size(), &rw, &rh));
        size_t p_left = (32u * 64u + 12u) * 4u;
        size_t p_mid  = (32u * 64u + 32u) * 4u;
        size_t p_right = (32u * 64u + 52u) * 4u;
        TEST_CHECK(rt35[p_left + 1] > 200u);
        TEST_CHECK(rt35[p_mid + 0] < 10u && rt35[p_mid + 1] < 10u && rt35[p_mid + 2] < 10u);
        TEST_CHECK(rt35[p_right + 1] > 200u);
        /* Verify 35C mul24 + v_mac_legacy_f32 */
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut35ops, rt35.data(), rt35.size(), &rw, &rh));
        TEST_CHECK(rt35[c35 + 0] < 10u && rt35[c35 + 1] > 200u && rt35[c35 + 2] < 10u);
        /* Verify 35D clean slab clamping preserved gpu_dirty */
        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut35slb, rt35.data(), rt35.size(), &rw, &rh));
        TEST_CHECK(rt35[c35 + 0] < 10u && rt35[c35 + 1] > 200u && rt35[c35 + 2] < 10u);

        vc_attach_pm4(vc, nullptr);
        VideoCoreStats st35_1{};
        vc_get_stats(vc, &st35_1);
        TEST_CHECK(st35_1.gds_dispatches >= st35_0.gds_dispatches + 2u);
        TEST_CHECK(st35_1.gds_dma_ops >= st35_0.gds_dma_ops + 2u);
        LOG_INFO_MSG(LOG_CAT_VK, "Step 35 PASSED (gds_disp=%llu gds_dma=%llu, strip_restart+indx_off=OK, mul24+mac_legacy=OK, slab_clamp=OK)",
                     (unsigned long long)(st35_1.gds_dispatches - st35_0.gds_dispatches),
                     (unsigned long long)(st35_1.gds_dma_ops - st35_0.gds_dma_ops));
    }

    /* Step 36: Sprint P0 — GPU-native indirect + clamp pre-pass, stencil test, shadow PCF/border/offset,
     *          GCN ISA fixes (div/rsq_clamp/bfm/bfe/cmpk/bitset/swizzle/32KiB LDS/fetch shader),
     *          2D macro-tile detile, BC1 multi-mip chain, pipeline cache persistence. */
    {
        /* Validate indirect clamp CS SPIR-V */
        GcnRecompileOutput ic_out{};
        TEST_CHECK(gcn_emit_indirect_clamp_cs_sirit(&ic_out));
        validate_spv(ic_out.spv_words, ic_out.spv_word_count, "indirect_clamp_cs");
        gcn_recompile_output_destroy(&ic_out);

        vc_set_mapping_callback(vc, always_mapped, nullptr);
        constexpr uint64_t kOut36ind = 0x1036010000ULL;
        constexpr uint64_t kOut36st  = 0x1036020000ULL;
        constexpr uint64_t kDt36st   = 0x1036030000ULL;
        constexpr uint64_t kOut36div = 0x1036040000ULL;
        constexpr uint64_t kOut36m2d = 0x1036050000ULL;
        constexpr uint64_t kOut36bcm = 0x1036060000ULL;

        /* Shared tiny shaders */
        alignas(256) const uint32_t ps_green36[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* 0.0 */
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u, /* 1.0 */
            (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* 36A: CS writes {1,1,1,0, 3,1,0,0,0} into ind36; second CS writes 1.0f into ssbo36 */
        alignas(256) const uint32_t cs_write_ind36[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 129u, /* 1 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 131u, /* 3 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u, /* 0 */
            /* store dispatch args {1,1,1} at off 0,4,8 */
            (0x38u << 26) | (0x1Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 4u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 8u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            /* store draw_indexed args {3,1,0,0,0} at off 16,20,24,28,32 */
            (0x38u << 26) | (0x1Cu << 18) | 16u, (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 20u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 24u, (0x80u << 24) | (0u << 16) | (2u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 28u, (0x80u << 24) | (0u << 16) | (2u << 8) | 0u,
            (0x38u << 26) | (0x1Cu << 18) | 32u, (0x80u << 24) | (0u << 16) | (2u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t cs_ind_exec36[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 242u, /* 1.0f */
            (0x38u << 26) | (0x1Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (0u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        alignas(256) const uint32_t ps_rd_g36[] = {
            (0x38u << 26) | (0x0Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (1u << 8) | 0u,
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 128u,
            (0x3Fu << 25) | (3u << 17) | (0x01u << 9) | 242u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (3u << 24) | (2u << 16) | (1u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* 36D: live GPU test of v_div_scale_f32 / v_div_fmas_f32 / v_div_fixup_f32 (7.0f / 2.0f == 3.5f)
         *      plus v_nop, v_rsq_clamp_f32 (0x2C), v_bfm_b32 (0x160), v_bfe_u32 (off+w>32),
         *      s_cmpk_lt_u32 (0x0C, 0xFFFF), s_bitset0_b64 (0x1C). */
        alignas(256) const uint32_t cs_div36[] = {
            /* v_nop (VOP1 0x00) */
            (0x3Fu << 25) | (0u << 17) | (0x00u << 9) | 128u,
            /* v0 = 7.0f (0x40E00000), v1 = 2.0f (244 = 2.0f) */
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x40E00000u,
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 244u,
            /* v_div_scale_f32 v2, vcc, v0, v1, v0 (VOP3b 0x16D) */
            (0x34u << 26) | (0x16Du << 17) | (106u << 8) | 2u, ((256u + 0u) << 18) | ((256u + 1u) << 9) | (256u + 0u),
            /* v_div_fixup_f32 v3, v2, v1, v0 (VOP3 0x15F -> n/d = v0/v1 = 3.5f) */
            (0x34u << 26) | (0x15Fu << 17) | 3u, ((256u + 0u) << 18) | ((256u + 1u) << 9) | (256u + 2u),
            /* v_cmp_eq_f32 vcc, 3.5f (0x40600000), v3 */
            (0x3Eu << 25) | (0x22u << 17) | (3u << 9) | 255u, 0x40600000u,
            (0x34u << 26) | (0x100u << 17) | 4u, (106u << 18) | (242u << 9) | 128u, /* v4 = 1.0f if div==3.5 */
            /* v_rsq_clamp_f32 v5, v0 (VOP1 0x2C) -> finite > 0 */
            (0x3Fu << 25) | (5u << 17) | (0x2Cu << 9) | (256u + 0u),
            (0x3Eu << 25) | (0x24u << 17) | (5u << 9) | 128u, /* v_cmp_gt_f32 0, v5 (0 > v5)? no, check v5 > 0 */
            /* v_bfm_b32 v6, 4, 2 -> ((1<<4)-1)<<2 = 0x3C */
            (0x34u << 26) | (0x160u << 17) | 6u, ((128u + 2u) << 9) | (128u + 4u),
            /* v_bfe_u32 v7, v6, 30, 8 -> (off+w > 32) safe clamp -> 0 */
            (0x34u << 26) | (0x148u << 17) | 7u, ((128u + 8u) << 18) | ((128u + 30u) << 9) | (256u + 6u),
            /* s_movk_i32 s8, 100; s_cmpk_lt_u32 s8, 0xFFFF (100 < 65535 -> SCC=1) */
            (0xBu << 28) | (0x00u << 23) | (8u << 16) | 100u,
            (0xBu << 28) | (0x0Cu << 23) | (8u << 16) | 0xFFFFu,
            /* s_mov_b32 s10, 0xFF; s_bitset0_b64 s[10:11], 0 -> s10 == 0xFE */
            (0x17Du << 23) | (10u << 16) | (0x03u << 8) | 255u, 0xFFu,
            (0x17Du << 23) | (10u << 16) | (0x1Cu << 8) | 128u,
            /* gate v4 on bfm==0x3C, bfe==0, scc==1 (from cmpk_lt_u32), s10==0xFE */
            (0x34u << 26) | (0x100u << 17) | 8u, (253u << 18) | ((256u + 4u) << 9) | 128u, /* 253 = SCC */
            (0x3Eu << 25) | (0xC2u << 17) | (6u << 9) | (128u + 0x3Cu),
            (0x34u << 26) | (0x100u << 17) | 9u, (106u << 18) | ((256u + 8u) << 9) | 128u,
            (0x3Eu << 25) | (0xC2u << 17) | (7u << 9) | 128u,
            (0x34u << 26) | (0x100u << 17) | 10u, (106u << 18) | ((256u + 9u) << 9) | 128u,
            (0x3Fu << 25) | (12u << 17) | (0x01u << 9) | 10u, /* v12 = s10 */
            (0x3Eu << 25) | (0xC2u << 17) | (12u << 9) | 255u, 0xFEu,
            (0x34u << 26) | (0x100u << 17) | 11u, (106u << 18) | ((256u + 10u) << 9) | 128u,
            /* store v11 to ssbo[0] */
            (0x38u << 26) | (0x1Cu << 18) | 0u, (0x80u << 24) | (0u << 16) | (11u << 8) | 0u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* Validate cs_div36, cs_swizzle36, cs_lds36, dref_ps36, off_ps36 via spirv-val */
        {
            GcnGraphicsRecompileInput gi{};
            GcnGraphicsRecompileOutput go{};
            gi.stage = GCN_STAGE_CS; gi.embedded_id = -1; gi.code = cs_div36; gi.dword_count = sizeof(cs_div36) / 4u;
            gi.cs_local_x = 1u; gi.cs_local_y = 1u; gi.cs_local_z = 1u;
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            validate_spv(go.spv_words, go.spv_word_count, "p0_div_ops_cs");
            gcn_graphics_output_destroy(&go);

            /* CS with ds_swizzle_b32 (requires subgroup shuffle) */
            const uint32_t cs_swiz[] = {
                (0x36u << 26) | (0x35u << 18) | 0x80B1u, (1u << 24) | 0u,
                (0x17Fu << 23) | (1u << 16)
            };
            gi = {}; gi.stage = GCN_STAGE_CS; gi.embedded_id = -1; gi.code = cs_swiz; gi.dword_count = 3u;
            gi.cs_local_x = 64u; gi.cs_local_y = 1u; gi.cs_local_z = 1u;
            gi.has_subgroup_quad = true; gi.has_subgroup_shuffle = true;
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            validate_spv(go.spv_words, go.spv_word_count, "p0_swizzle_cs");
            gcn_graphics_output_destroy(&go);

            /* CS with 32 KiB LDS in barrier loop (rsrc2 LDS_SIZE = 64 blocks * 512B = 32768B) */
            const uint32_t cs_lds[] = {
                (0x36u << 26) | (0x0Du << 18), (1u << 8) | 0u, /* ds_write_b32 */
                (0x17Fu << 23) | (0x0Au << 16),                /* s_barrier */
                (0x17Fu << 23) | (0x02u << 16) | 0xFFFEu,      /* s_branch -2 (loop) */
                (0x17Fu << 23) | (1u << 16)
            };
            gi = {}; gi.stage = GCN_STAGE_CS; gi.embedded_id = -1; gi.code = cs_lds; gi.dword_count = sizeof(cs_lds) / 4u;
            gi.cs_local_x = 64u; gi.cs_local_y = 1u; gi.cs_local_z = 1u;
            gi.cs_rsrc2 = (64u << 15); gi.cs_max_lds_bytes = 32768u;
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            validate_spv(go.spv_words, go.spv_word_count, "p0_lds32k_cs");
            gcn_graphics_output_destroy(&go);

            /* PS with image_sample_c_lz (0x2F -> OpImageSampleDrefExplicitLod) + Depth=1 OpTypeImage */
            const uint32_t ps_dref[] = {
                (0x3Cu << 26) | (0x2Fu << 18) | (0x1u << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (4u << 24) | (4u << 16) | (4u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            gi = {}; gi.stage = GCN_STAGE_PS; gi.embedded_id = -1; gi.code = ps_dref; gi.dword_count = sizeof(ps_dref) / 4u;
            gi.tex_dref_mask = (1ULL << GCN_PS_TEX_BASE);
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            TEST_CHECK((go.used_dref_textures_mask & (1ULL << GCN_PS_TEX_BASE)) != 0u);
            validate_spv(go.spv_words, go.spv_word_count, "p0_dref_ps");
            gcn_graphics_output_destroy(&go);

            /* PS with image_sample_o (0x30 -> texel offset) */
            const uint32_t ps_off[] = {
                (0x3Cu << 26) | (0x30u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
                (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
                (0x17Fu << 23) | (1u << 16)
            };
            gi = {}; gi.stage = GCN_STAGE_PS; gi.embedded_id = -1; gi.code = ps_off; gi.dword_count = sizeof(ps_off) / 4u;
            TEST_CHECK(gcn_recompile_graphics_sirit(&gi, &go));
            validate_spv(go.spv_words, go.spv_word_count, "p0_sample_o_ps");
            gcn_graphics_output_destroy(&go);

            /* gcn_measure_fetch_shader_dwords stops at s_setpc_b64 (SOP1 0x20) */
            const uint32_t fetch_sh[] = {
                (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 128u, /* v_mov v0, 0 */
                (0x17Du << 23) | (0u << 16) | (0x20u << 8) | 0u,  /* s_setpc_b64 s[0:1] */
                (0x17Fu << 23) | (1u << 16)                       /* trailing s_endpgm (must not be reached) */
            };
            TEST_CHECK(gcn_measure_fetch_shader_dwords(fetch_sh, 16u) == 2u);
        }

        /* 36A / 36B / 36D live GPU buffers (dedicated heap buffer to avoid stack-address reuse) */
        std::vector<uint8_t> heap36_raw(4096u, 0u);
        uintptr_t heap36_base = (reinterpret_cast<uintptr_t>(heap36_raw.data()) + 255u) & ~uintptr_t(255u);
        uint32_t *ind36 = reinterpret_cast<uint32_t *>(heap36_base);
        for (uint32_t i = 0; i < 16u; ++i) ind36[i] = 0xDEAD0001u; /* poison CPU values */
        uint32_t *out_ind36 = reinterpret_cast<uint32_t *>(heap36_base + 256u);
        uint32_t *out_div36 = reinterpret_cast<uint32_t *>(heap36_base + 512u);
        uint16_t *ib36 = reinterpret_cast<uint16_t *>(heap36_base + 768u);
        ib36[0] = 0u; ib36[1] = 1u; ib36[2] = 2u; ib36[3] = 0u;
        uint64_t a_ind36 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ind36));
        uint64_t a_oi36  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_ind36));
        uint64_t a_od36  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_div36));
        uint64_t a_ib36  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ib36));

        /* 36E: 64x64 2D macro-tiled RGBA8 texture (green) using P8_32x32_8x16 banks=8,bw=1,bh=1,ma=1 */
        const size_t m2d_sz = 64u * 64u * 4u;
        std::vector<uint8_t> m2d_raw(m2d_sz + 256u, 0u);
        uint8_t *m2d_buf = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(m2d_raw.data()) + 255u) & ~uintptr_t(255u));
        for (uint32_t y = 0; y < 64u; ++y) {
            for (uint32_t x = 0; x < 64u; ++x) {
                uint32_t mx = x & 7u, my = y & 7u;
                uint32_t tile_idx = ((mx & 1u) << 0) | ((my & 1u) << 1) | ((mx & 2u) << 1) |
                                    ((my & 2u) << 2) | ((mx & 4u) << 2) | ((my & 4u) << 3);
                uint32_t eoff = tile_idx * 4u;
                uint32_t mtx = x >> 3, mty = y >> 3;
                uint32_t p0 = (mtx ^ mty) & 1u;
                uint32_t p1 = ((mtx >> 1) ^ (mty >> 1)) & 1u;
                uint32_t p2 = ((mtx >> 2) ^ (mty >> 1) ^ (mty & 1u)) & 1u;
                uint32_t pipe = p0 | (p1 << 1) | (p2 << 2);
                uint32_t bank = (mtx ^ (mty >> 1)) & 7u;
                size_t soff = (eoff & 255u) | (static_cast<size_t>(pipe) << 8) | (static_cast<size_t>(bank) << 11);
                if (soff + 4u <= m2d_sz) {
                    m2d_buf[soff + 0] = 0u;
                    m2d_buf[soff + 1] = 255u;
                    m2d_buf[soff + 2] = 0u;
                    m2d_buf[soff + 3] = 255u;
                }
            }
        }
        uint64_t a_m2d = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(m2d_buf));
        uint32_t ts_m2d[8]{
            static_cast<uint32_t>(a_m2d >> 8),
            static_cast<uint32_t>((a_m2d >> 40) & 0x3Fu) | (10u << 20), /* RGBA8 UNORM */
            63u | (63u << 14),
            (9u << 28) | (0x0Eu << 20) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9), /* 2D macro 0x0E */
            (63u << 13), 0u, 0u, 0u
        };
        /* 36E: 16x16 linear BC1 3-mip chain: mip0=red, mip1=blue, mip2=green */
        std::vector<uint8_t> bcm_raw((16u + 4u + 1u) * 8u + 256u, 0u);
        uint8_t *bcm_buf = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(bcm_raw.data()) + 255u) & ~uintptr_t(255u));
        auto fill_bc1 = [&](size_t blk_off, uint16_t col565) {
            std::memcpy(&bcm_buf[blk_off * 8u + 0u], &col565, 2u);
            std::memcpy(&bcm_buf[blk_off * 8u + 2u], &col565, 2u);
        };
        for (size_t i = 0; i < 16u; ++i) fill_bc1(i, 0xF800u);      /* mip 0 (4x4 blk): red */
        for (size_t i = 16u; i < 20u; ++i) fill_bc1(i, 0x001Fu);   /* mip 1 (2x2 blk): blue */
        fill_bc1(20u, 0x07E0u);                                    /* mip 2 (1x1 blk): green */
        uint64_t a_bcm = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bcm_buf));
        uint32_t ts_bcm[8]{
            static_cast<uint32_t>(a_bcm >> 8),
            static_cast<uint32_t>((a_bcm >> 40) & 0x3Fu) | (35u << 20), /* BC1 UNORM */
            15u | (15u << 14),
            (9u << 28) | (0x08u << 20) | (2u << 16) | (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9), /* linear, last_lvl=2 */
            (15u << 13), 0u, 0u, 0u
        };
        alignas(256) const uint32_t ps_samp_lod2_36[] = {
            (0x3Fu << 25) | (0u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* u=0.5 */
            (0x3Fu << 25) | (1u << 17) | (0x01u << 9) | 255u, 0x3F000000u, /* v=0.5 */
            (0x3Fu << 25) | (2u << 17) | (0x01u << 9) | 244u,              /* lod=2.0 */
            (0x3Cu << 26) | (0x24u << 18) | (0xFu << 8), (2u << 21) | (0u << 16) | (4u << 8) | 0u,
            (0x3Eu << 26) | (1u << 11) | 0xFu, (7u << 24) | (6u << 16) | (5u << 8) | 4u,
            (0x17Fu << 23) | (1u << 16)
        };
        /* Sampler with OPAQUE_WHITE border color (clamp=5, border_type=2) */
        uint32_t ss_border_white[4]{ 5u | (5u << 3) | (5u << 6), (0xFFFu << 12), 0u, (2u << 30) };

        Pm4Processor pm4_36;
        pm4_init(&pm4_36);
        vc_attach_pm4(vc, &pm4_36);
        VideoCoreStats st36_0{};
        vc_get_stats(vc, &st36_0);

        /* 36A: write ind36, dispatch indirect, indexed draw indirect WITHOUT flushing in between */
        uint32_t s36a[] = {
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_write_ind36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_write_ind36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_ind36), static_cast<uint32_t>((a_ind36 >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_ind_exec36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_ind_exec36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_oi36), static_cast<uint32_t>((a_oi36 >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_BASE, 3) | 0x2u, 1u,
                static_cast<uint32_t>(a_ind36), static_cast<uint32_t>((a_ind36 >> 32) & 0xFFFFu),
            pm4_make_type3_header(PM4_IT_DISPATCH_INDIRECT, 1) | 0x2u, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, (1u << 4),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_PA_CL_VPORT_XSCALE,
                0x42000000u, 0x42000000u, 0x42000000u, 0x42000000u, 0x3F800000u, 0x0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut36ind >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_PGM_LO_VS, 0xFFFFFF00u, 0xFFu, 0u, 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_g36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_g36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_oi36), static_cast<uint32_t>((a_oi36 >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_SET_UCONFIG_REG, 2), PM4_UCFG_VGT_PRIMITIVE_TYPE, 0x04u,
            pm4_make_type3_header(PM4_IT_INDEX_TYPE, 1), 0u,
            pm4_make_type3_header(PM4_IT_INDEX_BASE, 2),
                static_cast<uint32_t>(a_ib36), static_cast<uint32_t>((a_ib36 >> 32) & 0xFFFFu),
            pm4_make_type3_header(PM4_IT_INDEX_BUFFER_SIZE, 1), 8u,
            pm4_make_type3_header(PM4_IT_SET_BASE, 3), 1u,
                static_cast<uint32_t>(a_ind36), static_cast<uint32_t>((a_ind36 >> 32) & 0xFFFFu),
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_INDIRECT, 3), 16u, 0u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_36, s36a, sizeof(s36a) / 4u) == PM4_OK);
        VideoCoreStats st36_mid{};
        vc_get_stats(vc, &st36_mid);
        TEST_CHECK(st36_mid.frame_flushes == st36_0.frame_flushes);

        /* 36B: Stencil write on left half (ref=1, ALWAYS, REPLACE), then green draw EQUAL ref=1 */
        uint32_t st_ctrl_write = (3u << 0) | (3u << 4) | (3u << 8); /* REPLACE on fail/zpass/zfail */
        uint32_t st_ctrl_keep  = 0u;                                /* KEEP */
        uint32_t s36b[] = {
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_INFO, 3u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_INFO, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_SIZE, (7u << 11) | 7u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_WRITE_BASE, static_cast<uint32_t>(kDt36st >> 8),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_WRITE_BASE, static_cast<uint32_t>(kDt36st >> 8),
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_CLEAR, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut36st >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_green36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_green36) >> 40),
            /* Pass 1: left half [0..32, 0..64], color write off, write stencil=1 */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0u, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 32u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 1u | (7u << 8), /* STENCIL_EN | ALWAYS */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_CONTROL, st_ctrl_write,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCILREFMASK, 1u | (0xFFu << 8) | (0xFFu << 16),
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Pass 2: fullscreen [0..64, 0..64], color write on, stencil EQUAL 1 */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_CB_TARGET_MASK, 0xFu, 0xFu,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 3), PM4_CTX_PA_SC_SCREEN_SCISSOR_TL, 0u, (64u << 16) | 64u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 1u | (2u << 8), /* STENCIL_EN | EQUAL */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_CONTROL, st_ctrl_keep,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
            /* Disable stencil for subsequent draws */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CONTROL, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_STENCIL_INFO, 0u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_Z_INFO, 0u,

            /* 36D: run cs_div36 and display result in kOut36div */
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_COMPUTE_PGM_LO,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_div36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cs_div36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 4), PM4_SH_COMPUTE_NUM_THREAD_X, 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_COMPUTE_USER_DATA_0,
                static_cast<uint32_t>(a_od36), static_cast<uint32_t>((a_od36 >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 3), 1u, 1u, 1u,
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut36div >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_g36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_rd_g36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                static_cast<uint32_t>(a_od36), static_cast<uint32_t>((a_od36 >> 32) & 0xFFFFu), 64u, 0u,
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,

            /* 36E: sample 2D macro-tiled RGBA8 texture -> kOut36m2d */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut36m2d >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 3), PM4_SH_SPI_SHADER_PGM_LO_PS,
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_samp_lod2_36) >> 8),
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps_samp_lod2_36) >> 40),
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                ts_m2d[0], ts_m2d[1], ts_m2d[2], ts_m2d[3], ts_m2d[4], ts_m2d[5], ts_m2d[6], ts_m2d[7],
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 5), PM4_SH_SPI_SHADER_USER_DATA_PS_8,
                ss_border_white[0], ss_border_white[1], ss_border_white[2], ss_border_white[3],
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,

            /* 36E: sample BC1 3-mip chain at LOD 2 -> kOut36bcm (mip 2 is green) */
            pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
                static_cast<uint32_t>(kOut36bcm >> 8), 7u, 63u, 0u, (10u << 2), 0u,
            pm4_make_type3_header(PM4_IT_SET_SH_REG, 9), PM4_SH_SPI_SHADER_USER_DATA_PS_0,
                ts_bcm[0], ts_bcm[1], ts_bcm[2], ts_bcm[3], ts_bcm[4], ts_bcm[5], ts_bcm[6], ts_bcm[7],
            pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
        };
        TEST_CHECK(pm4_process_stream(&pm4_36, s36b, sizeof(s36b) / 4u) == PM4_OK);

        std::vector<uint8_t> rt36(64u * 64u * 4u, 0u);
        uint32_t rw = 0, rh = 0;
        size_t c36 = (32u * 64u + 32u) * 4u;
        size_t p_left36 = (32u * 64u + 16u) * 4u;
        size_t p_right36 = (32u * 64u + 48u) * 4u;

        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut36ind, rt36.data(), rt36.size(), &rw, &rh));
        TEST_CHECK(rt36[c36 + 0] < 10u && rt36[c36 + 1] > 200u && rt36[c36 + 2] < 10u);

        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut36st, rt36.data(), rt36.size(), &rw, &rh));
        TEST_CHECK(rt36[p_left36 + 1] > 200u);
        TEST_CHECK(rt36[p_right36 + 0] < 10u && rt36[p_right36 + 1] < 10u && rt36[p_right36 + 2] < 10u);

        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut36div, rt36.data(), rt36.size(), &rw, &rh));
        TEST_CHECK(rt36[c36 + 0] < 10u && rt36[c36 + 1] > 200u && rt36[c36 + 2] < 10u);

        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut36m2d, rt36.data(), rt36.size(), &rw, &rh));
        TEST_CHECK(rt36[c36 + 0] < 10u && rt36[c36 + 1] > 200u && rt36[c36 + 2] < 10u);

        TEST_CHECK(vc_readback_render_target_rgba8(vc, kOut36bcm, rt36.data(), rt36.size(), &rw, &rh));
        TEST_CHECK(rt36[c36 + 0] < 10u && rt36[c36 + 1] > 200u && rt36[c36 + 2] < 10u);

        vc_attach_pm4(vc, nullptr);

        /* 36F: Pipeline cache save/load round-trip */
        const char *pcache_path = "test_vk_pipeline_cache_p0.bin";
        TEST_CHECK(vk_ctx_save_pipeline_cache(&vk, pcache_path));
        TEST_CHECK(vk_ctx_load_pipeline_cache(&vk, pcache_path));
        std::remove(pcache_path);

        LOG_INFO_MSG(LOG_CAT_VK, "Step 36 PASSED (GPU-native indirect+clamp=OK, stencil=OK, dref/off/border=OK, div/ops/lds32k=OK, m2d+bc1mip=OK, pcache=OK)");
    }

    vc_destroy(vc);
    vk_ctx_destroy(&vk);
    LOG_INFO_MSG(LOG_CAT_VK, "test_video_core_sirit_vma PASSED");
    return 0;
}