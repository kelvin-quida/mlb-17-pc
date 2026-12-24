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
    TEST_CHECK(tps_out.used_textures_mask == 1u);
    TEST_CHECK(tps_out.tex_sgpr_base[0] == 0u && tps_out.samp_sgpr_base[0] == 8u);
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
    /* 8 KiB index buffer (>= kLargeBufCacheThreshold = 4096) to exercise persistent cache reuse. */
    std::vector<uint16_t> idx_buf(4096u, 0u);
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
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 4096u,
            static_cast<uint32_t>(ib_addr), static_cast<uint32_t>(ib_addr >> 32), 4096u, 0u
    };
    TEST_CHECK(pm4_process_stream(&pm4, depth_only, sizeof(depth_only) / sizeof(depth_only[0])) == PM4_OK);

    /* Draw 2: color + depth pass reusing the same 8 KiB index buffer from persistent cache */
    const uint32_t color_depth[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_CB_COLOR_CONTROL, 0x00CC0010u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 7), PM4_CTX_CB_COLOR0_BASE,
            static_cast<uint32_t>(rt_addr >> 8), 7u, 63u, 0u, (1u << 11) | (6u << 8) | (10u << 2), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_2, 5), 4096u,
            static_cast<uint32_t>(ib_addr), static_cast<uint32_t>(ib_addr >> 32), 4096u, 0u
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

    /* 7. End-to-end Bink-style multi-SSBO fetch shader (indirect V# + C#) + 3-plane YUV PS + BGRA_SRGB readback */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 7: test_bink_multi_ssbo_fetch_and_yuv_ps");
    test_bink_multi_ssbo_fetch_and_yuv_ps(vc);

    /* 8. Persistent large buffer cache reuse + depth-only & color+depth dynamic rendering */
    LOG_INFO_MSG(LOG_CAT_VK, "Step 8: test_large_buf_cache_and_depth_only_render");
    test_large_buf_cache_and_depth_only_render(vc);

    vc_destroy(vc);
    vk_ctx_destroy(&vk);
    LOG_INFO_MSG(LOG_CAT_VK, "test_video_core_sirit_vma PASSED");
    return 0;
}