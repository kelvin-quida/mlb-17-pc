#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/ajm.h"
#include "hle/audio.h"
#include "loader/nid.h"
#include "test_check.h"

#include <math.h>
#include <string.h>

typedef struct MockAudioState {
    uint32_t open_count;
    uint32_t close_count;
    uint32_t submit_count;
    uint32_t pace_count;
    uint32_t frames_total;
    float last_l;
    float last_r;
} MockAudioState;

static void *mock_open(void *udata, int32_t handle, uint32_t len, uint32_t freq, uint32_t param) {
    (void)len; (void)freq; (void)param;
    MockAudioState *ms = (MockAudioState *)udata;
    ms->open_count++;
    return (void *)(uintptr_t)(0x1000 + handle);
}
static void mock_close(void *udata, void *port_ctx) {
    (void)port_ctx;
    MockAudioState *ms = (MockAudioState *)udata;
    ms->close_count++;
}
static void mock_submit(void *udata, void *port_ctx, const float *stereo, uint32_t frames) {
    (void)port_ctx;
    MockAudioState *ms = (MockAudioState *)udata;
    ms->submit_count++;
    ms->frames_total += frames;
    if (frames > 0u) {
        ms->last_l = stereo[0];
        ms->last_r = stereo[1];
    }
}
static void mock_pace(void *udata, void *port_ctx, uint32_t frames, uint32_t freq) {
    (void)port_ctx; (void)frames; (void)freq;
    MockAudioState *ms = (MockAudioState *)udata;
    ms->pace_count++;
}

static bool approx_eq(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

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
    TEST_CHECK(hle_register_ajm_symbols(&reg) == 19u);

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

    /* PCM -> stereo f32 conversion across all Orbis formats */
    {
        int32_t unity[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
        float dst[4] = { 0 };
        bool nz = false;

        int16_t s16_mono[2] = { 16384, -16384 };
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_S16_MONO, s16_mono, 2, unity, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], 0.5f, 1e-3f) && approx_eq(dst[1], 0.5f, 1e-3f));
        TEST_CHECK(approx_eq(dst[2], -0.5f, 1e-3f) && approx_eq(dst[3], -0.5f, 1e-3f));

        int16_t s16_st[2] = { 8192, -8192 };
        int32_t half_r[8] = { 32768, 16384, 32768, 32768, 32768, 32768, 32768, 32768 };
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_S16_STEREO, s16_st, 1, half_r, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], 0.25f, 1e-3f) && approx_eq(dst[1], -0.125f, 1e-3f));

        int16_t s16_8ch[8] = { 16384, 0, 16384, 0, 0, 0, 0, 0 }; /* FL=0.5, C=0.5 */
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_S16_8CH, s16_8ch, 1, unity, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], 0.5f + 0.70710678f * 0.5f, 1e-3f));
        TEST_CHECK(approx_eq(dst[1], 0.70710678f * 0.5f, 1e-3f));

        float f_mono[2] = { 2.5f, 0.0f / 0.0f }; /* clamp + NaN guard */
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_FLOAT_MONO, f_mono, 2, unity, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], 1.0f, 1e-6f) && approx_eq(dst[1], 1.0f, 1e-6f));
        TEST_CHECK(dst[2] == 0.0f && dst[3] == 0.0f);

        float f_st[2] = { -0.25f, 0.75f };
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO, f_st, 1, unity, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], -0.25f, 1e-6f) && approx_eq(dst[1], 0.75f, 1e-6f));

        float f_8ch[8] = { 0.2f, 0.1f, 0.0f, 0.4f, 0.0f, 0.0f, 0.2f, 0.0f }; /* FL, FR, LFE, SL */
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_FLOAT_8CH_STD, f_8ch, 1, unity, dst, &nz));
        TEST_CHECK(nz && approx_eq(dst[0], 0.2f + 0.5f * 0.4f + 0.70710678f * 0.2f, 1e-4f));
        TEST_CHECK(approx_eq(dst[1], 0.1f + 0.5f * 0.4f, 1e-4f));

        float f_zero[2] = { 0.0f, 0.0f };
        TEST_CHECK(hle_audio_convert_to_stereo_f32(ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO, f_zero, 1, unity, dst, &nz));
        TEST_CHECK(!nz);
    }

    /* Mock backend + sparse SetVolume + batched sceAudioOutOutputs pacing once */
    {
        typedef int32_t (PS4_ABI *AoOutsFn)(const void *, uint32_t);
        typedef int32_t (PS4_ABI *AoVolFn)(int32_t, uint32_t, int32_t *);
        AoOutsFn ao_outs = (AoOutsFn)must_get(&reg, "libSceAudioOut", "w3PdaSTSwGE");
        AoVolFn ao_vol = (AoVolFn)must_get(&reg, "libSceAudioOut", "b+uAV89IlxE");

        MockAudioState ms;
        memset(&ms, 0, sizeof(ms));
        HleAudioBackend be = {
            .udata = &ms,
            .open_port = mock_open,
            .close_port = mock_close,
            .submit_stereo_f32 = mock_submit,
            .pace_port = mock_pace
        };
        hle_audio_reset_stats();
        hle_audio_set_backend(&be);

        int32_t h1 = ao_open(0xFF, 0, 0, 4, 48000, ORBIS_AUDIO_OUT_FMT_FLOAT_8CH_STD);
        int32_t h2 = ao_open(0xFF, 0, 0, 4, 48000, ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO);
        int32_t h3 = ao_open(0xFF, 0, 0, 4, 48000, ORBIS_AUDIO_OUT_FMT_S16_MONO);
        TEST_CHECK(h1 >= 1 && h2 >= 1 && h3 >= 1);
        TEST_CHECK(ms.open_count == 3u);

        /* Sparse flag 0x05 updates ch0 and ch2 sequentially */
        int32_t sparse_vols[2] = { 16384, 0 }; /* ch0=0.5, ch2=0.0 */
        TEST_CHECK(ao_vol(h1, 0x05u, sparse_vols) == ORBIS_OK);

        float buf1[4 * 8];
        memset(buf1, 0, sizeof(buf1));
        buf1[0] = 0.8f; /* FL * 0.5 = 0.4 */
        buf1[2] = 0.8f; /* C * 0.0 = 0.0 */

        float buf2[4 * 2] = { 0.1f, -0.1f, 0, 0, 0, 0, 0, 0 };
        int16_t buf3[4] = { 16384, 0, 0, 0 };

        OrbisAudioOutOutputParam batch[3] = {
            { .handle = h1, .ptr = buf1 },
            { .handle = h2, .ptr = buf2 },
            { .handle = h3, .ptr = buf3 }
        };
        TEST_CHECK(ao_outs(batch, 3u) == ORBIS_OK);
        TEST_CHECK(ms.submit_count == 3u);
        TEST_CHECK(ms.pace_count == 1u);
        TEST_CHECK(ms.frames_total == 12u);

        /* Verify sparse volume took effect on h1 */
        TEST_CHECK(ao_out(h1, buf1) == 4);
        TEST_CHECK(approx_eq(ms.last_l, 0.4f, 1e-4f) && approx_eq(ms.last_r, 0.0f, 1e-4f));
        TEST_CHECK(ms.pace_count == 2u);

        HleAudioStats st_out;
        hle_audio_get_stats(&st_out);
        TEST_CHECK(st_out.outputs_calls == 1u);
        TEST_CHECK(st_out.output_calls == 1u);
        TEST_CHECK(st_out.frames_submitted == 16u);
        TEST_CHECK(st_out.nonzero_buffers == 4u);

        TEST_CHECK(ao_close(h1) == ORBIS_OK);
        TEST_CHECK(ao_close(h2) == ORBIS_OK);
        TEST_CHECK(ao_close(h3) == ORBIS_OK);
        TEST_CHECK(ms.close_count == 3u);

        hle_audio_set_backend(NULL);
    }

    /* Audio3d default params, object reserve, mixing, advance, push, and cleanup */
    {
        typedef int32_t (PS4_ABI *A3dDefFn)(OrbisAudio3dOpenParameters *);
        typedef int32_t (PS4_ABI *A3dOpenFn)(int32_t, const OrbisAudio3dOpenParameters *, uint32_t *);
        typedef int32_t (PS4_ABI *A3dResFn)(uint32_t, uint32_t *);
        typedef int32_t (PS4_ABI *A3dUnresFn)(uint32_t, uint32_t);
        typedef int32_t (PS4_ABI *A3dSetAttrsFn)(uint32_t, uint32_t, uint32_t, const void *);
        typedef int32_t (PS4_ABI *A3dAdvFn)(uint32_t);
        typedef int32_t (PS4_ABI *A3dPushFn)(uint32_t, uint32_t);
        typedef int32_t (PS4_ABI *A3dCloseFn)(uint32_t);

        A3dDefFn a3d_def = (A3dDefFn)must_get(&reg, "libSceAudio3d", "Im+jOoa5WAI");
        A3dOpenFn a3d_open = (A3dOpenFn)must_get(&reg, "libSceAudio3d", "XeDDK0xJWQA");
        A3dResFn a3d_res = (A3dResFn)must_get(&reg, "libSceAudio3d", "jO2tec4dJ2M");
        A3dUnresFn a3d_unres = (A3dUnresFn)must_get(&reg, "libSceAudio3d", "1HXxo-+1qCw");
        A3dSetAttrsFn a3d_set = (A3dSetAttrsFn)must_get(&reg, "libSceAudio3d", "4uyHN9q4ZeU");
        A3dAdvFn a3d_adv = (A3dAdvFn)must_get(&reg, "libSceAudio3d", "lw0qrdSjZt8");
        A3dPushFn a3d_push = (A3dPushFn)must_get(&reg, "libSceAudio3d", "VEVhZ9qd4ZY");
        A3dCloseFn a3d_close = (A3dCloseFn)must_get(&reg, "libSceAudio3d", "OyVqOeVNtSk");

        MockAudioState ms3d;
        memset(&ms3d, 0, sizeof(ms3d));
        HleAudioBackend be3d = {
            .udata = &ms3d,
            .open_port = mock_open,
            .close_port = mock_close,
            .submit_stereo_f32 = mock_submit,
            .pace_port = mock_pace
        };
        hle_audio_set_backend(&be3d);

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

        /* Mix two passthrough objects (L=0.5, R=0.25) -> advance -> push */
        typedef struct { uint32_t id, pad; const void *value; uint64_t size; } A3dAttr;
        typedef struct { uint32_t format, pad; const void *samples; uint32_t count; } A3dPcm;
        uint32_t obj_l = 0, obj_r = 0;
        TEST_CHECK(a3d_res(p3d, &obj_l) == ORBIS_OK && a3d_res(p3d, &obj_r) == ORBIS_OK);

        float ones[256];
        for (int i = 0; i < 256; ++i) ones[i] = 1.0f;
        float gain_l = 0.5f, gain_r = 0.25f;
        uint32_t pt_l = 1u, pt_r = 2u;
        A3dPcm pcm = { 1u /* float */, 0u, ones, 256u };

        A3dAttr attrs_l[3] = {
            { 5u, 0u, &gain_l, sizeof(gain_l) },
            { 6u, 0u, &pt_l, sizeof(pt_l) },
            { 1u, 0u, &pcm, sizeof(pcm) }
        };
        A3dAttr attrs_r[3] = {
            { 5u, 0u, &gain_r, sizeof(gain_r) },
            { 6u, 0u, &pt_r, sizeof(pt_r) },
            { 1u, 0u, &pcm, sizeof(pcm) }
        };
        TEST_CHECK(a3d_set(p3d, obj_l, 3u, attrs_l) == ORBIS_OK);
        TEST_CHECK(a3d_set(p3d, obj_r, 3u, attrs_r) == ORBIS_OK);
        TEST_CHECK(a3d_adv(p3d) == ORBIS_OK);
        TEST_CHECK(a3d_push(p3d, 1u) == ORBIS_OK);
        TEST_CHECK(ms3d.open_count == 1u && ms3d.submit_count == 1u && ms3d.pace_count == 1u);
        TEST_CHECK(approx_eq(ms3d.last_l, 0.5f, 1e-4f) && approx_eq(ms3d.last_r, 0.25f, 1e-4f));

        TEST_CHECK(a3d_close(p3d) == ORBIS_OK);
        TEST_CHECK(ms3d.close_count == 1u);
        hle_audio_set_backend(NULL);
    }

    /* AJM MP3 frame parser: real PS4 layout (MPEG-1 Layer III, 128 kbps, 44.1 kHz, Stereo) */
    typedef int32_t (PS4_ABI *Mp3ParseFn)(const uint8_t *, uint32_t, int32_t, OrbisAjmMp3FrameInfo *);
    Mp3ParseFn mp3 = (Mp3ParseFn)must_get(&reg, "libSceAjm", "eDFeTyi+G3Y");
    const uint8_t frame_ok[4] = { 0xFF, 0xFB, 0x90, 0x00 };
    OrbisAjmMp3FrameInfo info;
    TEST_CHECK(mp3(frame_ok, 4, 0, &info) == ORBIS_OK);
    TEST_CHECK(info.sample_rate == 44100u && info.bitrate == 128000u);
    TEST_CHECK(info.num_channels == 2u && info.frame_size == 417u && info.samples_per_channel == 1152u);

    const uint8_t frame_bad[4] = { 0x00, 0x00, 0x00, 0x00 };
    TEST_CHECK(mp3(frame_bad, 4, 0, &info) != ORBIS_OK);

    /* AJM ATRAC9 config parser + real void* batch builders + LibAtrac9 init/decode */
    {
        char at9_parse_nid[12], run_nid[12], codec_nid[12], cancel_nid[12];
        nid_from_name("sceAjmDecAt9ParseConfigData", at9_parse_nid);
        nid_from_name("sceAjmBatchJobRunBufferRa", run_nid);
        nid_from_name("sceAjmInstanceCodecType", codec_nid);
        nid_from_name("sceAjmBatchCancel", cancel_nid);

        typedef int32_t (PS4_ABI *At9ParseFn)(const uint8_t *, OrbisAjmAt9CodecInfo *);
        typedef int32_t (PS4_ABI *AjmInitFn)(int64_t, uint32_t *);
        typedef int32_t (PS4_ABI *AjmFinFn)(uint32_t);
        typedef int32_t (PS4_ABI *AjmModRegFn)(uint32_t, uint32_t, int64_t);
        typedef int32_t (PS4_ABI *AjmInstCreateFn)(uint32_t, uint32_t, uint64_t, uint32_t *);
        typedef int32_t (PS4_ABI *AjmInstDestroyFn)(uint32_t, uint32_t);
        typedef uint32_t (PS4_ABI *AjmCodecTypeFn)(uint32_t);
        typedef void *(PS4_ABI *AjmInlineFn)(void *, const void *, uint64_t, const void **);
        typedef void *(PS4_ABI *AjmCtrlFn)(void *, uint32_t, uint64_t, const void *, uint64_t, void *, uint64_t, void *);
        typedef void *(PS4_ABI *AjmRunFn)(void *, uint32_t, uint64_t, const void *, uint64_t, void *, uint64_t, void *, uint64_t, void *);
        typedef int32_t (PS4_ABI *AjmStartFn)(uint32_t, const void *, uint32_t, int32_t, void *, uint32_t *);
        typedef int32_t (PS4_ABI *AjmWaitFn)(uint32_t, uint32_t, uint32_t, void *);
        typedef int32_t (PS4_ABI *AjmCancelFn)(uint32_t, uint32_t);

        At9ParseFn at9_parse = (At9ParseFn)must_get(&reg, "libSceAjm", at9_parse_nid);
        AjmInitFn ajm_init = (AjmInitFn)must_get(&reg, "libSceAjm", "dl+4eHSzUu4");
        AjmFinFn ajm_fin = (AjmFinFn)must_get(&reg, "libSceAjm", "MHur6qCsUus");
        AjmModRegFn ajm_mod = (AjmModRegFn)must_get(&reg, "libSceAjm", "Q3dyFuwGn64");
        AjmInstCreateFn ajm_create = (AjmInstCreateFn)must_get(&reg, "libSceAjm", "AxoDrINp4J8");
        AjmInstDestroyFn ajm_destroy = (AjmInstDestroyFn)must_get(&reg, "libSceAjm", "RbLbuKv8zho");
        AjmCodecTypeFn ajm_ctype = (AjmCodecTypeFn)must_get(&reg, "libSceAjm", codec_nid);
        AjmInlineFn ajm_inline = (AjmInlineFn)must_get(&reg, "libSceAjm", "stlghnic3Jc");
        AjmCtrlFn ajm_ctrl = (AjmCtrlFn)must_get(&reg, "libSceAjm", "dmDybN--Fn8");
        AjmRunFn ajm_run = (AjmRunFn)must_get(&reg, "libSceAjm", run_nid);
        AjmStartFn ajm_start = (AjmStartFn)must_get(&reg, "libSceAjm", "fFFkk0xfGWs");
        AjmWaitFn ajm_wait = (AjmWaitFn)must_get(&reg, "libSceAjm", "-qLsfDAywIY");
        AjmCancelFn ajm_cancel = (AjmCancelFn)must_get(&reg, "libSceAjm", cancel_nid);

        /* 48 kHz (idx 7), stereo (idx 1), frame_bytes = 128 ((0x0F<<3)|(0xE0>>5))+1, 1 frame/superframe */
        const uint8_t at9_cfg[8] = { 0xFE, 0x72, 0x0F, 0xE0, 0, 0, 0, 0 };
        OrbisAjmAt9CodecInfo at9_info;
        TEST_CHECK(at9_parse(at9_cfg, &at9_info) == ORBIS_OK);
        TEST_CHECK(at9_info.sample_rate == 48000u && at9_info.channels == 2u);
        TEST_CHECK(at9_info.frames_in_super_frame == 1u && at9_info.frame_samples == 256u);
        TEST_CHECK(at9_info.frame_bytes == 128u);

        uint32_t ctx = 0;
        TEST_CHECK(ajm_init(0, &ctx) == ORBIS_OK && ctx >= 1u);
        TEST_CHECK(ajm_mod(ctx, 0u /* MP3 */, 0) == ORBIS_OK);
        TEST_CHECK(ajm_mod(ctx, 1u /* ATRAC9 */, 0) == ORBIS_OK);

        uint32_t inst = 0;
        /* flags: version=1, 2ch, format=S16 (0) */
        TEST_CHECK(ajm_create(ctx, 1u, (1u) | (2u << 3) | (0u << 7), &inst) == ORBIS_OK);
        TEST_CHECK(ajm_ctype(inst) == 1u);

        /* Control batch: initialize ATRAC9 decoder via LibAtrac9 */
        uint8_t batch_buf[512];
        memset(batch_buf, 0, sizeof(batch_buf));
        const void *inline_cfg = NULL;
        uint8_t *cur = (uint8_t *)ajm_inline(batch_buf, at9_cfg, sizeof(at9_cfg), &inline_cfg);
        TEST_CHECK(cur == batch_buf + 16 && inline_cfg == batch_buf + 8);

        uint8_t sideband_ctrl[16];
        memset(sideband_ctrl, 0xAA, sizeof(sideband_ctrl));
        /* CONTROL_INITIALIZE = bit 14 */
        cur = (uint8_t *)ajm_ctrl(cur, inst, (1ULL << 14), inline_cfg, sizeof(at9_cfg),
                                  sideband_ctrl, sizeof(sideband_ctrl), NULL);
        TEST_CHECK(cur > batch_buf + 16);

        uint8_t batch_err[32];
        uint32_t batch_id = 0;
        TEST_CHECK(ajm_start(ctx, batch_buf, (uint32_t)(cur - batch_buf), 0, batch_err, &batch_id) == ORBIS_OK);
        TEST_CHECK(ajm_wait(ctx, batch_id, 0, batch_err) == ORBIS_OK);
        uint32_t ctrl_res = 0;
        memcpy(&ctrl_res, sideband_ctrl, 4);
        TEST_CHECK(ctrl_res == 0u);

        /* Run batch: query format + stream + codec_info sidebands with 1 superframe */
        uint8_t in_frame[128] = { 0 };
        uint8_t out_pcm[256 * 2 * 2] = { 0 };
        uint8_t sb_run[8 + 16 + 24 + 16];
        memset(sb_run, 0xAA, sizeof(sb_run));
        uint64_t run_flags = (1ULL << 11) | (1ULL << 46) | (1ULL << 47); /* codec info | format | stream */
        uint8_t *end_run = (uint8_t *)ajm_run(batch_buf, inst, run_flags,
                                              in_frame, sizeof(in_frame),
                                              out_pcm, sizeof(out_pcm),
                                              sb_run, sizeof(sb_run), NULL);
        TEST_CHECK(end_run > batch_buf);
        TEST_CHECK(ajm_start(ctx, batch_buf, (uint32_t)(end_run - batch_buf), 0, batch_err, &batch_id) == ORBIS_OK);
        TEST_CHECK(ajm_cancel(ctx, batch_id) == ORBIS_OK);
        TEST_CHECK(ajm_wait(ctx, batch_id, 0, batch_err) == ORBIS_OK);

        /* Verify format sideband reports 48kHz stereo from LibAtrac9 */
        uint32_t fmt_ch = 0, fmt_sr = 0;
        memcpy(&fmt_ch, sb_run + 8 + 16 + 0, 4);
        memcpy(&fmt_sr, sb_run + 8 + 16 + 8, 4);
        TEST_CHECK(fmt_ch == 2u && fmt_sr == 48000u);

        /* Also verify MP3 instance creation + minimp3 decode path executes cleanly */
        uint32_t mp3_inst = 0;
        TEST_CHECK(ajm_create(ctx, 0u, (1u) | (2u << 3) | (0u << 7), &mp3_inst) == ORBIS_OK);
        TEST_CHECK(ajm_ctype(mp3_inst) == 0u);
        uint8_t mp3_in[417];
        memset(mp3_in, 0, sizeof(mp3_in));
        memcpy(mp3_in, frame_ok, 4);
        uint8_t mp3_pcm[1152 * 2 * 2] = { 0 };
        uint8_t sb_mp3[8 + 16 + 24];
        memset(sb_mp3, 0xAA, sizeof(sb_mp3));
        uint64_t mp3_flags = (1ULL << 46) | (1ULL << 47);
        uint8_t *end_mp3 = (uint8_t *)ajm_run(batch_buf, mp3_inst, mp3_flags,
                                              mp3_in, sizeof(mp3_in),
                                              mp3_pcm, sizeof(mp3_pcm),
                                              sb_mp3, sizeof(sb_mp3), NULL);
        TEST_CHECK(ajm_start(ctx, batch_buf, (uint32_t)(end_mp3 - batch_buf), 0, batch_err, &batch_id) == ORBIS_OK);
        TEST_CHECK(ajm_wait(ctx, batch_id, 0, batch_err) == ORBIS_OK);
        uint32_t mp3_in_used = 0, mp3_sr = 0;
        memcpy(&mp3_in_used, sb_mp3 + 8, 4);
        memcpy(&mp3_sr, sb_mp3 + 8 + 16 + 8, 4);
        TEST_CHECK(mp3_in_used == 417u && mp3_sr == 44100u);

        TEST_CHECK(ajm_destroy(ctx, mp3_inst) == ORBIS_OK);
        TEST_CHECK(ajm_destroy(ctx, inst) == ORBIS_OK);
        TEST_CHECK(ajm_fin(ctx) == ORBIS_OK);
    }

    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_audio_ajm PASSED (46/46 NIDs)");
    return 0;
}
