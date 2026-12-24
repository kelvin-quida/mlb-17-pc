#ifndef MLB17_MODULE_MANAGER_H
#define MLB17_MODULE_MANAGER_H

#include "loader/nid.h"
#include "loader/self_elf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MLB17_MAX_MODULES    16u
#define MLB17_MAX_TLS_SLOTS  16u

typedef struct LoadedModule {
    char name[64];
    uint64_t base_addr;
    uint64_t mapped_size;
    uint64_t entry_addr;
    uint32_t sdk_version;
    uint32_t tls_module_id;
    uint64_t tls_filesz;
    uint64_t tls_memsz;
    const uint8_t *tls_init_data;
    bool active;
} LoadedModule;

typedef struct ModuleManager {
    LoadedModule modules[MLB17_MAX_MODULES];
    size_t module_count;
    NidRegistry *registry;
} ModuleManager;

bool modmgr_init(ModuleManager *mgr, NidRegistry *registry);
void modmgr_destroy(ModuleManager *mgr);

/* Maps PT_LOAD segments of a parsed image into virtual memory (without executing). */
bool modmgr_register_image(ModuleManager *mgr,
                           const char *name,
                           const SelfImage *img,
                           bool map_memory);

/* Resolves all imported symbols of `img` against `mgr->registry`.
 * Never fabricates blind stubs; reports exact resolved/unresolved counts. */
void modmgr_check_imports(ModuleManager *mgr,
                          const SelfImage *img,
                          size_t *out_total,
                          size_t *out_resolved,
                          size_t *out_unresolved,
                          bool log_missing);

const LoadedModule *modmgr_find(const ModuleManager *mgr, const char *name);
void *modmgr_tls_get_addr(const ModuleManager *mgr, uint64_t module_id, uint64_t offset);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_MODULE_MANAGER_H */
