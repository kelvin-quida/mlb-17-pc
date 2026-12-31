/* libSceAjm: synchronous audio decoder batches matching PS4 SDK chunk ABI.
 * ATRAC9 (codec 1) is decoded by LibAtrac9 (MIT, third_party/LibAtrac9).
 * MP3 (codec 0) is decoded by minimp3 (CC0, third_party/minimp3).
 * Reference architecture: ChronoRixun/show24-pc src/runtime_ajm.c & runtime_mlb.c. */
#include "hle/ajm.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wtype-limits"
#endif

#ifdef _MSC_VER
#pragma push_macro("_MSC_VER")
#undef _MSC_VER
#include "libatrac9.h"
#pragma pop_macro("_MSC_VER")
#else
#include "libatrac9.h"
#endif

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#define MINIMP3_NO_SIMD
#include "minimp3.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define AJM_ERR_INVALID_CONTEXT   ((int32_t)0x80930002)
#define AJM_ERR_INVALID_INSTANCE  ((int32_t)0x80930003)
#define AJM_ERR_INVALID_BATCH     ((int32_t)0x80930004)
#define AJM_ERR_INVALID_PARAMETER ((int32_t)0x80930005)
#define AJM_ERR_OUT_OF_RESOURCES  ((int32_t)0x80930007)
#define AJM_ERR_ALREADY_REG       ((int32_t)0x80930009)
#define AJM_ERR_NOT_REGISTERED    ((int32_t)0x8093000A)
#define AJM_ERR_WRONG_REVISION    ((int32_t)0x8093000B)
#define AJM_ERR_MALFORMED_BATCH   ((int32_t)0x80930011)
#define AJM_ERR_CANCELLED         ((int32_t)0x80930017)

#define AJM_RESULT_NOT_INITIALIZED  0x01u
#define AJM_RESULT_INVALID_PARAM    0x04u
#define AJM_RESULT_PARTIAL_INPUT    0x08u
#define AJM_RESULT_NOT_ENOUGH_ROOM  0x10u
#define AJM_RESULT_CODEC_ERROR      0x40000000u
#define AJM_RESULT_FATAL            0x80000000u

#define AJM_STATISTICS_INSTANCE 0x80000u
#define AJM_MAX_INSTANCES       0x3fffu
#define AJM_MAX_CONTEXTS        8u
#define AJM_MAX_BATCHES         256u
#define AJM_MAX_CODECS          24u

enum {
    IDENT_JOB            = 0,
    IDENT_INPUT_RUN      = 1,
    IDENT_INPUT_CONTROL  = 2,
    IDENT_CONTROL_FLAGS  = 3,
    IDENT_RUN_FLAGS      = 4,
    IDENT_RETURN_ADDRESS = 6,
    IDENT_INLINE         = 7,
    IDENT_OUTPUT_RUN     = 17,
    IDENT_OUTPUT_CONTROL = 18
};

enum {
    AJM_FMT_S16   = 0,
    AJM_FMT_S32   = 1,
    AJM_FMT_FLOAT = 2
};

#define RUN_CODEC_INFO(f)      (((f) >> 11) & 1u)
#define RUN_MULTIPLE_FRAMES(f) (((f) >> 12) & 1u)
#define CONTROL_RESET(f)       (((f) >> 13) & 1u)
#define CONTROL_INITIALIZE(f)  (((f) >> 14) & 1u)
#define CONTROL_RESAMPLE(f)    (((f) >> 15) & 1u)
#define SIDEBAND_GAPLESS(f)    (((f) >> 45) & 1u)
#define SIDEBAND_FORMAT(f)     (((f) >> 46) & 1u)
#define SIDEBAND_STREAM(f)     (((f) >> 47) & 1u)

typedef struct AjmChunk {
    uint32_t word;
    uint32_t size;
} AjmChunk;

typedef struct AjmChunkBuffer {
    uint32_t word;
    uint32_t size;
    void *address;
} AjmChunkBuffer;

typedef struct AjmSidebandResult {
    int32_t result;
    int32_t internal_result;
} AjmSidebandResult;

typedef struct AjmSidebandStream {
    int32_t input_consumed;
    int32_t output_written;
    uint64_t total_decoded_samples;
} AjmSidebandStream;

typedef struct AjmSidebandFormat {
    uint32_t channels;
    uint32_t channel_mask;
    uint32_t sample_rate;
    uint32_t encoding;
    uint32_t bitrate;
    uint32_t reserved;
} AjmSidebandFormat;

typedef struct AjmSidebandGapless {
    uint32_t total_samples;
    uint16_t skip_samples;
    uint16_t skipped_samples;
} AjmSidebandGapless;

typedef struct AjmAt9RunInfo {
    uint32_t super_frame_size;
    uint32_t frames_in_super_frame;
    uint32_t next_frame_size;
    uint32_t frame_samples;
} AjmAt9RunInfo;

typedef struct AjmBatchError {
    int32_t error_code;
    const void *job_address;
    uint32_t command_offset;
    const void *job_return_address;
} AjmBatchError;

_Static_assert(sizeof(AjmChunkBuffer) == 16u, "AjmChunkBuffer must be 16 bytes");
_Static_assert(sizeof(AjmSidebandFormat) == 24u, "AjmSidebandFormat must be 24 bytes");
_Static_assert(sizeof(AjmSidebandGapless) == 8u, "AjmSidebandGapless must be 8 bytes");
_Static_assert(sizeof(AjmSidebandStream) == 16u, "AjmSidebandStream must be 16 bytes");

typedef struct AjmInstance {
    bool used;
    int codec;
    int format;
    int channels_hint;
    int gapless_loop;
    uint32_t codec_flags;

    /* ATRAC9 state */
    void *at9_handle;
    unsigned char at9_config[4];
    bool at9_initialized;
    Atrac9CodecInfo at9_info;
    uint32_t superframe_remain;
    uint32_t frames;

    /* Gapless state */
    AjmSidebandGapless gapless_init;
    AjmSidebandGapless gapless;
    uint64_t total_samples;

    /* MP3 state (minimp3) */
    mp3dec_t *mp3;
    uint32_t mp3_header;
    uint32_t mp3_channels;
    uint32_t mp3_rate;
    uint32_t mp3_bitrate;
    uint32_t mp3_frame_samples;

    /* Opt-in MLB17_AUDIO_DIAG=1 counters */
    uint64_t diag_jobs;
    uint64_t diag_resets;
    uint64_t diag_gapless_sets;
    uint64_t diag_in_bytes;
    uint64_t diag_out_bytes;
    uint64_t diag_zero_out_runs;
    uint32_t diag_err_mask;
    uint32_t diag_last_gl_total;
    uint16_t diag_last_gl_skip;
} AjmInstance;

typedef struct AjmContext {
    bool registered[AJM_MAX_CODECS];
    AjmInstance instances[AJM_MAX_INSTANCES + 1u];
} AjmContext;

typedef struct AjmBatch {
    bool used;
    uint32_t context;
    bool canceled;
} AjmBatch;

static _Atomic int g_ajm_lock = 0;
static AjmContext *g_contexts[AJM_MAX_CONTEXTS + 1u];
static AjmBatch g_batches[AJM_MAX_BATCHES];
static uint64_t g_ajm_diag_last_ns = 0u;

static bool ajm_diag_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("MLB17_AUDIO_DIAG");
        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v != 0;
}

typedef struct AjmDiagRow {
    uint32_t ctx;
    uint32_t inst;
    int codec;
    int format;
    uint64_t jobs;
    uint64_t resets;
    uint64_t gapless_sets;
    uint64_t in_bytes;
    uint64_t out_bytes;
    uint64_t zero_out_runs;
    uint32_t err_mask;
    uint32_t last_gl_total;
    uint16_t last_gl_skip;
} AjmDiagRow;

static void ajm_lock(void);
static void ajm_unlock(void);

static void ajm_diag_maybe_dump(void) {
    if (!ajm_diag_enabled()) return;
    uint64_t now = plat_time_ns();
    AjmDiagRow rows[32];
    size_t row_count = 0u;

    ajm_lock();
    if (g_ajm_diag_last_ns == 0u) {
        g_ajm_diag_last_ns = now;
        ajm_unlock();
        return;
    }
    if (now - g_ajm_diag_last_ns < 5000000000ULL) {
        ajm_unlock();
        return;
    }
    g_ajm_diag_last_ns = now;

    for (uint32_t ci = 1u; ci <= AJM_MAX_CONTEXTS; ++ci) {
        AjmContext *c = g_contexts[ci];
        if (!c) continue;
        for (uint32_t i = 1u; i <= AJM_MAX_INSTANCES; ++i) {
            AjmInstance *in = &c->instances[i];
            if (!in->used || in->diag_jobs == 0u) continue;
            if (row_count < sizeof(rows) / sizeof(rows[0])) {
                AjmDiagRow *r = &rows[row_count++];
                r->ctx = ci;
                r->inst = i | ((uint32_t)in->codec << 14);
                r->codec = in->codec;
                r->format = in->format;
                r->jobs = in->diag_jobs;
                r->resets = in->diag_resets;
                r->gapless_sets = in->diag_gapless_sets;
                r->in_bytes = in->diag_in_bytes;
                r->out_bytes = in->diag_out_bytes;
                r->zero_out_runs = in->diag_zero_out_runs;
                r->err_mask = in->diag_err_mask;
                r->last_gl_total = in->diag_last_gl_total;
                r->last_gl_skip = in->diag_last_gl_skip;
            }
            in->diag_jobs = 0u;
            in->diag_resets = 0u;
            in->diag_gapless_sets = 0u;
            in->diag_in_bytes = 0u;
            in->diag_out_bytes = 0u;
            in->diag_zero_out_runs = 0u;
            in->diag_err_mask = 0u;
        }
    }
    ajm_unlock();

    for (size_t i = 0u; i < row_count; ++i) {
        const AjmDiagRow *r = &rows[i];
        LOG_INFO_MSG(LOG_CAT_HLE,
                     "AUDIO_DIAG ajm ctx=%u inst=0x%x codec=%d fmt=%d jobs=%llu resets=%llu gl_sets=%llu in=%lluB out=%lluB zero_runs=%llu err=0x%x last_gl=(tot=%u skip=%u)",
                     r->ctx, r->inst, r->codec, r->format,
                     (unsigned long long)r->jobs,
                     (unsigned long long)r->resets,
                     (unsigned long long)r->gapless_sets,
                     (unsigned long long)r->in_bytes,
                     (unsigned long long)r->out_bytes,
                     (unsigned long long)r->zero_out_runs,
                     r->err_mask,
                     r->last_gl_total,
                     (unsigned)r->last_gl_skip);
    }
}

static void ajm_lock(void) {
    while (atomic_exchange_explicit(&g_ajm_lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
}

static void ajm_unlock(void) {
    atomic_store_explicit(&g_ajm_lock, 0, memory_order_release);
}

static inline uint32_t chunk_ident(uint32_t word) { return word & 0x3fu; }
static inline uint32_t chunk_payload(uint32_t word) { return (word >> 6) & 0xfffffu; }
static inline uint32_t chunk_header(uint32_t id, uint32_t val) {
    return (id & 0x3fu) | ((val & 0xfffffu) << 6);
}

static uint32_t ajm_channel_mask(int channels) {
    switch (channels) {
    case 1: return 0x004u;
    case 2: return 0x003u;
    case 4: return 0x033u;
    case 6: return 0x60fu;
    case 8: return 0x63fu;
    default: return 0u;
    }
}

static inline uint32_t ajm_pcm_sample_bytes(int fmt) {
    return (fmt == AJM_FMT_S16) ? 2u : 4u;
}

static AjmContext *ajm_get_context(uint32_t id) {
    return (id >= 1u && id <= AJM_MAX_CONTEXTS) ? g_contexts[id] : NULL;
}

/* ---- Batch builders (return pointer to next free byte in buffer!) ---- */

static unsigned char *put_buf_chunk(unsigned char *p, uint32_t id,
                                    const void *addr, uint64_t size) {
    AjmChunkBuffer c;
    c.word = chunk_header(id, 0u);
    c.size = (uint32_t)size;
    c.address = (void *)(uintptr_t)addr;
    memcpy(p, &c, sizeof(c));
    return p + sizeof(c);
}

static unsigned char *put_flags_chunk(unsigned char *p, uint32_t id, uint64_t flags) {
    AjmChunk c;
    c.word = chunk_header(id, (uint32_t)(flags >> 32));
    c.size = (uint32_t)flags;
    memcpy(p, &c, sizeof(c));
    return p + sizeof(c);
}

static void *finish_job_chunk(unsigned char *start, unsigned char *end, uint32_t instance) {
    AjmChunk job;
    job.word = chunk_header(IDENT_JOB, instance);
    job.size = (uint32_t)(end - start - sizeof(AjmChunk));
    memcpy(start, &job, sizeof(job));
    return end;
}

static PS4_ABI void *ajm_job_inline(void *buffer, const void *data,
                                    uint64_t size, const void **out_addr) {
    if (!buffer) return NULL;
    uint32_t aligned = (uint32_t)((size + 7u) & ~UINT64_C(7));
    AjmChunk c;
    c.word = chunk_header(IDENT_INLINE, 0u);
    c.size = aligned;
    memcpy(buffer, &c, sizeof(c));
    unsigned char *p = (unsigned char *)buffer + sizeof(c);
    if (data && size > 0u) {
        memcpy(p, data, (size_t)size);
    }
    if (aligned > size) {
        memset(p + size, 0, (size_t)(aligned - size));
    }
    if (out_addr) *out_addr = p;
    return p + aligned;
}

static PS4_ABI void *ajm_job_control(void *buffer, uint32_t instance, uint64_t flags,
                                     const void *in, uint64_t in_size,
                                     void *out, uint64_t out_size,
                                     void *return_address) {
    if (!buffer) return NULL;
    unsigned char *p = (unsigned char *)buffer + sizeof(AjmChunk);
    if (return_address) p = put_buf_chunk(p, IDENT_RETURN_ADDRESS, return_address, 0u);
    p = put_buf_chunk(p, IDENT_INPUT_CONTROL, in, in_size);
    uint64_t mask = (instance == AJM_STATISTICS_INSTANCE)
                        ? UINT64_C(0xC0018007)
                        : UINT64_C(0x60000000E7FF);
    p = put_flags_chunk(p, IDENT_CONTROL_FLAGS, flags & mask);
    p = put_buf_chunk(p, IDENT_OUTPUT_CONTROL, out, out_size);
    return finish_job_chunk((unsigned char *)buffer, p, instance);
}

static PS4_ABI void *ajm_job_run(void *buffer, uint32_t instance, uint64_t flags,
                                 const void *in, uint64_t in_size,
                                 void *out, uint64_t out_size,
                                 void *sideband, uint64_t sideband_size,
                                 void *return_address) {
    if (!buffer) return NULL;
    unsigned char *p = (unsigned char *)buffer + sizeof(AjmChunk);
    if (return_address) p = put_buf_chunk(p, IDENT_RETURN_ADDRESS, return_address, 0u);
    p = put_buf_chunk(p, IDENT_INPUT_RUN, in, in_size);
    p = put_flags_chunk(p, IDENT_RUN_FLAGS, flags & UINT64_C(0xE00000001FFF));
    p = put_buf_chunk(p, IDENT_OUTPUT_RUN, out, out_size);
    p = put_buf_chunk(p, IDENT_OUTPUT_CONTROL, sideband, sideband_size);
    return finish_job_chunk((unsigned char *)buffer, p, instance);
}

static PS4_ABI void *ajm_job_run_split(void *buffer, uint32_t instance, uint64_t flags,
                                       const OrbisAjmBuffer *in, uint64_t in_count,
                                       const OrbisAjmBuffer *out, uint64_t out_count,
                                       void *sideband, uint64_t sideband_size,
                                       void *return_address) {
    if (!buffer) return NULL;
    unsigned char *p = (unsigned char *)buffer + sizeof(AjmChunk);
    if (return_address) p = put_buf_chunk(p, IDENT_RETURN_ADDRESS, return_address, 0u);
    for (uint64_t i = 0; i < in_count; ++i) {
        p = put_buf_chunk(p, IDENT_INPUT_RUN, in[i].address, in[i].size);
    }
    p = put_flags_chunk(p, IDENT_RUN_FLAGS, flags & UINT64_C(0xE00000001FFF));
    for (uint64_t i = 0; i < out_count; ++i) {
        p = put_buf_chunk(p, IDENT_OUTPUT_RUN, out[i].address, out[i].size);
    }
    p = put_buf_chunk(p, IDENT_OUTPUT_CONTROL, sideband, sideband_size);
    return finish_job_chunk((unsigned char *)buffer, p, instance);
}

/* ---- Output writer helper ---- */

typedef struct AjmOutput {
    AjmChunkBuffer *chunks;
    int count;
    int current;
    uint32_t offset;
} AjmOutput;

static uint64_t ajm_output_room(const AjmOutput *o) {
    uint64_t room = 0u;
    for (int i = o->current; i < o->count; ++i) {
        room += (uint64_t)o->chunks[i].size - (i == o->current ? o->offset : 0u);
    }
    return room;
}

static void ajm_output_write(AjmOutput *o, const unsigned char *data, uint64_t size) {
    while (size > 0u && o->current < o->count) {
        AjmChunkBuffer *c = &o->chunks[o->current];
        uint64_t n = (uint64_t)c->size - o->offset;
        if (n > size) n = size;
        if (c->address) {
            memcpy((unsigned char *)c->address + o->offset, data, (size_t)n);
        }
        data += n;
        size -= n;
        o->offset += (uint32_t)n;
        if (o->offset == c->size) {
            o->current++;
            o->offset = 0u;
        }
    }
}

/* ---- Gapless helpers ---- */

static void gapless_reset(AjmInstance *in) {
    in->gapless.total_samples = in->gapless_init.total_samples;
    in->gapless.skip_samples = in->gapless_init.skip_samples;
    in->gapless.skipped_samples = 0u;
}

static inline bool gapless_end(const AjmInstance *in) {
    return in->gapless_init.total_samples != 0u && in->gapless.total_samples == 0u;
}

/* ---- ATRAC9 decoding (LibAtrac9) ---- */

static void at9_reset(AjmInstance *in) {
    if (in->at9_handle) {
        Atrac9ReleaseHandle(in->at9_handle);
        in->at9_handle = NULL;
    }
    in->at9_handle = Atrac9GetHandle();
    in->at9_initialized = (in->at9_handle != NULL &&
                           Atrac9InitDecoder(in->at9_handle, in->at9_config) == 0);
    if (in->at9_initialized) {
        (void)Atrac9GetCodecInfo(in->at9_handle, &in->at9_info);
    } else {
        memset(&in->at9_info, 0, sizeof(in->at9_info));
    }
    in->frames = 0u;
    in->superframe_remain = (uint32_t)in->at9_info.superframeSize;
}

static uint32_t at9_next_frame_bytes(const AjmInstance *in) {
    uint32_t frame = (uint32_t)in->at9_info.frameSamples;
    uint32_t skip = (in->gapless.skip_samples < frame) ? in->gapless.skip_samples : frame;
    uint32_t samples = frame - skip;
    if (in->gapless_init.total_samples != 0u && in->gapless.total_samples < samples) {
        samples = in->gapless.total_samples;
    }
    return samples * (uint32_t)in->at9_info.channels * ajm_pcm_sample_bytes(in->format);
}

static uint32_t at9_decode_frame(AjmInstance *in, const unsigned char **input,
                                 uint64_t *input_size, AjmOutput *out,
                                 uint32_t *samples_written, int32_t *internal) {
    int channels = in->at9_info.channels;
    int frame = in->at9_info.frameSamples;
    int used = 0;
    int16_t pcm[256 * 8];

    if (channels <= 0 || frame <= 0 || frame * channels > (int)(sizeof(pcm) / sizeof(pcm[0]))) {
        return AJM_RESULT_CODEC_ERROR | AJM_RESULT_FATAL;
    }

    int err = Atrac9Decode(in->at9_handle, *input, pcm, &used);
    if (err != 0) {
        if (internal) *internal = err;
        return AJM_RESULT_CODEC_ERROR | AJM_RESULT_FATAL;
    }
    *input += used;
    *input_size -= (uint64_t)used;
    in->superframe_remain -= (uint32_t)used;

    uint32_t skip = 0u;
    if (in->gapless.skip_samples > 0u) {
        skip = (in->gapless.skip_samples < (uint32_t)frame)
                   ? in->gapless.skip_samples
                   : (uint32_t)frame;
        in->gapless.skip_samples = (uint16_t)(in->gapless.skip_samples - skip);
    }
    uint32_t samples = (uint32_t)frame - skip;
    if (in->gapless_init.total_samples != 0u && samples > in->gapless.total_samples) {
        samples = in->gapless.total_samples;
    }
    uint32_t sample_bytes = ajm_pcm_sample_bytes(in->format);
    uint64_t room_samples = ajm_output_room(out) / ((uint64_t)channels * sample_bytes);
    if (samples > room_samples) samples = (uint32_t)room_samples;

    unsigned char converted[256 * 8 * 4];
    bool non_interleaved = ((in->codec_flags >> 8) & 1u) != 0u;
    for (uint32_t s = 0u; s < samples; ++s) {
        for (int c = 0; c < channels; ++c) {
            int16_t v = pcm[(skip + s) * (uint32_t)channels + (uint32_t)c];
            size_t idx = non_interleaved ? ((size_t)c * samples + s)
                                         : ((size_t)s * (size_t)channels + (size_t)c);
            if (in->format == AJM_FMT_S16) {
                memcpy(converted + idx * 2u, &v, 2u);
            } else if (in->format == AJM_FMT_S32) {
                int32_t w = (int32_t)v << 16;
                memcpy(converted + idx * 4u, &w, 4u);
            } else {
                float fv = (float)v / 32768.0f;
                memcpy(converted + idx * 4u, &fv, 4u);
            }
        }
    }
    ajm_output_write(out, converted, (uint64_t)samples * (uint64_t)channels * sample_bytes);
    *samples_written = samples;
    in->gapless.skipped_samples = (uint16_t)(in->gapless.skipped_samples + ((uint32_t)frame - samples));
    if (in->gapless_init.total_samples != 0u) {
        in->gapless.total_samples -= samples;
    }

    in->frames++;
    uint32_t fisf = (uint32_t)in->at9_info.framesInSuperframe;
    if (fisf > 0u && (in->frames % fisf) == 0u) {
        uint64_t skip_bytes = (in->superframe_remain < *input_size)
                                  ? in->superframe_remain
                                  : *input_size;
        *input += skip_bytes;
        *input_size -= skip_bytes;
        in->superframe_remain = (uint32_t)in->at9_info.superframeSize;
        in->frames = 0u;
    } else if (fisf > 0u && gapless_end(in)) {
        while ((in->frames % fisf) != 0u && *input_size > 0u) {
            if (Atrac9Decode(in->at9_handle, *input, pcm, &used) != 0) break;
            *input += used;
            *input_size -= (uint64_t)used;
            in->superframe_remain -= (uint32_t)used;
            in->frames++;
        }
        uint64_t skip_bytes = (in->superframe_remain < *input_size)
                                  ? in->superframe_remain
                                  : *input_size;
        *input += skip_bytes;
        *input_size -= skip_bytes;
        in->superframe_remain = (uint32_t)in->at9_info.superframeSize;
        in->frames = 0u;
    }
    return 0u;
}

static void at9_parse_riff(AjmInstance *in, const unsigned char **input, uint64_t *size) {
    const unsigned char *p = *input;
    const unsigned char *end = p + *size;
    if (p + 12u > end) return;
    p += 12u;
    while (p + 8u <= end) {
        uint32_t tag = 0u, length = 0u;
        memcpy(&tag, p, 4u);
        memcpy(&length, p + 4u, 4u);
        p += 8u;
        if (tag == 0x61746164u) break; /* "data" */
        if (tag == 0x20746d66u && length >= 52u && p + 52u <= end) { /* "fmt " */
            memcpy(in->at9_config, p + 44u, 4u);
            at9_reset(in);
        } else if (tag == 0x74636166u && length >= 12u && p + 12u <= end) { /* "fact" */
            uint32_t total = 0u, delay = 0u;
            memcpy(&total, p, 4u);
            memcpy(&delay, p + 4u, 4u);
            in->gapless_init.total_samples = total;
            in->gapless_init.skip_samples = (uint16_t)delay;
            gapless_reset(in);
        }
        if ((uint64_t)length > (uint64_t)(end - p)) break;
        p += length;
    }
    *size -= (uint64_t)(p - *input);
    *input = p;
}

/* ---- MP3 frame header parsing (with Sony FGH OFL gapless block) ---- */

static const int32_t k_mp3_rates[4][4] = {
    { 11025, 12000,  8000, 0 },
    {     0,     0,     0, 0 },
    { 22050, 24000, 16000, 0 },
    { 44100, 48000, 32000, 0 }
};

static const int32_t k_mp3_kbps[4][16] = {
    { 0, 8, 16, 24, 32, 40, 48, 56, 64,  80,  96, 112, 128, 144, 160, 0 },
    { 0 },
    { 0, 8, 16, 24, 32, 40, 48, 56, 64,  80,  96, 112, 128, 144, 160, 0 },
    { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 }
};

static uint32_t read_bits_be(const uint8_t *data, size_t *offset, unsigned count) {
    uint32_t value = 0u;
    for (unsigned i = 0u; i < count; ++i, ++(*offset)) {
        value = (value << 1) | ((data[*offset / 8u] >> (7u - (*offset % 8u))) & 1u);
    }
    return value;
}

static PS4_ABI int32_t ajm_mp3_parse_frame(const uint8_t *data, uint32_t size,
                                           int32_t parse_ofl, OrbisAjmMp3FrameInfo *frame) {
    if (!data || size < 4u || !frame) return AJM_ERR_INVALID_PARAMETER;
    uint32_t h = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                 ((uint32_t)data[2] << 8)  | (uint32_t)data[3];
    if ((h >> 21) != 0x7ffu || ((h >> 17) & 3u) != 1u) return AJM_ERR_INVALID_PARAMETER;

    unsigned version = (h >> 19) & 3u;
    unsigned protection = (h >> 16) & 1u;
    unsigned bitrate_index = (h >> 12) & 15u;
    unsigned rate_index = (h >> 10) & 3u;
    unsigned padding = (h >> 9) & 1u;
    unsigned mono = (((h >> 6) & 3u) == 3u);

    uint32_t sr = (uint32_t)k_mp3_rates[version][rate_index];
    uint32_t br = (uint32_t)k_mp3_kbps[version][bitrate_index] * 1000u;
    if (sr == 0u || br == 0u) return AJM_ERR_INVALID_PARAMETER;

    frame->sample_rate = sr;
    frame->bitrate = br;
    frame->num_channels = mono ? 1u : 2u;
    frame->samples_per_channel = (version == 3u) ? 1152u : 576u;
    frame->frame_size = (uint64_t)(version == 3u ? 144u : 72u) * br / sr + padding;
    frame->encoder_delay = 0u;
    frame->num_frames = 0u;
    frame->total_samples = 0u;
    frame->ofl_type = 0u;

    if (!parse_ofl || frame->frame_size > size) return ORBIS_OK;

    const uint8_t *body = data + 4u;
    const uint8_t *end = data + frame->frame_size;
    size_t bit = protection ? 0u : 16u;
    bit += (version == 3u) ? (mono ? 18u : 20u) : (mono ? 9u : 10u);

    uint32_t part23 = 0u;
    unsigned granules = (version == 3u) ? 2u : 1u;
    for (unsigned gr = 0u; gr < granules; ++gr) {
        for (unsigned ch = 0u; ch < frame->num_channels; ++ch) {
            if ((bit + 12u) / 8u >= (size_t)(end - body)) return ORBIS_OK;
            part23 += read_bits_be(body, &bit, 12u);
            bit += (version == 3u) ? 47u : 51u;
        }
    }
    bit += part23;
    const uint8_t *p = body + (bit + 7u) / 8u;
    if (p + 10u >= end || memcmp(p, "Xing", 4) == 0 ||
        memcmp(p, "Info", 4) == 0 || memcmp(p, "VBRI", 4) == 0) {
        return ORBIS_OK;
    }
    while (p + 9u < end && *p != 0xB4u) ++p;
    if (p + 9u >= end) return ORBIS_OK;

    uint8_t crc = 0xffu;
    for (int i = 0; i < 9; ++i) {
        for (int j = 7; j >= 0; --j) {
            bool bit_diff = (((crc >> 7) & 1u) != ((uint32_t)(p[i] >> j) & 1u));
            crc = bit_diff ? (uint8_t)(crc * 2u) : (uint8_t)((crc * 2u) ^ 0x45u);
        }
    }
    if (p[9] != crc) return ORBIS_OK;
    frame->encoder_delay = ((uint32_t)p[1] << 8) | p[2];
    frame->total_samples = ((uint32_t)p[3] << 24) | ((uint32_t)p[4] << 16) |
                           ((uint32_t)p[5] << 8)  | p[6];
    frame->ofl_type = 3u; /* FGH */
    return ORBIS_OK;
}

static PS4_ABI int32_t ajm_at9_parse_config(const uint8_t *config, OrbisAjmAt9CodecInfo *info) {
    static const uint32_t k_rates[16] = {
        11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
        44100, 48000, 64000, 88200, 96000, 128000, 176400, 192000
    };
    static const uint8_t k_frame_power[16] = {
        6, 6, 7, 7, 7, 8, 8, 8, 6, 6, 7, 7, 7, 8, 8, 8
    };
    static const uint8_t k_channels[6] = { 1, 2, 2, 6, 8, 4 };

    if (!config || !info) return AJM_ERR_INVALID_PARAMETER;
    unsigned rate = (unsigned)(config[1] >> 4);
    unsigned layout = (unsigned)((config[1] >> 1) & 7u);
    if (config[0] != 0xfeu || (config[1] & 1u) != 0u || layout > 5u) {
        return AJM_ERR_INVALID_INSTANCE; /* 0x80930003 */
    }
    unsigned frame_bytes = (((unsigned)config[2] << 3) | (unsigned)(config[3] >> 5)) + 1u;
    unsigned superframe = (unsigned)((config[3] >> 3) & 3u);
    info->sample_rate = k_rates[rate];
    info->channels = k_channels[layout];
    info->frames_in_super_frame = 1u << superframe;
    info->frame_samples = 1u << k_frame_power[rate];
    info->frame_bytes = frame_bytes;
    return ORBIS_OK;
}

/* ---- MP3 decoding (minimp3) ---- */

static void mp3_release(AjmInstance *in) {
    free(in->mp3);
    in->mp3 = NULL;
}

static bool mp3_ensure_open(AjmInstance *in) {
    if (in->mp3) return true;
    in->mp3 = (mp3dec_t *)malloc(sizeof(mp3dec_t));
    if (!in->mp3) return false;
    mp3dec_init(in->mp3);
    return true;
}

static void mp3_reset(AjmInstance *in) {
    if (in->mp3) {
        memset(in->mp3, 0, sizeof(*in->mp3));
        mp3dec_init(in->mp3);
    }
}

static uint32_t mp3_next_frame_bytes(const AjmInstance *in, const OrbisAjmMp3FrameInfo *fr) {
    uint32_t frame = fr->samples_per_channel;
    uint32_t skip = (in->gapless.skip_samples < frame) ? in->gapless.skip_samples : frame;
    uint32_t samples = frame - skip;
    if (in->gapless_init.total_samples != 0u && in->gapless.total_samples < samples) {
        samples = in->gapless.total_samples;
    }
    return samples * fr->num_channels * ajm_pcm_sample_bytes(in->format);
}

static uint32_t mp3_decode_frame(AjmInstance *in, const OrbisAjmMp3FrameInfo *fr,
                                 const unsigned char **input, uint64_t *input_size,
                                 AjmOutput *out, uint32_t *samples_written) {
    *samples_written = 0u;
    const unsigned char *h = *input;
    in->mp3_header = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) |
                     ((uint32_t)h[2] << 8)  | (uint32_t)h[3];

    float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    mp3dec_frame_info_t minfo;
    memset(&minfo, 0, sizeof(minfo));
    int dec_bytes = (fr->frame_size < (uint64_t)0x7fffffffu) ? (int)fr->frame_size : 0x7fffffff;
    if ((uint64_t)dec_bytes > *input_size) dec_bytes = (int)*input_size;
    int got_samples = mp3dec_decode_frame(in->mp3, *input, dec_bytes, pcm, &minfo);

    uint64_t consumed = (minfo.frame_bytes > 0) ? (uint64_t)minfo.frame_bytes : fr->frame_size;
    if (consumed > fr->frame_size) consumed = fr->frame_size;
    if (consumed > *input_size) consumed = *input_size;
    *input += consumed;
    *input_size -= consumed;

    in->mp3_channels = (minfo.channels > 0) ? (uint32_t)minfo.channels : fr->num_channels;
    in->mp3_rate = (minfo.hz > 0) ? (uint32_t)minfo.hz : fr->sample_rate;
    in->mp3_bitrate = (minfo.bitrate_kbps > 0) ? (uint32_t)minfo.bitrate_kbps * 1000u : fr->bitrate;
    in->mp3_frame_samples = (got_samples > 0) ? (uint32_t)got_samples : fr->samples_per_channel;

    if (got_samples <= 0) return 0u;

    int channels = (int)in->mp3_channels;
    uint32_t frame = (uint32_t)got_samples;
    uint32_t skip = 0u;
    if (in->gapless.skip_samples > 0u) {
        skip = (in->gapless.skip_samples < frame) ? in->gapless.skip_samples : frame;
        in->gapless.skip_samples = (uint16_t)(in->gapless.skip_samples - skip);
    }
    uint32_t samples = frame - skip;
    if (in->gapless_init.total_samples != 0u && samples > in->gapless.total_samples) {
        samples = in->gapless.total_samples;
    }
    uint32_t sample_bytes = ajm_pcm_sample_bytes(in->format);
    uint64_t room = ajm_output_room(out) / ((uint64_t)channels * sample_bytes);
    if (samples > room) samples = (uint32_t)room;

    unsigned char converted[1152 * 2 * 4];
    if ((size_t)samples * (size_t)channels * 4u > sizeof(converted)) {
        samples = (uint32_t)(sizeof(converted) / ((size_t)channels * 4u));
    }
    bool non_interleaved = ((in->codec_flags >> 8) & 1u) != 0u;
    for (uint32_t s = 0u; s < samples; ++s) {
        for (int c = 0; c < channels; ++c) {
            float v = pcm[(skip + s) * (uint32_t)channels + (uint32_t)c];
            if (v > 1.0f) v = 1.0f;
            else if (v < -1.0f) v = -1.0f;
            size_t idx = non_interleaved ? ((size_t)c * samples + s)
                                         : ((size_t)s * (size_t)channels + (size_t)c);
            if (in->format == AJM_FMT_S16) {
                int16_t w = (int16_t)(v * 32767.0f);
                memcpy(converted + idx * 2u, &w, 2u);
            } else if (in->format == AJM_FMT_S32) {
                int32_t w = (int32_t)(v * 2147483647.0f);
                memcpy(converted + idx * 4u, &w, 4u);
            } else {
                memcpy(converted + idx * 4u, &v, 4u);
            }
        }
    }
    ajm_output_write(out, converted, (uint64_t)samples * (uint64_t)channels * sample_bytes);
    *samples_written = samples;
    in->gapless.skipped_samples = (uint16_t)(in->gapless.skipped_samples + (frame - samples));
    if (in->gapless_init.total_samples != 0u) {
        in->gapless.total_samples -= samples;
    }
    return 0u;
}

/* ---- Job execution ---- */

typedef struct AjmJob {
    uint64_t flags;
    bool have_flags;
    AjmChunkBuffer inputs[16];
    int input_count;
    AjmChunkBuffer outputs[16];
    int output_count;
    AjmChunkBuffer input_control;
    AjmChunkBuffer output_control;
} AjmJob;

static bool parse_job(const unsigned char *p, uint32_t size, AjmJob *job) {
    memset(job, 0, sizeof(*job));
    const unsigned char *end = p + size;
    while (p < end) {
        if (p + 4u > end) return false;
        uint32_t word = 0u;
        memcpy(&word, p, 4u);
        switch (chunk_ident(word)) {
        case IDENT_CONTROL_FLAGS:
        case IDENT_RUN_FLAGS: {
            if (p + 8u > end) return false;
            AjmChunk c;
            memcpy(&c, p, 8u);
            job->flags = ((uint64_t)chunk_payload(c.word) << 32) | c.size;
            job->have_flags = true;
            p += 8u;
            break;
        }
        case IDENT_INPUT_RUN:
            if (p + 16u > end || job->input_count == 16) return false;
            memcpy(&job->inputs[job->input_count++], p, 16u);
            p += 16u;
            break;
        case IDENT_OUTPUT_RUN:
            if (p + 16u > end || job->output_count == 16) return false;
            memcpy(&job->outputs[job->output_count++], p, 16u);
            p += 16u;
            break;
        case IDENT_INPUT_CONTROL:
            if (p + 16u > end) return false;
            memcpy(&job->input_control, p, 16u);
            p += 16u;
            break;
        case IDENT_OUTPUT_CONTROL:
            if (p + 16u > end) return false;
            memcpy(&job->output_control, p, 16u);
            p += 16u;
            break;
        case IDENT_RETURN_ADDRESS:
            if (p + 16u > end) return false;
            p += 16u;
            break;
        default:
            return false;
        }
    }
    return job->have_flags;
}

static void run_job(AjmContext *ctx, uint32_t id, AjmJob *job) {
    unsigned char *side = (job->output_control.size > 0u) ? (unsigned char *)job->output_control.address : NULL;
    unsigned char *side_end = side ? side + job->output_control.size : NULL;
    AjmSidebandResult *result = NULL;

    if (side && side + sizeof(AjmSidebandResult) <= side_end) {
        result = (AjmSidebandResult *)side;
        side += sizeof(AjmSidebandResult);
        memset(result, 0, sizeof(*result));
    }
    if (id == AJM_STATISTICS_INSTANCE) {
        if (side) memset(side, 0, (size_t)(side_end - side));
        return;
    }

    uint32_t slot = id & AJM_MAX_INSTANCES;
    AjmInstance *in = &ctx->instances[slot];
    if (slot == 0u || !in->used) {
        if (result) result->result = (int32_t)(AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAM);
        return;
    }

    uint64_t f = job->flags;
    uint32_t flags_result = 0u;
    const unsigned char *control = (job->input_control.size > 0u)
                                       ? (const unsigned char *)job->input_control.address
                                       : NULL;
    const unsigned char *control_end = control ? control + job->input_control.size : NULL;
    bool is_mp3 = (in->codec == 0);

    if (CONTROL_RESET(f)) {
        in->total_samples = 0u;
        memset(&in->gapless_init, 0, sizeof(in->gapless_init));
        memset(&in->gapless, 0, sizeof(in->gapless));
        if (is_mp3) mp3_reset(in);
        else if (in->at9_initialized) at9_reset(in);
        if (ajm_diag_enabled()) in->diag_resets++;
    }
    if (control && SIDEBAND_FORMAT(f) && control + 24u <= control_end) {
        control += 24u;
    }
    if (control && SIDEBAND_GAPLESS(f) && control + 8u <= control_end) {
        AjmSidebandGapless g;
        memcpy(&g, control, 8u);
        control += 8u;
        if (gapless_end(in)) {
            in->total_samples = 0u;
            in->gapless_init.total_samples = g.total_samples;
            in->gapless_init.skip_samples = g.skip_samples;
            in->gapless_init.skipped_samples = 0u;
            gapless_reset(in);
        } else {
            uint32_t processed = in->gapless_init.total_samples - in->gapless.total_samples;
            if (g.total_samples != 0u || g.skip_samples == 0u) {
                if (g.total_samples >= processed) {
                    int64_t diff = (int64_t)in->gapless_init.total_samples - (int64_t)g.total_samples;
                    in->gapless_init.total_samples = g.total_samples;
                    in->gapless.total_samples = (uint32_t)((int64_t)in->gapless.total_samples - diff);
                } else {
                    flags_result |= AJM_RESULT_INVALID_PARAM;
                }
            }
            uint32_t skipped = (uint32_t)in->gapless_init.skip_samples - in->gapless.skip_samples;
            if (g.skip_samples != 0u || g.total_samples == 0u) {
                if (g.skip_samples >= skipped) {
                    int32_t diff = (int32_t)in->gapless_init.skip_samples - (int32_t)g.skip_samples;
                    in->gapless_init.skip_samples = g.skip_samples;
                    in->gapless.skip_samples = (uint16_t)((int32_t)in->gapless.skip_samples - diff);
                } else {
                    flags_result |= AJM_RESULT_INVALID_PARAM;
                }
            }
        }
        if (ajm_diag_enabled()) {
            in->diag_gapless_sets++;
            in->diag_last_gl_total = g.total_samples;
            in->diag_last_gl_skip = g.skip_samples;
        }
    }
    if (control && CONTROL_RESAMPLE(f) && control + 8u <= control_end) {
        control += 8u;
    }
    if (control && CONTROL_INITIALIZE(f) && control + 8u <= control_end) {
        if (is_mp3) {
            mp3_reset(in);
        } else {
            memcpy(in->at9_config, control, 4u);
            at9_reset(in);
        }
    }

    uint64_t in_size = 0u;
    for (int i = 0; i < job->input_count; ++i) in_size += job->inputs[i].size;
    unsigned char *joined = NULL;
    const unsigned char *input = NULL;
    if (job->input_count == 1) {
        input = (const unsigned char *)job->inputs[0].address;
    } else if (job->input_count > 1) {
        joined = (unsigned char *)malloc((size_t)(in_size ? in_size : 1u));
        if (joined) {
            uint64_t at = 0u;
            for (int i = 0; i < job->input_count; ++i) {
                if (job->inputs[i].address && job->inputs[i].size > 0u) {
                    memcpy(joined + at, job->inputs[i].address, job->inputs[i].size);
                }
                at += job->inputs[i].size;
            }
            input = joined;
        }
    }

    AjmOutput out = { job->outputs, job->output_count, 0, 0u };
    uint64_t in_start = in_size;
    uint64_t out_start = ajm_output_room(&out);
    uint32_t frames = 0u;
    int32_t internal = 0;

    if (input && in_size > 0u && is_mp3) {
        for (;;) {
            if (in->gapless_loop && gapless_end(in)) {
                gapless_reset(in);
                in->total_samples = 0u;
            }
            if (gapless_end(in) && frames > 0u) break;
            if (!mp3_ensure_open(in)) {
                flags_result |= AJM_RESULT_NOT_INITIALIZED;
                break;
            }
            if (in_size < 4u) {
                flags_result |= AJM_RESULT_PARTIAL_INPUT;
                break;
            }
            OrbisAjmMp3FrameInfo fr;
            uint32_t parse_sz = (in_size < UINT32_MAX) ? (uint32_t)in_size : UINT32_MAX;
            if (ajm_mp3_parse_frame(input, parse_sz, 0, &fr) != ORBIS_OK) {
                uint64_t skip = 1u;
                while (skip + 1u < in_size && !(input[skip] == 0xffu && (input[skip + 1u] & 0xe0u) == 0xe0u)) {
                    skip++;
                }
                if (skip + 1u >= in_size) {
                    uint64_t advance = (input[in_size - 1u] == 0xffu) ? (in_size - 1u) : in_size;
                    input += advance;
                    in_size -= advance;
                    if (frames == 0u) flags_result |= AJM_RESULT_PARTIAL_INPUT;
                    break;
                }
                input += skip;
                in_size -= skip;
                continue;
            }
            if (in_size < fr.frame_size) {
                flags_result |= AJM_RESULT_PARTIAL_INPUT;
                break;
            }
            if (!gapless_end(in) && ajm_output_room(&out) < mp3_next_frame_bytes(in, &fr)) {
                if (frames > 0u) break;
                flags_result |= AJM_RESULT_NOT_ENOUGH_ROOM;
                break;
            }
            uint32_t written = 0u;
            uint32_t r = mp3_decode_frame(in, &fr, &input, &in_size, &out, &written);
            in->total_samples += written;
            frames++;
            if (r != 0u) { flags_result |= r; break; }
            if (!RUN_MULTIPLE_FRAMES(f) || in_size == 0u) break;
        }
    } else if (input && in_size > 0u) {
        for (;;) {
            if (in->gapless_loop && gapless_end(in)) {
                gapless_reset(in);
                in->total_samples = 0u;
            }
            if (gapless_end(in) && frames > 0u) break;
            if ((in->codec_flags & 1u) != 0u && in_size >= 4u && memcmp(input, "RIFF", 4) == 0) {
                at9_parse_riff(in, &input, &in_size);
                in->total_samples = 0u;
            }
            if (!in->at9_initialized) {
                flags_result |= AJM_RESULT_NOT_INITIALIZED;
                break;
            }
            if (!gapless_end(in) && ajm_output_room(&out) < at9_next_frame_bytes(in)) {
                if (frames > 0u) break;
                flags_result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            }
            if (in_size < in->superframe_remain) {
                flags_result |= AJM_RESULT_PARTIAL_INPUT;
            }
            if (flags_result != 0u) break;
            uint32_t written = 0u;
            uint32_t r = at9_decode_frame(in, &input, &in_size, &out, &written, &internal);
            in->total_samples += written;
            frames++;
            if (r != 0u) { flags_result |= r; break; }
            if (!RUN_MULTIPLE_FRAMES(f)) break;
        }
    }

    free(joined);

    if (ajm_diag_enabled()) {
        uint64_t consumed = in_start - in_size;
        uint64_t written_b = out_start - ajm_output_room(&out);
        in->diag_jobs++;
        in->diag_in_bytes += consumed;
        in->diag_out_bytes += written_b;
        in->diag_err_mask |= flags_result;
        if (job->input_count > 0 && in_start > 0u && written_b == 0u) {
            in->diag_zero_out_runs++;
        }
    }

    if (result) {
        result->result = (int32_t)flags_result;
        result->internal_result = internal;
    }
    /* Output sideband order: stream, format, gapless, multi-frame, codec info. */
    if (side && SIDEBAND_STREAM(f) && side + 16u <= side_end) {
        AjmSidebandStream s = {
            .input_consumed = (int32_t)(in_start - in_size),
            .output_written = (int32_t)(out_start - ajm_output_room(&out)),
            .total_decoded_samples = in->total_samples
        };
        memcpy(side, &s, 16u);
        side += 16u;
    }
    if (side && SIDEBAND_FORMAT(f) && side + 24u <= side_end) {
        AjmSidebandFormat s;
        memset(&s, 0, sizeof(s));
        if (is_mp3) {
            s.channels = in->mp3_channels;
            s.channel_mask = ajm_channel_mask((int)in->mp3_channels);
            s.sample_rate = in->mp3_rate;
            s.encoding = (uint32_t)in->format;
            s.bitrate = in->mp3_bitrate;
        } else {
            s.channels = (uint32_t)in->at9_info.channels;
            s.channel_mask = ajm_channel_mask(in->at9_info.channels);
            s.sample_rate = (uint32_t)in->at9_info.samplingRate;
            s.encoding = (uint32_t)in->format;
            if (in->at9_info.framesInSuperframe > 0 && in->at9_info.frameSamples > 0) {
                s.bitrate = (uint32_t)((uint64_t)in->at9_info.samplingRate *
                                       (uint64_t)in->at9_info.superframeSize * 8ULL /
                                       ((uint64_t)in->at9_info.framesInSuperframe *
                                        (uint64_t)in->at9_info.frameSamples));
            }
        }
        memcpy(side, &s, 24u);
        side += 24u;
    }
    if (side && SIDEBAND_GAPLESS(f) && side + 8u <= side_end) {
        memcpy(side, &in->gapless, 8u);
        side += 8u;
    }
    if (side && RUN_MULTIPLE_FRAMES(f) && side + 8u <= side_end) {
        uint32_t m[2] = { frames, 0u };
        memcpy(side, m, 8u);
        side += 8u;
    }
    if (side && RUN_CODEC_INFO(f) && side + 16u <= side_end) {
        if (is_mp3) {
            uint32_t h = in->mp3_header;
            unsigned char info[16];
            memset(info, 0, sizeof(info));
            memcpy(info, &h, 4u);
            info[4] = (unsigned char)(!((h >> 16) & 1u));
            info[5] = (unsigned char)((h >> 6) & 3u);
            info[6] = (unsigned char)((h >> 4) & 3u);
            info[7] = (unsigned char)((h >> 3) & 1u);
            info[8] = (unsigned char)((h >> 2) & 1u);
            info[9] = (unsigned char)(h & 3u);
            memcpy(side, info, 16u);
        } else {
            AjmAt9RunInfo info = {
                .super_frame_size = (uint32_t)in->at9_info.superframeSize,
                .frames_in_super_frame = (uint32_t)in->at9_info.framesInSuperframe,
                .next_frame_size = in->superframe_remain,
                .frame_samples = (uint32_t)in->at9_info.frameSamples
            };
            memcpy(side, &info, 16u);
        }
    }
}

/* ---- Public libSceAjm API ---- */

static PS4_ABI int32_t ajm_init(int64_t reserved, uint32_t *out_ctx) {
    if (!out_ctx || reserved != 0) return AJM_ERR_INVALID_PARAMETER;
    ajm_lock();
    for (uint32_t i = 1u; i <= AJM_MAX_CONTEXTS; ++i) {
        if (!g_contexts[i]) {
            g_contexts[i] = (AjmContext *)calloc(1, sizeof(AjmContext));
            if (!g_contexts[i]) {
                ajm_unlock();
                return AJM_ERR_OUT_OF_RESOURCES;
            }
            *out_ctx = i;
            ajm_unlock();
            LOG_INFO_MSG(LOG_CAT_HLE, "libSceAjm initialized: ctx=%u (LibAtrac9 + minimp3)", i);
            return ORBIS_OK;
        }
    }
    ajm_unlock();
    return AJM_ERR_OUT_OF_RESOURCES;
}

static PS4_ABI int32_t ajm_fin(uint32_t ctx) {
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    if (!c) { ajm_unlock(); return AJM_ERR_INVALID_CONTEXT; }
    for (uint32_t i = 0u; i <= AJM_MAX_INSTANCES; ++i) {
        if (c->instances[i].at9_handle) Atrac9ReleaseHandle(c->instances[i].at9_handle);
        mp3_release(&c->instances[i]);
    }
    free(c);
    g_contexts[ctx] = NULL;
    ajm_unlock();
    return ORBIS_OK;
}

static PS4_ABI int32_t ajm_mod_reg(uint32_t ctx, uint32_t codec, int64_t reserved) {
    if (reserved != 0 || codec >= AJM_MAX_CODECS) return AJM_ERR_INVALID_PARAMETER;
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    int32_t rc = !c ? AJM_ERR_INVALID_CONTEXT
                    : (c->registered[codec] ? AJM_ERR_ALREADY_REG : ORBIS_OK);
    if (rc == ORBIS_OK) c->registered[codec] = true;
    ajm_unlock();
    return rc;
}

static PS4_ABI int32_t ajm_mod_unreg(uint32_t ctx, uint32_t codec) {
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    int32_t rc = !c ? AJM_ERR_INVALID_CONTEXT
                    : (codec >= AJM_MAX_CODECS ? AJM_ERR_INVALID_PARAMETER
                                               : (!c->registered[codec] ? AJM_ERR_NOT_REGISTERED : ORBIS_OK));
    if (rc == ORBIS_OK) c->registered[codec] = false;
    ajm_unlock();
    return rc;
}

static PS4_ABI int32_t ajm_mem_reg(uint32_t ctx, void *addr, uint64_t size, void **out_handle) {
    (void)size;
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    ajm_unlock();
    if (!c) return AJM_ERR_INVALID_CONTEXT;
    if (!addr) return AJM_ERR_INVALID_PARAMETER;
    if (out_handle) *out_handle = addr;
    return ORBIS_OK;
}

static PS4_ABI int32_t ajm_mem_unreg(uint32_t ctx, void *addr) {
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    ajm_unlock();
    if (!c) return AJM_ERR_INVALID_CONTEXT;
    return addr ? ORBIS_OK : AJM_ERR_INVALID_PARAMETER;
}

static PS4_ABI int32_t ajm_inst_create(uint32_t ctx, uint32_t codec, uint64_t flags, uint32_t *out_inst) {
    if (!out_inst || codec >= AJM_MAX_CODECS) return AJM_ERR_INVALID_PARAMETER;
    if ((flags & 7u) == 0u) return AJM_ERR_WRONG_REVISION;
    if (codec > 1u) {
        LOG_WARN_MSG(LOG_CAT_HLE, "sceAjmInstanceCreate: unsupported codec=%u", codec);
        return AJM_ERR_INVALID_PARAMETER;
    }
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    int32_t rc = !c ? AJM_ERR_INVALID_CONTEXT
                    : (!c->registered[codec] ? AJM_ERR_NOT_REGISTERED : AJM_ERR_OUT_OF_RESOURCES);
    if (c && c->registered[codec]) {
        for (uint32_t i = 1u; i <= AJM_MAX_INSTANCES; ++i) {
            if (!c->instances[i].used) {
                AjmInstance *in = &c->instances[i];
                memset(in, 0, sizeof(*in));
                in->used = true;
                in->codec = (int)codec;
                in->channels_hint = (int)((flags >> 3) & 15u);
                in->format = (int)((flags >> 7) & 7u);
                in->gapless_loop = (int)((flags >> 10) & 1u);
                in->codec_flags = (uint32_t)(flags >> 32);
                if (in->format > AJM_FMT_FLOAT) {
                    in->used = false;
                    rc = AJM_ERR_INVALID_PARAMETER;
                    break;
                }
                *out_inst = i | (codec << 14);
                rc = ORBIS_OK;
                break;
            }
        }
    }
    ajm_unlock();
    if (rc == ORBIS_OK && ajm_diag_enabled()) {
        LOG_INFO_MSG(LOG_CAT_HLE,
                     "AUDIO_DIAG ajm_create ctx=%u codec=%u flags=0x%llx inst=0x%x fmt=%u ch_hint=%u",
                     ctx, codec, (unsigned long long)flags, *out_inst,
                     (unsigned)((flags >> 7) & 7u), (unsigned)((flags >> 3) & 15u));
    }
    return rc;
}

static PS4_ABI int32_t ajm_inst_destroy(uint32_t ctx, uint32_t inst) {
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    uint32_t slot = inst & AJM_MAX_INSTANCES;
    AjmInstance *in = c ? &c->instances[slot] : NULL;
    int32_t rc = !c ? AJM_ERR_INVALID_CONTEXT
                    : ((slot == 0u || !in->used) ? AJM_ERR_INVALID_INSTANCE : ORBIS_OK);
    if (rc == ORBIS_OK) {
        if (in->at9_handle) Atrac9ReleaseHandle(in->at9_handle);
        mp3_release(in);
        memset(in, 0, sizeof(*in));
    }
    ajm_unlock();
    if (rc == ORBIS_OK && ajm_diag_enabled()) {
        LOG_INFO_MSG(LOG_CAT_HLE, "AUDIO_DIAG ajm_destroy ctx=%u inst=0x%x", ctx, inst);
    }
    return rc;
}

static PS4_ABI uint32_t ajm_inst_codec_type(uint32_t inst) {
    return (inst >> 14) & 0x1fu;
}

static PS4_ABI int32_t ajm_batch_start(uint32_t ctx, const void *pBatch, uint32_t szBatchSize,
                                       int32_t iPriority, void *pBatchError, uint32_t *pBatchId) {
    (void)iPriority;
    if (!pBatch || !pBatchId) {
        diag_io_record_ajm(szBatchSize, 0u, true);
        return AJM_ERR_INVALID_PARAMETER;
    }
    if ((szBatchSize & 7u) != 0u) {
        diag_io_record_ajm(szBatchSize, 0u, true);
        return AJM_ERR_MALFORMED_BATCH;
    }
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    if (!c) {
        ajm_unlock();
        diag_io_record_ajm(szBatchSize, 0u, true);
        return AJM_ERR_INVALID_CONTEXT;
    }
    int slot = -1;
    for (int i = 0; i < (int)AJM_MAX_BATCHES; ++i) {
        if (!g_batches[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        ajm_unlock();
        diag_io_record_ajm(szBatchSize, 0u, true);
        return AJM_ERR_OUT_OF_RESOURCES;
    }

    if (pBatchError) memset(pBatchError, 0, sizeof(AjmBatchError));

    const unsigned char *buf = (const unsigned char *)pBatch;
    const unsigned char *end = buf + szBatchSize;
    for (const unsigned char *p = buf; p < end;) {
        AjmChunk chunk;
        memcpy(&chunk, p, 8u);
        const unsigned char *body = p + 8u;
        if ((uint64_t)chunk.size > (uint64_t)(end - body)) {
            if (pBatchError) {
                AjmBatchError *err = (AjmBatchError *)pBatchError;
                err->error_code = AJM_ERR_MALFORMED_BATCH;
                err->job_address = p;
                err->command_offset = (uint32_t)(p - buf);
                err->job_return_address = NULL;
            }
            ajm_unlock();
            diag_io_record_ajm(szBatchSize, 0u, true);
            return AJM_ERR_MALFORMED_BATCH;
        }
        p = body + chunk.size;
        if (chunk_ident(chunk.word) == IDENT_INLINE) continue;
        AjmJob job;
        if (chunk_ident(chunk.word) != IDENT_JOB || !parse_job(body, chunk.size, &job)) {
            if (pBatchError) {
                AjmBatchError *err = (AjmBatchError *)pBatchError;
                err->error_code = AJM_ERR_MALFORMED_BATCH;
                err->job_address = body - 8u;
                err->command_offset = (uint32_t)((body - 8u) - buf);
                err->job_return_address = NULL;
            }
            ajm_unlock();
            diag_io_record_ajm(szBatchSize, 0u, true);
            return AJM_ERR_MALFORMED_BATCH;
        }
        run_job(c, chunk_payload(chunk.word), &job);
    }

    g_batches[slot].used = true;
    g_batches[slot].context = ctx;
    g_batches[slot].canceled = false;
    *pBatchId = (uint32_t)slot + 1u;
    ajm_unlock();
    diag_io_record_ajm(szBatchSize, 0u, false);
    ajm_diag_maybe_dump();
    return ORBIS_OK;
}

static PS4_ABI int32_t ajm_batch_wait(uint32_t ctx, uint32_t id, uint32_t tmo, void *pBatchError) {
    (void)tmo;
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    if (!c) { ajm_unlock(); return AJM_ERR_INVALID_CONTEXT; }
    if (id == 0u || id > AJM_MAX_BATCHES || !g_batches[id - 1u].used) {
        ajm_unlock();
        return AJM_ERR_INVALID_BATCH;
    }
    int32_t rc = g_batches[id - 1u].canceled ? AJM_ERR_CANCELLED : ORBIS_OK;
    g_batches[id - 1u].used = false;
    ajm_unlock();
    if (pBatchError) memset(pBatchError, 0, sizeof(AjmBatchError));
    return rc;
}

static PS4_ABI int32_t ajm_batch_cancel(uint32_t ctx, uint32_t id) {
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    if (!c) { ajm_unlock(); return AJM_ERR_INVALID_CONTEXT; }
    if (id == 0u || id > AJM_MAX_BATCHES || !g_batches[id - 1u].used) {
        ajm_unlock();
        return AJM_ERR_INVALID_BATCH;
    }
    ajm_unlock();
    return ORBIS_OK;
}

static PS4_ABI int32_t ajm_batch_err_dump(uint32_t ctx, const void *batch, const void *err) {
    (void)batch; (void)err;
    ajm_lock();
    AjmContext *c = ajm_get_context(ctx);
    ajm_unlock();
    return c ? ORBIS_OK : AJM_ERR_INVALID_CONTEXT;
}

size_t hle_register_ajm_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *nid; const char *name; void *fn; } defs[] = {
        { "dl+4eHSzUu4", "sceAjmInitialize",              (void *)&ajm_init },
        { "MHur6qCsUus", "sceAjmFinalize",                (void *)&ajm_fin },
        { "Q3dyFuwGn64", "sceAjmModuleRegister",          (void *)&ajm_mod_reg },
        { "Wi7DtlLV+KI", "sceAjmModuleUnregister",        (void *)&ajm_mod_unreg },
        { "bkRHEYG6lEM", "sceAjmMemoryRegister",          (void *)&ajm_mem_reg },
        { "pIpGiaYkHkM", "sceAjmMemoryUnregister",        (void *)&ajm_mem_unreg },
        { "AxoDrINp4J8", "sceAjmInstanceCreate",          (void *)&ajm_inst_create },
        { "RbLbuKv8zho", "sceAjmInstanceDestroy",         (void *)&ajm_inst_destroy },
        { "dmDybN--Fn8", "sceAjmBatchJobControlBufferRa", (void *)&ajm_job_control },
        { "7jdAXK+2fMo", "sceAjmBatchJobRunSplitBufferRa",(void *)&ajm_job_run_split },
        { "stlghnic3Jc", "sceAjmBatchJobInlineBuffer",    (void *)&ajm_job_inline },
        { "fFFkk0xfGWs", "sceAjmBatchStartBuffer",        (void *)&ajm_batch_start },
        { "-qLsfDAywIY", "sceAjmBatchWait",               (void *)&ajm_batch_wait },
        { "WfAiBW8Wcek", "sceAjmBatchErrorDump",          (void *)&ajm_batch_err_dump },
        { "eDFeTyi+G3Y", "sceAjmDecMp3ParseFrame",        (void *)&ajm_mp3_parse_frame },
    };
    const struct { const char *name; void *fn; } extra[] = {
        { "sceAjmInstanceCodecType",     (void *)&ajm_inst_codec_type },
        { "sceAjmBatchJobRunBufferRa",   (void *)&ajm_job_run },
        { "sceAjmBatchCancel",           (void *)&ajm_batch_cancel },
        { "sceAjmDecAt9ParseConfigData", (void *)&ajm_at9_parse_config },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, "libSceAjm", "libSceAjm", defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) {
        if (nid_registry_register_by_name(reg, "libSceAjm", "libSceAjm",
                                          extra[i].name, extra[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
