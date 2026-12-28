#include "hle/video_out.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "core/tracy_bridge.h"

#include <string.h>

static VideoOutState *g_vo = NULL;

void hle_video_out_attach(VideoOutState *state) {
    g_vo = state;
}

void hle_video_out_set_flip_callback(VideoOutState *state, VideoOutFlipCallback fn, void *udata) {
    if (!state || !state->initialized) return;
    plat_mutex_lock(&state->lock);
    state->flip_cb = fn;
    state->flip_cb_udata = udata;
    plat_mutex_unlock(&state->lock);
}

int32_t hle_video_out_init(VideoOutState *state, uint32_t default_w, uint32_t default_h) {
    if (!state) return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    memset(state, 0, sizeof(*state));
    if (!plat_mutex_init(&state->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;
    state->default_width = default_w ? default_w : 1920u;
    state->default_height = default_h ? default_h : 1080u;
    state->initialized = true;
    return ORBIS_OK;
}

void hle_video_out_destroy(VideoOutState *state) {
    if (!state || !state->initialized) return;
    plat_mutex_destroy(&state->lock);
    memset(state, 0, sizeof(*state));
    if (g_vo == state) g_vo = NULL;
}

static VideoOutPort *get_port(int32_t handle) {
    if (!g_vo || !g_vo->initialized || handle < 1 || handle > (int32_t)VIDEO_OUT_MAX_PORTS) {
        return NULL;
    }
    VideoOutPort *p = &g_vo->ports[handle - 1];
    return p->open ? p : NULL;
}

int32_t hle_video_out_do_flip(int32_t handle, int32_t buffer_idx, int64_t flip_arg) {
    if (!g_vo || !g_vo->initialized) return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) {
        plat_mutex_unlock(&g_vo->lock);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    if (buffer_idx < 0 || buffer_idx >= (int32_t)VIDEO_OUT_MAX_BUFFERS ||
        !p->buffers[buffer_idx].registered) {
        plat_mutex_unlock(&g_vo->lock);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    uint64_t now = plat_time_ns();
    if (p->last_flip_ns > 0 && now > p->last_flip_ns) {
        prof_record_cpu_frame_ns(now - p->last_flip_ns);
    }
    p->last_flip_ns = now;
    p->flip_count++;
    p->last_flip_arg = flip_arg;
    p->current_buffer = buffer_idx;

    HleEqueue *eq = p->flip_equeue;
    uintptr_t eid = p->flip_event_id;
    void *udata = p->flip_event_udata;
    VideoOutBufferSlot slot_copy = p->buffers[buffer_idx];
    VideoOutFlipCallback cb = g_vo->flip_cb;
    void *cb_udata = g_vo->flip_cb_udata;
    plat_mutex_unlock(&g_vo->lock);

    if (cb) {
        cb(cb_udata, handle, buffer_idx, &slot_copy, flip_arg);
    }
    diag_frame_end(p->flip_count);
    MLB17_TRACY_FRAME_MARK("VideoOutFlip");
    if (eq) {
        (void)hle_equeue_trigger_user_event(eq, eid, udata);
    }
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_open(int32_t user_id, int32_t bus_type, int32_t index, const void *param) {
    (void)param;
    if (!g_vo || !g_vo->initialized) return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    if (index != 0) return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    plat_mutex_lock(&g_vo->lock);
    for (uint32_t i = 0; i < VIDEO_OUT_MAX_PORTS; ++i) {
        if (!g_vo->ports[i].open) {
            VideoOutPort *p = &g_vo->ports[i];
            memset(p, 0, sizeof(*p));
            p->open = true;
            p->user_id = user_id;
            p->bus_type = bus_type;
            p->width = g_vo->default_width;
            p->height = g_vo->default_height;
            p->current_buffer = -1;
            plat_mutex_unlock(&g_vo->lock);
            LOG_DEBUG_MSG(LOG_CAT_GCN, "sceVideoOutOpen(user=%d bus=%d) -> handle=%u",
                          user_id, bus_type, i + 1u);
            return (int32_t)(i + 1);
        }
    }
    plat_mutex_unlock(&g_vo->lock);
    return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
}

static PS4_ABI void vo_set_buf_attr(OrbisVideoOutBufferAttribute *attr,
                                    int32_t pixel_format, int32_t tiling_mode,
                                    int32_t aspect_ratio, uint32_t width,
                                    uint32_t height, uint32_t pitch) {
    if (!attr) return;
    memset(attr, 0, sizeof(*attr));
    attr->pixel_format = pixel_format;
    attr->tiling_mode = tiling_mode;
    attr->aspect_ratio = aspect_ratio;
    attr->width = width;
    attr->height = height;
    attr->pitch_in_pixel = pitch;
}

static int32_t alloc_attr_set_id(VideoOutPort *p) {
    for (int32_t s = 0; s < (int32_t)VIDEO_OUT_MAX_BUFFERS; ++s) {
        if (!p->attr_sets_used[s]) return s;
    }
    return -1;
}

static PS4_ABI int32_t vo_register_buffers(int32_t handle, int32_t start_idx,
                                           void *const *addrs, int32_t num,
                                           const OrbisVideoOutBufferAttribute *attr) {
    if (!addrs || !attr || start_idx < 0 || num <= 0 ||
        start_idx + num > (int32_t)VIDEO_OUT_MAX_BUFFERS) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    for (int32_t i = 0; i < num; ++i) {
        if (p->buffers[start_idx + i].registered) {
            int32_t old_set = p->buffers[start_idx + i].attr_set_id;
            plat_mutex_unlock(&g_vo->lock);
            LOG_WARN_MSG(LOG_CAT_GCN,
                         "sceVideoOutRegisterBuffers collision: handle=%d start=%d num=%d "
                         "slot=%d already registered (set=%d)",
                         handle, start_idx, num, start_idx + i, old_set);
            return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
        }
    }
    int32_t set_id = alloc_attr_set_id(p);
    if (set_id < 0) {
        plat_mutex_unlock(&g_vo->lock);
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }
    p->attr_sets_used[set_id] = true;
    for (int32_t i = 0; i < num; ++i) {
        VideoOutBufferSlot *s = &p->buffers[start_idx + i];
        s->left_addr = addrs[i];
        s->right_addr = NULL;
        s->attr = *attr;
        s->attr_set_id = set_id;
        s->stereo = false;
        s->registered = true;
    }
    p->width = attr->width;
    p->height = attr->height;
    plat_mutex_unlock(&g_vo->lock);
    LOG_DEBUG_MSG(LOG_CAT_GCN,
                  "sceVideoOutRegisterBuffers(handle=%d start=%d num=%d %ux%u fmt=%d) -> set=%d",
                  handle, start_idx, num, attr->width, attr->height, attr->pixel_format, set_id);
    return set_id;
}

static PS4_ABI int32_t vo_register_stereo_buffers(int32_t handle, int32_t start_idx,
                                                  const void *buffers, int32_t num,
                                                  const OrbisVideoOutBufferAttribute *attr) {
    if (!buffers || !attr || start_idx < 0 || num <= 0 ||
        start_idx + num > (int32_t)VIDEO_OUT_MAX_BUFFERS) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    typedef struct StereoPair { const void *left; const void *right; } StereoPair;
    const StereoPair *pairs = (const StereoPair *)buffers;

    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    for (int32_t i = 0; i < num; ++i) {
        if (p->buffers[start_idx + i].registered) {
            int32_t old_set = p->buffers[start_idx + i].attr_set_id;
            plat_mutex_unlock(&g_vo->lock);
            LOG_WARN_MSG(LOG_CAT_GCN,
                         "sceVideoOutRegisterStereoBuffers collision: handle=%d start=%d num=%d "
                         "slot=%d already registered (set=%d)",
                         handle, start_idx, num, start_idx + i, old_set);
            return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
        }
    }
    int32_t set_id = alloc_attr_set_id(p);
    if (set_id < 0) {
        plat_mutex_unlock(&g_vo->lock);
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }
    p->attr_sets_used[set_id] = true;
    for (int32_t i = 0; i < num; ++i) {
        VideoOutBufferSlot *s = &p->buffers[start_idx + i];
        s->left_addr = pairs[i].left;
        s->right_addr = pairs[i].right;
        s->attr = *attr;
        s->attr_set_id = set_id;
        s->stereo = true;
        s->registered = true;
    }
    p->width = attr->width;
    p->height = attr->height;
    plat_mutex_unlock(&g_vo->lock);
    LOG_DEBUG_MSG(LOG_CAT_GCN,
                  "sceVideoOutRegisterStereoBuffers(handle=%d start=%d num=%d %ux%u) -> set=%d",
                  handle, start_idx, num, attr->width, attr->height, set_id);
    return set_id;
}

static PS4_ABI int32_t vo_unregister_buffers(int32_t handle, int32_t attr_idx) {
    if (attr_idx < 0 || attr_idx >= (int32_t)VIDEO_OUT_MAX_BUFFERS) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    int32_t cleared = 0;
    for (int32_t i = 0; i < (int32_t)VIDEO_OUT_MAX_BUFFERS; ++i) {
        if (p->buffers[i].registered && p->buffers[i].attr_set_id == attr_idx) {
            memset(&p->buffers[i], 0, sizeof(p->buffers[i]));
            cleared++;
        }
    }
    p->attr_sets_used[attr_idx] = false;
    plat_mutex_unlock(&g_vo->lock);
    (void)cleared;
    LOG_DEBUG_MSG(LOG_CAT_GCN,
                  "sceVideoOutUnregisterBuffers(handle=%d set=%d) cleared=%d",
                  handle, attr_idx, cleared);
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_submit_flip(int32_t handle, int32_t buffer_idx,
                                      int32_t flip_mode, int64_t flip_arg) {
    (void)flip_mode;
    LOG_DEBUG_MSG(LOG_CAT_GCN, "sceVideoOutSubmitFlip(handle=%d buf=%d arg=%lld)",
                  handle, buffer_idx, (long long)flip_arg);
    return hle_video_out_do_flip(handle, buffer_idx, flip_arg);
}

static PS4_ABI int32_t vo_get_flip_status(int32_t handle, OrbisVideoOutFlipStatus *status) {
    if (!status) return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    memset(status, 0, sizeof(*status));
    status->count = p->flip_count;
    status->process_time = p->last_flip_ns / 1000ULL;
    status->tsc = plat_tsc_read();
    status->flip_arg = p->last_flip_arg;
    status->submit_process_time = status->process_time;
    status->current_buffer = p->current_buffer;
    plat_mutex_unlock(&g_vo->lock);
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_get_resolution_status(int32_t handle, OrbisVideoOutResolutionStatus *status) {
    if (!status) return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    memset(status, 0, sizeof(*status));
    status->full_width = p->width;
    status->full_height = p->height;
    status->pane_width = p->width;
    status->pane_height = p->height;
    status->refresh_rate = 3u; /* ORBIS_VIDEO_OUT_REFRESH_RATE_59_94HZ */
    status->screen_size_in_inch = 50.0f;
    plat_mutex_unlock(&g_vo->lock);
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_set_flip_rate(int32_t handle, int32_t rate) {
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    p->flip_rate = rate;
    diag_timing_set_flip_rate(rate);
    plat_mutex_unlock(&g_vo->lock);
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_add_flip_event(HleEqueue *eq, int32_t handle, void *udata) {
    if (!eq) return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    plat_mutex_lock(&g_vo->lock);
    VideoOutPort *p = get_port(handle);
    if (!p) { plat_mutex_unlock(&g_vo->lock); return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE; }
    uintptr_t eid = (uintptr_t)(0x564F0000u + (uint32_t)handle);
    p->flip_equeue = eq;
    p->flip_event_id = eid;
    p->flip_event_udata = udata;
    plat_mutex_unlock(&g_vo->lock);
    LOG_DEBUG_MSG(LOG_CAT_GCN, "sceVideoOutAddFlipEvent(handle=%d eq=%p)", handle, (void *)eq);
    return hle_equeue_add_user_event(eq, eid, udata);
}

static PS4_ABI int32_t vo_set_window_margins(int32_t handle, int32_t top, int32_t bottom) {
    (void)top; (void)bottom;
    return get_port(handle) ? ORBIS_OK : ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
}

static PS4_ABI int32_t vo_configure_output_mode(int32_t handle, int32_t mode,
                                                const void *opt, uint64_t opt_size) {
    (void)mode; (void)opt; (void)opt_size;
    return get_port(handle) ? ORBIS_OK : ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
}

static PS4_ABI int32_t vo_get_device_capability_info(int32_t handle,
                                                     OrbisVideoOutDeviceCapabilityInfo *info) {
    if (!info) return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    if (!get_port(handle)) return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    info->capability = 0; /* Standard SDR 1080p baseline */
    return ORBIS_OK;
}

static PS4_ABI int32_t vo_mode_set_any(void *mode, uint64_t size) {
    if (!mode || size == 0) return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    memset(mode, 0, (size_t)size);
    return ORBIS_OK;
}

size_t hle_register_video_out_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct {
        const char *nid;
        const char *name;
        void *fn;
    } defs[] = {
        { "Up36PTk687E", "sceVideoOutOpen",                      (void *)&vo_open },
        { "i6-sR91Wt-4", "sceVideoOutSetBufferAttribute",        (void *)&vo_set_buf_attr },
        { "w3BY+tAEiQY", "sceVideoOutRegisterBuffers",           (void *)&vo_register_buffers },
        { "lCTCOogRbk0", "sceVideoOutRegisterStereoBuffers",     (void *)&vo_register_stereo_buffers },
        { "N5KDtkIjjJ4", "sceVideoOutUnregisterBuffers",         (void *)&vo_unregister_buffers },
        { "U46NwOiJpys", "sceVideoOutSubmitFlip",                (void *)&vo_submit_flip },
        { "SbU3dwp80lQ", "sceVideoOutGetFlipStatus",             (void *)&vo_get_flip_status },
        { "6kPnj51T62Y", "sceVideoOutGetResolutionStatus",       (void *)&vo_get_resolution_status },
        { "CBiu4mCE1DA", "sceVideoOutSetFlipRate",               (void *)&vo_set_flip_rate },
        { "HXzjK9yI30k", "sceVideoOutAddFlipEvent",              (void *)&vo_add_flip_event },
        { "MTxxrOCeSig", "sceVideoOutSetWindowModeMargins",      (void *)&vo_set_window_margins },
        { "N1bEoJ4SRw4", "sceVideoOutConfigureOutputMode_",      (void *)&vo_configure_output_mode },
        { "kGVLc3htQE8", "sceVideoOutGetDeviceCapabilityInfo_",  (void *)&vo_get_device_capability_info },
        { "pjkDsgxli6c", "sceVideoOutModeSetAny_",               (void *)&vo_mode_set_any },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, "libSceVideoOut", "libSceVideoOut",
                                  defs[i].nid, defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
