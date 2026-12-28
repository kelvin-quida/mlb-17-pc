#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "gpu/pm4.h"
#include "hle/gnm_driver.h"
#include "hle/sync.h"
#include "hle/video_out.h"
#include "loader/nid.h"
#include "test_check.h"

#include <string.h>

static void *must_resolve(NidRegistry *reg, const char *mod, const char *nid) {
    const char *rn = NULL;
    void *fn = nid_registry_resolve(reg, mod, mod, nid, &rn);
    TEST_CHECK(fn != NULL);
    return fn;
}

typedef struct CaptureDrawCtx {
    Pm4DrawInfo last_draw;
    uint32_t draw_count;
} CaptureDrawCtx;

static void on_capture_draw(void *udata, const Pm4DrawInfo *draw) {
    CaptureDrawCtx *ctx = (CaptureDrawCtx *)udata;
    ctx->last_draw = *draw;
    ctx->draw_count++;
}

int main(void) {
    log_init(LOG_INFO, false);

    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 256));

    VideoOutState vo;
    TEST_CHECK(hle_video_out_init(&vo, 1920, 1080) == ORBIS_OK);
    hle_video_out_attach(&vo);

    Pm4Processor pm4;
    pm4_init(&pm4);

    GnmDriverState gnm;
    hle_gnm_init(&gnm, &pm4);
    hle_gnm_attach(&gnm);

    TEST_CHECK(hle_register_video_out_symbols(&reg) == 14u);
    TEST_CHECK(hle_register_gnm_driver_symbols(&reg) == 85u);

    /* Confirm all 3 newly identified GnmDriver NIDs resolve */
    TEST_CHECK(must_resolve(&reg, "libSceGnmDriver", "5q95ravnueg") != NULL);
    TEST_CHECK(must_resolve(&reg, "libSceGnmDriver", "URDgJcXhQOs") != NULL);
    TEST_CHECK(must_resolve(&reg, "libSceGnmDriver", "f5QQLp9rzGk") != NULL);

    /* VideoOut lifecycle + stereo buffers + flip equeue wakeup */
    typedef int32_t (PS4_ABI *VoOpenFn)(int32_t, int32_t, int32_t, const void *);
    typedef void (PS4_ABI *VoSetAttrFn)(OrbisVideoOutBufferAttribute *, int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *VoRegStereoFn)(int32_t, int32_t, const void *, int32_t, const OrbisVideoOutBufferAttribute *);
    typedef int32_t (PS4_ABI *VoAddFlipEvFn)(HleEqueue *, int32_t, void *);
    typedef int32_t (PS4_ABI *VoGetFlipFn)(int32_t, OrbisVideoOutFlipStatus *);
    typedef int32_t (PS4_ABI *VoGetResFn)(int32_t, OrbisVideoOutResolutionStatus *);

    VoOpenFn vo_open = (VoOpenFn)must_resolve(&reg, "libSceVideoOut", "Up36PTk687E");
    VoSetAttrFn vo_attr = (VoSetAttrFn)must_resolve(&reg, "libSceVideoOut", "i6-sR91Wt-4");
    VoRegStereoFn vo_stereo = (VoRegStereoFn)must_resolve(&reg, "libSceVideoOut", "lCTCOogRbk0");
    VoAddFlipEvFn vo_addev = (VoAddFlipEvFn)must_resolve(&reg, "libSceVideoOut", "HXzjK9yI30k");
    VoGetFlipFn vo_flipst = (VoGetFlipFn)must_resolve(&reg, "libSceVideoOut", "SbU3dwp80lQ");
    VoGetResFn vo_resst = (VoGetResFn)must_resolve(&reg, "libSceVideoOut", "6kPnj51T62Y");

    int32_t handle = vo_open(0, 0, 0, NULL);
    TEST_CHECK(handle == 1);

    OrbisVideoOutBufferAttribute attr;
    vo_attr(&attr, 0, 0, 0, 1920, 1080, 1920);
    struct { const void *l; const void *r; } pair[2] = {
        { (void *)0x1000, (void *)0x2000 },
        { (void *)0x3000, (void *)0x4000 }
    };
    TEST_CHECK(vo_stereo(handle, 0, pair, 2, &attr) == 0);

    /* Unregister attribute set 0 must free BOTH slots 0 and 1, allowing re-registration at 0 */
    typedef int32_t (PS4_ABI *VoUnregFn)(int32_t, int32_t);
    typedef int32_t (PS4_ABI *VoRegFn)(int32_t, int32_t, void *const *, int32_t, const OrbisVideoOutBufferAttribute *);
    VoUnregFn vo_unreg = (VoUnregFn)must_resolve(&reg, "libSceVideoOut", "N5KDtkIjjJ4");
    VoRegFn vo_reg = (VoRegFn)must_resolve(&reg, "libSceVideoOut", "w3BY+tAEiQY");

    void *bufs[2] = { (void *)0x5000, (void *)0x6000 };
    TEST_CHECK(vo_reg(handle, 1, bufs, 1, &attr) == ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED);
    TEST_CHECK(vo_unreg(handle, 0) == ORBIS_OK);
    int32_t set_id = vo_reg(handle, 0, bufs, 2, &attr);
    TEST_CHECK(set_id == 0);
    int32_t set_id2 = vo_reg(handle, 4, bufs, 2, &attr);
    TEST_CHECK(set_id2 == 1);
    TEST_CHECK(vo_unreg(handle, set_id2) == ORBIS_OK);
    /* Slot 4 and 5 are free again */
    TEST_CHECK(vo_reg(handle, 5, bufs, 1, &attr) == 1);

    /* Verify GnmDriver EOP event triggers equeue on submit */
    typedef int32_t (PS4_ABI *GnmAddEqFn)(HleEqueue *, uint32_t, void *);
    typedef int32_t (PS4_ABI *GnmSubFn)(uint32_t, const void *const *, const uint32_t *,
                                        const void *const *, const uint32_t *);
    GnmAddEqFn gnm_addeq = (GnmAddEqFn)must_resolve(&reg, "libSceGnmDriver", "b0xyllnVY-I");
    GnmSubFn gnm_sub = (GnmSubFn)must_resolve(&reg, "libSceGnmDriver", "zwY0YV91TTI");
    HleEqueue eop_eq;
    TEST_CHECK(hle_equeue_create(&eop_eq, "eop_eq") == ORBIS_OK);
    TEST_CHECK(gnm_addeq(&eop_eq, 0x40u, (void *)0xEE00) == ORBIS_OK);
    const uint32_t eop_dcb[] = {
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5), 0x14u, 0u, 0u, 0u, 0u
    };
    const void *eop_dcbs[1] = { eop_dcb };
    uint32_t eop_sz[1] = { (uint32_t)sizeof(eop_dcb) };
    TEST_CHECK(gnm_sub(1, eop_dcbs, eop_sz, NULL, NULL) == ORBIS_OK);
    HleKevent eop_ev;
    int eop_got = 0;
    uint32_t eop_tmo = 10000;
    TEST_CHECK(hle_equeue_wait(&eop_eq, &eop_ev, 1, &eop_got, &eop_tmo) == ORBIS_OK);
    TEST_CHECK(eop_got == 1 && eop_ev.udata == (void *)0xEE00);
    hle_equeue_delete(&eop_eq);

    HleEqueue eq;
    TEST_CHECK(hle_equeue_create(&eq, "vo_eq") == ORBIS_OK);
    TEST_CHECK(vo_addev(&eq, handle, (void *)0xABCD) == ORBIS_OK);

    OrbisVideoOutResolutionStatus rs;
    TEST_CHECK(vo_resst(handle, &rs) == ORBIS_OK);
    TEST_CHECK(rs.full_width == 1920 && rs.full_height == 1080);

    /* GnmDriver SDK 3.50/4.00 PM4 emission -> SubmitAndFlip -> Pm4Processor + VideoOut
     * Note: Init funcs return dword count; Set/Draw/Dispatch/Marker funcs return ORBIS_OK (0). */
    typedef uint32_t (PS4_ABI *Init400Fn)(uint32_t *, uint32_t);
    typedef int32_t (PS4_ABI *SetVsFn)(uint32_t *, uint32_t, const void *, uint32_t);
    typedef int32_t (PS4_ABI *SetPsFn)(uint32_t *, uint32_t, const void *);
    typedef int32_t (PS4_ABI *DrawAutoFn)(uint32_t *, uint32_t, uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *DispDirectFn)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *MipStatsFn)(uint32_t *, uint32_t, void *, uint32_t);
    typedef int32_t (PS4_ABI *SubmitFlipFn)(uint32_t, const void *const *, const uint32_t *,
                                            const void *const *, const uint32_t *,
                                            int32_t, int32_t, int32_t, int64_t);

    Init400Fn init400 = (Init400Fn)must_resolve(&reg, "libSceGnmDriver", "im2ZuItabu4");
    SetVsFn set_vs = (SetVsFn)must_resolve(&reg, "libSceGnmDriver", "gAhCn6UiU4Y");
    SetPsFn set_ps = (SetPsFn)must_resolve(&reg, "libSceGnmDriver", "5uFKckiJYRM");
    DrawAutoFn draw_auto = (DrawAutoFn)must_resolve(&reg, "libSceGnmDriver", "GGsn7jMTxw4");
    DispDirectFn disp_dir = (DispDirectFn)must_resolve(&reg, "libSceGnmDriver", "0BzLGljcwBo");
    MipStatsFn mip_req = (MipStatsFn)must_resolve(&reg, "libSceGnmDriver", "f85orjx7qts");
    SubmitFlipFn sub_flip = (SubmitFlipFn)must_resolve(&reg, "libSceGnmDriver", "xbxNatawohc");

    uint32_t vs_regs[7] = { 0x00123400u, 0x11u, 0x00001111u, 0x00002222u, 0x01u, 0x04u, 0x00u };
    uint32_t ps_regs[12] = { 0x00567800u, 0x11u, 0x00003333u, 0x00004444u,
                             0x00u, 0x04u, 0x02u, 0x02u, 0x01u, 0x00u, 0x00u, 0x0Fu };

    uint32_t dcb[128];
    memset(dcb, 0xCC, sizeof(dcb));
    uint32_t off = 0;
    uint32_t init_dw = init400(dcb + off, 128 - off);
    TEST_CHECK(init_dw == 3u);
    off += init_dw;
    TEST_CHECK(set_vs(dcb + off, 29u, vs_regs, 0x10u) == ORBIS_OK);
    off += 29u;
    TEST_CHECK(set_ps(dcb + off, 40u, ps_regs) == ORBIS_OK);
    off += 40u;
    TEST_CHECK(draw_auto(dcb + off, 7u, 36, 0) == ORBIS_OK);
    off += 7u;
    TEST_CHECK(disp_dir(dcb + off, 9u, 8, 4, 1, 0) == ORBIS_OK);
    off += 9u;
    TEST_CHECK(mip_req(dcb + off, 4u, (void *)0x8000, 0) == ORBIS_OK);
    off += 4u;

    const void *dcbs[1] = { dcb };
    uint32_t sizes[1] = { off * 4u };
    TEST_CHECK(sub_flip(1, dcbs, sizes, NULL, NULL, handle, 0, 0, 0x1717) == ORBIS_OK);

    TEST_CHECK(pm4.stats.reg_writes >= 16);
    TEST_CHECK(pm4.sh_regs[0x0048u] == 0x00123400u && pm4.sh_regs[0x0049u] == 0x11u);
    TEST_CHECK(pm4.sh_regs[0x004Au] == (0x00001111u | 0x10u) && pm4.sh_regs[0x004Bu] == 0x00002222u);
    TEST_CHECK(pm4.context_regs[0x01B1u] == 0x01u && pm4.context_regs[0x01C3u] == 0x04u);
    TEST_CHECK(pm4.sh_regs[0x0008u] == 0x00567800u && pm4.sh_regs[0x0009u] == 0x11u);
    TEST_CHECK(pm4.context_regs[0x01C5u] == 0x04u && pm4.context_regs[0x008Fu] == 0x0Fu);
    TEST_CHECK(pm4.stats.draw_calls == 1 && pm4.last_draw_verts == 36);
    TEST_CHECK(pm4.stats.compute_dispatches == 1 && pm4.last_dispatch_x == 8);
    TEST_CHECK(pm4.stats.lod_stats_queries == 1);

    OrbisVideoOutFlipStatus fs;
    TEST_CHECK(vo_flipst(handle, &fs) == ORBIS_OK);
    TEST_CHECK(fs.count == 1 && fs.flip_arg == 0x1717 && fs.current_buffer == 0);

    HleKevent ev;
    int got = 0;
    uint32_t tmo = 10000;
    TEST_CHECK(hle_equeue_wait(&eq, &ev, 1, &got, &tmo) == ORBIS_OK);
    TEST_CHECK(got == 1 && ev.udata == (void *)0xABCD);

    /* Compute queue & workload stream lifecycle */
    typedef int32_t (PS4_ABI *MapQFn)(uint32_t, uint32_t, void *, uint32_t, uint32_t *);
    typedef void (PS4_ABI *DingFn)(uint32_t, uint32_t);
    typedef void (PS4_ABI *UnmapQFn)(uint32_t);
    MapQFn mapq = (MapQFn)must_resolve(&reg, "libSceGnmDriver", "29oKvKXzEZo");
    DingFn ding = (DingFn)must_resolve(&reg, "libSceGnmDriver", "bX5IbRvECXk");
    UnmapQFn unmapq = (UnmapQFn)must_resolve(&reg, "libSceGnmDriver", "ArSg-TGinhk");

    uint32_t ring[16], rptr = 0;
    int32_t vq = mapq(0, 0, ring, 16, &rptr);
    TEST_CHECK(vq >= 1);
    ding((uint32_t)vq, 12);
    TEST_CHECK(rptr == 12);
    unmapq((uint32_t)vq);

    typedef int32_t (PS4_ABI *CrWlFn)(const char *, uint32_t *);
    typedef int32_t (PS4_ABI *BgWlFn)(uint64_t *, uint32_t);
    typedef int32_t (PS4_ABI *EnWlFn)(uint64_t);
    typedef int32_t (PS4_ABI *DsWlFn)(uint32_t);
    CrWlFn crwl = (CrWlFn)must_resolve(&reg, "libSceGnmDriver", "5udAm+6boVg");
    BgWlFn bgwl = (BgWlFn)must_resolve(&reg, "libSceGnmDriver", "ihxrbsoSKWc");
    EnWlFn enwl = (EnWlFn)must_resolve(&reg, "libSceGnmDriver", "Fa3x75OOLRA");
    DsWlFn dswl = (DsWlFn)must_resolve(&reg, "libSceGnmDriver", "UtObDRQiGbs");
    uint32_t stream = 0; uint64_t wl_id = 0;
    TEST_CHECK(crwl("main", &stream) == ORBIS_OK && stream >= 1);
    TEST_CHECK(bgwl(&wl_id, stream) == ORBIS_OK);
    TEST_CHECK(enwl(wl_id) == ORBIS_OK);
    TEST_CHECK(dswl(stream) == ORBIS_OK);

    /* Regression test: fixed-size emitters return ORBIS_OK (0) and pad unused tail dwords
     * with PM4_TYPE_2 NOPs so advancing DCB pointer by num_dw never exposes stale garbage. */
    typedef int32_t (PS4_ABI *PopMarkerFn)(uint32_t *, uint32_t);
    PopMarkerFn pop_marker = (PopMarkerFn)must_resolve(&reg, "libSceGnmDriver", "7qZVNgEu+SY");
    uint32_t pad_dcb[28];
    for (size_t i = 0; i < 28u; ++i) pad_dcb[i] = 0xDEADBEEFu;
    TEST_CHECK(pop_marker(pad_dcb, 18u) == ORBIS_OK);
    TEST_CHECK(draw_auto(pad_dcb + 18u, 10u, 3u, 0u) == ORBIS_OK);
    for (size_t i = 0; i < 28u; ++i) {
        TEST_CHECK(pad_dcb[i] != 0xDEADBEEFu);
    }
    Pm4Processor pad_pm4;
    pm4_init(&pad_pm4);
    TEST_CHECK(pm4_process_stream(&pad_pm4, pad_dcb, 28u) == PM4_OK);
    TEST_CHECK(pad_pm4.stats.draw_calls == 1u && pad_pm4.last_draw_verts == 3u);

    /* Multi-DCB submit must continue past a truncated chunk so trailing EOP fences still fire. */
    HleEqueue rec_eq;
    TEST_CHECK(hle_equeue_create(&rec_eq, "rec_eq") == ORBIS_OK);
    TEST_CHECK(gnm_addeq(&rec_eq, 0x40u, (void *)0x9988) == ORBIS_OK);
    pm4.execute_memory_ops = true;
    volatile uint64_t fence64 = 0;
    uint64_t a_f64 = (uint64_t)(uintptr_t)&fence64;
    const uint32_t bad_chunk[] = {
        pm4_make_type3_header(PM4_IT_DISPATCH_DIRECT, 4), 1u, 2u
    };
    const uint32_t good_chunk[] = {
        pm4_make_type3_header(PM4_IT_EVENT_WRITE_EOP, 5),
            0x14u, (uint32_t)a_f64, ((uint32_t)(a_f64 >> 32) & 0xFFFFu) | (2u << 29),
            0x5566u, 0x0u
    };
    const void *multi_dcbs[2] = { bad_chunk, good_chunk };
    uint32_t multi_sz[2] = { (uint32_t)sizeof(bad_chunk), (uint32_t)sizeof(good_chunk) };
    TEST_CHECK(gnm_sub(2, multi_dcbs, multi_sz, NULL, NULL) == ORBIS_OK);
    TEST_CHECK(gnm.submit_errors == 1u);
    TEST_CHECK(gnm.max_dcb_count == 2u && gnm.last_dcb_count == 2u);
    TEST_CHECK(fence64 == 0x5566ULL);
    HleKevent rec_ev;
    int rec_got = 0;
    uint32_t rec_tmo = 10000;
    TEST_CHECK(hle_equeue_wait(&rec_eq, &rec_ev, 1, &rec_got, &rec_tmo) == ORBIS_OK);
    TEST_CHECK(rec_got == 1 && rec_ev.udata == (void *)0x9988);
    hle_equeue_delete(&rec_eq);

    /* PS4 SDK sceGnmSetGsRingSizes(esgs, gsvs) takes integer sizes, not pointers. */
    typedef int32_t (PS4_ABI *SetGsRingFn)(uint32_t, uint32_t);
    SetGsRingFn set_gs_ring = (SetGsRingFn)must_resolve(&reg, "libSceGnmDriver", "jtkqXpAOY6w");
    TEST_CHECK(set_gs_ring(0x400000u, 0x400000u) == ORBIS_OK);

    /* Regression test: sceGnmDrawIndexOffset emits PM4_IT_DRAW_INDEX_OFFSET preserving first_index. */
    typedef int32_t (PS4_ABI *DrawIdxOffFn)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    DrawIdxOffFn draw_idx_off = (DrawIdxOffFn)must_resolve(&reg, "libSceGnmDriver", "oYM+YzfCm2Y");
    uint32_t idx_off_dcb[16];
    memset(idx_off_dcb, 0, sizeof(idx_off_dcb));
    uint32_t fake_ib[16];
    uint64_t ib_addr = (uint64_t)(uintptr_t)fake_ib;
    uint32_t ib_base_pkt[] = {
        pm4_make_type3_header(PM4_IT_INDEX_BASE, 2),
        (uint32_t)(ib_addr & ~1ULL),
        (uint32_t)(ib_addr >> 32)
    };
    memcpy(idx_off_dcb, ib_base_pkt, sizeof(ib_base_pkt));
    TEST_CHECK(draw_idx_off(idx_off_dcb + 3, 10u, 12u, 6u, 0u) == ORBIS_OK);
    Pm4Processor off_pm4;
    pm4_init(&off_pm4);
    TEST_CHECK(pm4_process_stream(&off_pm4, idx_off_dcb, 13u) == PM4_OK);
    TEST_CHECK(off_pm4.stats.draw_calls == 1u && off_pm4.last_draw_verts == 6u);

    /* Regression test: PM4 0x42 (PFP_SYNC_ME) preserves state flags; 0x12 (CLEAR_STATE) resets them;
     * SPI_PS_INPUT_CNTL_0..31 writes populate draw.spi_ps_input_cntl & mask. */
    Pm4Processor cs_pm4;
    pm4_init(&cs_pm4);
    CaptureDrawCtx cctx;
    memset(&cctx, 0, sizeof(cctx));
    Pm4Callbacks c_cbs = { on_capture_draw, NULL, NULL, NULL, &cctx };
    pm4_set_callbacks(&cs_pm4, &c_cbs);
    const uint32_t sync_stream[] = {
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_PA_CL_CLIP_CNTL, 0x00080000u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 2), PM4_CTX_DB_DEPTH_CLEAR, 0x3F800000u,
        pm4_make_type3_header(PM4_IT_SET_CONTEXT_REG, 4), PM4_CTX_SPI_PS_INPUT_CNTL_0, 0x00000001u, 0x00000120u, 0x00000404u,
        pm4_make_type3_header(PM4_IT_PFP_SYNC_ME, 1), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u,
        pm4_make_type3_header(PM4_IT_CLEAR_STATE, 1), 0u,
        pm4_make_type3_header(PM4_IT_DRAW_INDEX_AUTO, 2), 3u, 0u
    };
    TEST_CHECK(pm4_process_stream(&cs_pm4, sync_stream, sizeof(sync_stream) / sizeof(sync_stream[0])) == PM4_OK);
    TEST_CHECK(cctx.draw_count == 2u);
    /* Wait: check via intermediate stream so we inspect after PFP_SYNC_ME before CLEAR_STATE */
    Pm4Processor cs_pm4_2;
    pm4_init(&cs_pm4_2);
    memset(&cctx, 0, sizeof(cctx));
    pm4_set_callbacks(&cs_pm4_2, &c_cbs);
    TEST_CHECK(pm4_process_stream(&cs_pm4_2, sync_stream, 16u) == PM4_OK);
    TEST_CHECK(cctx.draw_count == 1u);
    TEST_CHECK(cctx.last_draw.pa_cl_clip_cntl_valid);
    TEST_CHECK(cctx.last_draw.db_depth_clear_valid);
    TEST_CHECK((cctx.last_draw.spi_ps_input_cntl_mask & 0x7u) == 0x7u);
    TEST_CHECK(cctx.last_draw.spi_ps_input_cntl[0] == 0x00000001u);
    TEST_CHECK(cctx.last_draw.spi_ps_input_cntl[1] == 0x00000120u);
    TEST_CHECK(cctx.last_draw.spi_ps_input_cntl[2] == 0x00000404u);
    TEST_CHECK(pm4_process_stream(&cs_pm4_2, sync_stream + 16u, 5u) == PM4_OK);
    TEST_CHECK(cctx.draw_count == 2u);
    TEST_CHECK(!cctx.last_draw.pa_cl_clip_cntl_valid);
    TEST_CHECK(!cctx.last_draw.db_depth_clear_valid);
    TEST_CHECK(cctx.last_draw.spi_ps_input_cntl_mask == 0u);
    TEST_CHECK(cctx.last_draw.cb_color_control == 0x00CC0010u);

    hle_equeue_delete(&eq);
    hle_video_out_destroy(&vo);
    nid_registry_destroy(&reg);

    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_video_gnm PASSED (VideoOut 14/14, GnmDriver 85/85)");
    return 0;
}
