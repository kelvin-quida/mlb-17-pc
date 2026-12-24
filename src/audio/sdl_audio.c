#include "audio/sdl_audio.h"
#include "core/log.h"
#include "core/platform.h"

#include <SDL3/SDL.h>
#include <string.h>

#define SDL_AUDIO_OUT_FREQ 48000
#define SDL_AUDIO_OUT_CHANNELS 2

bool sdl_audio_init(SdlAudioBackend *ctx) {
    if (!ctx) return false;
    memset(ctx, 0, sizeof(*ctx));

    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            LOG_WARN_MSG(LOG_CAT_HLE, "SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s", SDL_GetError());
            return false;
        }
        ctx->own_sdl_audio = true;
    }

    SDL_AudioSpec dev_spec = {
        .format = SDL_AUDIO_F32,
        .channels = SDL_AUDIO_OUT_CHANNELS,
        .freq = SDL_AUDIO_OUT_FREQ
    };
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev_spec);
    if (dev == 0) {
        LOG_WARN_MSG(LOG_CAT_HLE, "SDL_OpenAudioDevice failed: %s", SDL_GetError());
        if (ctx->own_sdl_audio) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            ctx->own_sdl_audio = false;
        }
        return false;
    }

    (void)SDL_ResumeAudioDevice(dev);
    ctx->device_id = (uint32_t)dev;
    ctx->initialized = true;

    const char *name = SDL_GetAudioDeviceName(dev);
    LOG_INFO_MSG(LOG_CAT_HLE, "Audio playback device opened: %s (48000 Hz stereo f32)",
                 name ? name : "default");
    return true;
}

void sdl_audio_destroy(SdlAudioBackend *ctx) {
    if (!ctx) return;
    if (ctx->initialized && ctx->device_id != 0u) {
        SDL_CloseAudioDevice((SDL_AudioDeviceID)ctx->device_id);
        ctx->device_id = 0u;
    }
    if (ctx->own_sdl_audio) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        ctx->own_sdl_audio = false;
    }
    ctx->initialized = false;
}

static void *sdl_audio_open_port(void *udata, int32_t handle, uint32_t len, uint32_t freq, uint32_t param) {
    (void)handle; (void)len; (void)param;
    SdlAudioBackend *ctx = (SdlAudioBackend *)udata;
    if (!ctx || !ctx->initialized || ctx->device_id == 0u || freq == 0u) return NULL;

    SDL_AudioSpec src_spec = {
        .format = SDL_AUDIO_F32,
        .channels = SDL_AUDIO_OUT_CHANNELS,
        .freq = (int)freq
    };
    SDL_AudioSpec dst_spec = {
        .format = SDL_AUDIO_F32,
        .channels = SDL_AUDIO_OUT_CHANNELS,
        .freq = SDL_AUDIO_OUT_FREQ
    };
    SDL_AudioStream *stream = SDL_CreateAudioStream(&src_spec, &dst_spec);
    if (!stream) {
        LOG_WARN_MSG(LOG_CAT_HLE, "SDL_CreateAudioStream failed for handle=%d freq=%u: %s",
                     handle, freq, SDL_GetError());
        return NULL;
    }
    if (!SDL_BindAudioStream((SDL_AudioDeviceID)ctx->device_id, stream)) {
        LOG_WARN_MSG(LOG_CAT_HLE, "SDL_BindAudioStream failed for handle=%d: %s",
                     handle, SDL_GetError());
        SDL_DestroyAudioStream(stream);
        return NULL;
    }
    return (void *)stream;
}

static void sdl_audio_close_port(void *udata, void *port_ctx) {
    (void)udata;
    if (!port_ctx) return;
    SDL_DestroyAudioStream((SDL_AudioStream *)port_ctx);
}

static void sdl_audio_submit_stereo_f32(void *udata,
                                        void *port_ctx,
                                        const float *stereo_samples,
                                        uint32_t frame_count) {
    (void)udata;
    if (!port_ctx || !stereo_samples || frame_count == 0u) return;
    int byte_len = (int)(frame_count * SDL_AUDIO_OUT_CHANNELS * (uint32_t)sizeof(float));
    (void)SDL_PutAudioStreamData((SDL_AudioStream *)port_ctx, stereo_samples, byte_len);
}

static void sdl_audio_pace_port(void *udata, void *port_ctx, uint32_t frame_count, uint32_t freq) {
    (void)udata;
    if (!port_ctx || frame_count == 0u || freq == 0u) return;

    SDL_AudioStream *stream = (SDL_AudioStream *)port_ctx;
    uint32_t grain_bytes = frame_count * SDL_AUDIO_OUT_CHANNELS * (uint32_t)sizeof(float);
    uint32_t target_bytes = (uint32_t)(((uint64_t)freq * 8ULL * 50ULL) / 1000ULL);
    uint32_t high_water = (grain_bytes * 3u > target_bytes) ? (grain_bytes * 3u) : target_bytes;

    uint64_t deadline = plat_time_ns() + 100000000ULL; /* 100 ms max wait */
    for (;;) {
        int queued = SDL_GetAudioStreamQueued(stream);
        if (queued < 0) {
            uint64_t grain_ns = ((uint64_t)frame_count * 1000000000ULL) / (uint64_t)freq;
            if (grain_ns > 50000000ULL) grain_ns = 50000000ULL;
            plat_sleep_ns(grain_ns);
            return;
        }
        if ((uint32_t)queued <= high_water) return;
        if (plat_time_ns() >= deadline) return;
        plat_sleep_ns(2000000ULL); /* 2 ms */
    }
}

void sdl_audio_fill_hle_backend(SdlAudioBackend *ctx, HleAudioBackend *out_backend) {
    if (!out_backend) return;
    memset(out_backend, 0, sizeof(*out_backend));
    out_backend->udata = ctx;
    out_backend->open_port = sdl_audio_open_port;
    out_backend->close_port = sdl_audio_close_port;
    out_backend->submit_stereo_f32 = sdl_audio_submit_stereo_f32;
    out_backend->pace_port = sdl_audio_pace_port;
}
