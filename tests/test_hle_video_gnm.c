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

    HleEqueue eq;
    TEST_CHECK(hle_equeue_create(&eq, "vo_eq") == ORBIS_OK);
    TEST_CHECK(vo_addev(&eq, handle, (void *)0xABCD) == ORBIS_OK);

    OrbisVideoOutResolutionStatus rs;
    TEST_CHECK(vo_resst(handle, &rs) == ORBIS_OK);
    TEST_CHECK(rs.full_width == 1920 && rs.full_height == 1080);

    /* GnmDriver SDK 3.50/4.00 PM4 emission -> SubmitAndFlip -> Pm4Processor + VideoOut */
    typedef uint32_t (PS4_ABI *Init400Fn)(uint32_t *, uint32_t);
    typedef uint32_t (PS4_ABI *DrawAutoFn)(uint32_t *, uint32_t, uint32_t, uint32_t);
    typedef uint32_t (PS4_ABI *DispDirectFn)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *MipStatsFn)(uint32_t *, uint32_t, void *, uint32_t);
    typedef int32_t (PS4_ABI *SubmitFlipFn)(uint32_t, const void *const *, const uint32_t *,
                                            const void *const *, const uint32_t *,
                                            int32_t, int32_t, int32_t, int64_t);

    Init400Fn init400 = (Init400Fn)must_resolve(&reg, "libSceGnmDriver", "im2ZuItabu4");
    DrawAutoFn draw_auto = (DrawAutoFn)must_resolve(&reg, "libSceGnmDriver", "GGsn7jMTxw4");
    DispDirectFn disp_dir = (DispDirectFn)must_resolve(&reg, "libSceGnmDriver", "0BzLGljcwBo");
    MipStatsFn mip_req = (MipStatsFn)must_resolve(&reg, "libSceGnmDriver", "f85orjx7qts");
    SubmitFlipFn sub_flip = (SubmitFlipFn)must_resolve(&reg, "libSceGnmDriver", "xbxNatawohc");

    uint32_t dcb[64];
    uint32_t off = 0;
    off += init400(dcb + off, 64 - off);
    off += draw_auto(dcb + off, 64 - off, 36, 1);
    off += disp_dir(dcb + off, 64 - off, 8, 4, 1, 0);
    off += (uint32_t)mip_req(dcb + off, 64 - off, (void *)0x8000, 0);

    const void *dcbs[1] = { dcb };
    uint32_t sizes[1] = { off * 4u };
    TEST_CHECK(sub_flip(1, dcbs, sizes, NULL, NULL, handle, 0, 0, 0x1717) == ORBIS_OK);

    TEST_CHECK(pm4.stats.reg_writes >= 1);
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

    hle_equeue_delete(&eq);
    hle_video_out_destroy(&vo);
    nid_registry_destroy(&reg);

    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_video_gnm PASSED (VideoOut 14/14, GnmDriver 85/85)");
    return 0;
}
