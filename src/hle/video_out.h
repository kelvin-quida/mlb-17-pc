#ifndef MLB17_HLE_VIDEO_OUT_H
#define MLB17_HLE_VIDEO_OUT_H

#include "hle/sync.h"
#include "loader/nid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIDEO_OUT_MAX_PORTS   4u
#define VIDEO_OUT_MAX_BUFFERS 16u

#define ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE  ((int32_t)0x80290001)
#define ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE   ((int32_t)0x80290002)
#define ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS ((int32_t)0x80290003)
#define ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT   ((int32_t)0x8029000F)
#define ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED   ((int32_t)0x80290010)
#define ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY   ((int32_t)0x80290009)

typedef struct OrbisVideoOutBufferAttribute {
    int32_t pixel_format;
    int32_t tiling_mode;
    int32_t aspect_ratio;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_in_pixel;
    uint32_t option;
    uint32_t reserved0;
    uint64_t reserved1;
} OrbisVideoOutBufferAttribute;

typedef struct OrbisVideoOutFlipStatus {
    uint64_t count;
    uint64_t process_time;
    uint64_t tsc;
    int64_t flip_arg;
    uint64_t submit_process_time;
    uint64_t reserved0;
    int32_t gc_queue_num;
    int32_t flip_pending_num;
    int32_t current_buffer;
    uint32_t reserved1;
} OrbisVideoOutFlipStatus;

typedef struct OrbisVideoOutResolutionStatus {
    uint32_t full_width;
    uint32_t full_height;
    uint32_t pane_width;
    uint32_t pane_height;
    uint64_t refresh_rate;
    float screen_size_in_inch;
    uint16_t flags;
    uint16_t reserved0;
    uint32_t reserved1[3];
} OrbisVideoOutResolutionStatus;

typedef struct OrbisVideoOutDeviceCapabilityInfo {
    uint64_t capability;
} OrbisVideoOutDeviceCapabilityInfo;

typedef struct VideoOutBufferSlot {
    const void *left_addr;
    const void *right_addr;
    OrbisVideoOutBufferAttribute attr;
    int32_t attr_set_id;
    bool stereo;
    bool registered;
} VideoOutBufferSlot;

typedef struct VideoOutPort {
    bool open;
    int32_t user_id;
    int32_t bus_type;
    int32_t flip_rate;
    uint32_t width;
    uint32_t height;
    uint64_t flip_count;
    uint64_t last_flip_ns;
    int64_t last_flip_arg;
    int32_t current_buffer;
    HleEqueue *flip_equeue;
    uintptr_t flip_event_id;
    void *flip_event_udata;
    bool attr_sets_used[VIDEO_OUT_MAX_BUFFERS];
    VideoOutBufferSlot buffers[VIDEO_OUT_MAX_BUFFERS];
} VideoOutPort;

typedef void (*VideoOutFlipCallback)(void *udata,
                                     int32_t handle,
                                     int32_t buffer_idx,
                                     const VideoOutBufferSlot *slot,
                                     int64_t flip_arg);

typedef struct VideoOutState {
    PlatMutex lock;
    VideoOutPort ports[VIDEO_OUT_MAX_PORTS];
    uint32_t default_width;
    uint32_t default_height;
    VideoOutFlipCallback flip_cb;
    void *flip_cb_udata;
    bool initialized;
} VideoOutState;

int32_t hle_video_out_init(VideoOutState *state, uint32_t default_w, uint32_t default_h);
void hle_video_out_destroy(VideoOutState *state);
void hle_video_out_attach(VideoOutState *state);
void hle_video_out_set_flip_callback(VideoOutState *state, VideoOutFlipCallback fn, void *udata);

/* Internal helper invoked by libSceGnmDriver SubmitAndFlip */
int32_t hle_video_out_do_flip(int32_t handle, int32_t buffer_idx, int64_t flip_arg);

/* Registers all 14 libSceVideoOut symbols imported by MLB 17. */
size_t hle_register_video_out_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_VIDEO_OUT_H */
