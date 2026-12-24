#include "loader/param_sfo.h"
#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void copy_sfo_str(char *dst, size_t dst_cap, const uint8_t *src, uint32_t len) {
    if (dst_cap == 0) return;
    size_t n = (len < dst_cap - 1) ? len : (dst_cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

bool param_sfo_parse(const uint8_t *data, size_t size, ParamSfoInfo *out) {
    if (!data || !out || size < 20) return false;
    memset(out, 0, sizeof(*out));

    if (data[0] != 0x00 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F') {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "param.sfo: invalid magic");
        return false;
    }

    uint32_t key_off = rd_u32(data + 8);
    uint32_t data_off = rd_u32(data + 12);
    uint32_t count = rd_u32(data + 16);

    if ((size_t)count > (size - 20) / 16 || key_off > size || data_off > size) {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "param.sfo: header tables out of bounds");
        return false;
    }

    out->entry_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *ent = data + 20 + (size_t)i * 16;
        uint16_t k_rel = rd_u16(ent + 0);
        uint16_t fmt   = rd_u16(ent + 2);
        uint32_t dlen  = rd_u32(ent + 4);
        uint32_t dmax  = rd_u32(ent + 8);
        uint32_t d_rel = rd_u32(ent + 12);
        (void)dmax;

        size_t k_pos = (size_t)key_off + k_rel;
        size_t d_pos = (size_t)data_off + d_rel;
        if (k_pos >= size || d_pos > size || (size_t)dlen > size - d_pos) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "param.sfo: entry %u out of bounds", i);
            return false;
        }
        const void *nul = memchr(data + k_pos, '\0', size - k_pos);
        if (!nul) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "param.sfo: unterminated key %u", i);
            return false;
        }
        const char *key = (const char *)(data + k_pos);
        const uint8_t *val = data + d_pos;

        if (fmt == 0x0204) {
            if (strcmp(key, "TITLE_ID") == 0) copy_sfo_str(out->title_id, sizeof(out->title_id), val, dlen);
            else if (strcmp(key, "TITLE") == 0) copy_sfo_str(out->title, sizeof(out->title), val, dlen);
            else if (strcmp(key, "CONTENT_ID") == 0) copy_sfo_str(out->content_id, sizeof(out->content_id), val, dlen);
            else if (strcmp(key, "APP_VER") == 0) copy_sfo_str(out->app_ver, sizeof(out->app_ver), val, dlen);
            else if (strcmp(key, "VERSION") == 0) copy_sfo_str(out->version, sizeof(out->version), val, dlen);
            else if (strcmp(key, "USB_DIR_LIST") == 0) copy_sfo_str(out->usb_dir_list, sizeof(out->usb_dir_list), val, dlen);
            else if (strcmp(key, "SAVE_DATA_TRANSFER_TITLE_ID_LIST") == 0) {
                copy_sfo_str(out->save_transfer_list, sizeof(out->save_transfer_list), val, dlen);
            }
        } else if (fmt == 0x0404 && dlen >= 4) {
            uint32_t u = rd_u32(val);
            if (strcmp(key, "APP_TYPE") == 0) out->app_type = u;
            else if (strcmp(key, "SYSTEM_VER") == 0) out->system_ver = u;
            else if (strcmp(key, "ATTRIBUTE") == 0) out->attribute = u;
            else if (strcmp(key, "ATTRIBUTE2") == 0) out->attribute2 = u;
            else if (strcmp(key, "PARENTAL_LEVEL") == 0) out->parental_level = u;
        }
    }
    return true;
}

bool param_sfo_load_file(const char *path, ParamSfoInfo *out) {
    if (!path || !out) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 20 || sz > 16 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    bool ok = (got == (size_t)sz) && param_sfo_parse(buf, (size_t)sz, out);
    free(buf);
    return ok;
}
