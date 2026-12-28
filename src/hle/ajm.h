#ifndef MLB17_HLE_AJM_H
#define MLB17_HLE_AJM_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisAjmBuffer {
    void *address;
    uint64_t size;
} OrbisAjmBuffer;

/* Real PS4 libSceAjm MP3 frame info layout (matches sceAjmDecMp3ParseFrame). */
typedef struct OrbisAjmMp3FrameInfo {
    uint64_t frame_size;
    uint32_t num_channels;
    uint32_t samples_per_channel;
    uint32_t bitrate;
    uint32_t sample_rate;
    uint32_t encoder_delay;
    uint32_t num_frames;
    uint32_t total_samples;
    uint32_t ofl_type;
} OrbisAjmMp3FrameInfo;

/* Real PS4 libSceAjm ATRAC9 config info layout (matches sceAjmDecAt9ParseConfigData). */
typedef struct OrbisAjmAt9CodecInfo {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t frames_in_super_frame;
    uint32_t frame_samples;
    uint32_t frame_bytes;
} OrbisAjmAt9CodecInfo;

#if !defined(__cplusplus)
_Static_assert(sizeof(OrbisAjmMp3FrameInfo) == 40u, "OrbisAjmMp3FrameInfo must be 40 bytes");
_Static_assert(sizeof(OrbisAjmAt9CodecInfo) == 20u, "OrbisAjmAt9CodecInfo must be 20 bytes");
_Static_assert(offsetof(OrbisAjmAt9CodecInfo, frame_samples) == 0x0Cu,
               "OrbisAjmAt9CodecInfo.frame_samples must be at +0x0C");
_Static_assert(offsetof(OrbisAjmAt9CodecInfo, frame_bytes) == 0x10u,
               "OrbisAjmAt9CodecInfo.frame_bytes must be at +0x10");
#endif

/* Registers all 19 libSceAjm symbols (original 15 + RunBufferRa, Cancel, CodecType, At9ParseConfigData). */
size_t hle_register_ajm_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_AJM_H */
