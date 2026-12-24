#ifndef MLB17_HLE_PAD_INPUT_H
#define MLB17_HLE_PAD_INPUT_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisPadData {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;
    uint8_t l2, r2;
    uint8_t pad0[2];
    float quat[4];
    float vel[3];
    float acc[3];
    uint8_t touch_num;
    uint8_t pad1[3];
    uint32_t touch_pad[10];
    uint8_t connected;
    uint8_t pad2[7];
    uint64_t timestamp;
    uint8_t ext[16];
    uint8_t count;
    uint8_t reserved[15];
} OrbisPadData;

void hle_pad_set_state(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry,
                       uint8_t l2, uint8_t r2);

/* Registers libScePad (8) + libSceSystemGesture (10) = 18 symbols. */
size_t hle_register_pad_input_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_PAD_INPUT_H */
