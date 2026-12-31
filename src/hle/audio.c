#include "hle/audio.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define AUDIO_MAX_PORTS 32u
#define AUDIO3D_MAX_PORTS 4u
#define AUDIO3D_MAX_OBJS  512u
#define AUDIO3D_QUEUE_DEPTH 8u
#define AUDIO_STACK_FRAMES 2048u

#define ORBIS_AUDIO_OUT_ERROR_INVALID_PORT ((int32_t)0x80260003)
#define ORBIS_AUDIO_OUT_ERROR_PORT_FULL    ((int32_t)0x80260006)
#define ORBIS_AUDIO3D_ERROR_INVALID_PORT   ((int32_t)0x80EA0002)
#define ORBIS_AUDIO3D_ERROR_INVALID_PARAM  ((int32_t)0x80EA0004)
#define ORBIS_AUDIO3D_ERROR_FULL           ((int32_t)0x80EA0006)

typedef struct OrbisAudio3dAttribute {
    uint32_t id;
    uint32_t pad;
    const void *value;
    uint64_t size;
} OrbisAudio3dAttribute;

typedef struct OrbisAudio3dPcm {
    uint32_t format;
    uint32_t pad;
    const void *samples;
    uint32_t count;
} OrbisAudio3dPcm;

typedef struct Audio3dObjectState {
    bool used;
    float gain;
    uint32_t passthrough;
    bool is_ambisonics;
    uint32_t ambisonics_ch;
} Audio3dObjectState;

static _Atomic int g_ao_lock = 0;
static HleAudioBackend g_backend;
static bool g_has_backend = false;

static _Atomic uint64_t g_stat_output_calls = 0;
static _Atomic uint64_t g_stat_outputs_calls = 0;
static _Atomic uint64_t g_stat_frames_submitted = 0;
static _Atomic uint64_t g_stat_nonzero_buffers = 0;

static struct {
    bool open;
    int32_t type;
    uint32_t len;
    uint32_t freq;
    uint32_t param;
    int32_t vol[8];
    void *port_ctx;
    uint64_t diag_submits;
    uint64_t diag_nonzero_submits;
    float diag_ch_peak[8];
    float diag_out_peak;
} g_ao[AUDIO_MAX_PORTS];

static struct {
    _Atomic int lock;
    bool open;
    uint32_t granularity;
    uint32_t rate;
    uint32_t queue_depth;
    uint64_t next_push_ns;
    int32_t out_handle;
    Audio3dObjectState objs[AUDIO3D_MAX_OBJS];
    float mix[AUDIO_STACK_FRAMES * 2u];
    float queue[AUDIO3D_QUEUE_DEPTH][AUDIO_STACK_FRAMES * 2u];
    uint32_t queue_head;
    uint32_t queue_count;
    uint64_t diag_advances;
    uint64_t diag_pushes;
    uint64_t diag_queue_drops;
    uint64_t diag_set_attr_calls;
    uint64_t diag_pcm_objs_nonzero;
    uint64_t diag_pcm_objs_zero;
    bool diag_gain_seen;
    float diag_gain_min;
    float diag_gain_max;
    uint32_t diag_passthrough_mask;
    uint32_t diag_attr_id_mask;
    float diag_mix_peak;
} g_a3d[AUDIO3D_MAX_PORTS];

static _Atomic uint64_t g_audio_diag_last_ns = 0u;

static bool audio_diag_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("MLB17_AUDIO_DIAG");
        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v != 0;
}

static void audio_diag_input_peaks(uint32_t param, const void *src, uint32_t frame_count, float peaks[8]) {
    if (!src || frame_count == 0u) return;
    uint32_t fmt = param & 0xFFu;
    const float k_inv_i16 = 1.0f / 32768.0f;
    switch (fmt) {
    case ORBIS_AUDIO_OUT_FMT_S16_MONO: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            float a = fabsf((float)s[i] * k_inv_i16);
            if (a > peaks[0]) peaks[0] = a;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_S16_STEREO: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            for (int c = 0; c < 2; ++c) {
                float a = fabsf((float)s[i * 2u + (uint32_t)c] * k_inv_i16);
                if (a > peaks[c]) peaks[c] = a;
            }
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_S16_8CH:
    case ORBIS_AUDIO_OUT_FMT_S16_8CH_STD: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            const int16_t *f = s + (size_t)i * 8u;
            for (int c = 0; c < 8; ++c) {
                float a = fabsf((float)f[c] * k_inv_i16);
                if (a > peaks[c]) peaks[c] = a;
            }
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_MONO: {
        const float *f = (const float *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            float a = isfinite(f[i]) ? fabsf(f[i]) : 0.0f;
            if (a > peaks[0]) peaks[0] = a;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO: {
        const float *f = (const float *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            for (int c = 0; c < 2; ++c) {
                float v = f[i * 2u + (uint32_t)c];
                float a = isfinite(v) ? fabsf(v) : 0.0f;
                if (a > peaks[c]) peaks[c] = a;
            }
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_8CH:
    case ORBIS_AUDIO_OUT_FMT_FLOAT_8CH_STD: {
        const float *src_f = (const float *)src;
        for (uint32_t i = 0u; i < frame_count; ++i) {
            const float *f = src_f + (size_t)i * 8u;
            for (int c = 0; c < 8; ++c) {
                float a = isfinite(f[c]) ? fabsf(f[c]) : 0.0f;
                if (a > peaks[c]) peaks[c] = a;
            }
        }
        break;
    }
    default:
        break;
    }
}

typedef struct AoDiagSnap {
    int32_t handle;
    int32_t type;
    uint32_t param;
    int32_t vol[8];
    uint64_t submits;
    uint64_t nonzero;
    float ch_peak[8];
    float out_peak;
} AoDiagSnap;

typedef struct A3dDiagSnap {
    uint32_t port;
    int32_t out_handle;
    uint64_t advances;
    uint64_t pushes;
    uint64_t queue_drops;
    uint64_t set_attr_calls;
    uint64_t pcm_nonzero;
    uint64_t pcm_zero;
    bool gain_seen;
    float gain_min;
    float gain_max;
    uint32_t pt_mask;
    uint32_t attr_mask;
    float mix_peak;
} A3dDiagSnap;

static void ao_lock(void);
static void ao_unlock(void);
static void a3d_lock(uint32_t idx);
static void a3d_unlock(uint32_t idx);

static void audio_diag_maybe_dump(void) {
    if (!audio_diag_enabled()) return;
    uint64_t now = plat_time_ns();
    uint64_t last = atomic_load_explicit(&g_audio_diag_last_ns, memory_order_relaxed);
    if (last == 0u) {
        uint64_t expected = 0u;
        atomic_compare_exchange_strong_explicit(&g_audio_diag_last_ns, &expected, now,
                                                memory_order_relaxed, memory_order_relaxed);
        return;
    }
    if (now - last < 5000000000ULL) return;
    if (!atomic_compare_exchange_strong_explicit(&g_audio_diag_last_ns, &last, now,
                                                 memory_order_relaxed, memory_order_relaxed)) {
        return;
    }

    AoDiagSnap ao_snaps[AUDIO_MAX_PORTS];
    size_t ao_n = 0u;
    ao_lock();
    for (uint32_t i = 0u; i < AUDIO_MAX_PORTS; ++i) {
        if (!g_ao[i].open) continue;
        AoDiagSnap *s = &ao_snaps[ao_n++];
        s->handle = (int32_t)(i + 1u);
        s->type = g_ao[i].type;
        s->param = g_ao[i].param;
        memcpy(s->vol, g_ao[i].vol, sizeof(s->vol));
        s->submits = g_ao[i].diag_submits;
        s->nonzero = g_ao[i].diag_nonzero_submits;
        memcpy(s->ch_peak, g_ao[i].diag_ch_peak, sizeof(s->ch_peak));
        s->out_peak = g_ao[i].diag_out_peak;
        g_ao[i].diag_submits = 0u;
        g_ao[i].diag_nonzero_submits = 0u;
        memset(g_ao[i].diag_ch_peak, 0, sizeof(g_ao[i].diag_ch_peak));
        g_ao[i].diag_out_peak = 0.0f;
    }
    ao_unlock();

    for (size_t i = 0u; i < ao_n; ++i) {
        const AoDiagSnap *s = &ao_snaps[i];
        LOG_INFO_MSG(LOG_CAT_HLE,
                     "AUDIO_DIAG ao h=%d type=%d param=0x%x sub=%llu nz=%llu out_pk=%.3f in_pk=[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f] vol=[%d,%d,%d,%d,%d,%d,%d,%d]",
                     s->handle, s->type, s->param,
                     (unsigned long long)s->submits,
                     (unsigned long long)s->nonzero,
                     s->out_peak,
                     s->ch_peak[0], s->ch_peak[1], s->ch_peak[2], s->ch_peak[3],
                     s->ch_peak[4], s->ch_peak[5], s->ch_peak[6], s->ch_peak[7],
                     s->vol[0], s->vol[1], s->vol[2], s->vol[3],
                     s->vol[4], s->vol[5], s->vol[6], s->vol[7]);
    }

    for (uint32_t i = 0u; i < AUDIO3D_MAX_PORTS; ++i) {
        A3dDiagSnap s;
        memset(&s, 0, sizeof(s));
        bool is_open = false;
        a3d_lock(i);
        if (g_a3d[i].open) {
            is_open = true;
            s.port = i + 1u;
            s.out_handle = g_a3d[i].out_handle;
            s.advances = g_a3d[i].diag_advances;
            s.pushes = g_a3d[i].diag_pushes;
            s.queue_drops = g_a3d[i].diag_queue_drops;
            s.set_attr_calls = g_a3d[i].diag_set_attr_calls;
            s.pcm_nonzero = g_a3d[i].diag_pcm_objs_nonzero;
            s.pcm_zero = g_a3d[i].diag_pcm_objs_zero;
            s.gain_seen = g_a3d[i].diag_gain_seen;
            s.gain_min = g_a3d[i].diag_gain_min;
            s.gain_max = g_a3d[i].diag_gain_max;
            s.pt_mask = g_a3d[i].diag_passthrough_mask;
            s.attr_mask = g_a3d[i].diag_attr_id_mask;
            s.mix_peak = g_a3d[i].diag_mix_peak;
            g_a3d[i].diag_advances = 0u;
            g_a3d[i].diag_pushes = 0u;
            g_a3d[i].diag_queue_drops = 0u;
            g_a3d[i].diag_set_attr_calls = 0u;
            g_a3d[i].diag_pcm_objs_nonzero = 0u;
            g_a3d[i].diag_pcm_objs_zero = 0u;
            g_a3d[i].diag_gain_seen = false;
            g_a3d[i].diag_gain_min = 0.0f;
            g_a3d[i].diag_gain_max = 0.0f;
            g_a3d[i].diag_passthrough_mask = 0u;
            g_a3d[i].diag_attr_id_mask = 0u;
            g_a3d[i].diag_mix_peak = 0.0f;
        }
        a3d_unlock(i);
        if (is_open) {
            LOG_INFO_MSG(LOG_CAT_HLE,
                         "AUDIO_DIAG a3d p=%u out_h=%d adv=%llu push=%llu drops=%llu set=%llu pcm_nz=%llu pcm_z=%llu gain=[%.3f..%.3f] pt_mask=0x%x attr_mask=0x%x mix_pk=%.3f",
                         s.port, s.out_handle,
                         (unsigned long long)s.advances,
                         (unsigned long long)s.pushes,
                         (unsigned long long)s.queue_drops,
                         (unsigned long long)s.set_attr_calls,
                         (unsigned long long)s.pcm_nonzero,
                         (unsigned long long)s.pcm_zero,
                         s.gain_seen ? s.gain_min : 0.0f,
                         s.gain_seen ? s.gain_max : 0.0f,
                         s.pt_mask, s.attr_mask, s.mix_peak);
        }
    }
}

static void a3d_lock(uint32_t idx) {
    while (atomic_exchange_explicit(&g_a3d[idx].lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
}

static void a3d_unlock(uint32_t idx) {
    atomic_store_explicit(&g_a3d[idx].lock, 0, memory_order_release);
}

static bool a3d_objects_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("BB_AUDIO3D_OBJECTS");
        v = !(e && e[0] == '0') ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v != 0;
}

static void ao_lock(void) {
    while (atomic_exchange_explicit(&g_ao_lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
}

static void ao_unlock(void) {
    atomic_store_explicit(&g_ao_lock, 0, memory_order_release);
}

static inline float clamp_sample(float v) {
    if (!isfinite(v)) return 0.0f;
    if (v > 1.0f) return 1.0f;
    if (v < -1.0f) return -1.0f;
    return v;
}

void hle_audio_set_backend(const HleAudioBackend *backend) {
    ao_lock();
    if (backend) {
        g_backend = *backend;
        g_has_backend = true;
    } else {
        memset(&g_backend, 0, sizeof(g_backend));
        g_has_backend = false;
    }
    ao_unlock();
}

void hle_audio_get_stats(HleAudioStats *out) {
    if (!out) return;
    out->output_calls = atomic_load_explicit(&g_stat_output_calls, memory_order_relaxed);
    out->outputs_calls = atomic_load_explicit(&g_stat_outputs_calls, memory_order_relaxed);
    out->frames_submitted = atomic_load_explicit(&g_stat_frames_submitted, memory_order_relaxed);
    out->nonzero_buffers = atomic_load_explicit(&g_stat_nonzero_buffers, memory_order_relaxed);
}

void hle_audio_reset_stats(void) {
    atomic_store_explicit(&g_stat_output_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_outputs_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_frames_submitted, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_nonzero_buffers, 0, memory_order_relaxed);
}

bool hle_audio_convert_to_stereo_f32(uint32_t param,
                                     const void *src,
                                     uint32_t frame_count,
                                     const int32_t vol[8],
                                     float *dst_stereo,
                                     bool *out_nonzero) {
    if (!src || !dst_stereo || !vol) return false;
    if (out_nonzero) *out_nonzero = false;
    if (frame_count == 0u) return true;

    const float k_inv_i16 = 1.0f / 32768.0f;
    const float k_surr = 0.70710678f;
    const float k_lfe = 0.5f;

    float g[8];
    for (int c = 0; c < 8; ++c) {
        g[c] = (float)vol[c] * k_inv_i16;
    }

    uint32_t fmt = param & 0xFFu;
    bool nonzero = false;

    switch (fmt) {
    case ORBIS_AUDIO_OUT_FMT_S16_MONO: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            float v = clamp_sample((float)s[i] * k_inv_i16 * g[0]);
            dst_stereo[i * 2u + 0u] = v;
            dst_stereo[i * 2u + 1u] = v;
            if (fabsf(v) > 1e-6f) nonzero = true;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_S16_STEREO: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            float l = clamp_sample((float)s[i * 2u + 0u] * k_inv_i16 * g[0]);
            float r = clamp_sample((float)s[i * 2u + 1u] * k_inv_i16 * g[1]);
            dst_stereo[i * 2u + 0u] = l;
            dst_stereo[i * 2u + 1u] = r;
            if (fabsf(l) > 1e-6f || fabsf(r) > 1e-6f) nonzero = true;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_S16_8CH:
    case ORBIS_AUDIO_OUT_FMT_S16_8CH_STD: {
        const int16_t *s = (const int16_t *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            const int16_t *f = s + (size_t)i * 8u;
            float c0 = (float)f[0] * k_inv_i16 * g[0];
            float c1 = (float)f[1] * k_inv_i16 * g[1];
            float c2 = (float)f[2] * k_inv_i16 * g[2];
            float c3 = (float)f[3] * k_inv_i16 * g[3];
            float c4 = (float)f[4] * k_inv_i16 * g[4];
            float c5 = (float)f[5] * k_inv_i16 * g[5];
            float c6 = (float)f[6] * k_inv_i16 * g[6];
            float c7 = (float)f[7] * k_inv_i16 * g[7];
            float l = clamp_sample(c0 + k_surr * (c2 + c4 + c6) + k_lfe * c3);
            float r = clamp_sample(c1 + k_surr * (c2 + c5 + c7) + k_lfe * c3);
            dst_stereo[i * 2u + 0u] = l;
            dst_stereo[i * 2u + 1u] = r;
            if (fabsf(l) > 1e-6f || fabsf(r) > 1e-6f) nonzero = true;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_MONO: {
        const float *f = (const float *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            float v = clamp_sample(f[i] * g[0]);
            dst_stereo[i * 2u + 0u] = v;
            dst_stereo[i * 2u + 1u] = v;
            if (fabsf(v) > 1e-6f) nonzero = true;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO: {
        const float *f = (const float *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            float l = clamp_sample(f[i * 2u + 0u] * g[0]);
            float r = clamp_sample(f[i * 2u + 1u] * g[1]);
            dst_stereo[i * 2u + 0u] = l;
            dst_stereo[i * 2u + 1u] = r;
            if (fabsf(l) > 1e-6f || fabsf(r) > 1e-6f) nonzero = true;
        }
        break;
    }
    case ORBIS_AUDIO_OUT_FMT_FLOAT_8CH:
    case ORBIS_AUDIO_OUT_FMT_FLOAT_8CH_STD: {
        const float *src_f = (const float *)src;
        for (uint32_t i = 0; i < frame_count; ++i) {
            const float *f = src_f + (size_t)i * 8u;
            float c0 = clamp_sample(f[0]) * g[0];
            float c1 = clamp_sample(f[1]) * g[1];
            float c2 = clamp_sample(f[2]) * g[2];
            float c3 = clamp_sample(f[3]) * g[3];
            float c4 = clamp_sample(f[4]) * g[4];
            float c5 = clamp_sample(f[5]) * g[5];
            float c6 = clamp_sample(f[6]) * g[6];
            float c7 = clamp_sample(f[7]) * g[7];
            float l = clamp_sample(c0 + k_surr * (c2 + c4 + c6) + k_lfe * c3);
            float r = clamp_sample(c1 + k_surr * (c2 + c5 + c7) + k_lfe * c3);
            dst_stereo[i * 2u + 0u] = l;
            dst_stereo[i * 2u + 1u] = r;
            if (fabsf(l) > 1e-6f || fabsf(r) > 1e-6f) nonzero = true;
        }
        break;
    }
    default:
        return false;
    }

    if (out_nonzero) *out_nonzero = nonzero;
    return true;
}

/* ---- libSceAudioOut (12) ---- */
static PS4_ABI int32_t ao_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t ao_open(int32_t uid, int32_t type, int32_t idx, uint32_t len, uint32_t freq, uint32_t param) {
    (void)uid; (void)type; (void)idx;
    if (len == 0 || freq == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    ao_lock();
    for (uint32_t i = 0; i < AUDIO_MAX_PORTS; ++i) {
        if (!g_ao[i].open) {
            memset(&g_ao[i], 0, sizeof(g_ao[i]));
            g_ao[i].open = true;
            g_ao[i].type = type;
            g_ao[i].len = len;
            g_ao[i].freq = freq;
            g_ao[i].param = param;
            for (int c = 0; c < 8; ++c) g_ao[i].vol[c] = 32768;
            int32_t handle = (int32_t)(i + 1);
            if (g_has_backend && g_backend.open_port) {
                g_ao[i].port_ctx = g_backend.open_port(g_backend.udata, handle, len, freq, param);
            }
            ao_unlock();
            if (audio_diag_enabled()) {
                LOG_INFO_MSG(LOG_CAT_HLE,
                             "AUDIO_DIAG ao_open handle=%d uid=0x%x type=%d idx=%d len=%u freq=%u param=0x%x",
                             handle, (unsigned)uid, type, idx, len, freq, param);
            }
            LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudioOutOpen(uid=0x%x type=%d idx=%d len=%u freq=%u param=0x%x) -> %d",
                          (unsigned)uid, type, idx, len, freq, param, handle);
            return handle;
        }
    }
    ao_unlock();
    return ORBIS_AUDIO_OUT_ERROR_PORT_FULL;
}
static PS4_ABI int32_t ao_close(int32_t h) {
    ao_lock();
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) {
        ao_unlock();
        return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    }
    void *port_ctx = g_ao[h - 1].port_ctx;
    void (*close_fn)(void *, void *) = g_has_backend ? g_backend.close_port : NULL;
    void *udata = g_backend.udata;
    g_ao[h - 1].port_ctx = NULL;
    g_ao[h - 1].open = false;
    ao_unlock();
    if (close_fn && port_ctx) {
        close_fn(udata, port_ctx);
    }
    if (audio_diag_enabled()) {
        LOG_INFO_MSG(LOG_CAT_HLE, "AUDIO_DIAG ao_close handle=%d", h);
    }
    LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudioOutClose(handle=%d) -> 0", h);
    return ORBIS_OK;
}

static bool submit_port_buffer(int32_t h,
                               const void *ptr,
                               void **out_port_ctx,
                               uint32_t *out_len,
                               uint32_t *out_freq,
                               HleAudioBackend *out_be) {
    if (out_port_ctx) *out_port_ctx = NULL;
    if (out_len) *out_len = 0u;
    if (out_freq) *out_freq = 0u;
    if (out_be) memset(out_be, 0, sizeof(*out_be));

    ao_lock();
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) {
        ao_unlock();
        return false;
    }
    uint32_t len = g_ao[h - 1].len;
    uint32_t freq = g_ao[h - 1].freq;
    uint32_t param = g_ao[h - 1].param;
    int32_t vol[8];
    memcpy(vol, g_ao[h - 1].vol, sizeof(vol));
    void *port_ctx = g_ao[h - 1].port_ctx;
    bool has_be = g_has_backend;
    HleAudioBackend be = g_backend;
    ao_unlock();

    if (out_port_ctx) *out_port_ctx = port_ctx;
    if (out_len) *out_len = len;
    if (out_freq) *out_freq = freq;
    if (out_be && has_be) *out_be = be;

    if (!ptr || len == 0u) return true;

    float stack_buf[AUDIO_STACK_FRAMES * 2u];
    float *stereo = stack_buf;
    if (len > AUDIO_STACK_FRAMES) {
        stereo = (float *)malloc((size_t)len * 2u * sizeof(float));
        if (!stereo) return true;
    }

    bool nonzero = false;
    bool diag = audio_diag_enabled();
    float in_peaks[8] = { 0 };
    if (diag) {
        audio_diag_input_peaks(param, ptr, len, in_peaks);
    }
    if (hle_audio_convert_to_stereo_f32(param, ptr, len, vol, stereo, &nonzero)) {
        float out_peak = 0.0f;
        if (diag) {
            for (uint32_t s = 0u; s < len * 2u; ++s) {
                float a = fabsf(stereo[s]);
                if (a > out_peak) out_peak = a;
            }
        }
        atomic_fetch_add_explicit(&g_stat_frames_submitted, (uint64_t)len, memory_order_relaxed);
        if (nonzero) {
            atomic_fetch_add_explicit(&g_stat_nonzero_buffers, 1u, memory_order_relaxed);
        }
        if (has_be && be.submit_stereo_f32 && port_ctx) {
            ao_lock();
            if (g_ao[h - 1].open && g_ao[h - 1].port_ctx == port_ctx) {
                be.submit_stereo_f32(be.udata, port_ctx, stereo, len);
                if (diag) {
                    g_ao[h - 1].diag_submits++;
                    if (nonzero) g_ao[h - 1].diag_nonzero_submits++;
                    for (int c = 0; c < 8; ++c) {
                        if (in_peaks[c] > g_ao[h - 1].diag_ch_peak[c]) g_ao[h - 1].diag_ch_peak[c] = in_peaks[c];
                    }
                    if (out_peak > g_ao[h - 1].diag_out_peak) g_ao[h - 1].diag_out_peak = out_peak;
                }
            }
            ao_unlock();
        } else if (diag) {
            ao_lock();
            if (g_ao[h - 1].open) {
                g_ao[h - 1].diag_submits++;
                if (nonzero) g_ao[h - 1].diag_nonzero_submits++;
                for (int c = 0; c < 8; ++c) {
                    if (in_peaks[c] > g_ao[h - 1].diag_ch_peak[c]) g_ao[h - 1].diag_ch_peak[c] = in_peaks[c];
                }
                if (out_peak > g_ao[h - 1].diag_out_peak) g_ao[h - 1].diag_out_peak = out_peak;
            }
            ao_unlock();
        }
    }

    if (stereo != stack_buf) free(stereo);
    if (diag) audio_diag_maybe_dump();
    return true;
}

static PS4_ABI int32_t ao_output(int32_t h, const void *ptr) {
    atomic_fetch_add_explicit(&g_stat_output_calls, 1u, memory_order_relaxed);
    void *port_ctx = NULL;
    uint32_t len = 0u, freq = 0u;
    HleAudioBackend be;
    if (!submit_port_buffer(h, ptr, &port_ctx, &len, &freq, &be)) {
        return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    }
    if (ptr != NULL && freq > 0u) {
        if (be.pace_port && port_ctx) {
            be.pace_port(be.udata, port_ctx, len, freq);
        } else {
            uint64_t grain_ns = ((uint64_t)len * 1000000000ULL) / (uint64_t)freq;
            if (grain_ns > 50000000ULL) grain_ns = 50000000ULL;
            plat_sleep_ns(grain_ns);
        }
    }
    return (int32_t)len;
}
static PS4_ABI int32_t ao_outputs(const void *param, uint32_t num) {
    atomic_fetch_add_explicit(&g_stat_outputs_calls, 1u, memory_order_relaxed);
    if (!param) return ORBIS_KERNEL_ERROR_EINVAL;
    if (num == 0u) return ORBIS_OK;

    const OrbisAudioOutOutputParam *items = (const OrbisAudioOutOutputParam *)param;
    void *pace_ctx = NULL;
    uint32_t pace_len = 0u, pace_freq = 0u;
    HleAudioBackend pace_be;
    memset(&pace_be, 0, sizeof(pace_be));
    uint64_t max_grain_ns = 0u;
    bool any_nonnull = false;

    for (uint32_t i = 0; i < num; ++i) {
        if (!items[i].ptr) continue;
        void *port_ctx = NULL;
        uint32_t len = 0u, freq = 0u;
        HleAudioBackend be;
        if (!submit_port_buffer(items[i].handle, items[i].ptr, &port_ctx, &len, &freq, &be)) {
            continue;
        }
        any_nonnull = true;
        if (freq > 0u) {
            uint64_t gns = ((uint64_t)len * 1000000000ULL) / (uint64_t)freq;
            if (gns > max_grain_ns) max_grain_ns = gns;
        }
        if (!pace_ctx && be.pace_port && port_ctx && freq > 0u) {
            pace_ctx = port_ctx;
            pace_len = len;
            pace_freq = freq;
            pace_be = be;
        }
    }

    if (any_nonnull) {
        if (pace_be.pace_port && pace_ctx) {
            pace_be.pace_port(pace_be.udata, pace_ctx, pace_len, pace_freq);
        } else if (max_grain_ns > 0u) {
            if (max_grain_ns > 50000000ULL) max_grain_ns = 50000000ULL;
            plat_sleep_ns(max_grain_ns);
        }
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_set_volume(int32_t h, uint32_t flag, int32_t *vol) {
    if (!vol) return ORBIS_KERNEL_ERROR_EINVAL;
    ao_lock();
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) {
        ao_unlock();
        return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    }
    int32_t snap_vol[8];
    for (int i = 0; i < 8; ++i) {
        if (flag & (1u << i)) g_ao[h - 1].vol[i] = vol[i];
        snap_vol[i] = g_ao[h - 1].vol[i];
    }
    ao_unlock();
    if (audio_diag_enabled()) {
        LOG_INFO_MSG(LOG_CAT_HLE,
                     "AUDIO_DIAG ao_set_vol h=%d flag=0x%x vol=[%d,%d,%d,%d,%d,%d,%d,%d]",
                     h, flag, snap_vol[0], snap_vol[1], snap_vol[2], snap_vol[3],
                     snap_vol[4], snap_vol[5], snap_vol[6], snap_vol[7]);
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_get_port_state(int32_t h, OrbisAudioOutPortState *st) {
    if (!st) return ORBIS_KERNEL_ERROR_EINVAL;
    ao_lock();
    bool ok = (h >= 1 && h <= (int32_t)AUDIO_MAX_PORTS && g_ao[h - 1].open);
    int32_t type = ok ? g_ao[h - 1].type : 0;
    ao_unlock();
    if (!ok) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    memset(st, 0, sizeof(*st));
    if (type == 4) {
        st->output = 0x04; /* Pad speaker */
        st->channel = 1;
        st->volume = 127;
    } else if (type == 2 || type == 3) {
        st->output = 0x40; /* Voice / personal */
        st->channel = 1;
        st->volume = 127;
    } else {
        st->output = 0x01; /* TV/Stereo */
        st->channel = 2;
        st->volume = 127;
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_get_sys_state(OrbisAudioOutSystemState *st) {
    if (!st) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(st, 0, sizeof(*st));
    st->loudness = -70.0f;
    st->channels = 2u;
    st->dim = 0u;
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_master_init(uint32_t flag) { (void)flag; return ORBIS_OK; }
static PS4_ABI int32_t ao_master_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t ao_master_get_state(void *st) {
    if (!st) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(st, 0, 32);
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_master_set_param(const void *p, uint32_t sz) {
    (void)p; (void)sz;
    return ORBIS_OK;
}

/* ---- libSceAudio3d (15) ---- */
static PS4_ABI int32_t a3d_init(int64_t reserved) { (void)reserved; return ORBIS_OK; }
static PS4_ABI int32_t a3d_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t a3d_default_params(OrbisAudio3dOpenParameters *p) {
    if (!p) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    p->size = sizeof(*p);
    p->granularity = 256u;
    p->rate = 48000u;
    p->max_objects = 32u;
    p->queue_depth = 2u;
    p->buffer_mode = 1u;
    p->pad = 0u;
    p->num_beds = 1u;
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_open(int32_t uid, const OrbisAudio3dOpenParameters *p, uint32_t *out_port) {
    (void)uid;
    if (!p || !out_port) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    for (uint32_t i = 0; i < AUDIO3D_MAX_PORTS; ++i) {
        a3d_lock(i);
        if (!g_a3d[i].open) {
            g_a3d[i].open = true;
            g_a3d[i].granularity = p->granularity ? p->granularity : 256u;
            g_a3d[i].rate = p->rate ? p->rate : 48000u;
            g_a3d[i].queue_depth = p->queue_depth ? p->queue_depth : 2u;
            g_a3d[i].next_push_ns = 0u;
            g_a3d[i].out_handle = 0;
            g_a3d[i].queue_head = 0u;
            g_a3d[i].queue_count = 0u;
            g_a3d[i].diag_advances = 0u;
            g_a3d[i].diag_pushes = 0u;
            g_a3d[i].diag_queue_drops = 0u;
            g_a3d[i].diag_set_attr_calls = 0u;
            g_a3d[i].diag_pcm_objs_nonzero = 0u;
            g_a3d[i].diag_pcm_objs_zero = 0u;
            g_a3d[i].diag_gain_seen = false;
            g_a3d[i].diag_gain_min = 0.0f;
            g_a3d[i].diag_gain_max = 0.0f;
            g_a3d[i].diag_passthrough_mask = 0u;
            g_a3d[i].diag_attr_id_mask = 0u;
            g_a3d[i].diag_mix_peak = 0.0f;
            memset(g_a3d[i].objs, 0, sizeof(g_a3d[i].objs));
            memset(g_a3d[i].mix, 0, sizeof(g_a3d[i].mix));
            uint32_t gran = g_a3d[i].granularity;
            (void)gran;
            a3d_unlock(i);
            *out_port = i + 1u;
            if (audio_diag_enabled()) {
                LOG_INFO_MSG(LOG_CAT_HLE,
                             "AUDIO_DIAG a3d_open port=%u uid=0x%x gran=%u rate=%u max_obj=%u q=%u",
                             *out_port, (unsigned)uid, gran, p->rate, p->max_objects, p->queue_depth);
            }
            LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudio3dPortOpen(uid=0x%x gran=%u rate=%u max_obj=%u q=%u) -> %u",
                          (unsigned)uid, gran, p->rate, p->max_objects, p->queue_depth, *out_port);
            return ORBIS_OK;
        }
        a3d_unlock(i);
    }
    return ORBIS_AUDIO3D_ERROR_FULL;
}
static PS4_ABI int32_t a3d_port_close(uint32_t port) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    uint32_t idx = port - 1u;
    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    int32_t out_h = g_a3d[idx].out_handle;
    g_a3d[idx].out_handle = 0;
    g_a3d[idx].open = false;
    g_a3d[idx].queue_head = 0u;
    g_a3d[idx].queue_count = 0u;
    memset(g_a3d[idx].objs, 0, sizeof(g_a3d[idx].objs));
    memset(g_a3d[idx].mix, 0, sizeof(g_a3d[idx].mix));
    a3d_unlock(idx);
    /* Close internal AudioOut port outside the Audio3d lock to preserve lock ordering. */
    if (out_h > 0) (void)ao_close(out_h);
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_attrs_supported(uint32_t port, uint32_t *caps, uint32_t *count) {
    /* Omit POSITION (3), SPREAD (4), and AMBISONICS (9) to match a non-VR/non-3D-headset
     * PS4 on stereo/TV speakers so brbDriverBase::Pump3D keeps the main mix on AudioOut 8ch
     * while Audio3d passthrough L/R (6=1/2) still plays licensed music. */
    static const uint32_t k_supported[] = { 1, 2, 5, 6, 7, 10 };
    if (port < 1u || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1u].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (!count) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    if (caps) memcpy(caps, k_supported, sizeof(k_supported));
    *count = (uint32_t)(sizeof(k_supported) / sizeof(k_supported[0]));
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_set_attr(uint32_t port, uint32_t attr_id, const void *val, size_t sz) {
    (void)attr_id; (void)val; (void)sz;
    return (port >= 1u && port <= AUDIO3D_MAX_PORTS && g_a3d[port - 1u].open)
        ? ORBIS_OK : ORBIS_AUDIO3D_ERROR_INVALID_PORT;
}
static PS4_ABI int32_t a3d_port_advance(uint32_t port) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    uint32_t idx = port - 1u;
    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    if (!a3d_objects_enabled()) {
        a3d_unlock(idx);
        return ORBIS_OK;
    }
    uint32_t gran = g_a3d[idx].granularity;
    if (gran > AUDIO_STACK_FRAMES) gran = AUDIO_STACK_FRAMES;
    bool diag = audio_diag_enabled();
    if (g_a3d[idx].queue_count == AUDIO3D_QUEUE_DEPTH) {
        g_a3d[idx].queue_head = (g_a3d[idx].queue_head + 1u) % AUDIO3D_QUEUE_DEPTH;
        g_a3d[idx].queue_count--;
        if (diag) g_a3d[idx].diag_queue_drops++;
    }
    uint32_t slot_idx = (g_a3d[idx].queue_head + g_a3d[idx].queue_count) % AUDIO3D_QUEUE_DEPTH;
    float *slot = g_a3d[idx].queue[slot_idx];
    for (uint32_t s = 0u; s < gran * 2u; ++s) {
        float v = clamp_sample(g_a3d[idx].mix[s]);
        slot[s] = v;
        if (diag) {
            float a = fabsf(v);
            if (a > g_a3d[idx].diag_mix_peak) g_a3d[idx].diag_mix_peak = a;
        }
    }
    g_a3d[idx].queue_count++;
    if (diag) g_a3d[idx].diag_advances++;
    memset(g_a3d[idx].mix, 0, sizeof(float) * gran * 2u);
    a3d_unlock(idx);
    if (diag) audio_diag_maybe_dump();
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_push(uint32_t port, uint32_t blocking) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    uint32_t idx = port - 1u;

    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    uint32_t gran = g_a3d[idx].granularity;
    uint32_t rate = g_a3d[idx].rate ? g_a3d[idx].rate : 48000u;
    int32_t out_h = g_a3d[idx].out_handle;
    if (audio_diag_enabled()) g_a3d[idx].diag_pushes++;
    a3d_unlock(idx);

    if (a3d_objects_enabled() && gran <= AUDIO_STACK_FRAMES && (gran & 0xffu) == 0u) {
        if (out_h == 0) {
            /* Open internal stereo f32 AudioOut port outside the Audio3d lock. */
            int32_t opened = ao_open(255, 0, 0, gran, rate, ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO);
            int32_t to_close = 0;
            a3d_lock(idx);
            if (!g_a3d[idx].open) {
                to_close = opened;
                out_h = -1;
            } else if (g_a3d[idx].out_handle == 0) {
                g_a3d[idx].out_handle = (opened > 0) ? opened : -1;
                out_h = g_a3d[idx].out_handle;
            } else {
                to_close = opened;
                out_h = g_a3d[idx].out_handle;
            }
            a3d_unlock(idx);
            if (to_close > 0) (void)ao_close(to_close);
        }

        static const float k_silence[AUDIO_STACK_FRAMES * 2u] = { 0 };
        float buf[AUDIO_STACK_FRAMES * 2u];
        const float *data = k_silence;
        a3d_lock(idx);
        if (!g_a3d[idx].open) {
            a3d_unlock(idx);
            return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
        }
        if (g_a3d[idx].queue_count > 0u) {
            memcpy(buf, g_a3d[idx].queue[g_a3d[idx].queue_head], sizeof(float) * gran * 2u);
            g_a3d[idx].queue_head = (g_a3d[idx].queue_head + 1u) % AUDIO3D_QUEUE_DEPTH;
            g_a3d[idx].queue_count--;
            data = buf;
        }
        a3d_unlock(idx);

        if (out_h > 0) {
            if (blocking != 0u) {
                (void)ao_output(out_h, data);
                a3d_lock(idx);
                g_a3d[idx].next_push_ns = 0u;
                a3d_unlock(idx);
                return ORBIS_OK;
            } else {
                (void)submit_port_buffer(out_h, data, NULL, NULL, NULL, NULL);
                return ORBIS_OK;
            }
        }
    }

    uint64_t period = ((uint64_t)gran * 1000000000ULL) / (uint64_t)rate;
    uint64_t now = plat_time_ns();
    uint64_t sleep_ns = 0u;
    a3d_lock(idx);
    uint64_t *next = &g_a3d[idx].next_push_ns;
    if (*next < now || *next > now + period * 8u) *next = now;
    if (blocking != 0u && *next > now) {
        sleep_ns = *next - now;
    }
    *next += period;
    a3d_unlock(idx);
    if (sleep_ns > 0u) plat_sleep_ns(sleep_ns);
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_obj_reserve(uint32_t port, uint32_t *out_obj) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (!out_obj) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    uint32_t idx = port - 1u;
    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    for (uint32_t i = 0; i < AUDIO3D_MAX_OBJS; ++i) {
        if (!g_a3d[idx].objs[i].used) {
            g_a3d[idx].objs[i].used = true;
            g_a3d[idx].objs[i].gain = 1.0f;
            g_a3d[idx].objs[i].passthrough = 0u;
            g_a3d[idx].objs[i].is_ambisonics = false;
            g_a3d[idx].objs[i].ambisonics_ch = 0u;
            *out_obj = i + 1u;
            a3d_unlock(idx);
            return ORBIS_OK;
        }
    }
    a3d_unlock(idx);
    return ORBIS_AUDIO3D_ERROR_FULL;
}
static PS4_ABI int32_t a3d_obj_unreserve(uint32_t port, uint32_t obj) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (obj < 1u || obj > AUDIO3D_MAX_OBJS) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    uint32_t idx = port - 1u;
    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    g_a3d[idx].objs[obj - 1u].used = false;
    g_a3d[idx].objs[obj - 1u].gain = 1.0f;
    g_a3d[idx].objs[obj - 1u].passthrough = 0u;
    g_a3d[idx].objs[obj - 1u].is_ambisonics = false;
    g_a3d[idx].objs[obj - 1u].ambisonics_ch = 0u;
    a3d_unlock(idx);
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_obj_set_attrs(uint32_t port, uint32_t obj, uint32_t num, const void *attrs_raw) {
    if (port < 1u || port > AUDIO3D_MAX_PORTS) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (num > 0u && !attrs_raw) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    if (obj < 1u || obj > AUDIO3D_MAX_OBJS) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    uint32_t idx = port - 1u;
    a3d_lock(idx);
    if (!g_a3d[idx].open) {
        a3d_unlock(idx);
        return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    }
    if (!a3d_objects_enabled() || num == 0u) {
        a3d_unlock(idx);
        return ORBIS_OK;
    }
    Audio3dObjectState *o = &g_a3d[idx].objs[obj - 1u];
    if (!o->used) {
        o->used = true;
        o->gain = 1.0f;
        o->passthrough = 0u;
        o->is_ambisonics = false;
        o->ambisonics_ch = 0u;
    }
    const OrbisAudio3dAttribute *attrs = (const OrbisAudio3dAttribute *)attrs_raw;
    uint32_t gran = g_a3d[idx].granularity;
    if (gran > AUDIO_STACK_FRAMES) gran = AUDIO_STACK_FRAMES;
    bool diag = audio_diag_enabled();
    if (diag) g_a3d[idx].diag_set_attr_calls++;

    /* Pass 0: apply reset (7) first so subsequent attributes in the same call are preserved. */
    for (uint32_t i = 0u; i < num; ++i) {
        const OrbisAudio3dAttribute *a = &attrs[i];
        if (diag && a->id < 32u) g_a3d[idx].diag_attr_id_mask |= (1u << a->id);
        if (a->id == 7u) {
            o->gain = 1.0f;
            o->passthrough = 0u;
            o->is_ambisonics = false;
            o->ambisonics_ch = 0u;
        }
    }
    /* Pass 1: apply gain (5), passthrough (6), and Ambisonics channel (9) before mixing PCM. */
    for (uint32_t i = 0u; i < num; ++i) {
        const OrbisAudio3dAttribute *a = &attrs[i];
        if (a->id == 5u && a->value && a->size >= 4u) {
            float g = 1.0f;
            memcpy(&g, a->value, 4u);
            if (isfinite(g) && g >= 0.0f && g <= 16.0f) o->gain = g;
            if (diag) {
                if (!g_a3d[idx].diag_gain_seen) {
                    g_a3d[idx].diag_gain_seen = true;
                    g_a3d[idx].diag_gain_min = o->gain;
                    g_a3d[idx].diag_gain_max = o->gain;
                } else {
                    if (o->gain < g_a3d[idx].diag_gain_min) g_a3d[idx].diag_gain_min = o->gain;
                    if (o->gain > g_a3d[idx].diag_gain_max) g_a3d[idx].diag_gain_max = o->gain;
                }
            }
        } else if (a->id == 6u && a->value && a->size >= 4u) {
            uint32_t pt = 0u;
            memcpy(&pt, a->value, 4u);
            o->passthrough = pt;
            if (pt != 0u) o->is_ambisonics = false;
            if (diag && pt < 32u) g_a3d[idx].diag_passthrough_mask |= (1u << pt);
        } else if (a->id == 9u && a->value && a->size >= 4u) {
            uint32_t ch = 0u;
            memcpy(&ch, a->value, 4u);
            o->is_ambisonics = true;
            o->ambisonics_ch = ch;
        }
    }
    /* Pass 2: mix PCM buffers (1) into the current stereo granule. */
    for (uint32_t i = 0u; i < num; ++i) {
        const OrbisAudio3dAttribute *a = &attrs[i];
        if (a->id != 1u || !a->value || a->size < sizeof(OrbisAudio3dPcm)) continue;
        const OrbisAudio3dPcm *pcm = (const OrbisAudio3dPcm *)a->value;
        if (!pcm->samples || pcm->count == 0u) continue;
        uint32_t n = (pcm->count < gran) ? pcm->count : gran;
        float left = 0.0f;
        float right = 0.0f;
        if (o->passthrough == 1u) {
            left = o->gain;
            right = 0.0f;
        } else if (o->passthrough == 2u) {
            left = 0.0f;
            right = o->gain;
        } else if (o->is_ambisonics) {
            /* FuMa stereo decode: keep W (0) and Y (2), drop X/Z/higher harmonics to prevent
             * rear-crowd (W+X) and right-panned (W+Y) phase cancellation. */
            if (o->ambisonics_ch == 0u) {
                left = o->gain * 0.70710678f;
                right = o->gain * 0.70710678f;
            } else if (o->ambisonics_ch == 2u) {
                left = o->gain * 0.5f;
                right = -o->gain * 0.5f;
            } else {
                left = 0.0f;
                right = 0.0f;
            }
        } else {
            left = o->gain * 0.70710678f;
            right = o->gain * 0.70710678f;
        }
        if (left == 0.0f && right == 0.0f && !diag) continue;
        bool obj_nz = false;
        for (uint32_t s = 0u; s < n; ++s) {
            float v = 0.0f;
            if ((pcm->format & 1u) != 0u) {
                memcpy(&v, (const unsigned char *)pcm->samples + (size_t)s * 4u, 4u);
            } else {
                int16_t w = 0;
                memcpy(&w, (const unsigned char *)pcm->samples + (size_t)s * 2u, 2u);
                v = (float)w / 32768.0f;
            }
            if (!isfinite(v)) continue;
            if (diag && fabsf(v) > 1e-6f) obj_nz = true;
            g_a3d[idx].mix[s * 2u + 0u] += v * left;
            g_a3d[idx].mix[s * 2u + 1u] += v * right;
        }
        if (diag) {
            if (obj_nz) g_a3d[idx].diag_pcm_objs_nonzero++;
            else g_a3d[idx].diag_pcm_objs_zero++;
        }
    }
    a3d_unlock(idx);
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_ao_open(uint32_t port, int32_t uid, int32_t type, int32_t idx, uint32_t len, uint32_t freq, uint32_t param) {
    (void)port;
    return ao_open(uid, type, idx, len, freq, param);
}
static PS4_ABI int32_t a3d_ao_close(int32_t h) { return ao_close(h); }
static PS4_ABI int32_t a3d_ao_outputs(const void *p, uint32_t num) { return ao_outputs(p, num); }

size_t hle_register_audio_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        /* libSceAudioOut (12) */
        { "libSceAudioOut", "libSceAudioOut", "JfEPXVxhFqA", "sceAudioOutInit",              (void *)&ao_init },
        { "libSceAudioOut", "libSceAudioOut", "ekNvsT22rsY", "sceAudioOutOpen",              (void *)&ao_open },
        { "libSceAudioOut", "libSceAudioOut", "s1--uE9mBFw", "sceAudioOutClose",             (void *)&ao_close },
        { "libSceAudioOut", "libSceAudioOut", "QOQtbeDqsT4", "sceAudioOutOutput",            (void *)&ao_output },
        { "libSceAudioOut", "libSceAudioOut", "w3PdaSTSwGE", "sceAudioOutOutputs",           (void *)&ao_outputs },
        { "libSceAudioOut", "libSceAudioOut", "b+uAV89IlxE", "sceAudioOutSetVolume",         (void *)&ao_set_volume },
        { "libSceAudioOut", "libSceAudioOut", "GrQ9s4IrNaQ", "sceAudioOutGetPortState",      (void *)&ao_get_port_state },
        { "libSceAudioOut", "libSceAudioOut", "R5hemoKKID8", "sceAudioOutGetSystemState",    (void *)&ao_get_sys_state },
        { "libSceAudioOut", "libSceAudioOut", "xX4RLegarbg", "sceAudioOutMasteringInit",     (void *)&ao_master_init },
        { "libSceAudioOut", "libSceAudioOut", "RVWtUgoif5o", "sceAudioOutMasteringTerm",     (void *)&ao_master_term },
        { "libSceAudioOut", "libSceAudioOut", "r+qKw+ueD+Q", "sceAudioOutMasteringGetState", (void *)&ao_master_get_state },
        { "libSceAudioOut", "libSceAudioOut", "4055yaUg3EY", "sceAudioOutMasteringSetParam", (void *)&ao_master_set_param },
        /* libSceAudio3d (15) */
        { "libSceAudio3d", "libSceAudio3d", "UmCvjSmuZIw", "sceAudio3dInitialize",                  (void *)&a3d_init },
        { "libSceAudio3d", "libSceAudio3d", "WW1TS2iz5yc", "sceAudio3dTerminate",                   (void *)&a3d_term },
        { "libSceAudio3d", "libSceAudio3d", "Im+jOoa5WAI", "sceAudio3dGetDefaultOpenParameters",    (void *)&a3d_default_params },
        { "libSceAudio3d", "libSceAudio3d", "XeDDK0xJWQA", "sceAudio3dPortOpen",                    (void *)&a3d_port_open },
        { "libSceAudio3d", "libSceAudio3d", "OyVqOeVNtSk", "sceAudio3dPortClose",                   (void *)&a3d_port_close },
        { "libSceAudio3d", "libSceAudio3d", "9ZA23Ia46Po", "sceAudio3dPortGetAttributesSupported",  (void *)&a3d_port_attrs_supported },
        { "libSceAudio3d", "libSceAudio3d", "Yq9bfUQ0uJg", "sceAudio3dPortSetAttribute",            (void *)&a3d_port_set_attr },
        { "libSceAudio3d", "libSceAudio3d", "lw0qrdSjZt8", "sceAudio3dPortAdvance",                 (void *)&a3d_port_advance },
        { "libSceAudio3d", "libSceAudio3d", "VEVhZ9qd4ZY", "sceAudio3dPortPush",                    (void *)&a3d_port_push },
        { "libSceAudio3d", "libSceAudio3d", "jO2tec4dJ2M", "sceAudio3dObjectReserve",               (void *)&a3d_obj_reserve },
        { "libSceAudio3d", "libSceAudio3d", "1HXxo-+1qCw", "sceAudio3dObjectUnreserve",             (void *)&a3d_obj_unreserve },
        { "libSceAudio3d", "libSceAudio3d", "4uyHN9q4ZeU", "sceAudio3dObjectSetAttributes",         (void *)&a3d_obj_set_attrs },
        { "libSceAudio3d", "libSceAudio3d", "ucEsi62soTo", "sceAudio3dAudioOutOpen",                (void *)&a3d_ao_open },
        { "libSceAudio3d", "libSceAudio3d", "pZlOm1aF3aA", "sceAudio3dAudioOutClose",               (void *)&a3d_ao_close },
        { "libSceAudio3d", "libSceAudio3d", "HbxYY27lK6E", "sceAudio3dAudioOutOutputs",             (void *)&a3d_ao_outputs },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, defs[i].mod, defs[i].lib, defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
