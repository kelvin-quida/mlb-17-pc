#ifndef MLB17_HLE_JSON2_H
#define MLB17_HLE_JSON2_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4 sce::Json::ValueType enum */
typedef enum SceJsonValueType {
    SCE_JSON_TYPE_NULL    = 0,
    SCE_JSON_TYPE_BOOLEAN = 1,
    SCE_JSON_TYPE_INTEGER = 2,
    SCE_JSON_TYPE_UINTEGER = 3,
    SCE_JSON_TYPE_REAL    = 4,
    SCE_JSON_TYPE_STRING  = 5,
    SCE_JSON_TYPE_ARRAY   = 6,
    SCE_JSON_TYPE_OBJECT  = 7
} SceJsonValueType;

/* Exact PS4 SDK binary layout sizes: String = 8 bytes, Value = 16 bytes */
typedef struct SceJsonString {
    const char *text;
} SceJsonString;

struct JsonNode;

typedef struct SceJsonValue {
    uint32_t pad;
    uint32_t magic;
    struct JsonNode *node;
} SceJsonValue;

_Static_assert(sizeof(SceJsonString) == 8, "SceJsonString must be 8 bytes");
_Static_assert(sizeof(SceJsonValue) == 16, "SceJsonValue must be 16 bytes");

#define SCE_JSON_ERROR_INVALID_ARG  ((int32_t)0x80920001)
#define SCE_JSON_ERROR_PARSE_FAILED ((int32_t)0x80920101)

/* Registers all 26 libSceJson::libSceJson2 symbols imported by MLB 17. */
size_t hle_register_json2_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_JSON2_H */
