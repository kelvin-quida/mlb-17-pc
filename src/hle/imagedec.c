#include "hle/imagedec.h"
#include "core/diag.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t g_dec_handle = 1;

/* ---- libScePngDec (5) ---- */
static PS4_ABI int32_t png_query_mem(const void *param) { (void)param; return 65536; }
static PS4_ABI int32_t png_create(const void *param, const void *mem, uint32_t mem_sz, void **handle) {
    (void)param; (void)mem; (void)mem_sz;
    if (!handle) return ORBIS_KERNEL_ERROR_EINVAL;
    *handle = (void *)(uintptr_t)(g_dec_handle++);
    return ORBIS_OK;
}
static PS4_ABI int32_t png_delete(void *handle) { return handle ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t png_parse_header(const uint8_t *data, uint32_t size, OrbisImageInfo *info) {
    static const uint8_t k_png_sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (!data || !info || size < 33) return ORBIS_KERNEL_ERROR_EINVAL;
    if (memcmp(data, k_png_sig, 8) != 0) return (int32_t)0x80680001;
    if (memcmp(data + 12, "IHDR", 4) != 0) return (int32_t)0x80680002;
    memset(info, 0, sizeof(*info));
    info->width = be32(data + 16);
    info->height = be32(data + 20);
    info->bit_depth = data[24];
    info->color_type = data[25];
    info->components = (info->color_type == 6) ? 4u : (info->color_type == 2 ? 3u : 1u);
    return ORBIS_OK;
}
static PS4_ABI int32_t png_decode(void *handle, const void *in, uint32_t in_sz, void *out, uint32_t out_sz) {
    if (!handle || !in || !out || in_sz < 33 || out_sz == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    OrbisImageInfo info;
    int32_t rc = png_parse_header((const uint8_t *)in, in_sz, &info);
    if (rc != ORBIS_OK) { diag_io_record_imagedec(true); return rc; }
    diag_io_record_imagedec(true);
    DIAG_API_TRACK("libScePngDec", "scePngDecDecode", DIAG_API_STUB, ORBIS_KERNEL_ERROR_ENOSYS);
    return ORBIS_KERNEL_ERROR_ENOSYS; /* Full IDAT inflate pending stb_image integration */
}

/* ---- libSceJpegDec (5) ---- */
static PS4_ABI int32_t jpg_query_mem(const void *param) { (void)param; return 65536; }
static PS4_ABI int32_t jpg_create(const void *param, const void *mem, uint32_t mem_sz, void **handle) {
    (void)param; (void)mem; (void)mem_sz;
    if (!handle) return ORBIS_KERNEL_ERROR_EINVAL;
    *handle = (void *)(uintptr_t)(g_dec_handle++);
    return ORBIS_OK;
}
static PS4_ABI int32_t jpg_delete(void *handle) { return handle ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t jpg_parse_header(const uint8_t *data, uint32_t size, OrbisImageInfo *info) {
    if (!data || !info || size < 4) return ORBIS_KERNEL_ERROR_EINVAL;
    if (data[0] != 0xFF || data[1] != 0xD8) return (int32_t)0x80650001; /* SOI */
    size_t pos = 2;
    while (pos + 4 <= size) {
        if (data[pos] != 0xFF) return (int32_t)0x80650002;
        uint8_t marker = data[pos + 1];
        if (marker == 0xD9 || marker == 0xDA) break; /* EOI / SOS */
        uint16_t seg_len = be16(data + pos + 2);
        if (seg_len < 2 || pos + 2 + seg_len > size) return (int32_t)0x80650002;
        if ((marker == 0xC0 || marker == 0xC2) && seg_len >= 8) { /* SOF0 / SOF2 */
            memset(info, 0, sizeof(*info));
            info->bit_depth = data[pos + 4];
            info->height = be16(data + pos + 5);
            info->width = be16(data + pos + 7);
            info->components = data[pos + 9];
            return ORBIS_OK;
        }
        pos += 2 + seg_len;
    }
    return (int32_t)0x80650003;
}
static PS4_ABI int32_t jpg_decode(void *handle, const void *in, uint32_t in_sz, void *out, uint32_t out_sz) {
    if (!handle || !in || !out || in_sz < 4 || out_sz == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    OrbisImageInfo info;
    int32_t rc = jpg_parse_header((const uint8_t *)in, in_sz, &info);
    if (rc != ORBIS_OK) { diag_io_record_imagedec(true); return rc; }
    diag_io_record_imagedec(true);
    DIAG_API_TRACK("libSceJpegDec", "sceJpegDecDecode", DIAG_API_STUB, ORBIS_KERNEL_ERROR_ENOSYS);
    return ORBIS_KERNEL_ERROR_ENOSYS; /* Full Huffman/IDCT decode pending stb_image integration */
}

size_t hle_register_imagedec_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; uint32_t extra; } defs[] = {
        { "libScePngDec", "libScePngDec", "-6srIGbLTIU", "scePngDecQueryMemorySize", (void *)&png_query_mem, 0 },
        { "libScePngDec", "libScePngDec", "m0uW+8pFyaw", "scePngDecCreate",          (void *)&png_create, 0 },
        { "libScePngDec", "libScePngDec", "QbD+eENEwo8", "scePngDecDelete",          (void *)&png_delete, 0 },
        { "libScePngDec", "libScePngDec", "U6h4e5JRPaQ", "scePngDecParseHeader",     (void *)&png_parse_header, 0 },
        { "libScePngDec", "libScePngDec", "WC216DD3El4", "scePngDecDecode",          (void *)&png_decode, NID_SYM_STUB },
        { "libSceJpegDec", "libSceJpegDec", "uNAUmANZMEw", "sceJpegDecQueryMemorySize", (void *)&jpg_query_mem, 0 },
        { "libSceJpegDec", "libSceJpegDec", "JPh3Zgg0Zwc", "sceJpegDecCreate",          (void *)&jpg_create, 0 },
        { "libSceJpegDec", "libSceJpegDec", "Hwh11+m5KoI", "sceJpegDecDelete",          (void *)&jpg_delete, 0 },
        { "libSceJpegDec", "libSceJpegDec", "LSinoSQH790", "sceJpegDecParseHeader",     (void *)&jpg_parse_header, 0 },
        { "libSceJpegDec", "libSceJpegDec", "1kzQRoWEgSA", "sceJpegDecDecode",          (void *)&jpg_decode, NID_SYM_STUB },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, defs[i].mod, defs[i].lib, defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE | defs[i].extra)) {
            count++;
        }
    }
    return count;
}
