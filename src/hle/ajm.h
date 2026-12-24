#ifndef MLB17_HLE_AJM_H
#define MLB17_HLE_AJM_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisAjmMp3FrameInfo {
    uint32_t sample_rate;
    uint32_t bitrate_kbps;
    uint32_t channels;
    uint32_t frame_bytes;
    uint32_t samples_per_frame;
    uint32_t mpeg_version;
} OrbisAjmMp3FrameInfo;

/* Registers all 15 libSceAjm symbols imported by MLB 17. */
size_t hle_register_ajm_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_AJM_H */
