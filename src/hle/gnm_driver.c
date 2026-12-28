#include "hle/gnm_driver.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/sync.h"
#include "hle/video_out.h"

#include <string.h>

static GnmDriverState *g_gnm = NULL;

void hle_gnm_init(GnmDriverState *state, Pm4Processor *pm4) {
    if (!state) return;
    memset(state, 0, sizeof(*state));
    state->pm4 = pm4;
    state->initialized = true;
}

void hle_gnm_attach(GnmDriverState *state) {
    g_gnm = state;
}

static uint32_t emit_type3_nopad(uint32_t *cmdbuf, uint32_t cap_dw, uint32_t opcode,
                                 const uint32_t *body, uint32_t body_dw) {
    uint32_t total = 1u + body_dw;
    if (!cmdbuf || cap_dw < total) return 0u;
    cmdbuf[0] = pm4_make_type3_header(opcode, body_dw);
    for (uint32_t i = 0; i < body_dw; ++i) {
        cmdbuf[1u + i] = body ? body[i] : 0u;
    }
    return total;
}

static void pad_type2_nops(uint32_t *cmdbuf, uint32_t written, uint32_t num_dw) {
    if (!cmdbuf || num_dw > 4096u) return;
    for (uint32_t i = written; i < num_dw; ++i) {
        cmdbuf[i] = pm4_make_type2_nop();
    }
}

static int32_t emit_type3_status(uint32_t *cmdbuf, uint32_t num_dw, uint32_t opcode,
                                 const uint32_t *body, uint32_t body_dw) {
    uint32_t written = emit_type3_nopad(cmdbuf, num_dw, opcode, body, body_dw);
    if (written == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pad_type2_nops(cmdbuf, written, num_dw);
    return ORBIS_OK;
}

static int32_t emit_type3_compute_status(uint32_t *cmdbuf, uint32_t num_dw, uint32_t opcode,
                                         const uint32_t *body, uint32_t body_dw) {
    uint32_t written = emit_type3_nopad(cmdbuf, num_dw, opcode, body, body_dw);
    if (written == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    cmdbuf[0] |= 0x2u; /* shaderType = 1 (compute) */
    pad_type2_nops(cmdbuf, written, num_dw);
    return ORBIS_OK;
}

static uint32_t emit_set_sh_reg_nopad(uint32_t *cmdbuf, uint32_t cap_dw, uint32_t reg, uint32_t val) {
    uint32_t body[2] = { reg & 0xFFFFu, val };
    return emit_type3_nopad(cmdbuf, cap_dw, PM4_IT_SET_SH_REG, body, 2);
}

static uint32_t emit_set_sh_reg_n_nopad(uint32_t *cmdbuf, uint32_t cap_dw, uint32_t reg,
                                        const uint32_t *vals, uint32_t count) {
    if (count == 0u || count > 16u) return 0u;
    uint32_t body[17];
    body[0] = reg & 0xFFFFu;
    for (uint32_t i = 0; i < count; ++i) body[1u + i] = vals[i];
    return emit_type3_nopad(cmdbuf, cap_dw, PM4_IT_SET_SH_REG, body, 1u + count);
}

static uint32_t emit_set_ctx_reg_nopad(uint32_t *cmdbuf, uint32_t cap_dw, uint32_t reg, uint32_t val) {
    uint32_t body[2] = { reg & 0xFFFFu, val };
    return emit_type3_nopad(cmdbuf, cap_dw, PM4_IT_SET_CONTEXT_REG, body, 2);
}

static uint32_t emit_set_ctx_reg_n_nopad(uint32_t *cmdbuf, uint32_t cap_dw, uint32_t reg,
                                         const uint32_t *vals, uint32_t count) {
    if (count == 0u || count > 16u) return 0u;
    uint32_t body[17];
    body[0] = reg & 0xFFFFu;
    for (uint32_t i = 0; i < count; ++i) body[1u + i] = vals[i];
    return emit_type3_nopad(cmdbuf, cap_dw, PM4_IT_SET_CONTEXT_REG, body, 1u + count);
}

/* ---- SDK 3.50 / 4.00 Initialization & State Emitters ----
 * These three return the number of dwords written (NOT ORBIS_OK). */
static PS4_ABI uint32_t gnm_draw_init_ctx_400(uint32_t *cmd, uint32_t num_dw) {
    return emit_set_ctx_reg_nopad(cmd, num_dw, 0x0000u, 0u);
}
static PS4_ABI uint32_t gnm_draw_init_hw_350(uint32_t *cmd, uint32_t num_dw) {
    return emit_set_ctx_reg_nopad(cmd, num_dw, 0x0001u, 0u);
}
static PS4_ABI uint32_t gnm_dispatch_init_hw(uint32_t *cmd, uint32_t num_dw) {
    return emit_set_sh_reg_nopad(cmd, num_dw, 0x0200u, 0u);
}

/* ---- Fixed-size state emitters (return ORBIS_OK=0 on success) ---- */
static PS4_ABI int32_t gnm_set_vgt_control(uint32_t *cmd, uint32_t num_dw,
                                           uint32_t prim_group_sz, uint32_t partial_vs, uint32_t switch_w) {
    (void)partial_vs; (void)switch_w;
    uint32_t body[2] = { 0x02AAu, prim_group_sz };
    return emit_type3_status(cmd, num_dw, PM4_IT_SET_CONTEXT_REG, body, 2);
}
static PS4_ABI int32_t gnm_reset_vgt_control(uint32_t *cmd, uint32_t num_dw) {
    uint32_t body[2] = { 0x02AAu, 128u };
    return emit_type3_status(cmd, num_dw, PM4_IT_SET_CONTEXT_REG, body, 2);
}
static PS4_ABI int32_t gnm_set_gs_ring_sizes(uint32_t esgs, uint32_t gsvs) {
    (void)esgs; (void)gsvs;
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_set_wave_limits(uint32_t pipe_id, const void *multipliers) {
    /* eboot.bin passes (pipe_id, &multipliers), NOT a command buffer pointer. */
    (void)pipe_id; (void)multipliers;
    return ORBIS_OK;
}

/* ---- Shader Binding Emitters (PS4 StageRegisters ABI, return ORBIS_OK=0) ---- */
static int32_t emit_stage_ptr_2(uint32_t *cmd, uint32_t num_dw, uint32_t reg_base, const void *sh_regs) {
    if (!cmd || num_dw < 4u) return ORBIS_KERNEL_ERROR_EINVAL;
    uint32_t vals[2] = { 0u, 0u };
    if (sh_regs) {
        const uint32_t *r = (const uint32_t *)sh_regs;
        vals[0] = r[0];
        vals[1] = r[1];
    }
    uint32_t w = emit_set_sh_reg_n_nopad(cmd, num_dw, reg_base, vals, 2u);
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pad_type2_nops(cmd, w, num_dw);
    return ORBIS_OK;
}

static PS4_ABI int32_t gnm_set_vs(uint32_t *c, uint32_t n, const void *sh, uint32_t mod) {
    if (!c) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!sh) {
        uint32_t vals[2] = { 0u, 0u };
        uint32_t w = emit_set_sh_reg_n_nopad(c, n, 0x0048u, vals, 2u);
        if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
        pad_type2_nops(c, w, n);
        return ORBIS_OK;
    }
    if (n < 15u) return ORBIS_KERNEL_ERROR_EINVAL;
    const uint32_t *r = (const uint32_t *)sh;
    uint32_t pos = 0u;
    uint32_t sh_vals[4] = { r[0], r[1], r[2] | mod, r[3] };
    uint32_t w;
    w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0048u, sh_vals, 4u);
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01B1u, r[4]); /* SPI_VS_OUT_CONFIG */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01C3u, r[5]); /* SPI_SHADER_POS_FORMAT */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x0207u, r[6]); /* PA_CL_VS_OUT_CNTL */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    pad_type2_nops(c, pos, n);
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_update_vs(uint32_t *c, uint32_t n, const void *sh, uint32_t mod) {
    return gnm_set_vs(c, n, sh, mod);
}

static PS4_ABI int32_t gnm_set_ps_350(uint32_t *c, uint32_t n, const void *sh) {
    if (!c) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!sh) {
        if (n < 7u) return ORBIS_KERNEL_ERROR_EINVAL;
        uint32_t pos = 0u;
        uint32_t vals[2] = { 0u, 0u };
        uint32_t w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0008u, vals, 2u);
        if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
        pos += w;
        w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01C5u, 0u);
        if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
        pos += w;
        pad_type2_nops(c, pos, n);
        return ORBIS_OK;
    }
    if (n < 26u) return ORBIS_KERNEL_ERROR_EINVAL;
    const uint32_t *r = (const uint32_t *)sh;
    uint32_t pos = 0u;
    uint32_t w;
    w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0008u, &r[0], 4u); /* PGM_LO/HI/RSRC1/RSRC2_PS */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_n_nopad(c + pos, n - pos, 0x01C4u, &r[4], 2u); /* Z_FORMAT, COL_FORMAT */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_n_nopad(c + pos, n - pos, 0x01B3u, &r[6], 2u); /* PS_INPUT_ENA, PS_INPUT_ADDR */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01B6u, r[8]);        /* SPI_PS_IN_CONTROL */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01B8u, r[9]);        /* SPI_BARYC_CNTL */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x0203u, r[10]);       /* DB_SHADER_CONTROL */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x008Fu, r[11]);       /* CB_SHADER_MASK */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    pad_type2_nops(c, pos, n);
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_update_ps_350(uint32_t *c, uint32_t n, const void *sh) {
    return gnm_set_ps_350(c, n, sh);
}

static PS4_ABI int32_t gnm_set_cs_mod(uint32_t *c, uint32_t n, const void *sh, uint32_t mod) {
    if (!c) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!sh) {
        uint32_t vals[2] = { 0u, 0u };
        uint32_t w = emit_set_sh_reg_n_nopad(c, n, 0x020Cu, vals, 2u);
        if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
        pad_type2_nops(c, w, n);
        return ORBIS_OK;
    }
    if (n < 13u) return ORBIS_KERNEL_ERROR_EINVAL;
    const uint32_t *r = (const uint32_t *)sh;
    uint32_t pos = 0u;
    uint32_t w;
    w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x020Cu, &r[0], 2u); /* COMPUTE_PGM_LO/HI */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    uint32_t rsrc[2] = { r[2] | mod, r[3] };
    w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0212u, rsrc, 2u);  /* COMPUTE_PGM_RSRC1/2 */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0207u, &r[4], 3u); /* COMPUTE_NUM_THREAD_X/Y/Z */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    pad_type2_nops(c, pos, n);
    return ORBIS_OK;
}

static PS4_ABI int32_t gnm_set_es(uint32_t *c, uint32_t n, const void *sh, uint32_t mod) { (void)mod; if (g_gnm && sh) g_gnm->es_binds++; return emit_stage_ptr_2(c, n, 0x00C8u, sh); }
static PS4_ABI int32_t gnm_set_gs(uint32_t *c, uint32_t n, const void *sh) { if (g_gnm && sh) g_gnm->gs_binds++; return emit_stage_ptr_2(c, n, 0x0088u, sh); }
static PS4_ABI int32_t gnm_update_gs(uint32_t *c, uint32_t n, const void *sh) { if (g_gnm && sh) g_gnm->gs_binds++; return emit_stage_ptr_2(c, n, 0x0088u, sh); }
static PS4_ABI int32_t gnm_set_hs(uint32_t *c, uint32_t n, const void *sh, const void *t) { (void)t; if (g_gnm && sh) g_gnm->hs_binds++; return emit_stage_ptr_2(c, n, 0x0108u, sh); }
static PS4_ABI int32_t gnm_update_hs(uint32_t *c, uint32_t n, const void *sh, const void *t) { (void)t; if (g_gnm && sh) g_gnm->hs_binds++; return emit_stage_ptr_2(c, n, 0x0108u, sh); }
static PS4_ABI int32_t gnm_set_ls(uint32_t *c, uint32_t n, const void *sh, uint32_t mod) { (void)mod; if (g_gnm && sh) g_gnm->ls_binds++; return emit_stage_ptr_2(c, n, 0x0148u, sh); }

static PS4_ABI int32_t gnm_set_emb_vs(uint32_t *c, uint32_t n, uint32_t id, uint32_t mod) {
    if (!c || n < 9u) return ORBIS_KERNEL_ERROR_EINVAL;
    uint32_t vals[4] = { 0xFFFFFF00u | (id & 0xFFu), 0xFFu, mod, 0u };
    uint32_t pos = 0u;
    uint32_t w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0048u, vals, 4u);
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01C3u, 4u); /* SPI_SHADER_POS_FORMAT */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    pad_type2_nops(c, pos, n);
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_set_emb_ps(uint32_t *c, uint32_t n, uint32_t id) {
    if (!c || n < 12u) return ORBIS_KERNEL_ERROR_EINVAL;
    uint32_t vals[4] = { 0xFFFFFF00u | (id & 0xFFu), 0xFFu, 0u, 0u };
    uint32_t pos = 0u;
    uint32_t w = emit_set_sh_reg_n_nopad(c + pos, n - pos, 0x0008u, vals, 4u);
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x01C5u, 4u); /* SPI_SHADER_COL_FORMAT */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    w = emit_set_ctx_reg_nopad(c + pos, n - pos, 0x008Fu, 0xFu); /* CB_SHADER_MASK */
    if (w == 0u) return ORBIS_KERNEL_ERROR_EINVAL;
    pos += w;
    pad_type2_nops(c, pos, n);
    return ORBIS_OK;
}

/* ---- Draw & Dispatch Emitters (return ORBIS_OK=0 on success) ---- */
static PS4_ABI int32_t gnm_draw_index(uint32_t *c, uint32_t n, uint32_t count, const void *idx_addr,
                                      uint32_t flags, uint32_t type) {
    (void)type;
    uint64_t a = (uint64_t)(uintptr_t)idx_addr;
    uint32_t body[5] = { count, (uint32_t)a, (uint32_t)(a >> 32), count, flags };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_2, body, 5);
}
static PS4_ABI int32_t gnm_draw_index_auto(uint32_t *c, uint32_t n, uint32_t count, uint32_t flags) {
    uint32_t body[2] = { count, flags };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_AUTO, body, 2);
}
static PS4_ABI int32_t gnm_draw_index_offset(uint32_t *c, uint32_t n, uint32_t off, uint32_t count, uint32_t flags) {
    uint32_t body[3] = { off, flags, count };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_OFFSET, body, 3);
}
static PS4_ABI int32_t gnm_draw_index_multi_inst(uint32_t *c, uint32_t n, uint32_t count,
                                                 uint32_t inst, const void *idx_addr) {
    uint64_t a = (uint64_t)(uintptr_t)idx_addr;
    uint32_t body[5] = { count, (uint32_t)a, (uint32_t)(a >> 32), count, inst };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_2, body, 5);
}
static PS4_ABI int32_t gnm_draw_indirect(uint32_t *c, uint32_t n, uint32_t off, uint32_t stage) {
    uint32_t body[3] = { off, stage, 0u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_index_indirect(uint32_t *c, uint32_t n, uint32_t off, uint32_t stage) {
    uint32_t body[3] = { off, stage, 0u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_indirect_multi(uint32_t *c, uint32_t n, uint32_t off, uint32_t max_cnt) {
    uint32_t body[3] = { off, max_cnt, 0u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_index_indirect_multi(uint32_t *c, uint32_t n, uint32_t off, uint32_t max_cnt) {
    uint32_t body[3] = { off, max_cnt, 0u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_indirect_count_multi(uint32_t *c, uint32_t n, uint32_t off, uint32_t max_cnt) {
    uint32_t body[3] = { off, max_cnt, 1u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_index_indirect_count_multi(uint32_t *c, uint32_t n, uint32_t off, uint32_t max_cnt) {
    uint32_t body[3] = { off, max_cnt, 1u };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_INDIRECT, body, 3);
}
static PS4_ABI int32_t gnm_draw_opaque_auto(uint32_t *c, uint32_t n, uint32_t flags) {
    uint32_t body[2] = { 0u, flags };
    return emit_type3_status(c, n, PM4_IT_DRAW_INDEX_AUTO, body, 2);
}
static PS4_ABI int32_t gnm_dispatch_direct(uint32_t *c, uint32_t n, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t flags) {
    uint32_t body[4] = { gx, gy, gz, flags };
    return emit_type3_compute_status(c, n, PM4_IT_DISPATCH_DIRECT, body, 4);
}
static PS4_ABI int32_t gnm_dispatch_indirect(uint32_t *c, uint32_t n, uint32_t off, uint32_t flags) {
    uint32_t body[2] = { off, flags };
    return emit_type3_compute_status(c, n, PM4_IT_DISPATCH_INDIRECT, body, 2);
}
static PS4_ABI int32_t gnm_dispatch_indirect_mec(uint32_t *c, uint32_t n, const void *addr, uint32_t flags) {
    uint64_t a = (uint64_t)(uintptr_t)addr;
    uint32_t body[3] = { (uint32_t)a, (uint32_t)(a >> 32), flags };
    return emit_type3_compute_status(c, n, PM4_IT_DISPATCH_INDIRECT, body, 3);
}

/* ---- Markers, Wait & Mip Stats (return ORBIS_OK=0 on success) ---- */
static PS4_ABI int32_t gnm_nop_marker(uint32_t *c, uint32_t n, const char *s) {
    diag_gpu_record_marker(s, true);
    uint32_t body[1] = { 0x68750001u };
    return emit_type3_status(c, n, PM4_IT_NOP, body, 1);
}
static PS4_ABI int32_t gnm_pop_marker(uint32_t *c, uint32_t n) {
    diag_gpu_record_marker(NULL, false);
    uint32_t body[1] = { 0x68750002u };
    return emit_type3_status(c, n, PM4_IT_NOP, body, 1);
}
static PS4_ABI int32_t gnm_color_marker(uint32_t *c, uint32_t n, const char *s, uint32_t argb) {
    (void)s;
    uint32_t body[1] = { argb };
    return emit_type3_status(c, n, PM4_IT_NOP, body, 1);
}
static PS4_ABI int32_t gnm_dingdong_marker(uint32_t *c, uint32_t n, const char *s) {
    return gnm_nop_marker(c, n, s);
}
static PS4_ABI int32_t gnm_thread_trace_marker(uint32_t *c, uint32_t n, uint32_t val) {
    uint32_t body[1] = { val };
    return emit_type3_status(c, n, PM4_IT_NOP, body, 1);
}
static PS4_ABI int32_t gnm_wait_flip_done(uint32_t *c, uint32_t n, int32_t vo_handle, int32_t disp_idx) {
    uint32_t body[2] = { (uint32_t)vo_handle, (uint32_t)disp_idx };
    return emit_type3_status(c, n, PM4_IT_WAIT_REG_MEM, body, 2);
}
static PS4_ABI int32_t gnm_setup_mip_stats(uint32_t *c, uint32_t n, void *dst, uint32_t flags) {
    (void)flags;
    uint64_t a = (uint64_t)(uintptr_t)dst;
    uint32_t body[3] = { (uint32_t)a, (uint32_t)(a >> 32), 1u };
    return emit_type3_status(c, n, PM4_IT_GET_LOD_STATS, body, 3);
}
static PS4_ABI int32_t gnm_disable_mip_stats(uint32_t *c, uint32_t n) {
    return gnm_pop_marker(c, n);
}
static PS4_ABI int32_t gnm_request_mip_stats(uint32_t *c, uint32_t n, void *dst, uint32_t flags) {
    if (g_gnm) g_gnm->mip_stats_reports++;
    return gnm_setup_mip_stats(c, n, dst, flags);
}

/* ---- Command Submission & Flips ---- */
static int32_t submit_dcb_array(uint32_t count, const void *const *dcbs, const uint32_t *sizes_bytes) {
    if (!g_gnm || !g_gnm->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    if (count > 0 && (!dcbs || !sizes_bytes)) return ORBIS_KERNEL_ERROR_EINVAL;

    g_gnm->last_dcb_count = count;
    if (count > g_gnm->max_dcb_count) {
        g_gnm->max_dcb_count = count;
    }

    if (g_gnm->pm4) {
        uint64_t eop_before = g_gnm->pm4->stats.eop_events;
        for (uint32_t i = 0; i < count; ++i) {
            if (!dcbs[i] || sizes_bytes[i] == 0) continue;
            Pm4Result pr = pm4_process_stream(g_gnm->pm4,
                                              (const uint32_t *)dcbs[i],
                                              sizes_bytes[i] / 4u);
            if (pr != PM4_OK) {
                g_gnm->submit_errors++;
                LOG_ERROR_MSG(LOG_CAT_PM4,
                              "PM4 submit[%u/%u] failed: rc=%d hdr=0x%08x pos=%u/%u",
                              i, count, (int)pr,
                              g_gnm->pm4->last_err_hdr,
                              g_gnm->pm4->last_err_pos,
                              g_gnm->pm4->last_err_dw);
                continue;
            }
        }
        if (g_gnm->pm4->stats.eop_events > eop_before && g_gnm->eop_equeue) {
            (void)hle_equeue_trigger_user_event(g_gnm->eop_equeue,
                                                g_gnm->eop_event_id,
                                                g_gnm->eop_event_udata);
        }
    }
    g_gnm->submit_count++;
    diag_gpu_record_gnm_submit(count, false);
    return ORBIS_OK;
}

static PS4_ABI int32_t gnm_submit(uint32_t count, const void *const *dcbs, const uint32_t *dcb_sz,
                                  const void *const *ccbs, const uint32_t *ccb_sz) {
    (void)ccbs; (void)ccb_sz;
    LOG_DEBUG_MSG(LOG_CAT_PM4, "sceGnmSubmitCommandBuffers(count=%u)", count);
    return submit_dcb_array(count, dcbs, dcb_sz);
}
static PS4_ABI int32_t gnm_submit_and_flip(uint32_t count, const void *const *dcbs, const uint32_t *dcb_sz,
                                           const void *const *ccbs, const uint32_t *ccb_sz,
                                           int32_t vo_handle, int32_t buf_idx, int32_t flip_mode, int64_t flip_arg) {
    (void)ccbs; (void)ccb_sz; (void)flip_mode;
    LOG_DEBUG_MSG(LOG_CAT_PM4,
                  "sceGnmSubmitAndFlipCommandBuffers(count=%u vo=%d buf=%d arg=%lld)",
                  count, vo_handle, buf_idx, (long long)flip_arg);
    int32_t rc = submit_dcb_array(count, dcbs, dcb_sz);
    if (rc != ORBIS_OK) return rc;
    g_gnm->submit_flip_count++;
    return hle_video_out_do_flip(vo_handle, buf_idx, flip_arg);
}
static PS4_ABI int32_t gnm_submit_done(void) { return ORBIS_OK; }
static PS4_ABI int32_t gnm_req_flip_and_done(int32_t vo_handle, int32_t buf_idx, int32_t mode, int64_t arg) {
    (void)mode;
    LOG_DEBUG_MSG(LOG_CAT_PM4,
                  "sceGnmRequestFlipAndSubmitDone(vo=%d buf=%d arg=%lld)",
                  vo_handle, buf_idx, (long long)arg);
    return hle_video_out_do_flip(vo_handle, buf_idx, arg);
}
static PS4_ABI int32_t gnm_are_submits_allowed(void) { return 1; }
static PS4_ABI void gnm_flush_garlic(void) {
    DIAG_API_TRACK("libSceGnmDriver", "sceGnmFlushGarlic", DIAG_API_STUB, 0);
}

/* ---- Compute Queues ---- */
static PS4_ABI int32_t gnm_map_compute_queue_prio(uint32_t pipe_id, uint32_t queue_id,
                                                  void *ring_base, uint32_t ring_sz_dw,
                                                  uint32_t *read_ptr, uint32_t prio) {
    if (!g_gnm || !ring_base || ring_sz_dw == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    for (uint32_t i = 0; i < GNM_MAX_COMPUTE_QUEUES; ++i) {
        if (!g_gnm->queues[i].mapped) {
            GnmComputeQueue *q = &g_gnm->queues[i];
            q->mapped = true;
            q->pipe_id = pipe_id;
            q->queue_id = queue_id;
            q->priority = prio;
            q->ring_base = ring_base;
            q->ring_size_dw = ring_sz_dw;
            q->read_ptr = read_ptr;
            q->ding_dongs = 0;
            return (int32_t)(i + 1);
        }
    }
    return ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t gnm_map_compute_queue(uint32_t pipe_id, uint32_t queue_id,
                                             void *ring_base, uint32_t ring_sz_dw,
                                             uint32_t *read_ptr) {
    return gnm_map_compute_queue_prio(pipe_id, queue_id, ring_base, ring_sz_dw, read_ptr, 0);
}
static PS4_ABI void gnm_unmap_compute_queue(uint32_t vqueue_id) {
    if (!g_gnm || vqueue_id == 0 || vqueue_id > GNM_MAX_COMPUTE_QUEUES) return;
    memset(&g_gnm->queues[vqueue_id - 1], 0, sizeof(GnmComputeQueue));
}
static PS4_ABI void gnm_ding_dong(uint32_t vqueue_id, uint32_t offset_dw) {
    if (!g_gnm || vqueue_id == 0 || vqueue_id > GNM_MAX_COMPUTE_QUEUES) return;
    GnmComputeQueue *q = &g_gnm->queues[vqueue_id - 1];
    if (!q->mapped) return;
    q->ding_dongs++;
    if (q->read_ptr) *q->read_ptr = offset_dw;
    DIAG_API_TRACK("libSceGnmDriver", "sceGnmDingDong", DIAG_API_PARTIAL, offset_dw);
}

/* ---- SDK 4.00 Workload Streams ---- */
static PS4_ABI int32_t gnm_create_workload(const char *name, uint32_t *out_stream) {
    if (!g_gnm || !out_stream) return ORBIS_KERNEL_ERROR_EINVAL;
    for (uint32_t i = 0; i < GNM_MAX_WORKLOAD_STREAMS; ++i) {
        if (!g_gnm->workloads[i].active) {
            g_gnm->workloads[i].active = true;
            g_gnm->workloads[i].in_workload = false;
            g_gnm->workloads[i].submit_count = 0;
            if (name) strncpy(g_gnm->workloads[i].name, name, sizeof(g_gnm->workloads[i].name) - 1);
            *out_stream = i + 1;
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t gnm_destroy_workload(uint32_t stream) {
    if (!g_gnm || stream == 0 || stream > GNM_MAX_WORKLOAD_STREAMS ||
        !g_gnm->workloads[stream - 1].active) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    memset(&g_gnm->workloads[stream - 1], 0, sizeof(GnmWorkloadStream));
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_begin_workload(uint64_t *wl_id, uint32_t stream) {
    if (!g_gnm || !wl_id || stream == 0 || stream > GNM_MAX_WORKLOAD_STREAMS ||
        !g_gnm->workloads[stream - 1].active) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    g_gnm->workloads[stream - 1].in_workload = true;
    *wl_id = (uint64_t)stream;
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_end_workload(uint64_t wl_id) {
    if (!g_gnm || wl_id == 0 || wl_id > GNM_MAX_WORKLOAD_STREAMS) return ORBIS_KERNEL_ERROR_EINVAL;
    g_gnm->workloads[wl_id - 1].in_workload = false;
    return ORBIS_OK;
}
static PS4_ABI int32_t gnm_submit_for_workload(uint64_t wl_id, uint32_t count,
                                               const void *const *dcbs, const uint32_t *dcb_sz,
                                               const void *const *ccbs, const uint32_t *ccb_sz) {
    (void)ccbs; (void)ccb_sz;
    if (!g_gnm || wl_id == 0 || wl_id > GNM_MAX_WORKLOAD_STREAMS) return ORBIS_KERNEL_ERROR_EINVAL;
    g_gnm->workloads[wl_id - 1].submit_count++;
    return submit_dcb_array(count, dcbs, dcb_sz);
}
static PS4_ABI int32_t gnm_submit_and_flip_for_workload(uint64_t wl_id, uint32_t count,
                                                        const void *const *dcbs, const uint32_t *dcb_sz,
                                                        const void *const *ccbs, const uint32_t *ccb_sz,
                                                        int32_t vo_handle, int32_t buf_idx, int32_t mode, int64_t arg) {
    (void)wl_id;
    return gnm_submit_and_flip(count, dcbs, dcb_sz, ccbs, ccb_sz, vo_handle, buf_idx, mode, arg);
}
static PS4_ABI int32_t gnm_req_flip_for_workload(uint64_t wl_id, int32_t vo_handle, int32_t buf_idx,
                                                 int32_t mode, int64_t arg) {
    (void)wl_id;
    return gnm_req_flip_and_done(vo_handle, buf_idx, mode, arg);
}
static PS4_ABI void gnm_ding_dong_for_workload(uint64_t wl_id, uint32_t vqueue_id, uint32_t off) {
    (void)wl_id;
    gnm_ding_dong(vqueue_id, off);
}

/* ---- EQ Events, Hardware Queries & Razor ---- */
static PS4_ABI int32_t gnm_add_eq_event(HleEqueue *eq, uint32_t event_type, void *udata) {
    uintptr_t eid = (uintptr_t)(0x474E0000u + event_type);
    if (g_gnm && event_type == 0x40u) {
        g_gnm->eop_equeue = eq;
        g_gnm->eop_event_id = eid;
        g_gnm->eop_event_udata = udata;
    }
    return hle_equeue_add_user_event(eq, eid, udata);
}
static PS4_ABI int32_t gnm_del_eq_event(HleEqueue *eq, uint32_t event_type) {
    if (g_gnm && event_type == 0x40u && g_gnm->eop_equeue == eq) {
        g_gnm->eop_equeue = NULL;
        g_gnm->eop_event_id = 0;
        g_gnm->eop_event_udata = NULL;
    }
    return hle_equeue_delete_user_event(eq, (uintptr_t)(0x474E0000u + event_type));
}
static PS4_ABI int32_t gnm_get_eq_event_type(const HleKevent *ev) {
    return ev ? (int32_t)(ev->ident & 0xFFFFu) : -1;
}
static PS4_ABI uint64_t gnm_get_eq_timestamp(const HleKevent *ev) {
    (void)ev;
    return plat_tsc_read();
}
static PS4_ABI uint32_t gnm_get_num_tca_units(void) { return 2u; }
static PS4_ABI uint32_t gnm_logical_cu_to_phys(uint32_t se, uint32_t cu) { (void)se; return cu; }
static PS4_ABI uint32_t gnm_logical_cu_mask_to_phys(uint32_t se, uint32_t mask) { (void)se; return mask; }
static PS4_ABI uint32_t gnm_get_offchip_tess_buf_size(void) { return 0x400000u; }
static PS4_ABI uint64_t gnm_get_tess_factor_ring_base(void) { return g_gnm ? g_gnm->tess_ring_base : 0u; }
static PS4_ABI const void *gnm_get_shader_prog_base(const void *sh) { return sh; }
static PS4_ABI int32_t gnm_get_shader_status(const void *sh) { return sh ? 0 : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI const void *gnm_get_last_waited_addr(void) { return g_gnm ? g_gnm->last_waited_addr : NULL; }
static PS4_ABI uint64_t gnm_get_prot_fault_ts(void) { return 0u; }
static PS4_ABI int32_t gnm_get_gpu_block_status(int32_t b, uint32_t *out) { (void)b; if (out) *out = 0; return 0; }
static PS4_ABI int32_t gnm_get_gpu_info_status(int32_t b, uint32_t *out) { (void)b; if (out) *out = 0; return 0; }
static PS4_ABI int32_t gnm_debug_hw_status(int32_t flag) { (void)flag; return 0; }
static PS4_ABI int32_t gnm_zero_flag(void) { return 0; }
static PS4_ABI void gnm_razor_capture_imm(uint32_t num_frames, const char *path) { (void)num_frames; (void)path; }

size_t hle_register_gnm_driver_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct {
        const char *nid;
        const char *name;
        void *fn;
        uint32_t extra_flags;
    } defs[] = {
        { "+AFvOEXrKJk", "sceGnmSetEmbeddedVsShader",                  (void *)&gnm_set_emb_vs, 0 },
        { "+xuDhxlWRPg", "sceGnmSetupMipStatsReport",                  (void *)&gnm_setup_mip_stats, NID_SYM_PARTIAL },
        { "0BzLGljcwBo", "sceGnmDispatchDirect",                       (void *)&gnm_dispatch_direct, 0 },
        { "1qXLHIpROPE", "sceGnmInsertWaitFlipDone",                   (void *)&gnm_wait_flip_done, NID_SYM_PARTIAL },
        { "26PM5Mzl8zc", "sceGnmLogicalCuIndexToPhysicalCuIndex",      (void *)&gnm_logical_cu_to_phys, 0 },
        { "29oKvKXzEZo", "sceGnmMapComputeQueue",                      (void *)&gnm_map_compute_queue, NID_SYM_PARTIAL },
        { "4v+otIIdjqg", "sceGnmDrawIndirect",                         (void *)&gnm_draw_indirect, NID_SYM_PARTIAL },
        { "5q95ravnueg", "sceGnmDrawIndexIndirectMulti",               (void *)&gnm_draw_index_indirect_multi, NID_SYM_PARTIAL },
        { "5uFKckiJYRM", "sceGnmSetPsShader350",                       (void *)&gnm_set_ps_350, 0 },
        { "5udAm+6boVg", "sceGnmCreateWorkloadStream",                 (void *)&gnm_create_workload, 0 },
        { "6YRHhh5mHCs", "sceGnmRequestFlipAndSubmitDoneForWorkload",  (void *)&gnm_req_flip_for_workload, 0 },
        { "7qZVNgEu+SY", "sceGnmInsertPopMarker",                      (void *)&gnm_pop_marker, 0 },
        { "A+uGq+3KFtQ", "sceGnmMapComputeQueueWithPriority",          (void *)&gnm_map_compute_queue_prio, NID_SYM_PARTIAL },
        { "ArSg-TGinhk", "sceGnmUnmapComputeQueue",                    (void *)&gnm_unmap_compute_queue, 0 },
        { "ED9-Fjr8Ta4", "sceGnmDrawIndexIndirect",                    (void *)&gnm_draw_index_indirect, NID_SYM_PARTIAL },
        { "FFVZcCu3zWU", "sceGnmGetOffChipTessellationBufferSize",     (void *)&gnm_get_offchip_tess_buf_size, 0 },
        { "FUHG8sQ3R58", "sceGnmSetEsShader",                          (void *)&gnm_set_es, NID_SYM_PARTIAL },
        { "Fa3x75OOLRA", "sceGnmEndWorkload",                          (void *)&gnm_end_workload, 0 },
        { "GGsn7jMTxw4", "sceGnmDrawIndexAuto",                        (void *)&gnm_draw_index_auto, 0 },
        { "GNlx+y7xPdE", "sceGnmUpdateHsShader",                       (void *)&gnm_update_hs, NID_SYM_PARTIAL },
        { "Ga6r7H6Y0RI", "sceGnmSubmitAndFlipCommandBuffersForWorkload", (void *)&gnm_submit_and_flip_for_workload, 0 },
        { "H7-fgvEutM0", "sceGnmGetEqTimeStamp",                       (void *)&gnm_get_eq_timestamp, 0 },
        { "HHo1BAljZO8", "sceGnmDisableMipStatsReport",                (void *)&gnm_disable_mip_stats, NID_SYM_PARTIAL },
        { "HlTPoZ-oY7Y", "sceGnmDrawIndex",                            (void *)&gnm_draw_index, 0 },
        { "KnldROUkWJY", "sceGnmGetNumTcaUnits",                       (void *)&gnm_get_num_tca_units, 0 },
        { "Kx-h-nWQJ8A", "sceGnmSetCsShaderWithModifier",              (void *)&gnm_set_cs_mod, 0 },
        { "MYRtYhojKdA", "sceGnmResetVgtControl",                      (void *)&gnm_reset_vgt_control, 0 },
        { "NfvOrNzy6sk", "sceGnmInsertDingDongMarker",                 (void *)&gnm_dingdong_marker, NID_SYM_STUB },
        { "PVT+fuoS9gU", "sceGnmDeleteEqEvent",                        (void *)&gnm_del_eq_event, 0 },
        { "R6z1xM3pW-w", "sceGnmDriverTraceInProgress",                (void *)&gnm_zero_flag, 0 },
        { "RU74kek-N0c", "sceGnmLogicalCuMaskToPhysicalCuMask",        (void *)&gnm_logical_cu_mask_to_phys, 0 },
        { "TLV4mswiZ4A", "sceGnmDriverCaptureInProgress",              (void *)&gnm_zero_flag, 0 },
        { "UJwNuMBcUAk", "sceGnmSetGsShader",                          (void *)&gnm_set_gs, NID_SYM_PARTIAL },
        { "URDgJcXhQOs", "sceGnmInsertThreadTraceMarker",              (void *)&gnm_thread_trace_marker, NID_SYM_STUB },
        { "UoYY0DWMC0U", "sceGnmGetEqEventType",                       (void *)&gnm_get_eq_event_type, 0 },
        { "UtObDRQiGbs", "sceGnmDestroyWorkloadStream",                (void *)&gnm_destroy_workload, 0 },
        { "V31V01UiScY", "sceGnmUpdateVsShader",                       (void *)&gnm_update_vs, 0 },
        { "VJNjFtqiF5w", "sceGnmSetHsShader",                          (void *)&gnm_set_hs, NID_SYM_PARTIAL },
        { "W1Etj-jlW7Y", "sceGnmInsertPushMarker",                     (void *)&gnm_nop_marker, 0 },
        { "X9Omw9dwv5M", "sceGnmSetEmbeddedPsShader",                  (void *)&gnm_set_emb_ps, 0 },
        { "XiyzNZ9J4nQ", "sceGnmSetWaveLimitMultipliers",              (void *)&gnm_set_wave_limits, NID_SYM_STUB },
        { "Z43vKp5k7r0", "sceGnmDispatchIndirect",                     (void *)&gnm_dispatch_indirect, NID_SYM_PARTIAL },
        { "aPIZJTXC+cU", "sceGnmInsertPushColorMarker",                (void *)&gnm_color_marker, 0 },
        { "aj3L-iaFmyk", "sceGnmInsertSetColorMarker",                 (void *)&gnm_color_marker, 0 },
        { "b08AgtPlHPg", "sceGnmAreSubmitsAllowed",                    (void *)&gnm_are_submits_allowed, 0 },
        { "b0xyllnVY-I", "sceGnmAddEqEvent",                           (void *)&gnm_add_eq_event, 0 },
        { "bX5IbRvECXk", "sceGnmDingDong",                             (void *)&gnm_ding_dong, NID_SYM_PARTIAL },
        { "byXlqupd8cE", "sceGnmDingDongForWorkload",                  (void *)&gnm_ding_dong_for_workload, NID_SYM_PARTIAL },
        { "cFCp0NX8wf0", "sceGnmSetVgtControl",                        (void *)&gnm_set_vgt_control, 0 },
        { "cUCo8OvArrw", "sceGnmDrawIndirectCountMulti",               (void *)&gnm_draw_indirect_count_multi, NID_SYM_PARTIAL },
        { "d88anrgNoKY", "sceGnmDriverTriggerCapture",                 (void *)&gnm_zero_flag, NID_SYM_STUB },
        { "f33OrruQYbM", "sceRazorIsLoaded",                           (void *)&gnm_zero_flag, 0 },
        { "f5QQLp9rzGk", "sceGnmDrawIndirectMulti",                    (void *)&gnm_draw_indirect_multi, NID_SYM_PARTIAL },
        { "f85orjx7qts", "sceGnmRequestMipStatsReportAndReset",        (void *)&gnm_request_mip_stats, NID_SYM_PARTIAL },
        { "fzJdEihTFV4", "sceGnmGetProtectionFaultTimeStamp",          (void *)&gnm_get_prot_fault_ts, NID_SYM_STUB },
        { "gAhCn6UiU4Y", "sceGnmSetVsShader",                          (void *)&gnm_set_vs, 0 },
        { "gObODli-OH8", "sceGnmRequestFlipAndSubmitDone",             (void *)&gnm_req_flip_and_done, 0 },
        { "iBt3Oe00Kvc", "sceGnmFlushGarlic",                          (void *)&gnm_flush_garlic, NID_SYM_STUB },
        { "iFirFzgYsvw", "sceGnmGetLastWaitedAddress",                 (void *)&gnm_get_last_waited_addr, 0 },
        { "ihxrbsoSKWc", "sceGnmBeginWorkload",                        (void *)&gnm_begin_workload, 0 },
        { "im2ZuItabu4", "sceGnmDrawInitToDefaultContextState400",     (void *)&gnm_draw_init_ctx_400, 0 },
        { "jHdPvIzlpKc", "sceGnmDrawIndexMultiInstanced",              (void *)&gnm_draw_index_multi_inst, 0 },
        { "jRcI8VcgTz4", "sceGnmSubmitCommandBuffersForWorkload",      (void *)&gnm_submit_for_workload, 0 },
        { "jg33rEKLfVs", "sceGnmIsUserPaEnabled",                      (void *)&gnm_zero_flag, 0 },
        { "jiItzS6+22g", "sceGnmInsertSetMarker",                      (void *)&gnm_nop_marker, 0 },
        { "jtkqXpAOY6w", "sceGnmSetGsRingSizes",                       (void *)&gnm_set_gs_ring_sizes, NID_SYM_STUB },
        { "k7iGTvDQPLQ", "sceGnmGetShaderStatus",                      (void *)&gnm_get_shader_status, 0 },
        { "ln33zjBrfjk", "sceGnmGetTheTessellationFactorRingBufferBaseAddress", (void *)&gnm_get_tess_factor_ring_base, 0 },
        { "mLVL7N7BVBg", "sceGnmUpdatePsShader350",                    (void *)&gnm_update_ps_350, 0 },
        { "nEyFbYUloIM", "sceGnmGetShaderProgramBaseAddress",          (void *)&gnm_get_shader_prog_base, 0 },
        { "nF6bFRUBRAU", "sceGnmDispatchInitDefaultHardwareState",     (void *)&gnm_dispatch_init_hw, 0 },
        { "nLM2i2+65hA", "sceGnmUpdateGsShader",                       (void *)&gnm_update_gs, NID_SYM_PARTIAL },
        { "oL4hGI1PMpw", "sceGnmGetGpuBlockStatus",                    (void *)&gnm_get_gpu_block_status, NID_SYM_STUB },
        { "oYM+YzfCm2Y", "sceGnmDrawIndexOffset",                      (void *)&gnm_draw_index_offset, 0 },
        { "qpGITzPE+Zc", "sceGnmDebugHardwareStatus",                  (void *)&gnm_debug_hw_status, NID_SYM_STUB },
        { "stDSYW2SBVM", "sceGnmDrawOpaqueAuto",                       (void *)&gnm_draw_opaque_auto, NID_SYM_PARTIAL },
        { "tZCSL5ulnB4", "sceGnmGetGpuInfoStatus",                     (void *)&gnm_get_gpu_info_status, NID_SYM_STUB },
        { "thbPcG7E7qk", "sceGnmDrawIndexIndirectCountMulti",          (void *)&gnm_draw_index_indirect_count_multi, NID_SYM_PARTIAL },
        { "u9YKpRRHe-M", "sceRazorCaptureImmediate",                   (void *)&gnm_razor_capture_imm, NID_SYM_STUB },
        { "vckdzbQ46SI", "sceGnmSetLsShader",                          (void *)&gnm_set_ls, NID_SYM_PARTIAL },
        { "wED4ZXCFJT0", "sceGnmDispatchIndirectOnMec",                (void *)&gnm_dispatch_indirect_mec, NID_SYM_PARTIAL },
        { "xbxNatawohc", "sceGnmSubmitAndFlipCommandBuffers",          (void *)&gnm_submit_and_flip, 0 },
        { "yb2cRhagD1I", "sceGnmDrawInitDefaultHardwareState350",      (void *)&gnm_draw_init_hw_350, 0 },
        { "yvZ73uQUqrk", "sceGnmSubmitDone",                           (void *)&gnm_submit_done, 0 },
        { "zwY0YV91TTI", "sceGnmSubmitCommandBuffers",                 (void *)&gnm_submit, 0 },
    };

    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, "libSceGnmDriver", "libSceGnmDriver",
                                  defs[i].nid, defs[i].name, defs[i].fn,
                                  NID_SYM_HLE | defs[i].extra_flags)) {
            count++;
        }
    }
    return count;
}
