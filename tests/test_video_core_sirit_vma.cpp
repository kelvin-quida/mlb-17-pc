#include "core/log.h"
#include "gpu/gcn_decoder.h"
#include "gpu/gcn_recompiler.h"
#include "gpu/pm4.h"
#include "gpu/video_core.h"
#include "gpu/vk_context.h"
#include "gpu/vma_allocator.h"
#include "test_check.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static bool always_unmapped(void *ctx, uintptr_t addr, uint64_t size) {
    (void)ctx; (void)addr; (void)size;
    return false;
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
    TEST_CHECK(tps_out.used_textures_mask == 1u);
    TEST_CHECK(tps_out.tex_sgpr_base[0] == 0u && tps_out.samp_sgpr_base[0] == 8u);
    TEST_CHECK(tps_out.num_params_in == 1u);
    validate_spv(tps_out.spv_words, tps_out.spv_word_count, "tex_ps");
    gcn_graphics_output_destroy(&tps_out);

    /* 3. Opt-in real MLB 17 .FXBPS4 extraction & SPIR-V validation if game dump is present */
    const char *fxb_paths[2] = {
        "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_ISOLATE/SIMPLE.FXBPS4",
        "D:/mlb17/CUSA06387/PS4/SHADERS/BANK_STANDARD/SPRITE.FXBPS4"
    };
    for (int f = 0; f < 2; ++f) {
        FILE *fp = std::fopen(fxb_paths[f], "rb");
        if (!fp) continue;
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        size_t rd = std::fread(buf.data(), 1, buf.size(), fp);
        std::fclose(fp);
        TEST_CHECK(rd == buf.size());

        FxbShaderEntry entries[32]{};
        size_t n = fxbps4_extract_shaders(buf.data(), buf.size(), entries, 32);
        TEST_CHECK(n > 0);
        size_t ok_count = 0;
        for (size_t i = 0; i < n; ++i) {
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
        TEST_CHECK(ok_count == n);
        LOG_INFO_MSG(LOG_CAT_GCN, "FXBPS4 verified: %s (%zu/%zu shaders compiled + validated)",
                     fxb_paths[f], ok_count, n);
    }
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
    uint64_t tex_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tex_buf.data()));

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

    VideoCoreStats after{};
    vc_get_stats(vc, &after);
    TEST_CHECK(after.cb_resolves - before.cb_resolves == 1u);
    TEST_CHECK(after.bc_textures_uploaded - before.bc_textures_uploaded == 1u);
    TEST_CHECK(after.rt_texture_reuses - before.rt_texture_reuses == 1u);
    TEST_CHECK(after.shader_cache_hits - before.shader_cache_hits >= 1u);

    std::vector<uint8_t> rgba(64u * 64u * 4u);
    uint32_t rw = 0, rh = 0;
    TEST_CHECK(vc_readback_render_target_rgba8(vc, rt_disp, rgba.data(), rgba.size(), &rw, &rh));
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

    /* Test T# guard */
    uint32_t valid_t[8]{ 0x00100000u, 0, (255u) | (255u << 14), 0, 0, 0, 0, 0 };
    uint32_t w = 0, h = 0, m = 0; uint64_t base = 0, bytes = 0;
    TEST_CHECK(vc_validate_tsharp(vc, valid_t, 4, &base, &w, &h, &m, &bytes));
    TEST_CHECK(w == 256 && h == 256 && m == 1 && bytes == 256ULL * 256ULL * 4ULL);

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

    vc_destroy(vc);
    vk_ctx_destroy(&vk);
    LOG_INFO_MSG(LOG_CAT_VK, "test_video_core_sirit_vma PASSED");
    return 0;
}