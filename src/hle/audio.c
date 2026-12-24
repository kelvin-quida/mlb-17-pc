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
#define AUDIO_STACK_FRAMES 2048u

#define ORBIS_AUDIO_OUT_ERROR_INVALID_PORT ((int32_t)0x80260003)
#define ORBIS_AUDIO_OUT_ERROR_PORT_FULL    ((int32_t)0x80260006)
#define ORBIS_AUDIO3D_ERROR_INVALID_PORT   ((int32_t)0x80EA0002)
#define ORBIS_AUDIO3D_ERROR_INVALID_PARAM  ((int32_t)0x80EA0004)
#define ORBIS_AUDIO3D_ERROR_FULL           ((int32_t)0x80EA0006)

static _Atomic int g_ao_lock = 0;
static HleAudioBackend g_backend;
static bool g_has_backend = false;

static _Atomic uint64_t g_stat_output_calls = 0;
static _Atomic uint64_t g_stat_outputs_calls = 0;
static _Atomic uint64_t g_stat_frames_submitted = 0;
static _Atomic uint64_t g_stat_nonzero_buffers = 0;

static struct {
    bool open;
    uint32_t len;
    uint32_t freq;
    uint32_t param;
    int32_t vol[8];
    void *port_ctx;
} g_ao[AUDIO_MAX_PORTS];

static struct {
    bool open;
    uint32_t granularity;
    uint32_t queue_depth;
    uint32_t next_obj;
    bool objs[AUDIO3D_MAX_OBJS];
} g_a3d[AUDIO3D_MAX_PORTS];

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
            g_ao[i].len = len;
            g_ao[i].freq = freq;
            g_ao[i].param = param;
            for (int c = 0; c < 8; ++c) g_ao[i].vol[c] = 32768;
            int32_t handle = (int32_t)(i + 1);
            if (g_has_backend && g_backend.open_port) {
                g_ao[i].port_ctx = g_backend.open_port(g_backend.udata, handle, len, freq, param);
            }
            ao_unlock();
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
    if (hle_audio_convert_to_stereo_f32(param, ptr, len, vol, stereo, &nonzero)) {
        atomic_fetch_add_explicit(&g_stat_frames_submitted, (uint64_t)len, memory_order_relaxed);
        if (nonzero) {
            atomic_fetch_add_explicit(&g_stat_nonzero_buffers, 1u, memory_order_relaxed);
        }
        if (has_be && be.submit_stereo_f32 && port_ctx) {
            ao_lock();
            if (g_ao[h - 1].open && g_ao[h - 1].port_ctx == port_ctx) {
                be.submit_stereo_f32(be.udata, port_ctx, stereo, len);
            }
            ao_unlock();
        }
    }

    if (stereo != stack_buf) free(stereo);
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
    int vidx = 0;
    for (int i = 0; i < 8; ++i) {
        if (flag & (1u << i)) g_ao[h - 1].vol[i] = vol[vidx++];
    }
    ao_unlock();
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_get_port_state(int32_t h, OrbisAudioOutPortState *st) {
    if (!st) return ORBIS_KERNEL_ERROR_EINVAL;
    ao_lock();
    bool ok = (h >= 1 && h <= (int32_t)AUDIO_MAX_PORTS && g_ao[h - 1].open);
    ao_unlock();
    if (!ok) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    memset(st, 0, sizeof(*st));
    st->output = 1; /* TV/Stereo */
    st->channel = 2;
    st->volume = 127;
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
        if (!g_a3d[i].open) {
            memset(&g_a3d[i], 0, sizeof(g_a3d[i]));
            g_a3d[i].open = true;
            g_a3d[i].granularity = p->granularity ? p->granularity : 256u;
            g_a3d[i].queue_depth = p->queue_depth ? p->queue_depth : 2u;
            *out_port = i + 1;
            LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudio3dPortOpen(uid=0x%x gran=%u rate=%u max_obj=%u q=%u) -> %u",
                          (unsigned)uid, p->granularity, p->rate, p->max_objects, p->queue_depth, *out_port);
            return ORBIS_OK;
        }
    }
    return ORBIS_AUDIO3D_ERROR_FULL;
}
static PS4_ABI int32_t a3d_port_close(uint32_t port) {
    if (port < 1 || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    g_a3d[port - 1].open = false;
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_attrs_supported(uint32_t port, uint32_t *caps, uint32_t *count) {
    static const uint32_t k_supported[] = { 1, 2, 3, 4, 5, 6, 7 };
    if (port < 1 || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (!count) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    if (caps) memcpy(caps, k_supported, sizeof(k_supported));
    *count = (uint32_t)(sizeof(k_supported) / sizeof(k_supported[0]));
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_port_set_attr(uint32_t port, uint32_t attr_id, const void *val, size_t sz) {
    (void)attr_id; (void)val; (void)sz;
    return (port >= 1 && port <= AUDIO3D_MAX_PORTS && g_a3d[port - 1].open)
        ? ORBIS_OK : ORBIS_AUDIO3D_ERROR_INVALID_PORT;
}
static PS4_ABI int32_t a3d_port_advance(uint32_t port) {
    return (port >= 1 && port <= AUDIO3D_MAX_PORTS && g_a3d[port - 1].open)
        ? ORBIS_OK : ORBIS_AUDIO3D_ERROR_INVALID_PORT;
}
static PS4_ABI int32_t a3d_port_push(uint32_t port, uint32_t blocking) {
    (void)blocking;
    return (port >= 1 && port <= AUDIO3D_MAX_PORTS && g_a3d[port - 1].open)
        ? ORBIS_OK : ORBIS_AUDIO3D_ERROR_INVALID_PORT;
}
static PS4_ABI int32_t a3d_obj_reserve(uint32_t port, uint32_t *out_obj) {
    if (port < 1 || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (!out_obj) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    for (uint32_t i = 0; i < AUDIO3D_MAX_OBJS; ++i) {
        if (!g_a3d[port - 1].objs[i]) {
            g_a3d[port - 1].objs[i] = true;
            *out_obj = i + 1;
            return ORBIS_OK;
        }
    }
    return ORBIS_AUDIO3D_ERROR_FULL;
}
static PS4_ABI int32_t a3d_obj_unreserve(uint32_t port, uint32_t obj) {
    if (port < 1 || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (obj < 1 || obj > AUDIO3D_MAX_OBJS) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
    g_a3d[port - 1].objs[obj - 1] = false;
    return ORBIS_OK;
}
static PS4_ABI int32_t a3d_obj_set_attrs(uint32_t port, uint32_t obj, uint32_t num, const void *attrs) {
    (void)num; (void)attrs;
    if (port < 1 || port > AUDIO3D_MAX_PORTS || !g_a3d[port - 1].open) return ORBIS_AUDIO3D_ERROR_INVALID_PORT;
    if (obj < 1 || obj > AUDIO3D_MAX_OBJS) return ORBIS_AUDIO3D_ERROR_INVALID_PARAM;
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
