#include "hle/pad_input.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <stdatomic.h>
#include <string.h>

static struct {
    _Atomic bool open;
    _Atomic uint32_t buttons;
    _Atomic uint32_t sticks;   /* lx | (ly<<8) | (rx<<16) | (ry<<24) */
    _Atomic uint32_t trig_cnt; /* l2 | (r2<<8) | (count<<16) */
} g_pad = { .sticks = 0x80808080u };

void hle_pad_set_state(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry,
                       uint8_t l2, uint8_t r2) {
    uint32_t sticks = (uint32_t)lx | ((uint32_t)ly << 8) |
                      ((uint32_t)rx << 16) | ((uint32_t)ry << 24);
    uint32_t prev = atomic_load_explicit(&g_pad.trig_cnt, memory_order_relaxed);
    uint8_t next_cnt = (uint8_t)(((prev >> 16) + 1u) & 0xFFu);
    uint32_t trig = (uint32_t)l2 | ((uint32_t)r2 << 8) | ((uint32_t)next_cnt << 16);
    atomic_store_explicit(&g_pad.sticks, sticks, memory_order_relaxed);
    atomic_store_explicit(&g_pad.trig_cnt, trig, memory_order_relaxed);
    atomic_store_explicit(&g_pad.buttons, buttons, memory_order_release);
}

static PS4_ABI int32_t pad_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t pad_open(int32_t uid, int32_t type, int32_t idx, const void *param) {
    (void)uid; (void)type; (void)param;
    if (idx != 0) return ORBIS_KERNEL_ERROR_EINVAL;
    atomic_store_explicit(&g_pad.open, true, memory_order_release);
    return 1;
}
static PS4_ABI int32_t pad_close(int32_t handle) {
    if (handle != 1) return ORBIS_KERNEL_ERROR_EINVAL;
    atomic_store_explicit(&g_pad.open, false, memory_order_release);
    return ORBIS_OK;
}
static PS4_ABI int32_t pad_read(int32_t handle, OrbisPadData *data, int32_t count) {
    if (handle != 1 || !data || count <= 0) return ORBIS_KERNEL_ERROR_EINVAL;
    uint32_t buttons = atomic_load_explicit(&g_pad.buttons, memory_order_acquire);
    uint32_t sticks = atomic_load_explicit(&g_pad.sticks, memory_order_relaxed);
    uint32_t trig = atomic_load_explicit(&g_pad.trig_cnt, memory_order_relaxed);
    memset(data, 0, sizeof(*data));
    data->buttons = buttons;
    data->lx = (uint8_t)(sticks & 0xFFu);
    data->ly = (uint8_t)((sticks >> 8) & 0xFFu);
    data->rx = (uint8_t)((sticks >> 16) & 0xFFu);
    data->ry = (uint8_t)((sticks >> 24) & 0xFFu);
    data->l2 = (uint8_t)(trig & 0xFFu);
    data->r2 = (uint8_t)((trig >> 8) & 0xFFu);
    data->quat[3] = 1.0f;
    data->connected = 1u;
    data->timestamp = plat_time_ns() / 1000ULL;
    data->count = (uint8_t)((trig >> 16) & 0xFFu);
    return 1;
}
static PS4_ABI int32_t pad_get_info(int32_t handle, void *info) {
    if (handle != 1 || !info) return ORBIS_KERNEL_ERROR_EINVAL;
    OrbisPadControllerInfo *ci = (OrbisPadControllerInfo *)info;
    memset(ci, 0, sizeof(*ci));
    ci->touch_pixel_density = 44.86f;
    ci->touch_res_x = 1920u;
    ci->touch_res_y = 943u;
    ci->deadzone_left = 13u;
    ci->deadzone_right = 13u;
    ci->connection_type = 0u;
    ci->connected_count = 1u;
    ci->connected = 1u;
    ci->device_class = 0;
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
