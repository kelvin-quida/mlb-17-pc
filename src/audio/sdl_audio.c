#include "audio/sdl_audio.h"
#include "core/log.h"
#include "core/platform.h"

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

#define SDL_AUDIO_OUT_FREQ 48000
#define SDL_AUDIO_OUT_CHANNELS 2

typedef struct SdlAudioPort {
    SDL_AudioStream *stream;
    uint32_t freq;
    uint64_t next_deadline_ns;
    int64_t adjust_ns;
    int window_min;
    int window_count;
} SdlAudioPort;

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
    SdlAudioPort *port = (SdlAudioPort *)calloc(1, sizeof(*port));
    if (!port) {
        LOG_WARN_MSG(LOG_CAT_HLE, "SdlAudioPort allocation failed for handle=%d", handle);
        SDL_DestroyAudioStream(stream);
        return NULL;
    }
    port->stream = stream;
    port->freq = freq;
    return (void *)port;
}

static void sdl_audio_close_port(void *udata, void *port_ctx) {
    (void)udata;
    if (!port_ctx) return;
    SdlAudioPort *port = (SdlAudioPort *)port_ctx;
    if (port->stream) {
        SDL_DestroyAudioStream(port->stream);
        port->stream = NULL;
    }
    free(port);
}

static void sdl_audio_submit_stereo_f32(void *udata,
                                        void *port_ctx,
                                        const float *stereo_samples,
                                        uint32_t frame_count) {
    (void)udata;
    if (!port_ctx || !stereo_samples || frame_count == 0u) return;
    SdlAudioPort *port = (SdlAudioPort *)port_ctx;
    if (!port->stream) return;

    int byte_len = (int)(frame_count * SDL_AUDIO_OUT_CHANNELS * (uint32_t)sizeof(float));
    if (byte_len <= 0) return;

    int queued = SDL_GetAudioStreamQueued(port->stream);
    if (queued >= 0) {
        static const float k_silence[2048u * SDL_AUDIO_OUT_CHANNELS] = { 0 };
        int low = 2 * byte_len;
        if (queued < byte_len) {
            int pad = (low - queued < byte_len) ? (low - queued) : byte_len;
            if (pad > (int)sizeof(k_silence)) pad = (int)sizeof(k_silence);
            if (pad > 0) {
                (void)SDL_PutAudioStreamData(port->stream, k_silence, pad);
            }
            queued = low;
        }
        if (port->window_count == 0 || queued < port->window_min) {
            port->window_min = queued;
        }
        if (++port->window_count == 32) {
            uint64_t period = (port->freq > 0u)
                ? (((uint64_t)frame_count * 1000000000ULL) / (uint64_t)port->freq)
                : 0u;
            port->adjust_ns = (port->window_min > low + 2 * byte_len)
                ? (int64_t)(period / 32u)
                : (port->window_min < low)
                    ? -(int64_t)(period / 32u)
                    : 0;
            port->window_count = 0;
        }
    }
    (void)SDL_PutAudioStreamData(port->stream, stereo_samples, byte_len);
}

static void sdl_audio_pace_port(void *udata, void *port_ctx, uint32_t frame_count, uint32_t freq) {
    (void)udata;
    if (!port_ctx || frame_count == 0u || freq == 0u) return;

    SdlAudioPort *port = (SdlAudioPort *)port_ctx;
    uint64_t period = ((uint64_t)frame_count * 1000000000ULL) / (uint64_t)freq;
    if (period == 0u) return;

    uint64_t now = plat_time_ns();
    if (port->next_deadline_ns == 0u || now > port->next_deadline_ns + period * 8u) {
        port->next_deadline_ns = now;
    } else if (port->next_deadline_ns > now) {
        uint64_t wait_ns = port->next_deadline_ns - now;
        if (wait_ns > 100000000ULL) wait_ns = 100000000ULL;
        plat_sleep_ns(wait_ns);
    }

    int64_t step = (int64_t)period + port->adjust_ns;
    int64_t min_step = (int64_t)(period / 2u);
    int64_t max_step = (int64_t)(period * 2u);
    if (step < min_step) step = min_step;
    if (step > max_step) step = max_step;
    port->next_deadline_ns += (uint64_t)step;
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
