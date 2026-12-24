#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/imagedec.h"
#include "hle/pad_input.h"
#include "hle/sys_services.h"
#include "loader/nid.h"
#include "test_check.h"

#include <string.h>

static void *must_get(NidRegistry *reg, const char *mod, const char *lib, const char *nid) {
    const char *rn = NULL;
    void *fn = nid_registry_resolve(reg, mod, lib, nid, &rn);
    TEST_CHECK(fn != NULL);
    return fn;
}

int main(void) {
    log_init(LOG_INFO, false);
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 256));

    TEST_CHECK(hle_register_sys_services_symbols(&reg) == 54u);
    TEST_CHECK(hle_register_pad_input_symbols(&reg) == 18u);
    TEST_CHECK(hle_register_imagedec_symbols(&reg) == 10u);

    /* RTC RFC3339 round-trip */
    typedef int32_t (PS4_ABI *ParseRfcFn)(uint64_t *, const char *);
    typedef int32_t (PS4_ABI *SetTickFn)(OrbisRtcDateTime *, const uint64_t *);
    ParseRfcFn parse_rfc = (ParseRfcFn)must_get(&reg, "libSceRtc", "libSceRtc", "99bMGglFW3I");
    SetTickFn set_tick = (SetTickFn)must_get(&reg, "libSceRtc", "libSceRtc", "ueega6v3GUw");
    uint64_t tick = 0;
    OrbisRtcDateTime dt;
    TEST_CHECK(parse_rfc(&tick, "2017-11-06T11:16:31Z") == ORBIS_OK);
    TEST_CHECK(set_tick(&dt, &tick) == ORBIS_OK);
    TEST_CHECK(dt.year == 2017 && dt.month == 11 && dt.day == 6 && dt.hour == 11);

    /* UserService initial LOGIN event delivered once after initialize */
    typedef int32_t (PS4_ABI *UsInitFn)(const void *);
    typedef int32_t (PS4_ABI *UsGetEventFn)(void *);
    UsInitFn us_init = (UsInitFn)must_get(&reg, "libSceUserService", "libSceUserService", "j3YMu1MVNNo");
    UsGetEventFn us_get_ev = (UsGetEventFn)must_get(&reg, "libSceUserService", "libSceUserService", "yH17Q6NWtVg");
    TEST_CHECK(us_init(NULL) == ORBIS_OK);
    struct { int32_t event_type; int32_t user_id; } us_ev = { -1, -1 };
    TEST_CHECK(us_get_ev(&us_ev) == ORBIS_OK);
    TEST_CHECK(us_ev.event_type == 0 && us_ev.user_id == 0x10000001);
    TEST_CHECK(us_get_ev(&us_ev) == (int32_t)0x80960007);

    /* Pad ABI layout, inject/read, and controller info stack-canary guard */
    TEST_CHECK(sizeof(OrbisPadData) == 0x78u);
    TEST_CHECK(offsetof(OrbisPadData, connected) == 0x4Cu);
    TEST_CHECK(sizeof(OrbisPadControllerInfo) == 0x20u);

    typedef int32_t (PS4_ABI *PadOpenFn)(int32_t, int32_t, int32_t, const void *);
    typedef int32_t (PS4_ABI *PadReadFn)(int32_t, OrbisPadData *, int32_t);
    typedef int32_t (PS4_ABI *PadGetInfoFn)(int32_t, void *);
    PadOpenFn popen = (PadOpenFn)must_get(&reg, "libScePad", "libScePad", "xk0AcarP3V4");
    PadReadFn pread = (PadReadFn)must_get(&reg, "libScePad", "libScePad", "q1cHNfGycLI");
    PadGetInfoFn pinfo = (PadGetInfoFn)must_get(&reg, "libScePad", "libScePad", "gjP9-KQzoUk");
    int32_t ph = popen(0x10000001, 0, 0, NULL);
    TEST_CHECK(ph == 1);
    hle_pad_set_state(ORBIS_PAD_BUTTON_CROSS, 200, 128, 128, 128, 0, 255);
    OrbisPadData pd;
    TEST_CHECK(pread(ph, &pd, 1) == 1);
    TEST_CHECK(pd.buttons == ORBIS_PAD_BUTTON_CROSS && pd.lx == 200 && pd.r2 == 255 && pd.connected == 1);

    struct {
        OrbisPadControllerInfo info;
        uint64_t guard;
    } info_box;
    info_box.guard = 0xDEADBEEFCAFEBABEULL;
    TEST_CHECK(pinfo(ph, &info_box.info) == ORBIS_OK);
    TEST_CHECK(info_box.guard == 0xDEADBEEFCAFEBABEULL);
    TEST_CHECK(info_box.info.touch_res_x == 1920u && info_box.info.touch_res_y == 943u);
    TEST_CHECK(info_box.info.connected == 1u && info_box.info.connected_count == 1u);

    /* PNG IHDR header parser */
    typedef int32_t (PS4_ABI *ImgParseFn)(const uint8_t *, uint32_t, OrbisImageInfo *);
    ImgParseFn png_hdr = (ImgParseFn)must_get(&reg, "libScePngDec", "libScePngDec", "U6h4e5JRPaQ");
    uint8_t png[33] = {
        0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
        0, 0, 0, 13, 'I', 'H', 'D', 'R',
        0, 0, 0x01, 0x00, /* width=256 */
        0, 0, 0x00, 0x80, /* height=128 */
        8, 6, 0, 0, 0, 0, 0, 0, 0
    };
    OrbisImageInfo ii;
    TEST_CHECK(png_hdr(png, sizeof(png), &ii) == ORBIS_OK);
    TEST_CHECK(ii.width == 256 && ii.height == 128 && ii.bit_depth == 8 && ii.components == 4);
    png[0] = 0;
    TEST_CHECK(png_hdr(png, sizeof(png), &ii) != ORBIS_OK);

    /* JPEG SOF0 header parser */
    ImgParseFn jpg_hdr = (ImgParseFn)must_get(&reg, "libSceJpegDec", "libSceJpegDec", "LSinoSQH790");
    const uint8_t jpg[] = {
        0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x0B, 8,
        0x00, 0xF0, /* height=240 */
        0x01, 0x40, /* width=320 */
        3, 1, 0x11, 0
    };
    TEST_CHECK(jpg_hdr(jpg, sizeof(jpg), &ii) == ORBIS_OK);
    TEST_CHECK(ii.width == 320 && ii.height == 240 && ii.components == 3);

    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_sys_pad_img PASSED (82/82 NIDs)");
    return 0;
}
