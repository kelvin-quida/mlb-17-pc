#ifndef MLB17_HLE_AUDIO_H
#define MLB17_HLE_AUDIO_H

#include "loader/nid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORBIS_AUDIO_OUT_FMT_S16_MONO       0u
#define ORBIS_AUDIO_OUT_FMT_S16_STEREO     1u
#define ORBIS_AUDIO_OUT_FMT_S16_8CH        2u
#define ORBIS_AUDIO_OUT_FMT_FLOAT_MONO     3u
#define ORBIS_AUDIO_OUT_FMT_FLOAT_STEREO   4u
#define ORBIS_AUDIO_OUT_FMT_FLOAT_8CH      5u
#define ORBIS_AUDIO_OUT_FMT_S16_8CH_STD    6u
#define ORBIS_AUDIO_OUT_FMT_FLOAT_8CH_STD  7u

typedef struct OrbisAudioOutOutputParam {
    int32_t handle;
    const void *ptr;
} OrbisAudioOutOutputParam;

#if !defined(__cplusplus)
_Static_assert(sizeof(OrbisAudioOutOutputParam) == 16u,
               "OrbisAudioOutOutputParam must be 16 bytes");
_Static_assert(offsetof(OrbisAudioOutOutputParam, ptr) == 8u,
               "OrbisAudioOutOutputParam.ptr must be at +0x08");
#endif

typedef struct HleAudioStats {
    uint64_t output_calls;
    uint64_t outputs_calls;
    uint64_t frames_submitted;
    uint64_t nonzero_buffers;
} HleAudioStats;

typedef struct HleAudioBackend {
    void *udata;
    void *(*open_port)(void *udata, int32_t handle, uint32_t len, uint32_t freq, uint32_t param);
    void (*close_port)(void *udata, void *port_ctx);
    void (*submit_stereo_f32)(void *udata, void *port_ctx, const float *stereo_samples, uint32_t frame_count);
    void (*pace_port)(void *udata, void *port_ctx, uint32_t frame_count, uint32_t freq);
} HleAudioBackend;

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

void hle_audio_set_backend(const HleAudioBackend *backend);
void hle_audio_get_stats(HleAudioStats *out);
void hle_audio_reset_stats(void);
bool hle_audio_convert_to_stereo_f32(uint32_t param,
                                     const void *src,
                                     uint32_t frame_count,
                                     const int32_t vol[8],
                                     float *dst_stereo,
                                     bool *out_nonzero);

/* Registers libSceAudioOut (12) + libSceAudio3d (15) = 27 symbols. */
size_t hle_register_audio_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_AUDIO_H */
