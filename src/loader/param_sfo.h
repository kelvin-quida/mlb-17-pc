#ifndef MLB17_PARAM_SFO_H
#define MLB17_PARAM_SFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ParamSfoInfo {
    char title_id[32];
    char title[128];
    char content_id[64];
    char app_ver[16];
    char version[16];
    char usb_dir_list[64];
    char save_transfer_list[64];
    uint32_t app_type;
    uint32_t system_ver;
    uint32_t attribute;
    uint32_t attribute2;
    uint32_t parental_level;
    uint32_t entry_count;
} ParamSfoInfo;

bool param_sfo_parse(const uint8_t *data, size_t size, ParamSfoInfo *out);
bool param_sfo_load_file(const char *path, ParamSfoInfo *out);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_PARAM_SFO_H */
