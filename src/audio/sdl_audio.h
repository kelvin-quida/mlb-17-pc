#ifndef MLB17_SDL_AUDIO_H
#define MLB17_SDL_AUDIO_H

#include "hle/audio.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SdlAudioBackend {
    uint32_t device_id;
    bool initialized;
    bool own_sdl_audio;
} SdlAudioBackend;

bool sdl_audio_init(SdlAudioBackend *ctx);
void sdl_audio_destroy(SdlAudioBackend *ctx);
void sdl_audio_fill_hle_backend(SdlAudioBackend *ctx, HleAudioBackend *out_backend);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_SDL_AUDIO_H */
