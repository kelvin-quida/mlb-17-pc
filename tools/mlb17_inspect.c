#include "core/log.h"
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
#include "loader/param_sfo.h"
#include "loader/self_elf.h"

#include <stdio.h>
#include <string.h>

static void inspect_binary(ModuleManager *mgr, const char *path, const char *label) {
    SelfImage img;
    LoaderError err = self_load_file(path, &img);
    if (err != LOADER_OK) {
        printf("  %-34s : ERROR (%s)\n", label, loader_error_name(err));
        return;
    }

    size_t total = 0, resolved = 0, unresolved = 0;
    modmgr_check_imports(mgr, &img, &total, &resolved, &unresolved, false);

    printf("  %-34s : %s enc=%d sdk=0x%08x needed=%zu imports=%zu (resolved=%zu unresolved=%zu)\n",
           label,
           img.is_self ? "FSELF" : "ELF64",
           img.has_encrypted_segment ? 1 : 0,
           img.sdk_version,
           img.needed_module_count,
           total, resolved, unresolved);

    self_image_destroy(&img);
}

static size_t register_all_hle(NidRegistry *reg) {
    size_t hle_syms = 0;
    hle_syms += hle_register_kernel_ext_symbols(reg);
    hle_syms += hle_register_libc_internal_symbols(reg);
    hle_syms += hle_register_json2_symbols(reg);
    hle_syms += hle_register_video_out_symbols(reg);
    hle_syms += hle_register_gnm_driver_symbols(reg);
    hle_syms += hle_register_sys_services_symbols(reg);
    hle_syms += hle_register_pad_input_symbols(reg);
    hle_syms += hle_register_imagedec_symbols(reg);
    hle_syms += hle_register_audio_symbols(reg);
    hle_syms += hle_register_ajm_symbols(reg);
    hle_syms += hle_register_net_offline_symbols(reg);
    hle_syms += hle_register_dialogs_aux_symbols(reg);
    return hle_syms;
}

static int run_offline_link(const char *dir, const char *manifest_path) {
    NidRegistry reg;
    if (!nid_registry_init(&reg, 2048)) return 1;
    size_t hle_syms = register_all_hle(&reg);

    char p_libc[512], p_fios[512], p_ff[512], p_eboot[512];
    snprintf(p_libc, sizeof(p_libc), "%s/sce_module/libc.prx", dir);
    snprintf(p_fios, sizeof(p_fios), "%s/sce_module/libSceFios2.prx", dir);
    snprintf(p_ff, sizeof(p_ff), "%s/PS4/ffmpeg.prx", dir);
    snprintf(p_eboot, sizeof(p_eboot), "%s/eboot.bin", dir);

    LinkedModuleSpec specs[4] = {
        { "libc",        p_libc },
        { "libSceFios2", p_fios },
        { "ffmpeg",      p_ff },
        { "eboot",       p_eboot }
    };

    ModuleManager mgr;
    modmgr_init(&mgr, &reg);

    LinkerOptions opts;
    linker_options_default(&opts);
    LinkPlanResult res;
    LinkerError err = linker_load_and_link_batch(&mgr, specs, 4, &opts, &res);

    printf("\n=== OFFLINE 4-MODULE LINK ===\n");
    printf("Status     : %s (modules_linked=%zu/4, hle_syms=%zu, reg_total=%zu)\n",
           linker_error_name(err), res.modules_linked, hle_syms, nid_registry_count(&reg));
    for (size_t i = 0; i < mgr.module_count; ++i) {
        const LoadedModule *m = &mgr.modules[i];
        const RelocStats *s = &res.per_module[i];
        printf("  %-12s base=0x%016llx size=%7.2f MiB relro=%d tls_id=%u init=%d(0x%llx) "
               "rel=%zu abs64=%zu jmp=%zu dtpmod=%zu unres=%zu\n",
               m->name,
               (unsigned long long)m->base_addr,
               (double)m->mapped_size / 1048576.0,
               m->relro_protected ? 1 : 0,
               m->tls_module_id,
               m->has_init ? 1 : 0,
               (unsigned long long)m->init_addr,
               s->relative_count, s->abs64_count, s->jump_slot_count,
               s->dtpmod64_count, s->unresolved_count);
    }
    printf("Totals     : total=%zu applied=%zu rel=%zu abs64=%zu glob=%zu jmp=%zu "
           "dtpmod=%zu dtpoff=%zu tpoff=%zu weak0=%zu unres=%zu unsup=%zu oob=%zu\n",
           res.totals.total, res.totals.applied, res.totals.relative_count,
           res.totals.abs64_count, res.totals.glob_dat_count, res.totals.jump_slot_count,
           res.totals.dtpmod64_count, res.totals.dtpoff64_count, res.totals.tpoff64_count,
           res.totals.weak_zero_count, res.totals.unresolved_count,
           res.totals.unsupported_count, res.totals.oob_count);

    int rc = (err == LINKER_OK) ? 0 : 1;
    if (rc == 0 && manifest_path && *manifest_path) {
        LinkerError merr = linker_write_manifest(&mgr, &res, manifest_path);
        if (merr == LINKER_OK) {
            printf("Manifest   : wrote %s\n", manifest_path);
        } else {
            fprintf(stderr, "Failed to write manifest %s: %s\n",
                    manifest_path, linker_error_name(merr));
            rc = 1;
        }
    }

    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);
    return rc;
}

int main(int argc, char **argv) {
    log_init(LOG_WARN, false);
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ps4_game_dir> [--link] [--manifest <path>]\n",
                argc > 0 ? argv[0] : "mlb17-inspect");
        return 2;
    }
    const char *dir = argv[1];
    bool do_link = false;
    const char *manifest_path = NULL;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--link") == 0) {
            do_link = true;
        } else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            manifest_path = argv[++i];
            do_link = true;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", dir);
    ParamSfoInfo sfo;
    if (!param_sfo_load_file(path, &sfo)) {
        fprintf(stderr, "Failed to read %s\n", path);
        return 1;
    }

    printf("=== MLB17 COMPATIBILITY INSPECTOR ===\n");
    printf("Title      : %s\n", sfo.title);
    printf("Title ID   : %s\n", sfo.title_id);
    printf("Content ID : %s\n", sfo.content_id);
    printf("App/Ver    : %s / %s\n", sfo.app_ver, sfo.version);
    printf("System Ver : 0x%08x\n", sfo.system_ver);
    printf("Attributes : 0x%08x / 0x%08x\n", sfo.attribute, sfo.attribute2);
    printf("USB Dirs   : %s\n", sfo.usb_dir_list[0] ? sfo.usb_dir_list : "-");

    if (do_link) {
        return run_offline_link(dir, manifest_path);
    }

    NidRegistry reg;
    if (!nid_registry_init(&reg, 2048)) return 1;
    size_t hle_syms = register_all_hle(&reg);

    ModuleManager mgr;
    modmgr_init(&mgr, &reg);

    /* Register bundled PRX exports (metadata-only, read-only) */
    const char *bundled[][2] = {
        { "libc",        "sce_module/libc.prx" },
        { "libSceFios2", "sce_module/libSceFios2.prx" },
        { "ffmpeg",      "PS4/ffmpeg.prx" }
    };
    for (size_t i = 0; i < 3; ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, bundled[i][1]);
        SelfImage prx;
        if (self_load_file(path, &prx) == LOADER_OK) {
            (void)modmgr_register_image(&mgr, bundled[i][0], &prx, false);
            self_image_destroy(&prx);
        }
    }

    printf("\nRegistry   : %zu HLE core symbols + PRX exports (%zu total)\n\n",
           hle_syms, nid_registry_count(&reg));
    printf("Binaries:\n");

    const char *targets[] = {
        "eboot.bin",
        "PS4/ffmpeg.prx",
        "sce_module/libc.prx",
        "sce_module/libSceFios2.prx",
        "sce_module/libSceFace.prx",
        "sce_module/libSceHand.prx",
        "sce_module/libSceS3DConversion.prx",
        "sce_module/libSceSmart.prx"
    };
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, targets[i]);
        inspect_binary(&mgr, path, targets[i]);
    }

    modmgr_destroy(&mgr);
    nid_registry_destroy(&reg);
    return 0;
}
