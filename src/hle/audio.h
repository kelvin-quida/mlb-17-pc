#ifndef MLB17_HLE_AUDIO_H
#define MLB17_HLE_AUDIO_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisAudioOutPortState {
    uint16_t output;
    uint8_t channel;
    uint8_t reserved8[1];
    int16_t volume;
    uint16_t reroute_counter;
    uint64_t flag;
    uint64_t reserved64[2];
} OrbisAudioOutPortState;

typedef struct OrbisAudioOutSystemState {
    float loudness;
    uint8_t channels;
    uint8_t reserved[3];
    uint32_t dim;
    uint8_t reserved2[20];
} OrbisAudioOutSystemState;

typedef struct OrbisAudio3dOpenParameters {
    uint64_t size;
    uint32_t granularity;
    uint32_t rate;
    uint32_t max_objects;
    uint32_t queue_depth;
    uint32_t buffer_mode;
    uint32_t pad;
    uint32_t num_beds;
} OrbisAudio3dOpenParameters;

/* Registers libSceAudioOut (12) + libSceAudio3d (15) = 27 symbols. */
size_t hle_register_audio_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_AUDIO_H */
