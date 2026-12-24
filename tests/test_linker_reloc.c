#include "core/log.h"
#include "core/platform.h"
#include "hle/ajm.h"
#include "hle/audio.h"
#include "hle/dialogs_aux.h"
#include "hle/gnm_driver.h"
#include "hle/hle_registry.h"
#include "hle/imagedec.h"
#include "hle/json2.h"
#include "hle/libc_internal.h"
#include "hle/libkernel_ext.h"
#include "hle/net_offline.h"
#include "hle/pad_input.h"
#include "hle/sys_services.h"
#include "hle/video_out.h"
#include "loader/linker.h"
#include "loader/module_manager.h"
#include "loader/nid.h"
#include "loader/self_elf.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static void wr_ph(uint8_t *p, uint32_t type, uint32_t flags,
                  uint64_t off, uint64_t vaddr,
                  uint64_t filesz, uint64_t memsz, uint64_t align) {
    wr32(p + 0, type);
    wr32(p + 4, flags);
    wr64(p + 8, off);
    wr64(p + 16, vaddr);
    wr64(p + 24, vaddr);
    wr64(p + 32, filesz);
    wr64(p + 40, memsz);
    wr64(p + 48, align);
}

static void wr_dyn(uint8_t *p, uint64_t tag, uint64_t val) {
    wr64(p + 0, tag);
    wr64(p + 8, val);
}

static void wr_sym(uint8_t *p, uint32_t name_off, uint8_t info,
                   uint16_t shndx, uint64_t value, uint64_t size) {
    wr32(p + 0, name_off);
    p[4] = info;
    p[5] = 0;
    wr16(p + 6, shndx);
    wr64(p + 8, value);
    wr64(p + 16, size);
}

static void wr_rel(uint8_t *p, uint64_t offset, uint32_t type,
                   uint32_t sym_idx, int64_t addend) {
    wr64(p + 0, offset);
    wr64(p + 8, ((uint64_t)sym_idx << 32) | (uint64_t)type);
    wr64(p + 16, (uint64_t)addend);
}

static uint32_t strtab_add(uint8_t *strtab, uint32_t *pos, const char *s) {
    uint32_t off = *pos;
    size_t len = strlen(s) + 1;
    memcpy(strtab + off, s, len);
    *pos += (uint32_t)len;
    return off;
}

static int synth_hle_fn(void) { return 1234; }

static size_t build_synth_lib_elf(uint8_t *buf, size_t cap, const char *prx_nid) {
    memset(buf, 0, cap);
    const uint64_t rx_off = 0x1000, relro_off = 0x2000, rw_off = 0x3000, dld_off = 0x4000;
    const uint32_t phnum = 6;

    /* ELF64 header */
    buf[0] = 0x7F; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2; buf[5] = 1; buf[6] = 1;
    wr16(buf + 16, 0xFE18u);
    wr16(buf + 18, 0x3Eu);
    wr32(buf + 20, 1u);
    wr64(buf + 24, 0x10u);
    wr64(buf + 32, 0x40u);
    wr16(buf + 52, 64u);
    wr16(buf + 54, 56u);
    wr16(buf + 56, (uint16_t)phnum);

    /* DLD layout: strtab @0x0, symtab @0x100, rela @0x200, dyn @0x300 */
    uint8_t *dld = buf + dld_off;
    uint32_t spos = 1;
    uint32_t lib_name_off = strtab_add(dld, &spos, "mod_lib");
    char exp_sym[48];
    snprintf(exp_sym, sizeof(exp_sym), "%s#A#A", prx_nid);
    uint32_t exp_sym_off = strtab_add(dld, &spos, exp_sym);

    /* sym[0] = undef null, sym[1] = export PrxFn @ 0x40 */
    wr_sym(dld + 0x100 + 24 * 1, exp_sym_off, 0x12u, 1u, 0x40u, 16u);

    /* Preinit array entry at RW+0 (0x8000) -> relative to base + 0x50 */
    wr_rel(dld + 0x200, 0x8000u, R_X86_64_RELATIVE, 0u, 0x50);

    size_t dn = 0;
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_STRTAB, 0x0);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_STRSZ, spos);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_SYMTAB, 0x100);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_SYMTABSZ, 24u * 2u);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_RELA, 0x200);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_RELASZ, 24u);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_SCE_EXPORT_LIB, (0ULL << 48) | lib_name_off);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_INIT, 0x0); /* valid DT_INIT at offset 0! */
    wr_dyn(dld + 0x300 + 16 * dn++, DT_FINI, 0x20);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_PREINIT_ARRAY, 0x8000u);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_PREINIT_ARRAYSZ, 8u);
    wr_dyn(dld + 0x300 + 16 * dn++, DT_NULL, 0);
    uint64_t dyn_sz = dn * 16u;
    uint64_t dld_sz = 0x300u + dyn_sz;

    wr_ph(buf + 0x40 + 56 * 0, PT_LOAD,         5u, rx_off,    0x0000u, 0x100u, 0x100u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 1, PT_SCE_RELRO,    4u, relro_off, 0x4000u, 0x100u, 0x100u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 2, PT_LOAD,         6u, rw_off,    0x8000u, 0x100u, 0x200u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 3, PT_GNU_EH_FRAME, 4u, rx_off + 0x80, 0x80u, 0x20u, 0x20u, 4u);
    wr_ph(buf + 0x40 + 56 * 4, PT_SCE_DYNLIBDATA, 4u, dld_off, 0x0u, dld_sz, 0x0u, 0x10u);
    wr_ph(buf + 0x40 + 56 * 5, PT_DYNAMIC,      6u, dld_off + 0x300u, 0x0u, dyn_sz, dyn_sz, 8u);

    return (size_t)(dld_off + dld_sz);
}

static size_t build_synth_app_elf(uint8_t *buf, size_t cap,
                                  const char *hle_nid, const char *prx_nid,
                                  const char *weak_nid, const char *extra_reloc_nid,
                                  uint32_t extra_reloc_type, uint64_t extra_reloc_off,
                                  bool extra_reloc_nonweak) {
    memset(buf, 0, cap);
    const uint64_t rx_off = 0x1000, relro_off = 0x2000, rw_off = 0x3000, dld_off = 0x4000;
    const uint32_t phnum = 7;

    buf[0] = 0x7F; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2; buf[5] = 1; buf[6] = 1;
    wr16(buf + 16, 0xFE18u);
    wr16(buf + 18, 0x3Eu);
    wr32(buf + 20, 1u);
    wr64(buf + 24, 0x10u);
    wr64(buf + 32, 0x40u);
    wr16(buf + 52, 64u);
    wr16(buf + 54, 56u);
    wr16(buf + 56, (uint16_t)phnum);

    /* Pre-seed adjacent ti_offset qword at RELRO+0x38 to confirm DTPMOD64 preserves it */
    wr64(buf + relro_off + 0x38u, 0xCAFEBABE12345678ULL);

    /* Seed .tdata at RW+0x20 (16 bytes) */
    wr64(buf + rw_off + 0x20u, 0x1122334455667788ULL);
    wr64(buf + rw_off + 0x28u, 0xAABBCCDDEEFF0011ULL);

    /* DLD layout: strtab @0x0, symtab @0x200, rela @0x400, jmprel @0x700, dyn @0x800 */
    uint8_t *dld = buf + dld_off;
    uint32_t spos = 1;
    uint32_t mod_k_off  = strtab_add(dld, &spos, "libkernel");
    uint32_t mod_l_off  = strtab_add(dld, &spos, "mod_lib");
    uint32_t lib_k_off  = strtab_add(dld, &spos, "libkernel");
    uint32_t lib_l_off  = strtab_add(dld, &spos, "mod_lib");
    uint32_t exp_off    = strtab_add(dld, &spos, "mod_app");

    char s_hle[48], s_prx[48], s_weak[48], s_int[48], s_tls[48], s_extra[48];
    snprintf(s_hle, sizeof(s_hle), "%s#A#A", hle_nid);
    snprintf(s_prx, sizeof(s_prx), "%s#B#B", prx_nid);
    snprintf(s_weak, sizeof(s_weak), "%s#A#A", weak_nid);
    snprintf(s_int, sizeof(s_int), "IntSymAAAA0#A#A");
    snprintf(s_tls, sizeof(s_tls), "TlsSymAAAA0#A#A");
    snprintf(s_extra, sizeof(s_extra), "%s#A#A", extra_reloc_nid ? extra_reloc_nid : "NoExtra0000");

    uint32_t o_hle   = strtab_add(dld, &spos, s_hle);
    uint32_t o_prx   = strtab_add(dld, &spos, s_prx);
    uint32_t o_weak  = strtab_add(dld, &spos, s_weak);
    uint32_t o_int   = strtab_add(dld, &spos, s_int);
    uint32_t o_tls   = strtab_add(dld, &spos, s_tls);
    uint32_t o_extra = strtab_add(dld, &spos, s_extra);

    /* symtab:
     * 0: STN_UNDEF
     * 1: STT_SECTION empty name, shndx=0 (mirrors PS4 libc/Fios2 DTPMOD64)
     * 2: HleFn (import from libkernel::libkernel, STB_GLOBAL=1, STT_FUNC=2)
     * 3: PrxFn (import from mod_lib::mod_lib, STB_GLOBAL=1, STT_FUNC=2)
     * 4: WeakMissing (import, STB_WEAK=2, STT_FUNC=2)
     * 5: IntSym (defined, shndx=1, value=0x4000)
     * 6: TlsSym (defined, shndx=1, value=0x18, STT_TLS=6)
     * 7: Extra (optional negative-test sym)
     */
    wr_sym(dld + 0x200 + 24 * 1, 0,       0x03u, 0u, 0x0u,    0u);
    wr_sym(dld + 0x200 + 24 * 2, o_hle,   0x12u, 0u, 0x0u,    0u);
    wr_sym(dld + 0x200 + 24 * 3, o_prx,   0x12u, 0u, 0x0u,    0u);
    wr_sym(dld + 0x200 + 24 * 4, o_weak,  0x22u, 0u, 0x0u,    0u);
    wr_sym(dld + 0x200 + 24 * 5, o_int,   0x11u, 1u, 0x4000u, 8u);
    wr_sym(dld + 0x200 + 24 * 6, o_tls,   0x16u, 1u, 0x18u,   8u);
    wr_sym(dld + 0x200 + 24 * 7, o_extra, extra_reloc_nonweak ? 0x12u : 0x22u, 0u, 0x0u, 0u);

    size_t rn = 0;
    wr_rel(dld + 0x400 + 24 * rn++, 0x4000u, R_X86_64_RELATIVE, 0u, 0x8010);
    wr_rel(dld + 0x400 + 24 * rn++, 0x4008u, R_X86_64_64,       2u, 0x10);
    wr_rel(dld + 0x400 + 24 * rn++, 0x4010u, R_X86_64_64,       3u, 0);
    wr_rel(dld + 0x400 + 24 * rn++, 0x4018u, R_X86_64_64,       5u, 0x20);
    wr_rel(dld + 0x400 + 24 * rn++, 0x4020u, R_X86_64_GLOB_DAT, 2u, 0);
    wr_rel(dld + 0x400 + 24 * rn++, 0x4030u, R_X86_64_DTPMOD64, 1u, 0);
    wr_rel(dld + 0x400 + 24 * rn++, 0x8080u, R_X86_64_DTPOFF64, 6u, 4);
    wr_rel(dld + 0x400 + 24 * rn++, 0x8088u, R_X86_64_TPOFF64,  6u, -8);
    wr_rel(dld + 0x400 + 24 * rn++, 0x8090u, R_X86_64_64,       4u, 0);
    if (extra_reloc_nid) {
        wr_rel(dld + 0x400 + 24 * rn++, extra_reloc_off, extra_reloc_type, 7u, 0);
    }

    wr_rel(dld + 0x700, 0x4028u, R_X86_64_JUMP_SLOT, 3u, 0);

    size_t dn = 0;
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_STRTAB, 0x0);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_STRSZ, spos);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_SYMTAB, 0x200);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_SYMTABSZ, 24u * 8u);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_RELA, 0x400);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_RELASZ, 24u * rn);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_JMPREL, 0x700);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_PLTRELSZ, 24u);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_NEEDED_MODULE, (0ULL << 48) | mod_k_off);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_NEEDED_MODULE, (1ULL << 48) | mod_l_off);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_IMPORT_LIB,    (0ULL << 48) | lib_k_off);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_IMPORT_LIB,    (1ULL << 48) | lib_l_off);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_EXPORT_LIB,    (0ULL << 48) | exp_off);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_SCE_PLTGOT, 0x4028u);
    wr_dyn(dld + 0x800 + 16 * dn++, DT_NULL, 0);
    uint64_t dyn_sz = dn * 16u;
    uint64_t dld_sz = 0x800u + dyn_sz;

    wr_ph(buf + 0x40 + 56 * 0, PT_LOAD,         5u, rx_off,    0x0000u, 0x100u, 0x100u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 1, PT_SCE_RELRO,    4u, relro_off, 0x4000u, 0x100u, 0x100u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 2, PT_LOAD,         6u, rw_off,    0x8000u, 0x100u, 0x200u, 0x4000u);
    wr_ph(buf + 0x40 + 56 * 3, PT_TLS,          4u, rw_off + 0x20u, 0x8020u, 0x10u, 0x40u, 0x20u);
    wr_ph(buf + 0x40 + 56 * 4, PT_GNU_EH_FRAME, 4u, rx_off + 0x80u, 0x80u, 0x20u, 0x20u, 4u);
    wr_ph(buf + 0x40 + 56 * 5, PT_SCE_DYNLIBDATA, 4u, dld_off, 0x0u, dld_sz, 0x0u, 0x10u);
    wr_ph(buf + 0x40 + 56 * 6, PT_DYNAMIC,      6u, dld_off + 0x800u, 0x0u, dyn_sz, dyn_sz, 8u);

    return (size_t)(dld_off + dld_sz);
}

typedef struct TlsWorkerArgs {
    const ModuleManager *mgr;
    uint32_t mod_id;
    uint64_t marker;
    uint64_t seen_init0;
    uint64_t seen_init1;
    uint64_t seen_tbss;
    uint64_t seen_after_sleep;
    uintptr_t tls_ptr;
} TlsWorkerArgs;

static void *tls_worker_fn(void *arg) {
    TlsWorkerArgs *w = (TlsWorkerArgs *)arg;
    uint64_t *p = (uint64_t *)modmgr_tls_get_addr(w->mgr, w->mod_id, 0);
    if (!p) return NULL;
    w->tls_ptr = (uintptr_t)p;
    w->seen_init0 = p[0];
    w->seen_init1 = p[1];
    w->seen_tbss  = p[2];
    p[2] = w->marker;
    plat_sleep_ns(5000000ULL);
    w->seen_after_sleep = p[2];
    modmgr_tls_reset_current_thread();
    return w;
}

static void test_synthetic_relocs_and_tls(void) {
    char hle_nid[12], prx_nid[12], weak_nid[12];
    nid_from_name("SynthHleFn", hle_nid);
    nid_from_name("PrxFn", prx_nid);
    nid_from_name("WeakMissing", weak_nid);

    uint8_t lib_buf[0x5000], app_buf[0x6000];
    size_t lib_sz = build_synth_lib_elf(lib_buf, sizeof(lib_buf), prx_nid);
    size_t app_sz = build_synth_app_elf(app_buf, sizeof(app_buf), hle_nid, prx_nid, weak_nid,
                                        NULL, 0, 0, false);

    SelfImage lib_img, app_img;
    TEST_CHECK(self_parse_memory(lib_buf, lib_sz, &lib_img) == LOADER_OK);
    TEST_CHECK(self_parse_memory(app_buf, app_sz, &app_img) == LOADER_OK);
    TEST_CHECK(lib_img.has_init && lib_img.init_vaddr == 0x0);
    TEST_CHECK(lib_img.has_fini && lib_img.fini_vaddr == 0x20);
    TEST_CHECK(app_img.raw_symbol_count == 8u);
    TEST_CHECK(app_img.rela_count == 9u);
    TEST_CHECK(app_img.jmprel_count == 1u);

    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 64));
    TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libkernel",
                                             "SynthHleFn", (void *)&synth_hle_fn, NID_SYM_HLE));

    ModuleManager mgr;
    TEST_CHECK(modmgr_init(&mgr, &reg));
    TEST_CHECK(modmgr_register_image(&mgr, "mod_lib", &lib_img, true));
    TEST_CHECK(modmgr_register_image(&mgr, "mod_app", &app_img, true));

    LoadedModule *mlib = modmgr_find_mut(&mgr, "mod_lib");
    LoadedModule *mapp = modmgr_find_mut(&mgr, "mod_app");
    TEST_CHECK(mlib && mapp);
    TEST_CHECK(mlib->has_init && mlib->init_addr == mlib->base_addr + 0x0);
    TEST_CHECK(mapp->tls_module_id != 0 && mapp->tls_align == 0x20u);

    LinkerOptions opts;
    linker_options_default(&opts);

    RelocStats lib_stats, app_stats;
    TEST_CHECK(linker_apply_relocations(&mgr, mlib, &lib_img, &opts, &lib_stats) == LINKER_OK);
    TEST_CHECK(linker_apply_relocations(&mgr, mapp, &app_img, &opts, &app_stats) == LINKER_OK);

    TEST_CHECK(lib_stats.relative_count == 1u && lib_stats.applied == 1u);
    TEST_CHECK(*(const uint64_t *)(uintptr_t)(mlib->base_addr + 0x8000u) == mlib->base_addr + 0x50u);

    TEST_CHECK(app_stats.total == 10u);
    TEST_CHECK(app_stats.applied == 10u);
    TEST_CHECK(app_stats.relative_count == 1u);
    TEST_CHECK(app_stats.abs64_count == 4u); /* HLE, PRX, IntSym, WeakMissing */
    TEST_CHECK(app_stats.glob_dat_count == 1u);
    TEST_CHECK(app_stats.jump_slot_count == 1u);
    TEST_CHECK(app_stats.dtpmod64_count == 1u);
    TEST_CHECK(app_stats.dtpoff64_count == 1u);
    TEST_CHECK(app_stats.tpoff64_count == 1u);
    TEST_CHECK(app_stats.weak_zero_count == 1u);
    TEST_CHECK(app_stats.unresolved_count == 0u);

    const uint8_t *ab = (const uint8_t *)(uintptr_t)mapp->base_addr;
    uint64_t hle_addr = (uint64_t)(uintptr_t)&synth_hle_fn;
    uint64_t prx_addr = mlib->base_addr + 0x40u;

    TEST_CHECK(*(const uint64_t *)(ab + 0x4000u) == mapp->base_addr + 0x8010u);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4008u) == hle_addr + 0x10u);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4010u) == prx_addr);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4018u) == mapp->base_addr + 0x4020u);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4020u) == hle_addr);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4028u) == prx_addr);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4030u) == (uint64_t)mapp->tls_module_id);
    TEST_CHECK(*(const uint64_t *)(ab + 0x4038u) == 0xCAFEBABE12345678ULL); /* preserved! */
    TEST_CHECK(*(const uint64_t *)(ab + 0x8080u) == 0x1Cu);
    TEST_CHECK(*(const uint64_t *)(ab + 0x8088u) == 0x10u);
    TEST_CHECK(*(const uint64_t *)(ab + 0x8090u) == 0x0u);

    /* Verify PT_SCE_RELRO is locked to read-only */
    PlatVmRegionInfo info;
    TEST_CHECK(plat_vm_query(ab + 0x4000u, &info));
    TEST_CHECK(info.committed && info.prot == PLAT_PROT_READ);
    TEST_CHECK(mapp->relro_protected);

    /* Verify TLS isolation across two worker threads */
    TlsWorkerArgs w1 = { &mgr, mapp->tls_module_id, 0x1111111111111111ULL, 0, 0, 0, 0, 0 };
    TlsWorkerArgs w2 = { &mgr, mapp->tls_module_id, 0x2222222222222222ULL, 0, 0, 0, 0, 0 };
    PlatThread t1, t2;
    TEST_CHECK(plat_thread_create(&t1, tls_worker_fn, &w1));
    TEST_CHECK(plat_thread_create(&t2, tls_worker_fn, &w2));
    TEST_CHECK(plat_thread_join(&t1, NULL));
    TEST_CHECK(plat_thread_join(&t2, NULL));
    TEST_CHECK(w1.tls_ptr != 0 && w2.tls_ptr != 0 && w1.tls_ptr != w2.tls_ptr);
    TEST_CHECK((w1.tls_ptr % 0x20u) == 0 && (w2.tls_ptr % 0x20u) == 0);
    TEST_CHECK(w1.seen_init0 == 0x1122334455667788ULL && w1.seen_init1 == 0xAABBCCDDEEFF0011ULL);
    TEST_CHECK(w2.seen_init0 == 0x1122334455667788ULL && w2.seen_init1 == 0xAABBCCDDEEFF0011ULL);
    TEST_CHECK(w1.seen_tbss == 0 && w2.seen_tbss == 0);
    TEST_CHECK(w1.seen_after_sleep == w1.marker && w2.seen_after_sleep == w2.marker);

    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);
    self_image_destroy(&app_img);
    self_image_destroy(&lib_img);
}

static void test_synthetic_negative_cases(void) {
    char hle_nid[12], prx_nid[12], weak_nid[12];
    nid_from_name("SynthHleFn", hle_nid);
    nid_from_name("PrxFn", prx_nid);
    nid_from_name("WeakMissing", weak_nid);

    uint8_t buf[0x6000];
    LinkerOptions opts;
    linker_options_default(&opts);
    opts.log_unresolved = false;

    /* Case 1: non-weak unresolved symbol must return LINKER_ERR_UNRESOLVED_SYMBOL */
    {
        size_t sz = build_synth_app_elf(buf, sizeof(buf), hle_nid, prx_nid, weak_nid,
                                        "MissingReq0", R_X86_64_64, 0x8098u, true);
        SelfImage img;
        TEST_CHECK(self_parse_memory(buf, sz, &img) == LOADER_OK);
        NidRegistry reg;
        TEST_CHECK(nid_registry_init(&reg, 64));
        TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libkernel",
                                                 "SynthHleFn", (void *)&synth_hle_fn, NID_SYM_HLE));
        TEST_CHECK(nid_registry_register_by_name(&reg, "mod_lib", "mod_lib",
                                                 "PrxFn", (void *)&synth_hle_fn, NID_SYM_PRX));
        ModuleManager mgr;
        TEST_CHECK(modmgr_init(&mgr, &reg));
        TEST_CHECK(modmgr_register_image(&mgr, "mod_app", &img, true));
        RelocStats stats;
        TEST_CHECK(linker_apply_relocations(&mgr, modmgr_find_mut(&mgr, "mod_app"),
                                            &img, &opts, &stats) == LINKER_ERR_UNRESOLVED_SYMBOL);
        TEST_CHECK(stats.unresolved_count == 1u);
        modmgr_destroy(&mgr);
        nid_registry_destroy(&reg);
        self_image_destroy(&img);
    }

    /* Case 2: OOB r_offset must return LINKER_ERR_OUT_OF_BOUNDS */
    {
        size_t sz = build_synth_app_elf(buf, sizeof(buf), hle_nid, prx_nid, weak_nid,
                                        "WeakExtra00", R_X86_64_64, 0xF0000u, false);
        SelfImage img;
        TEST_CHECK(self_parse_memory(buf, sz, &img) == LOADER_OK);
        NidRegistry reg;
        TEST_CHECK(nid_registry_init(&reg, 64));
        TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libkernel",
                                                 "SynthHleFn", (void *)&synth_hle_fn, NID_SYM_HLE));
        TEST_CHECK(nid_registry_register_by_name(&reg, "mod_lib", "mod_lib",
                                                 "PrxFn", (void *)&synth_hle_fn, NID_SYM_PRX));
        ModuleManager mgr;
        TEST_CHECK(modmgr_init(&mgr, &reg));
        TEST_CHECK(modmgr_register_image(&mgr, "mod_app", &img, true));
        RelocStats stats;
        TEST_CHECK(linker_apply_relocations(&mgr, modmgr_find_mut(&mgr, "mod_app"),
                                            &img, &opts, &stats) == LINKER_ERR_OUT_OF_BOUNDS);
        TEST_CHECK(stats.oob_count == 1u);
        modmgr_destroy(&mgr);
        nid_registry_destroy(&reg);
        self_image_destroy(&img);
    }

    /* Case 3: unsupported reloc type must return LINKER_ERR_UNSUPPORTED_RELOC */
    {
        size_t sz = build_synth_app_elf(buf, sizeof(buf), hle_nid, prx_nid, weak_nid,
                                        "WeakExtra00", 99u, 0x8098u, false);
        SelfImage img;
        TEST_CHECK(self_parse_memory(buf, sz, &img) == LOADER_OK);
        NidRegistry reg;
        TEST_CHECK(nid_registry_init(&reg, 64));
        TEST_CHECK(nid_registry_register_by_name(&reg, "libkernel", "libkernel",
                                                 "SynthHleFn", (void *)&synth_hle_fn, NID_SYM_HLE));
        TEST_CHECK(nid_registry_register_by_name(&reg, "mod_lib", "mod_lib",
                                                 "PrxFn", (void *)&synth_hle_fn, NID_SYM_PRX));
        ModuleManager mgr;
        TEST_CHECK(modmgr_init(&mgr, &reg));
        TEST_CHECK(modmgr_register_image(&mgr, "mod_app", &img, true));
        RelocStats stats;
        TEST_CHECK(linker_apply_relocations(&mgr, modmgr_find_mut(&mgr, "mod_app"),
                                            &img, &opts, &stats) == LINKER_ERR_UNSUPPORTED_RELOC);
        TEST_CHECK(stats.unsupported_count == 1u);
        modmgr_destroy(&mgr);
        nid_registry_destroy(&reg);
        self_image_destroy(&img);
    }
}

static void test_optional_live_mlb17_link(void) {
    const char *game_dir = getenv("MLB17_GAME_DIR");
    if (!game_dir || !*game_dir) {
        LOG_INFO_MSG(LOG_CAT_LOADER, "MLB17_GAME_DIR not set; skipping live 4-module link test");
        return;
    }

    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 2048));
    (void)hle_register_kernel_ext_symbols(&reg);
    (void)hle_register_libc_internal_symbols(&reg);
    (void)hle_register_json2_symbols(&reg);
    (void)hle_register_video_out_symbols(&reg);
    (void)hle_register_gnm_driver_symbols(&reg);
    (void)hle_register_sys_services_symbols(&reg);
    (void)hle_register_pad_input_symbols(&reg);
    (void)hle_register_imagedec_symbols(&reg);
    (void)hle_register_audio_symbols(&reg);
    (void)hle_register_ajm_symbols(&reg);
    (void)hle_register_net_offline_symbols(&reg);
    (void)hle_register_dialogs_aux_symbols(&reg);

    char p_libc[512], p_fios[512], p_ff[512], p_eboot[512];
    snprintf(p_libc, sizeof(p_libc), "%s/sce_module/libc.prx", game_dir);
    snprintf(p_fios, sizeof(p_fios), "%s/sce_module/libSceFios2.prx", game_dir);
    snprintf(p_ff, sizeof(p_ff), "%s/PS4/ffmpeg.prx", game_dir);
    snprintf(p_eboot, sizeof(p_eboot), "%s/eboot.bin", game_dir);

    LinkedModuleSpec specs[4] = {
        { "libc",        p_libc },
        { "libSceFios2", p_fios },
        { "ffmpeg",      p_ff },
        { "eboot",       p_eboot }
    };

    ModuleManager mgr;
    TEST_CHECK(modmgr_init(&mgr, &reg));

    LinkerOptions opts;
    linker_options_default(&opts);
    LinkPlanResult res;
    LinkerError err = linker_load_and_link_batch(&mgr, specs, 4, &opts, &res);
    TEST_CHECK(err == LINKER_OK);
    TEST_CHECK(res.modules_linked == 4u);
    TEST_CHECK(res.totals.unresolved_count == 0u);
    TEST_CHECK(res.totals.unsupported_count == 0u);
    TEST_CHECK(res.totals.oob_count == 0u);

    /* Exact verified relocation counts for MLB The Show 17 (CUSA06387 v01.13) */
    TEST_CHECK(res.per_module[0].relative_count == 527u);   /* libc */
    TEST_CHECK(res.per_module[0].abs64_count == 1064u);
    TEST_CHECK(res.per_module[0].jump_slot_count == 80u);
    TEST_CHECK(res.per_module[0].dtpmod64_count == 13u);

    TEST_CHECK(res.per_module[1].relative_count == 240u);   /* libSceFios2 */
    TEST_CHECK(res.per_module[1].abs64_count == 4u);
    TEST_CHECK(res.per_module[1].jump_slot_count == 78u);
    TEST_CHECK(res.per_module[1].dtpmod64_count == 3u);

    TEST_CHECK(res.per_module[2].relative_count == 11032u); /* ffmpeg */
    TEST_CHECK(res.per_module[2].abs64_count == 16u);
    TEST_CHECK(res.per_module[2].jump_slot_count == 123u);
    TEST_CHECK(res.per_module[2].dtpmod64_count == 0u);

    TEST_CHECK(res.per_module[3].relative_count == 45318u); /* eboot */
    TEST_CHECK(res.per_module[3].abs64_count == 172u);
    TEST_CHECK(res.per_module[3].jump_slot_count == 714u);
    TEST_CHECK(res.per_module[3].dtpmod64_count == 0u);

    const LoadedModule *mlibc = modmgr_find(&mgr, "libc");
    const LoadedModule *mfios = modmgr_find(&mgr, "libSceFios2");
    const LoadedModule *mff   = modmgr_find(&mgr, "ffmpeg");
    const LoadedModule *meboot = modmgr_find(&mgr, "eboot");
    TEST_CHECK(mlibc && mfios && mff && meboot);

    /* Verify PT_SCE_RELRO locked to read-only across all 4 modules */
    const LoadedModule *all_mods[4] = { mlibc, mfios, mff, meboot };
    for (size_t i = 0; i < 4; ++i) {
        TEST_CHECK(all_mods[i]->relocations_applied && all_mods[i]->relro_protected);
        for (size_t s = 0; s < all_mods[i]->segment_count; ++s) {
            if (all_mods[i]->segments[s].type == PT_SCE_RELRO) {
                PlatVmRegionInfo vinfo;
                void *addr = (void *)(uintptr_t)(all_mods[i]->base_addr + all_mods[i]->segments[s].vaddr);
                TEST_CHECK(plat_vm_query(addr, &vinfo));
                TEST_CHECK(vinfo.committed && vinfo.prot == PLAT_PROT_READ);
            }
        }
    }

    /* Verify eboot PROC_PARAM magic & relocated pointer */
    TEST_CHECK(meboot->proc_param_addr == meboot->base_addr + 0x1948000u);
    const uint64_t *pp = (const uint64_t *)(uintptr_t)meboot->proc_param_addr;
    TEST_CHECK(pp[1] == 0x24942524fULL);
    TEST_CHECK(pp[7] == meboot->base_addr + 0x18cc000u);

    /* Verify libc DT_INIT==base+0 and relocated DT_PREINIT_ARRAY[0]==base+0x5e0 */
    TEST_CHECK(mlibc->has_init && mlibc->init_addr == mlibc->base_addr + 0x0u);
    TEST_CHECK(mlibc->preinit_array_count == 1u);
    TEST_CHECK(*(const uint64_t *)(uintptr_t)mlibc->preinit_array_addr == mlibc->base_addr + 0x5e0u);

    /* Verify libSceFios2 DTPMOD64 slots & preserved static ti_offset values (8, 0, 56) */
    const uint8_t *fb = (const uint8_t *)(uintptr_t)mfios->base_addr;
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c408u) == mfios->tls_module_id);
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c410u) == 8u);
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c418u) == mfios->tls_module_id);
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c420u) == 0u);
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c428u) == mfios->tls_module_id);
    TEST_CHECK(*(const uint64_t *)(fb + 0x5c430u) == 56u);

    /* Verify TLS allocation & alignment for eboot, libc, and libSceFios2 */
    const LoadedModule *tls_mods[3] = { meboot, mlibc, mfios };
    for (size_t i = 0; i < 3; ++i) {
        TEST_CHECK(tls_mods[i]->tls_module_id != 0);
        void *tp = modmgr_tls_get_addr(&mgr, tls_mods[i]->tls_module_id, 0);
        TEST_CHECK(tp != NULL);
        TEST_CHECK(((uintptr_t)tp % tls_mods[i]->tls_align) == 0);
        if (tls_mods[i]->tls_filesz > 0 && tls_mods[i]->tls_init_data) {
            TEST_CHECK(memcmp(tp, tls_mods[i]->tls_init_data, (size_t)tls_mods[i]->tls_filesz) == 0);
        }
    }

    /* Verify manifest writer and clean up temp file */
    const char *tmp_manifest = "mlb17_test_link_manifest.tmp";
    TEST_CHECK(linker_write_manifest(&mgr, &res, tmp_manifest) == LINKER_OK);
    FILE *mfp = fopen(tmp_manifest, "rb");
    TEST_CHECK(mfp != NULL);
    fseek(mfp, 0, SEEK_END);
    TEST_CHECK(ftell(mfp) > 200);
    fclose(mfp);
    TEST_CHECK(remove(tmp_manifest) == 0);

    LOG_INFO_MSG(LOG_CAT_LOADER,
                 "Live 4-module MLB 17 link PASSED: total_relocs=%zu applied=%zu unres=%zu",
                 res.totals.total, res.totals.applied, res.totals.unresolved_count);

    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_synthetic_relocs_and_tls();
    test_synthetic_negative_cases();
    test_optional_live_mlb17_link();
    LOG_INFO_MSG(LOG_CAT_LOADER, "test_linker_reloc PASSED");
    return 0;
}
