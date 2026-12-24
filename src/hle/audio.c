#include "hle/audio.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

#define AUDIO_MAX_PORTS 32u
#define AUDIO3D_MAX_PORTS 4u
#define AUDIO3D_MAX_OBJS  512u

#define ORBIS_AUDIO_OUT_ERROR_INVALID_PORT ((int32_t)0x80260003)
#define ORBIS_AUDIO_OUT_ERROR_PORT_FULL    ((int32_t)0x80260006)
#define ORBIS_AUDIO3D_ERROR_INVALID_PORT   ((int32_t)0x80EA0002)
#define ORBIS_AUDIO3D_ERROR_INVALID_PARAM  ((int32_t)0x80EA0004)
#define ORBIS_AUDIO3D_ERROR_FULL           ((int32_t)0x80EA0006)

static struct {
    bool open;
    uint32_t len;
    uint32_t freq;
    uint32_t param;
    int32_t vol[8];
} g_ao[AUDIO_MAX_PORTS];

static struct {
    bool open;
    uint32_t granularity;
    uint32_t queue_depth;
    uint32_t next_obj;
    bool objs[AUDIO3D_MAX_OBJS];
} g_a3d[AUDIO3D_MAX_PORTS];

/* ---- libSceAudioOut (12) ---- */
static PS4_ABI int32_t ao_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t ao_open(int32_t uid, int32_t type, int32_t idx, uint32_t len, uint32_t freq, uint32_t param) {
    (void)uid; (void)type; (void)idx;
    if (len == 0 || freq == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    for (uint32_t i = 0; i < AUDIO_MAX_PORTS; ++i) {
        if (!g_ao[i].open) {
            memset(&g_ao[i], 0, sizeof(g_ao[i]));
            g_ao[i].open = true;
            g_ao[i].len = len;
            g_ao[i].freq = freq;
            g_ao[i].param = param;
            for (int c = 0; c < 8; ++c) g_ao[i].vol[c] = 32768;
            int32_t handle = (int32_t)(i + 1);
            LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudioOutOpen(uid=0x%x type=%d idx=%d len=%u freq=%u param=0x%x) -> %d",
                          (unsigned)uid, type, idx, len, freq, param, handle);
            return handle;
        }
    }
    return ORBIS_AUDIO_OUT_ERROR_PORT_FULL;
}
static PS4_ABI int32_t ao_close(int32_t h) {
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    g_ao[h - 1].open = false;
    LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAudioOutClose(handle=%d) -> 0", h);
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_output(int32_t h, const void *ptr) {
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    uint32_t len = g_ao[h - 1].len;
    uint32_t freq = g_ao[h - 1].freq;
    if (ptr != NULL && freq > 0u) {
        uint64_t grain_ns = ((uint64_t)len * 1000000000ULL) / (uint64_t)freq;
        if (grain_ns > 50000000ULL) grain_ns = 50000000ULL;
        plat_sleep_ns(grain_ns);
    }
    return (int32_t)len;
}
static PS4_ABI int32_t ao_outputs(const void *param, uint32_t num) {
    (void)param;
    return (int32_t)num;
}
static PS4_ABI int32_t ao_set_volume(int32_t h, uint32_t flag, int32_t *vol) {
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
    if (!vol) return ORBIS_KERNEL_ERROR_EINVAL;
    for (int i = 0; i < 8; ++i) {
        if (flag & (1u << i)) g_ao[h - 1].vol[i] = vol[i];
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ao_get_port_state(int32_t h, OrbisAudioOutPortState *st) {
    if (!st) return ORBIS_KERNEL_ERROR_EINVAL;
    if (h < 1 || h > (int32_t)AUDIO_MAX_PORTS || !g_ao[h - 1].open) return ORBIS_AUDIO_OUT_ERROR_INVALID_PORT;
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
