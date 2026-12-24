#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/ajm.h"
#include "hle/audio.h"
#include "loader/nid.h"
#include "test_check.h"

#include <string.h>

static void *must_get(NidRegistry *reg, const char *mod, const char *nid) {
    const char *rn = NULL;
    void *fn = nid_registry_resolve(reg, mod, mod, nid, &rn);
    TEST_CHECK(fn != NULL);
    return fn;
}

int main(void) {
    log_init(LOG_INFO, false);
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 128));
    TEST_CHECK(hle_register_audio_symbols(&reg) == 27u);
    TEST_CHECK(hle_register_ajm_symbols(&reg) == 15u);

    /* AudioOut open/output/state/close */
    typedef int32_t (PS4_ABI *AoOpenFn)(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *AoOutFn)(int32_t, const void *);
    typedef int32_t (PS4_ABI *AoStateFn)(int32_t, OrbisAudioOutPortState *);
    typedef int32_t (PS4_ABI *AoCloseFn)(int32_t);
    AoOpenFn ao_open = (AoOpenFn)must_get(&reg, "libSceAudioOut", "ekNvsT22rsY");
    AoOutFn ao_out = (AoOutFn)must_get(&reg, "libSceAudioOut", "QOQtbeDqsT4");
    AoStateFn ao_st = (AoStateFn)must_get(&reg, "libSceAudioOut", "GrQ9s4IrNaQ");
    AoCloseFn ao_close = (AoCloseFn)must_get(&reg, "libSceAudioOut", "s1--uE9mBFw");

    int32_t port = ao_open(0x10000001, 0, 0, 256, 48000, 1);
    TEST_CHECK(port >= 1);
    TEST_CHECK(ao_out(port, NULL) == 256);
    OrbisAudioOutPortState st;
    TEST_CHECK(ao_st(port, &st) == ORBIS_OK && st.channel == 2);
    TEST_CHECK(ao_close(port) == ORBIS_OK);

    /* Open 16 concurrent AudioOut ports and close them all */
    int32_t ports[16];
    for (int i = 0; i < 16; ++i) {
        ports[i] = ao_open(0x10000001, 0, i, 256, 48000, 1);
        TEST_CHECK(ports[i] >= 1);
    }
    for (int i = 0; i < 16; ++i) {
        TEST_CHECK(ao_close(ports[i]) == ORBIS_OK);
    }

    /* AudioOut system state reports valid channel count */
    typedef int32_t (PS4_ABI *AoSysStateFn)(OrbisAudioOutSystemState *);
    AoSysStateFn ao_sys = (AoSysStateFn)must_get(&reg, "libSceAudioOut", "R5hemoKKID8");
    OrbisAudioOutSystemState sys_st;
    TEST_CHECK(ao_sys(&sys_st) == ORBIS_OK && sys_st.channels == 2u);

    /* Audio3d default params (Im+jOoa5WAI) + object reserve */
    typedef int32_t (PS4_ABI *A3dDefFn)(OrbisAudio3dOpenParameters *);
    typedef int32_t (PS4_ABI *A3dOpenFn)(int32_t, const OrbisAudio3dOpenParameters *, uint32_t *);
    typedef int32_t (PS4_ABI *A3dResFn)(uint32_t, uint32_t *);
    typedef int32_t (PS4_ABI *A3dUnresFn)(uint32_t, uint32_t);
    typedef int32_t (PS4_ABI *A3dCloseFn)(uint32_t);
    A3dDefFn a3d_def = (A3dDefFn)must_get(&reg, "libSceAudio3d", "Im+jOoa5WAI");
    A3dOpenFn a3d_open = (A3dOpenFn)must_get(&reg, "libSceAudio3d", "XeDDK0xJWQA");
    A3dResFn a3d_res = (A3dResFn)must_get(&reg, "libSceAudio3d", "jO2tec4dJ2M");
    A3dUnresFn a3d_unres = (A3dUnresFn)must_get(&reg, "libSceAudio3d", "1HXxo-+1qCw");
    A3dCloseFn a3d_close = (A3dCloseFn)must_get(&reg, "libSceAudio3d", "OyVqOeVNtSk");

    OrbisAudio3dOpenParameters op;
    TEST_CHECK(a3d_def(&op) == ORBIS_OK && op.rate == 48000);
    uint32_t p3d = 0, obj = 0;
    TEST_CHECK(a3d_open(0x10000001, &op, &p3d) == ORBIS_OK && p3d >= 1);
    TEST_CHECK(a3d_res(p3d, &obj) == ORBIS_OK && obj >= 1);
    TEST_CHECK(a3d_unres(p3d, obj) == ORBIS_OK);

    /* Reserve and unreserve 128 Audio3d objects */
    uint32_t objs[128];
    for (int i = 0; i < 128; ++i) {
        objs[i] = 0;
        TEST_CHECK(a3d_res(p3d, &objs[i]) == ORBIS_OK && objs[i] >= 1);
    }
    for (int i = 0; i < 128; ++i) {
        TEST_CHECK(a3d_unres(p3d, objs[i]) == ORBIS_OK);
    }
    TEST_CHECK(a3d_close(p3d) == ORBIS_OK);

    /* AJM MP3 frame parser: MPEG-1 Layer III, 128 kbps, 44.1 kHz, Stereo (FF FB 90 00) */
    typedef int32_t (PS4_ABI *Mp3ParseFn)(const uint8_t *, uint32_t, int32_t, OrbisAjmMp3FrameInfo *);
    Mp3ParseFn mp3 = (Mp3ParseFn)must_get(&reg, "libSceAjm", "eDFeTyi+G3Y");
    const uint8_t frame_ok[4] = { 0xFF, 0xFB, 0x90, 0x00 };
    OrbisAjmMp3FrameInfo info;
    TEST_CHECK(mp3(frame_ok, 4, 0, &info) == ORBIS_OK);
    TEST_CHECK(info.sample_rate == 44100 && info.bitrate_kbps == 128);
    TEST_CHECK(info.channels == 2 && info.frame_bytes == 417 && info.samples_per_frame == 1152);

    const uint8_t frame_bad[4] = { 0x00, 0x00, 0x00, 0x00 };
    TEST_CHECK(mp3(frame_bad, 4, 0, &info) != ORBIS_OK);

    /* Regression test: libSceAjm batch ABI signatures (inline, control, start, wait) */
    {
        typedef int32_t (PS4_ABI *AjmInitFn)(int64_t, uint32_t *);
        typedef int32_t (PS4_ABI *AjmFinFn)(uint32_t);
        typedef int32_t (PS4_ABI *AjmInlineFn)(void *, const void *, size_t, const void **);
        typedef int32_t (PS4_ABI *AjmCtrlFn)(void *, uint32_t, uint64_t, const void *, size_t, void *, size_t, void *);
        typedef int32_t (PS4_ABI *AjmStartFn)(uint32_t, const void *, size_t, int32_t, void *, uint32_t *);
        typedef int32_t (PS4_ABI *AjmWaitFn)(uint32_t, uint32_t, uint32_t, void *);

        AjmInitFn ajm_init = (AjmInitFn)must_get(&reg, "libSceAjm", "dl+4eHSzUu4");
        AjmFinFn ajm_fin = (AjmFinFn)must_get(&reg, "libSceAjm", "MHur6qCsUus");
        AjmInlineFn ajm_inline = (AjmInlineFn)must_get(&reg, "libSceAjm", "stlghnic3Jc");
        AjmCtrlFn ajm_ctrl = (AjmCtrlFn)must_get(&reg, "libSceAjm", "dmDybN--Fn8");
        AjmStartFn ajm_start = (AjmStartFn)must_get(&reg, "libSceAjm", "fFFkk0xfGWs");
        AjmWaitFn ajm_wait = (AjmWaitFn)must_get(&reg, "libSceAjm", "-qLsfDAywIY");

        uint32_t ctx = 0;
        TEST_CHECK(ajm_init(0, &ctx) == ORBIS_OK && ctx >= 1);

        uint8_t batch_buf[0x60];
        memset(batch_buf, 0, sizeof(batch_buf));
        const uint8_t payload[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
        const void *out_addr = NULL;
        TEST_CHECK(ajm_inline(batch_buf, payload, sizeof(payload), &out_addr) == ORBIS_OK);
        TEST_CHECK(out_addr != NULL && out_addr == (const void *)(batch_buf + 8));
        TEST_CHECK(memcmp(out_addr, payload, sizeof(payload)) == 0);

        uint8_t sideband_out[48];
        memset(sideband_out, 0xAA, sizeof(sideband_out));
        TEST_CHECK(ajm_ctrl(batch_buf + 0x18, 0x80008001u, 0x80000ULL,
                            out_addr, sizeof(payload), sideband_out, sizeof(sideband_out), NULL) == ORBIS_OK);
        for (size_t i = 0; i < sizeof(sideband_out); ++i) {
            TEST_CHECK(sideband_out[i] == 0);
        }

        uint8_t batch_err[32];
        memset(batch_err, 0xFF, sizeof(batch_err));
        uint32_t batch_id = 0;
        TEST_CHECK(ajm_start(ctx, batch_buf, 0x58, 0x28, batch_err, &batch_id) == ORBIS_OK);
        TEST_CHECK(batch_id >= 1);
        for (size_t i = 0; i < sizeof(batch_err); ++i) {
            TEST_CHECK(batch_err[i] == 0);
        }

        memset(batch_err, 0xFF, sizeof(batch_err));
        TEST_CHECK(ajm_wait(ctx, batch_id, 0, batch_err) == ORBIS_OK);
        for (size_t i = 0; i < sizeof(batch_err); ++i) {
            TEST_CHECK(batch_err[i] == 0);
        }

        TEST_CHECK(ajm_fin(ctx) == ORBIS_OK);
    }

    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_audio_ajm PASSED (42/42 NIDs)");
    return 0;
}
