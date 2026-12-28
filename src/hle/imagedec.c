/* libScePngDec and libSceJpegDec backed by stb_image (third_party/stb/stb_image.h).
 * Structures and return codes match PS4 SDK ABI (reference: ChronoRixun/show24-pc
 * src/runtime_imagedec.c). */
#include "hle/imagedec.h"
#include "core/diag.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

#define IMAGEDEC_HANDLE_MAGIC UINT32_C(0x44454349) /* "ICED" */

typedef struct ImageDecoder {
    uint32_t magic;
    uint32_t max_width;
} ImageDecoder;

/* ---- libScePngDec (5) ---- */
#define PNG_INVALID_ADDR   ((int32_t)0x80690001)
#define PNG_INVALID_SIZE   ((int32_t)0x80690002)
#define PNG_INVALID_PARAM  ((int32_t)0x80690003)
#define PNG_INVALID_HANDLE ((int32_t)0x80690004)
#define PNG_INVALID_DATA   ((int32_t)0x80690010)
#define PNG_DECODE_ERROR   ((int32_t)0x80690012)

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static int32_t png_read_header(const uint8_t *data, uint32_t size, OrbisPngDecImageInfo *info) {
    static const uint8_t k_sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    static const uint16_t k_spaces[7] = { 2, 0, 3, 4, 18, 0, 19 };
    if (!data) return PNG_INVALID_ADDR;
    if (size < 33u || memcmp(data, k_sig, 8) != 0 || memcmp(data + 12, "IHDR", 4) != 0) {
        return PNG_INVALID_DATA;
    }
    uint8_t color_type = data[25];
    if (color_type > 6u || k_spaces[color_type] == 0u) return PNG_INVALID_DATA;
    OrbisPngDecImageInfo r = {
        .width = be32(data + 16),
        .height = be32(data + 20),
        .color_space = k_spaces[color_type],
        .bit_depth = data[24],
        .flags = (data[28] == 1u) ? 1u : 0u
    };
    for (uint32_t at = 8u; at + 8u <= size;) {
        uint32_t length = be32(data + at);
        if (memcmp(data + at + 4u, "tRNS", 4) == 0) {
            r.flags |= 2u;
            break;
        }
        if (memcmp(data + at + 4u, "IDAT", 4) == 0 || length > size - at - 8u) break;
        at += length + 12u;
    }
    if (info) *info = r;
    return ORBIS_OK;
}

static PS4_ABI int32_t png_query_mem(const OrbisPngDecCreateParam *param) {
    if (!param) return PNG_INVALID_PARAM;
    if (param->attribute > 1u) return PNG_INVALID_ADDR;
    if (param->max_width - 1u > 1000000u) return PNG_INVALID_SIZE;
    return (int32_t)sizeof(ImageDecoder);
}

static PS4_ABI int32_t png_create(const OrbisPngDecCreateParam *param, void *mem,
                                  uint32_t mem_sz, void **handle) {
    if (!param || param->attribute > 1u) return PNG_INVALID_PARAM;
    if (!mem || !handle) return PNG_INVALID_ADDR;
    if (mem_sz < sizeof(ImageDecoder) || param->max_width - 1u > 1000000u) return PNG_INVALID_SIZE;
    ImageDecoder *d = (ImageDecoder *)mem;
    d->magic = IMAGEDEC_HANDLE_MAGIC;
    d->max_width = param->max_width;
    *handle = mem;
    return ORBIS_OK;
}

static PS4_ABI int32_t png_delete(void *handle) {
    if (!handle || ((ImageDecoder *)handle)->magic != IMAGEDEC_HANDLE_MAGIC) {
        return PNG_INVALID_HANDLE;
    }
    ((ImageDecoder *)handle)->magic = 0u;
    return ORBIS_OK;
}

static PS4_ABI int32_t png_parse_header(const OrbisPngDecParseParam *param,
                                        OrbisPngDecImageInfo *info) {
    if (!param) return PNG_INVALID_PARAM;
    return png_read_header(param->data, param->size, info);
}

static PS4_ABI int32_t png_decode(void *handle, const OrbisPngDecDecodeParam *param,
                                  OrbisPngDecImageInfo *info) {
    if (!handle || ((ImageDecoder *)handle)->magic != IMAGEDEC_HANDLE_MAGIC) {
        diag_io_record_imagedec(true);
        return PNG_INVALID_HANDLE;
    }
    if (!param) {
        diag_io_record_imagedec(true);
        return PNG_INVALID_PARAM;
    }
    if (!param->data || !param->image) {
        diag_io_record_imagedec(true);
        return PNG_INVALID_ADDR;
    }
    OrbisPngDecImageInfo hdr;
    int32_t rc = png_read_header(param->data, param->size, &hdr);
    if (rc != ORBIS_OK) {
        diag_io_record_imagedec(true);
        return rc;
    }
    if (info) *info = hdr;

    int width = 0, height = 0, channels = 0;
    stbi_uc *pixels = stbi_load_from_memory(param->data, (int)param->size, &width, &height, &channels, 4);
    if (!pixels || width <= 0 || height <= 0) {
        if (pixels) stbi_image_free(pixels);
        diag_io_record_imagedec(true);
        return PNG_DECODE_ERROR;
    }
    uint32_t row = (uint32_t)width * 4u;
    uint32_t pitch = param->pitch ? param->pitch : row;
    if (pitch < row || (uint64_t)pitch * (uint64_t)(height - 1) + row > param->image_size) {
        stbi_image_free(pixels);
        diag_io_record_imagedec(true);
        return PNG_INVALID_SIZE;
    }
    bool fill_alpha = (hdr.color_space == 2u || hdr.color_space == 3u || hdr.color_space == 4u) &&
                      ((hdr.flags & 2u) == 0u);
    for (int y = 0; y < height; ++y) {
        const stbi_uc *src = pixels + (size_t)y * row;
        uint8_t *dst = param->image + (size_t)y * pitch;
        for (int x = 0; x < width; ++x, src += 4, dst += 4) {
            dst[0] = (param->pixel_format == 1u) ? src[2] : src[0];
            dst[1] = src[1];
            dst[2] = (param->pixel_format == 1u) ? src[0] : src[2];
            dst[3] = fill_alpha ? (uint8_t)param->alpha : src[3];
        }
    }
    stbi_image_free(pixels);
    diag_io_record_imagedec(false);
    return (width > 32767 || height > 32767)
               ? 0
               : (int32_t)(((uint32_t)width << 16) | (uint32_t)height);
}

/* ---- libSceJpegDec (5) ---- */
#define JPEG_INVALID_ADDR     ((int32_t)0x80650001)
#define JPEG_INVALID_SIZE     ((int32_t)0x80650002)
#define JPEG_INVALID_PARAM    ((int32_t)0x80650003)
#define JPEG_INVALID_HANDLE   ((int32_t)0x80650004)
#define JPEG_EXCEED_MAX_WIDTH ((int32_t)0x80650006)
#define JPEG_INVALID_DATA     ((int32_t)0x80650010)
#define JPEG_DECODE_ERROR     ((int32_t)0x80650012)

static uint32_t jpeg_ratio_of(uint16_t ratio) {
    return (ratio == 2u || ratio == 4u || ratio == 8u) ? (uint32_t)ratio : 1u;
}

static void jpeg_fill_info(OrbisJpegDecImageInfo *info, int w, int h, int channels,
                           uint16_t mode, uint32_t ratio) {
    memset(info, 0, sizeof(*info));
    info->width = (uint32_t)w;
    info->height = (uint32_t)h;
    info->color_space = (channels == 1) ? 2u : 1u;
    info->components = (uint16_t)channels;
    info->component_id[0] = 1u;
    info->component_id[1] = 2u;
    info->component_id[2] = 3u;
    info->sampling[0] = 0x22u;
    info->sampling[1] = 0x11u;
    info->sampling[2] = 0x11u;
    info->decode_mode = mode;
    info->required_mode = 1u;
    info->output_width = ((uint32_t)w + ratio - 1u) / ratio;
    info->output_height = ((uint32_t)h + ratio - 1u) / ratio;
}

static PS4_ABI int32_t jpg_query_mem(const OrbisJpegDecCreateParam *param) {
    if (!param) return JPEG_INVALID_ADDR;
    if (param->size != sizeof(OrbisJpegDecCreateParam)) return JPEG_INVALID_SIZE;
    if (param->decode_mode < 1u || param->decode_mode > 2u ||
        param->max_width == 0u || param->max_width > 0xffffu) {
        return JPEG_INVALID_PARAM;
    }
    uint32_t w = ((param->max_width + 0x1fu) & ~0x1fu) | 0x10u;
    uint32_t size = (param->decode_mode == 2u) ? ((w << 5) * 5u) : ((w << 4) * 3u);
    return (int32_t)(size + w * 6u + 0x7360u);
}

static PS4_ABI int32_t jpg_create(const OrbisJpegDecCreateParam *param, void *mem,
                                  uint32_t mem_sz, void **handle) {
    if (!mem || !handle) return JPEG_INVALID_ADDR;
    int32_t need = jpg_query_mem(param);
    if (need < 0) return need;
    if (mem_sz < (uint32_t)need) return JPEG_INVALID_SIZE;
    ImageDecoder *d = (ImageDecoder *)mem;
    d->magic = IMAGEDEC_HANDLE_MAGIC;
    d->max_width = param->max_width;
    *handle = mem;
    return ORBIS_OK;
}

static PS4_ABI int32_t jpg_delete(void *handle) {
    if (!handle || ((ImageDecoder *)handle)->magic != IMAGEDEC_HANDLE_MAGIC) {
        return JPEG_INVALID_HANDLE;
    }
    ((ImageDecoder *)handle)->magic = 0u;
    return ORBIS_OK;
}

static PS4_ABI int32_t jpg_parse_header(const OrbisJpegDecParseParam *param,
                                        OrbisJpegDecImageInfo *info) {
    if (!param || !info || !param->data) return JPEG_INVALID_ADDR;
    int w = 0, h = 0, channels = 0;
    if (!stbi_info_from_memory((const stbi_uc *)param->data, (int)param->size, &w, &h, &channels)) {
        return JPEG_INVALID_DATA;
    }
    jpeg_fill_info(info, w, h, channels, param->decode_mode, jpeg_ratio_of(param->ratio));
    return ORBIS_OK;
}

static PS4_ABI int32_t jpg_decode(void *handle, const OrbisJpegDecDecodeParam *param,
                                  OrbisJpegDecImageInfo *info) {
    ImageDecoder *d = (ImageDecoder *)handle;
    if (!d || d->magic != IMAGEDEC_HANDLE_MAGIC) {
        diag_io_record_imagedec(true);
        return JPEG_INVALID_HANDLE;
    }
    if (!param || !param->data || !param->image) {
        diag_io_record_imagedec(true);
        return JPEG_INVALID_ADDR;
    }
    if (param->pixel_format != 0u && param->pixel_format != 1u && param->pixel_format != 11u) {
        diag_io_record_imagedec(true);
        return JPEG_INVALID_PARAM;
    }
    int w = 0, h = 0, channels = 0;
    stbi_uc *pixels = stbi_load_from_memory((const stbi_uc *)param->data, (int)param->size,
                                            &w, &h, &channels, 4);
    if (!pixels || w <= 0 || h <= 0) {
        if (pixels) stbi_image_free(pixels);
        diag_io_record_imagedec(true);
        return JPEG_DECODE_ERROR;
    }
    if ((uint32_t)w > d->max_width) {
        stbi_image_free(pixels);
        diag_io_record_imagedec(true);
        return JPEG_EXCEED_MAX_WIDTH;
    }
    uint32_t ratio = jpeg_ratio_of(param->ratio);
    uint32_t out_w = ((uint32_t)w + ratio - 1u) / ratio;
    uint32_t out_h = ((uint32_t)h + ratio - 1u) / ratio;
    uint32_t bpp = (param->pixel_format == 11u) ? 1u : 4u;
    uint32_t pitch = param->pitch ? param->pitch : (out_w * bpp);
    if (pitch < out_w * bpp || (uint64_t)pitch * out_h > param->image_size) {
        stbi_image_free(pixels);
        diag_io_record_imagedec(true);
        return JPEG_INVALID_SIZE;
    }
    for (uint32_t y = 0u; y < out_h; ++y) {
        uint8_t *dst = (uint8_t *)param->image + (size_t)y * pitch;
        for (uint32_t x = 0u; x < out_w; ++x) {
            const stbi_uc *src = pixels + ((size_t)(y * ratio) * (uint32_t)w + x * ratio) * 4u;
            if (bpp == 1u) {
                dst[x] = (uint8_t)((src[0] * 77u + src[1] * 150u + src[2] * 29u) >> 8);
                continue;
            }
            dst[x * 4u + 0u] = (param->pixel_format == 1u) ? src[2] : src[0];
            dst[x * 4u + 1u] = src[1];
            dst[x * 4u + 2u] = (param->pixel_format == 1u) ? src[0] : src[2];
            dst[x * 4u + 3u] = param->alpha ? (uint8_t)param->alpha : src[3];
        }
    }
    stbi_image_free(pixels);
    if (info) jpeg_fill_info(info, w, h, channels, param->decode_mode, ratio);
    diag_io_record_imagedec(false);
    return (int32_t)((out_w << 16) | (out_h & 0xffffu));
}

size_t hle_register_imagedec_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        { "libScePngDec",  "libScePngDec",  "-6srIGbLTIU", "scePngDecQueryMemorySize",  (void *)&png_query_mem },
        { "libScePngDec",  "libScePngDec",  "m0uW+8pFyaw", "scePngDecCreate",           (void *)&png_create },
        { "libScePngDec",  "libScePngDec",  "QbD+eENEwo8", "scePngDecDelete",           (void *)&png_delete },
        { "libScePngDec",  "libScePngDec",  "U6h4e5JRPaQ", "scePngDecParseHeader",      (void *)&png_parse_header },
        { "libScePngDec",  "libScePngDec",  "WC216DD3El4", "scePngDecDecode",           (void *)&png_decode },
        { "libSceJpegDec", "libSceJpegDec", "uNAUmANZMEw", "sceJpegDecQueryMemorySize", (void *)&jpg_query_mem },
        { "libSceJpegDec", "libSceJpegDec", "JPh3Zgg0Zwc", "sceJpegDecCreate",          (void *)&jpg_create },
        { "libSceJpegDec", "libSceJpegDec", "Hwh11+m5KoI", "sceJpegDecDelete",          (void *)&jpg_delete },
        { "libSceJpegDec", "libSceJpegDec", "LSinoSQH790", "sceJpegDecParseHeader",     (void *)&jpg_parse_header },
        { "libSceJpegDec", "libSceJpegDec", "1kzQRoWEgSA", "sceJpegDecDecode",          (void *)&jpg_decode },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, defs[i].mod, defs[i].lib, defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
