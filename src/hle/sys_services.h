#ifndef MLB17_HLE_SYS_SERVICES_H
#define MLB17_HLE_SYS_SERVICES_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisRtcDateTime {
    uint16_t year;
    uint16_t month;
    uint16_t day;
    uint16_t hour;
    uint16_t minute;
    uint16_t second;
    uint32_t microsecond;
} OrbisRtcDateTime;

/* Registers all 54 symbols across:
 *   libSceSysmodule (3), libSceDiscMap (2), libScePlayGo (8), libSceRtc (7),
 *   libSceUserService (7), libSceSystemService (6), libSceAppContentUtil (4),
 *   libSceSaveData (9), libSceNpTrophy (6), libSceUlt (1), libSceScreenShot (1). */
size_t hle_register_sys_services_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_SYS_SERVICES_H */
