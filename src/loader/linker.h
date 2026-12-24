#ifndef MLB17_LINKER_H
#define MLB17_LINKER_H

#include "loader/module_manager.h"
#include "loader/self_elf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LinkerError {
    LINKER_OK = 0,
    LINKER_ERR_INVALID_ARG = -1,
    LINKER_ERR_LOAD_FAILED = -2,
    LINKER_ERR_MAP_FAILED = -3,
    LINKER_ERR_UNRESOLVED_SYMBOL = -4,
    LINKER_ERR_UNSUPPORTED_RELOC = -5,
    LINKER_ERR_OUT_OF_BOUNDS = -6,
    LINKER_ERR_PROTECT_FAILED = -7,
    LINKER_ERR_IO = -8,
    LINKER_ERR_OUT_OF_MEMORY = -9
} LinkerError;

typedef struct RelocStats {
    size_t total;
    size_t applied;
    size_t none_count;
    size_t relative_count;
    size_t abs64_count;
    size_t glob_dat_count;
    size_t jump_slot_count;
    size_t dtpmod64_count;
    size_t dtpoff64_count;
    size_t tpoff64_count;
    size_t weak_zero_count;
    size_t unresolved_count;
    size_t unsupported_count;
    size_t oob_count;
} RelocStats;

typedef struct LinkerOptions {
    bool strict_unresolved;
    bool protect_relro;
    bool apply_protections;
    bool log_unresolved;
    void *unresolved_trap_fn;
} LinkerOptions;

typedef struct LinkedModuleSpec {
    const char *name;
    const char *path;
} LinkedModuleSpec;

typedef struct LinkPlanResult {
    size_t modules_linked;
    RelocStats per_module[MLB17_MAX_MODULES];
    RelocStats totals;
} LinkPlanResult;

const char *linker_error_name(LinkerError err);
void linker_options_default(LinkerOptions *opts);

LinkerError linker_apply_relocations(ModuleManager *mgr,
                                     LoadedModule *mod,
                                     const SelfImage *img,
                                     const LinkerOptions *opts,
                                     RelocStats *out_stats);

LinkerError linker_load_and_link_batch(ModuleManager *mgr,
                                       const LinkedModuleSpec *specs,
                                       size_t spec_count,
                                       const LinkerOptions *opts,
                                       LinkPlanResult *out_result);

LinkerError linker_write_manifest(const ModuleManager *mgr,
                                  const LinkPlanResult *res,
                                  const char *output_path);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_LINKER_H */
