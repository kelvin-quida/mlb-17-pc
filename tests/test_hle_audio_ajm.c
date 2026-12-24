#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/ajm.h"
#include "hle/audio.h"
#include "loader/nid.h"
#include "test_check.h"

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

    /* Audio3d default params (Im+jOoa5WAI) + object reserve */
    typedef int32_t (PS4_ABI *A3dDefFn)(OrbisAudio3dOpenParameters *);
    typedef int32_t (PS4_ABI *A3dOpenFn)(int32_t, const OrbisAudio3dOpenParameters *, uint32_t *);
    typedef int32_t (PS4_ABI *A3dResFn)(uint32_t, uint32_t *);
    typedef int32_t (PS4_ABI *A3dCloseFn)(uint32_t);
    A3dDefFn a3d_def = (A3dDefFn)must_get(&reg, "libSceAudio3d", "Im+jOoa5WAI");
    A3dOpenFn a3d_open = (A3dOpenFn)must_get(&reg, "libSceAudio3d", "XeDDK0xJWQA");
    A3dResFn a3d_res = (A3dResFn)must_get(&reg, "libSceAudio3d", "jO2tec4dJ2M");
    A3dCloseFn a3d_close = (A3dCloseFn)must_get(&reg, "libSceAudio3d", "OyVqOeVNtSk");

    OrbisAudio3dOpenParameters op;
    TEST_CHECK(a3d_def(&op) == ORBIS_OK && op.rate == 48000);
    uint32_t p3d = 0, obj = 0;
    TEST_CHECK(a3d_open(0x10000001, &op, &p3d) == ORBIS_OK && p3d >= 1);
    TEST_CHECK(a3d_res(p3d, &obj) == ORBIS_OK && obj >= 1);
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

    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_audio_ajm PASSED (42/42 NIDs)");
    return 0;
}
