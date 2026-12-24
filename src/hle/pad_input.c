#include "hle/pad_input.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

static struct {
    bool open;
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    uint8_t count;
} g_pad = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };

void hle_pad_set_state(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry,
                       uint8_t l2, uint8_t r2) {
    g_pad.buttons = buttons;
    g_pad.lx = lx; g_pad.ly = ly;
    g_pad.rx = rx; g_pad.ry = ry;
    g_pad.l2 = l2; g_pad.r2 = r2;
    g_pad.count++;
}

static PS4_ABI int32_t pad_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t pad_open(int32_t uid, int32_t type, int32_t idx, const void *param) {
    (void)uid; (void)type; (void)param;
    if (idx != 0) return ORBIS_KERNEL_ERROR_EINVAL;
    g_pad.open = true;
    return 1;
}
static PS4_ABI int32_t pad_close(int32_t handle) {
    if (handle != 1) return ORBIS_KERNEL_ERROR_EINVAL;
    g_pad.open = false;
    return ORBIS_OK;
}
static PS4_ABI int32_t pad_read(int32_t handle, OrbisPadData *data, int32_t count) {
    if (handle != 1 || !data || count <= 0) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(data, 0, sizeof(*data));
    data->buttons = g_pad.buttons;
    data->lx = g_pad.lx; data->ly = g_pad.ly;
    data->rx = g_pad.rx; data->ry = g_pad.ry;
    data->l2 = g_pad.l2; data->r2 = g_pad.r2;
    data->quat[3] = 1.0f;
    data->connected = 1u;
    data->timestamp = plat_time_ns() / 1000ULL;
    data->count = g_pad.count;
    return 1;
}
static PS4_ABI int32_t pad_get_info(int32_t handle, void *info) {
    if (handle != 1 || !info) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(info, 0, 128);
    ((uint8_t *)info)[28] = 1; /* connected */
    return ORBIS_OK;
}
static PS4_ABI int32_t pad_ok_arg(int32_t handle, const void *p) {
    (void)p;
    return handle == 1 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t pad_reset_light(int32_t handle) {
    return handle == 1 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

/* ---- libSceSystemGesture (10) ---- */
static uint32_t g_sg_next = 1;
static PS4_ABI int32_t sg_open(int32_t pad_h) { (void)pad_h; return (int32_t)(g_sg_next++); }
static PS4_ABI int32_t sg_close(int32_t h) { return h > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t sg_init_prim(void *r) { (void)r; return ORBIS_OK; }
static PS4_ABI int32_t sg_fin_prim(void *r) { (void)r; return ORBIS_OK; }
static PS4_ABI int32_t sg_create_rec(int32_t h, void *rec, uint32_t type, const void *p) {
    (void)rec; (void)type; (void)p;
    return h > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t sg_update(int32_t h, void *rec) { (void)rec; return h > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t sg_get_count(int32_t h, const void *rec) { (void)h; (void)rec; return 0; }
static PS4_ABI int32_t sg_get_ev(int32_t h, const void *rec, uint32_t idx, void *ev) {
    (void)h; (void)rec; (void)idx; (void)ev;
    return ORBIS_KERNEL_ERROR_ENOENT;
}

size_t hle_register_pad_input_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        /* libScePad (8) */
        { "libScePad", "libScePad", "hv1luiJrqQM", "scePadInit",                     (void *)&pad_init },
        { "libScePad", "libScePad", "xk0AcarP3V4", "scePadOpen",                     (void *)&pad_open },
        { "libScePad", "libScePad", "6ncge5+l5Qs", "scePadClose",                    (void *)&pad_close },
        { "libScePad", "libScePad", "q1cHNfGycLI", "scePadRead",                     (void *)&pad_read },
        { "libScePad", "libScePad", "gjP9-KQzoUk", "scePadGetControllerInformation", (void *)&pad_get_info },
        { "libScePad", "libScePad", "RR4novUEENY", "scePadSetLightBar",              (void *)&pad_ok_arg },
        { "libScePad", "libScePad", "DscD1i9HX1w", "scePadResetLightBar",            (void *)&pad_reset_light },
        { "libScePad", "libScePad", "yFVnOdGxvZY", "scePadSetVibration",             (void *)&pad_ok_arg },
        /* libSceSystemGesture (10) */
        { "libSceSystemGesture", "libSceSystemGesture", "qpo-mEOwje0", "sceSystemGestureOpen",                              (void *)&sg_open },
        { "libSceSystemGesture", "libSceSystemGesture", "j4yXIA2jJ68", "sceSystemGestureClose",                             (void *)&sg_close },
        { "libSceSystemGesture", "libSceSystemGesture", "3pcAvmwKCvM", "sceSystemGestureInitializePrimitiveTouchRecognizer", (void *)&sg_init_prim },
        { "libSceSystemGesture", "libSceSystemGesture", "3QYCmMlOlCY", "sceSystemGestureFinalizePrimitiveTouchRecognizer",  (void *)&sg_fin_prim },
        { "libSceSystemGesture", "libSceSystemGesture", "GgFMb22sbbI", "sceSystemGestureUpdatePrimitiveTouchRecognizer",    (void *)&sg_update },
        { "libSceSystemGesture", "libSceSystemGesture", "FWF8zkhr854", "sceSystemGestureCreateTouchRecognizer",             (void *)&sg_create_rec },
        { "libSceSystemGesture", "libSceSystemGesture", "j4h82CQWENo", "sceSystemGestureUpdateTouchRecognizer",             (void *)&sg_update },
        { "libSceSystemGesture", "libSceSystemGesture", "h8uongcBNVs", "sceSystemGestureGetTouchEventsCount",               (void *)&sg_get_count },
        { "libSceSystemGesture", "libSceSystemGesture", "TSKvgSz5ChU", "sceSystemGestureGetTouchEventByIndex",              (void *)&sg_get_ev },
        { "libSceSystemGesture", "libSceSystemGesture", "lpsXm7tzeoc", "sceSystemGestureGetTouchEventByEventID",            (void *)&sg_get_ev },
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
