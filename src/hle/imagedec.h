#ifndef MLB17_HLE_IMAGEDEC_H
#define MLB17_HLE_IMAGEDEC_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Real PS4 libScePngDec ABI structures. */
typedef struct OrbisPngDecCreateParam {
    uint32_t this_size;
    uint32_t attribute;
    uint32_t max_width;
} OrbisPngDecCreateParam;

typedef struct OrbisPngDecParseParam {
    const uint8_t *data;
    uint32_t size;
    uint32_t reserved;
} OrbisPngDecParseParam;

typedef struct OrbisPngDecImageInfo {
    uint32_t width;
    uint32_t height;
    uint16_t color_space;
    uint16_t bit_depth;
    uint32_t flags;
} OrbisPngDecImageInfo;

typedef struct OrbisPngDecDecodeParam {
    const uint8_t *data;
    uint8_t *image;
    uint32_t size;
    uint32_t image_size;
    uint16_t pixel_format;
    uint16_t alpha;
    uint32_t pitch;
} OrbisPngDecDecodeParam;

/* Real PS4 libSceJpegDec ABI structures. */
typedef struct OrbisJpegDecCreateParam {
    uint32_t size;
    uint32_t decode_mode;
    uint32_t max_width;
} OrbisJpegDecCreateParam;

typedef struct OrbisJpegDecParseParam {
    const void *data;
    uint32_t size;
    uint16_t decode_mode;
    uint16_t ratio;
} OrbisJpegDecParseParam;

typedef struct OrbisJpegDecImageInfo {
    uint32_t width;
    uint32_t height;
    uint16_t color_space;
    uint16_t components;
    uint8_t component_id[4];
    uint8_t sampling[4];
    uint32_t decode_mode;
    uint32_t required_mode;
    uint32_t output_width;
    uint32_t output_height;
} OrbisJpegDecImageInfo;

typedef struct OrbisJpegDecDecodeParam {
    const void *data;
    void *image;
    void *aux;
    uint32_t size;
    uint32_t image_size;
    uint32_t aux_size;
    uint16_t decode_mode;
    uint16_t ratio;
    uint16_t pixel_format;
    uint16_t alpha;
    uint32_t pitch;
} OrbisJpegDecDecodeParam;

#if !defined(__cplusplus)
_Static_assert(sizeof(OrbisJpegDecImageInfo) == 0x24u, "OrbisJpegDecImageInfo must be 0x24 bytes");
_Static_assert(sizeof(OrbisJpegDecDecodeParam) == 0x30u, "OrbisJpegDecDecodeParam must be 0x30 bytes");
#endif

/* Registers libScePngDec (5) + libSceJpegDec (5) = 10 symbols. */
size_t hle_register_imagedec_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_IMAGEDEC_H */
