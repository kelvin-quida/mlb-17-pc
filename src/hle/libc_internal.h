#ifndef MLB17_HLE_LIBC_INTERNAL_H
#define MLB17_HLE_LIBC_INTERNAL_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4/FreeBSD struct tm (56 bytes) */
typedef struct OrbisTm {
    int32_t tm_sec;
    int32_t tm_min;
    int32_t tm_hour;
    int32_t tm_mday;
    int32_t tm_mon;
    int32_t tm_year;
    int32_t tm_wday;
    int32_t tm_yday;
    int32_t tm_isdst;
    int64_t tm_gmtoff;
    const char *tm_zone;
} OrbisTm;

typedef struct OrbisLibcHeapTraceInfo {
    uint64_t size;
    uint32_t flag;
    uint32_t get_segment_info;
    uint64_t max_system_size;
    uint64_t current_system_size;
    uint64_t max_inuse_size;
    uint64_t current_inuse_size;
} OrbisLibcHeapTraceInfo;

/* Registers all 16 libSceLibcInternal + 1 libSceLibcInternalExt MLB 17 symbols. */
size_t hle_register_libc_internal_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_LIBC_INTERNAL_H */
