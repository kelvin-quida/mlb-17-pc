#ifndef MLB17_HLE_IMAGEDEC_H
#define MLB17_HLE_IMAGEDEC_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisImageInfo {
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;
    uint32_t color_type;
    uint32_t components;
} OrbisImageInfo;

/* Registers libScePngDec (5) + libSceJpegDec (5) = 10 symbols. */
size_t hle_register_imagedec_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_IMAGEDEC_H */
