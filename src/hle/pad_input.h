#ifndef MLB17_HLE_PAD_INPUT_H
#define MLB17_HLE_PAD_INPUT_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORBIS_PAD_BUTTON_L3         0x00000002u
#define ORBIS_PAD_BUTTON_R3         0x00000004u
#define ORBIS_PAD_BUTTON_OPTIONS    0x00000008u
#define ORBIS_PAD_BUTTON_UP         0x00000010u
#define ORBIS_PAD_BUTTON_RIGHT      0x00000020u
#define ORBIS_PAD_BUTTON_DOWN       0x00000040u
#define ORBIS_PAD_BUTTON_LEFT       0x00000080u
#define ORBIS_PAD_BUTTON_L2         0x00000100u
#define ORBIS_PAD_BUTTON_R2         0x00000200u
#define ORBIS_PAD_BUTTON_L1         0x00000400u
#define ORBIS_PAD_BUTTON_R1         0x00000800u
#define ORBIS_PAD_BUTTON_TRIANGLE   0x00001000u
#define ORBIS_PAD_BUTTON_CIRCLE     0x00002000u
#define ORBIS_PAD_BUTTON_CROSS      0x00004000u
#define ORBIS_PAD_BUTTON_SQUARE     0x00008000u
#define ORBIS_PAD_BUTTON_TOUCH_PAD  0x00100000u

typedef struct OrbisPadTouch {
    uint16_t x;
    uint16_t y;
    uint8_t id;
    uint8_t reserve[3];
} OrbisPadTouch;

typedef struct OrbisPadTouchData {
    uint8_t touch_num;
    uint8_t reserve[3];
    uint32_t reserve1;
    OrbisPadTouch touch[2];
} OrbisPadTouchData;

typedef struct OrbisPadData {
    uint32_t buttons;           /* +0x00 */
    uint8_t lx, ly, rx, ry;     /* +0x04 */
    uint8_t l2, r2;             /* +0x08 */
    uint8_t pad0[2];            /* +0x0A */
    float quat[4];              /* +0x0C */
    float vel[3];               /* +0x1C */
    float acc[3];               /* +0x28 */
    OrbisPadTouchData touch;    /* +0x34 (24 bytes -> +0x4C) */
    uint8_t connected;          /* +0x4C */
    uint8_t pad2[3];            /* +0x4D */
    uint64_t timestamp;         /* +0x50 */
    uint8_t ext[16];            /* +0x58 */
    uint8_t count;              /* +0x68 */
    uint8_t reserved[15];       /* +0x69 .. +0x77 */
} OrbisPadData;

typedef struct OrbisPadControllerInfo {
    float touch_pixel_density;  /* +0x00 */
    uint16_t touch_res_x;       /* +0x04 */
    uint16_t touch_res_y;       /* +0x06 */
    uint8_t deadzone_left;      /* +0x08 */
    uint8_t deadzone_right;     /* +0x09 */
    uint8_t pad0[2];            /* +0x0A */
    uint8_t connection_type;    /* +0x0C */
    uint8_t pad1[3];            /* +0x0D */
    uint32_t connected_count;   /* +0x10 */
    uint8_t connected;          /* +0x14 */
    uint8_t pad2[3];            /* +0x15 */
    int32_t device_class;       /* +0x18 */
    uint8_t reserve[4];         /* +0x1C */
} OrbisPadControllerInfo;

#if !defined(__cplusplus)
_Static_assert(sizeof(OrbisPadData) == 0x78u, "OrbisPadData must be 0x78 bytes");
_Static_assert(offsetof(OrbisPadData, connected) == 0x4Cu, "OrbisPadData.connected must be at +0x4C");
_Static_assert(sizeof(OrbisPadControllerInfo) == 0x20u, "OrbisPadControllerInfo must be 0x20 bytes");
#endif

void hle_pad_set_state(uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry,
                       uint8_t l2, uint8_t r2);

/* Registers libScePad (8) + libSceSystemGesture (10) = 18 symbols. */
size_t hle_register_pad_input_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_PAD_INPUT_H */
