#include "core/log.h"
#include "loader/module_manager.h"
#include "loader/nid.h"
#include "loader/param_sfo.h"
#include "loader/self_elf.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_u64(uint8_t *p, uint64_t v) {
    wr_u32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_u32(p + 4, (uint32_t)(v >> 32));
}

static int dummy_fn_a(void) { return 42; }
static int dummy_fn_b(void) { return 99; }

static void test_nid_generation_and_registry(void) {
    /* Verified real PS4 NIDs cross-checked against MLB 17 eboot.bin & shadPS4 aerolib */
    char nid[12];
    nid_from_name("sceGnmDrawIndex", nid);
    TEST_CHECK(strcmp(nid, "HlTPoZ-oY7Y") == 0);

    nid_from_name("sceAudioOutInit", nid);
    TEST_CHECK(strcmp(nid, "JfEPXVxhFqA") == 0);

    nid_from_name("sceVideoOutOpen", nid);
    TEST_CHECK(strcmp(nid, "Up36PTk687E") == 0);

    nid_from_name("sceKernelOpen", nid);
    TEST_CHECK(strcmp(nid, "1G3lF1Gg1k8") == 0);

    nid_from_name("scePthreadCreate", nid);
    TEST_CHECK(strcmp(nid, "6UgtwV+0zb4") == 0);

    /* Split symbol test */
    char n[16], lt[16], mt[16];
    TEST_CHECK(nid_split_symbol("1G3lF1Gg1k8#B#C", n, lt, mt));
    TEST_CHECK(strcmp(n, "1G3lF1Gg1k8") == 0);
    uint16_t lid = 0, mid = 0;
    TEST_CHECK(nid_decode_b64_id(lt, &lid) && lid == 1);
    TEST_CHECK(nid_decode_b64_id(mt, &mid) && mid == 2);

    /* Strict registry resolution + libkernel/libScePosix equivalence */
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 64));
    TEST_CHECK(!nid_registry_register(&reg, "libkernel", "libkernel", "bad", "bad", NULL, 0));
    TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libkernel",
                                             "sceKernelOpen", (void *)&dummy_fn_a, NID_SYM_HLE));
    TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libScePosix",
                                             "pthread_mutex_lock", (void *)&dummy_fn_b, NID_SYM_HLE));

    const char *rname = NULL;
    TEST_CHECK(nid_registry_resolve(&reg, "libkernel", "libkernel", "1G3lF1Gg1k8", &rname) == (void *)&dummy_fn_a);
    TEST_CHECK(strcmp(rname, "sceKernelOpen") == 0);

    /* Cross-alias libkernel <-> libScePosix */
    char mtx_nid[12];
    nid_from_name("pthread_mutex_lock", mtx_nid);
    TEST_CHECK(nid_registry_resolve(&reg, "libkernel", "libkernel", mtx_nid, &rname) == (void *)&dummy_fn_b);

    /* Unresolved symbol must return NULL (never auto-stub!) */
    TEST_CHECK(nid_registry_resolve(&reg, "libSceGnmDriver", "libSceGnmDriver", "UNKNOWN1234", &rname) == NULL);
    TEST_CHECK(reg.unresolved_count == 1);

    nid_registry_destroy(&reg);
}

static void test_synthetic_param_sfo(void) {
    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    /* Header: magic, version, key_table_off=0x34, data_table_off=0x50, count=2 */
    buf[0] = 0x00; buf[1] = 'P'; buf[2] = 'S'; buf[3] = 'F';
    wr_u32(buf + 4, 0x00000101u);
    wr_u32(buf + 8, 0x34u);
    wr_u32(buf + 12, 0x50u);
    wr_u32(buf + 16, 2u);

    /* Entry 0: TITLE_ID (utf8) */
    wr_u16(buf + 20, 0);
    wr_u16(buf + 22, 0x0204u);
    wr_u32(buf + 24, 10u);
    wr_u32(buf + 28, 16u);
    wr_u32(buf + 32, 0u);

    /* Entry 1: SYSTEM_VER (u32) */
    wr_u16(buf + 36, 9u);
    wr_u16(buf + 38, 0x0404u);
    wr_u32(buf + 40, 4u);
    wr_u32(buf + 44, 4u);
    wr_u32(buf + 48, 16u);

    memcpy(buf + 0x34, "TITLE_ID\0SYSTEM_VER\0", 20);
    memcpy(buf + 0x50, "CUSA06387\0", 10);
    wr_u32(buf + 0x60, 0x02700000u);

    ParamSfoInfo info;
    TEST_CHECK(param_sfo_parse(buf, sizeof(buf), &info));
    TEST_CHECK(strcmp(info.title_id, "CUSA06387") == 0);
    TEST_CHECK(info.system_ver == 0x02700000u);
}

static void test_synthetic_self_encrypted_reject(void) {
    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    wr_u32(buf + 0, SELF_MAGIC_PS4);
    wr_u16(buf + 0x18, 1u); /* 1 entry */
    wr_u64(buf + 0x20, (1ULL << 1)); /* encrypted bit set */
    /* Fake ELF header right after entry table */
    buf[0x40] = 0x7F; buf[0x41] = 'E'; buf[0x42] = 'L'; buf[0x43] = 'F';
    wr_u16(buf + 0x40 + 18, 0x3Eu);

    SelfImage img;
    TEST_CHECK(self_parse_memory(buf, sizeof(buf), &img) == LOADER_ERR_ENCRYPTED_SEGMENT);
}

static void test_optional_live_game_dump(void) {
    const char *game_dir = getenv("MLB17_GAME_DIR");
    if (!game_dir || !*game_dir) {
        LOG_INFO_MSG(LOG_CAT_LOADER, "MLB17_GAME_DIR not set; skipping live dump check");
        return;
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", game_dir);
    ParamSfoInfo sfo;
    TEST_CHECK(param_sfo_load_file(path, &sfo));
    TEST_CHECK(strcmp(sfo.title_id, "CUSA06387") == 0);
    TEST_CHECK(strcmp(sfo.version, "01.13") == 0);

    snprintf(path, sizeof(path), "%s/eboot.bin", game_dir);
    SelfImage eboot;
    TEST_CHECK(self_load_file(path, &eboot) == LOADER_OK);
    TEST_CHECK(eboot.is_self);
    TEST_CHECK(!eboot.has_encrypted_segment);
    TEST_CHECK(eboot.sdk_version == 0x04008061u);
    size_t import_count = 0;
    for (size_t i = 0; i < eboot.symbol_count; ++i) {
        if (eboot.symbols[i].is_import) import_count++;
    }
    TEST_CHECK(import_count == 730u);

    LOG_INFO_MSG(LOG_CAT_LOADER, "Live dump verified: %s v%s sdk=0x%x imports=%zu (total_syms=%zu)",
                 sfo.title_id, sfo.version, eboot.sdk_version, import_count, eboot.symbol_count);
    self_image_destroy(&eboot);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_nid_generation_and_registry();
    test_synthetic_param_sfo();
    test_synthetic_self_encrypted_reject();
    test_optional_live_game_dump();
    LOG_INFO_MSG(LOG_CAT_LOADER, "test_loader_nid PASSED");
    return 0;
}
