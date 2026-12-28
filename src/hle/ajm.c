#include "hle/ajm.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <stdatomic.h>
#include <string.h>

#define AJM_MAX_INSTANCES 64u
#define ORBIS_AJM_ERROR_INVALID_PARAM ((int32_t)0x80510002)
#define ORBIS_AJM_ERROR_BAD_FRAME     ((int32_t)0x80510010)

static _Atomic uint32_t g_next_ctx = 1;
static _Atomic uint32_t g_next_batch = 1;
static struct { bool used; uint32_t codec; } g_inst[AJM_MAX_INSTANCES];

static PS4_ABI int32_t ajm_init(int64_t reserved, uint32_t *out_ctx) {
    (void)reserved;
    if (!out_ctx) return ORBIS_AJM_ERROR_INVALID_PARAM;
    *out_ctx = atomic_fetch_add_explicit(&g_next_ctx, 1u, memory_order_relaxed);
    LOG_DEBUG_MSG(LOG_CAT_HLE, "sceAjmInitialize() -> ctx=%u", *out_ctx);
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_fin(uint32_t ctx) { return ctx > 0 ? ORBIS_OK : ORBIS_AJM_ERROR_INVALID_PARAM; }
static PS4_ABI int32_t ajm_mod_reg(uint32_t ctx, uint32_t codec, int64_t r) {
    (void)codec; (void)r; return ctx > 0 ? ORBIS_OK : ORBIS_AJM_ERROR_INVALID_PARAM;
}
static PS4_ABI int32_t ajm_mod_unreg(uint32_t ctx, uint32_t codec) {
    (void)codec; return ctx > 0 ? ORBIS_OK : ORBIS_AJM_ERROR_INVALID_PARAM;
}
static PS4_ABI int32_t ajm_mem_reg(uint32_t ctx, void *addr, uint64_t size, void **out_handle) {
    (void)size;
    if (!ctx || !addr) return ORBIS_AJM_ERROR_INVALID_PARAM;
    if (out_handle) *out_handle = addr;
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_mem_unreg(uint32_t ctx, void *addr) {
    return (ctx > 0 && addr) ? ORBIS_OK : ORBIS_AJM_ERROR_INVALID_PARAM;
}
static PS4_ABI int32_t ajm_inst_create(uint32_t ctx, uint32_t codec, uint64_t flags, uint32_t *out_inst) {
    (void)flags;
    if (!ctx || !out_inst) return ORBIS_AJM_ERROR_INVALID_PARAM;
    for (uint32_t i = 0; i < AJM_MAX_INSTANCES; ++i) {
        if (!g_inst[i].used) {
            g_inst[i].used = true;
            g_inst[i].codec = codec;
            *out_inst = i + 1;
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ENOMEM;
}
static PS4_ABI int32_t ajm_inst_destroy(uint32_t ctx, uint32_t inst) {
    if (!ctx || inst < 1 || inst > AJM_MAX_INSTANCES || !g_inst[inst - 1].used) {
        return ORBIS_AJM_ERROR_INVALID_PARAM;
    }
    g_inst[inst - 1].used = false;
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_job_inline_buffer(void *pBuffer, const void *pData,
                                                   size_t szSize, const void **ppOutAddr) {
    if (!pBuffer) return ORBIS_AJM_ERROR_INVALID_PARAM;
    uint8_t *dst = (uint8_t *)pBuffer + 8;
    if (pData && szSize > 0) {
        memcpy(dst, pData, szSize);
    }
    if (ppOutAddr) *ppOutAddr = dst;
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_job_control_buffer_ra(void *pBuffer, uint32_t uiInstance,
                                                       uint64_t uiFlags, const void *pSidebandInput,
                                                       size_t szSidebandInputSize, void *pSidebandOutput,
                                                       size_t szSidebandOutputSize, void *pReturnAddress) {
    (void)uiInstance; (void)uiFlags; (void)pSidebandInput; (void)szSidebandInputSize; (void)pReturnAddress;
    if (!pBuffer) return ORBIS_AJM_ERROR_INVALID_PARAM;
    if (pSidebandOutput && szSidebandOutputSize > 0) {
        memset(pSidebandOutput, 0, szSidebandOutputSize);
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_job_run_split_buffer_ra(void *pBuffer, uint32_t uiInstance,
                                                         uint64_t uiFlags, const void *pInputDesc,
                                                         size_t nInputDesc, const void *pOutputDesc,
                                                         size_t nOutputDesc, void *pSidebandOutput,
                                                         size_t szSidebandOutputSize, void *pReturnAddress) {
    (void)uiInstance; (void)uiFlags; (void)pInputDesc; (void)nInputDesc;
    (void)pOutputDesc; (void)nOutputDesc; (void)pReturnAddress;
    if (!pBuffer) return ORBIS_AJM_ERROR_INVALID_PARAM;
    if (pSidebandOutput && szSidebandOutputSize > 0) {
        memset(pSidebandOutput, 0, szSidebandOutputSize);
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_start(uint32_t ctx, const void *pBatch, size_t szBatchSize,
                                       int32_t iPriority, void *pBatchError, uint32_t *pBatchId) {
    (void)pBatch; (void)iPriority;
    if (!ctx || !pBatchId) { diag_io_record_ajm(szBatchSize, 0u, true); return ORBIS_AJM_ERROR_INVALID_PARAM; }
    if (pBatchError) memset(pBatchError, 0, 32);
    *pBatchId = atomic_fetch_add_explicit(&g_next_batch, 1u, memory_order_relaxed);
    diag_io_record_ajm(szBatchSize, 0u, false);
    DIAG_API_TRACK("libSceAjm", "sceAjmBatchStartBuffer", DIAG_API_PARTIAL, ORBIS_OK);
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_wait(uint32_t ctx, uint32_t id, uint32_t tmo, void *pBatchError) {
    (void)tmo;
    if (!ctx || !id) return ORBIS_AJM_ERROR_INVALID_PARAM;
    if (pBatchError) memset(pBatchError, 0, 32);
    return ORBIS_OK;
}
static PS4_ABI int32_t ajm_batch_err_dump(uint32_t ctx, const void *batch, const void *err) {
    (void)batch; (void)err;
    return ctx > 0 ? ORBIS_OK : ORBIS_AJM_ERROR_INVALID_PARAM;
}

/* Real MPEG-1 / MPEG-2 / MPEG-2.5 Layer III frame header parser */
static PS4_ABI int32_t ajm_mp3_parse_frame(const uint8_t *hdr, uint32_t size,
                                           int32_t parse_flags, OrbisAjmMp3FrameInfo *out) {
    (void)parse_flags;
    static const uint32_t k_br_v1_l3[16] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
    };
    static const uint32_t k_br_v2_l3[16] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
    };
    static const uint32_t k_sr_v1[4]   = { 44100, 48000, 32000, 0 };
    static const uint32_t k_sr_v2[4]   = { 22050, 24000, 16000, 0 };
    static const uint32_t k_sr_v25[4]  = { 11025, 12000,  8000, 0 };

    if (!hdr || !out || size < 4) return ORBIS_AJM_ERROR_INVALID_PARAM;
    uint32_t h = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                 ((uint32_t)hdr[2] << 8)  | (uint32_t)hdr[3];
    if ((h & 0xFFE00000u) != 0xFFE00000u) return ORBIS_AJM_ERROR_BAD_FRAME;

    uint32_t ver_id = (h >> 19) & 3u;   /* 3=MPEG1, 2=MPEG2, 0=MPEG2.5 */
    uint32_t layer  = (h >> 17) & 3u;   /* 1=Layer III */
    uint32_t br_idx = (h >> 12) & 0xFu;
    uint32_t sr_idx = (h >> 10) & 3u;
    uint32_t pad    = (h >> 9) & 1u;
    uint32_t chmode = (h >> 6) & 3u;    /* 3=Mono */

    if (ver_id == 1u || layer != 1u || br_idx == 0u || br_idx == 15u || sr_idx == 3u) {
        return ORBIS_AJM_ERROR_BAD_FRAME;
    }

    uint32_t br = (ver_id == 3u) ? k_br_v1_l3[br_idx] : k_br_v2_l3[br_idx];
    uint32_t sr = (ver_id == 3u) ? k_sr_v1[sr_idx] : (ver_id == 2u ? k_sr_v2[sr_idx] : k_sr_v25[sr_idx]);
    uint32_t coef = (ver_id == 3u) ? 144u : 72u;
    uint32_t samples = (ver_id == 3u) ? 1152u : 576u;

    memset(out, 0, sizeof(*out));
    out->sample_rate = sr;
    out->bitrate_kbps = br;
    out->channels = (chmode == 3u) ? 1u : 2u;
    out->frame_bytes = (coef * br * 1000u) / sr + pad;
    out->samples_per_frame = samples;
    out->mpeg_version = (ver_id == 3u) ? 1u : (ver_id == 2u ? 2u : 25u);
    return ORBIS_OK;
}

size_t hle_register_ajm_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *nid; const char *name; void *fn; uint32_t extra; } defs[] = {
        { "dl+4eHSzUu4", "sceAjmInitialize",             (void *)&ajm_init, 0 },
        { "MHur6qCsUus", "sceAjmFinalize",               (void *)&ajm_fin, 0 },
        { "Q3dyFuwGn64", "sceAjmModuleRegister",         (void *)&ajm_mod_reg, 0 },
        { "Wi7DtlLV+KI", "sceAjmModuleUnregister",       (void *)&ajm_mod_unreg, 0 },
        { "bkRHEYG6lEM", "sceAjmMemoryRegister",         (void *)&ajm_mem_reg, 0 },
        { "pIpGiaYkHkM", "sceAjmMemoryUnregister",       (void *)&ajm_mem_unreg, 0 },
        { "AxoDrINp4J8", "sceAjmInstanceCreate",         (void *)&ajm_inst_create, 0 },
        { "RbLbuKv8zho", "sceAjmInstanceDestroy",        (void *)&ajm_inst_destroy, 0 },
        { "dmDybN--Fn8", "sceAjmBatchJobControlBufferRa",(void *)&ajm_batch_job_control_buffer_ra, NID_SYM_PARTIAL },
        { "7jdAXK+2fMo", "sceAjmBatchJobRunSplitBufferRa",(void *)&ajm_batch_job_run_split_buffer_ra, NID_SYM_PARTIAL },
        { "stlghnic3Jc", "sceAjmBatchJobInlineBuffer",   (void *)&ajm_batch_job_inline_buffer, NID_SYM_PARTIAL },
        { "fFFkk0xfGWs", "sceAjmBatchStartBuffer",       (void *)&ajm_batch_start, NID_SYM_PARTIAL },
        { "-qLsfDAywIY", "sceAjmBatchWait",              (void *)&ajm_batch_wait, NID_SYM_PARTIAL },
        { "WfAiBW8Wcek", "sceAjmBatchErrorDump",         (void *)&ajm_batch_err_dump, 0 },
        { "eDFeTyi+G3Y", "sceAjmDecMp3ParseFrame",       (void *)&ajm_mp3_parse_frame, 0 },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, "libSceAjm", "libSceAjm", defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE | defs[i].extra)) {
            count++;
        }
    }
    return count;
}
