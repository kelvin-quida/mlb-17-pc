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
#define MLB17_MAX_SEGMENTS   8u

typedef struct LoadedSegment {
    uint32_t type;
    uint32_t elf_flags;
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
} LoadedSegment;

typedef struct LoadedModule {
    char name[64];
    uint64_t base_addr;
    uint64_t mapped_size;
    uint64_t entry_addr;
    uint32_t sdk_version;

    LoadedSegment segments[MLB17_MAX_SEGMENTS];
    size_t segment_count;

    uint32_t tls_module_id;
    uint64_t tls_filesz;
    uint64_t tls_memsz;
    uint64_t tls_align;
    const uint8_t *tls_init_data;

    uint64_t proc_param_addr;
    uint64_t module_param_addr;
    uint64_t eh_frame_hdr_addr;
    uint64_t eh_frame_hdr_size;

    bool has_init;
    uint64_t init_addr;
    bool has_fini;
    uint64_t fini_addr;
    uint64_t preinit_array_addr;
    uint64_t preinit_array_count;
    uint64_t init_array_addr;
    uint64_t init_array_count;
    uint64_t fini_array_addr;
    uint64_t fini_array_count;
    uint64_t pltgot_addr;

    bool relocations_applied;
    bool relro_protected;
    bool active;
} LoadedModule;

typedef struct ModuleManager {
    LoadedModule modules[MLB17_MAX_MODULES];
    size_t module_count;
    NidRegistry *registry;
    bool demand_page_bss;
} ModuleManager;

bool modmgr_init(ModuleManager *mgr, NidRegistry *registry);
void modmgr_destroy(ModuleManager *mgr);
void modmgr_set_demand_page_bss(ModuleManager *mgr, bool enabled);
bool modmgr_handle_page_fault(const ModuleManager *mgr, uintptr_t fault_addr, bool is_write);
bool modmgr_ensure_committed(const ModuleManager *mgr, const void *addr, uint64_t size, bool is_write);

/* Maps PT_LOAD and PT_SCE_RELRO segments of a parsed image into virtual memory
 * as RW so relocations can be applied before calling modmgr_protect_module(). */
bool modmgr_register_image(ModuleManager *mgr,
                           const char *name,
                           const SelfImage *img,
                           bool map_memory);

/* Applies final page protections (RX/R/RW) to all mapped segments of `mod`. */
bool modmgr_protect_module(LoadedModule *mod, bool protect_relro);

/* Resolves all imported symbols of `img` against `mgr->registry`.
 * Never fabricates blind stubs; reports exact resolved/unresolved counts. */
void modmgr_check_imports(ModuleManager *mgr,
                          const SelfImage *img,
                          size_t *out_total,
                          size_t *out_resolved,
                          size_t *out_unresolved,
                          bool log_missing);

const LoadedModule *modmgr_find(const ModuleManager *mgr, const char *name);
LoadedModule *modmgr_find_mut(ModuleManager *mgr, const char *name);
void *modmgr_tls_get_addr(const ModuleManager *mgr, uint64_t module_id, uint64_t offset);
void modmgr_tls_reset_current_thread(void);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_MODULE_MANAGER_H */
