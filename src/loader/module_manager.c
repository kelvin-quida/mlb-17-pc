#include "loader/module_manager.h"
#include "core/log.h"
#include "core/platform.h"

#include <stdlib.h>
#include <string.h>

static _Thread_local uint8_t *tl_tls_blocks[MLB17_MAX_TLS_SLOTS];

bool modmgr_init(ModuleManager *mgr, NidRegistry *registry) {
    if (!mgr || !registry) return false;
    memset(mgr, 0, sizeof(*mgr));
    mgr->registry = registry;
    return true;
}

void modmgr_destroy(ModuleManager *mgr) {
    if (!mgr) return;
    for (size_t i = 0; i < mgr->module_count; ++i) {
        LoadedModule *m = &mgr->modules[i];
        if (m->active && m->base_addr != 0 && m->mapped_size != 0) {
            (void)plat_vm_release((void *)(uintptr_t)m->base_addr, (size_t)m->mapped_size);
        }
    }
    memset(mgr, 0, sizeof(*mgr));
}

bool modmgr_register_image(ModuleManager *mgr,
                           const char *name,
                           const SelfImage *img,
                           bool map_memory) {
    if (!mgr || !name || !img) return false;
    if (mgr->module_count >= MLB17_MAX_MODULES) {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "Module table full (max=%u)", MLB17_MAX_MODULES);
        return false;
    }

    uint64_t max_end = 0;
    for (size_t i = 0; i < img->segment_count; ++i) {
        const SelfSegment *s = &img->segments[i];
        if (s->type == PT_LOAD) {
            uint64_t end = s->vaddr + s->memsz;
            if (end > max_end) max_end = end;
        }
    }
    uint64_t mapped_size = plat_align_up(max_end, MLB17_PS4_PAGE_SIZE);

    LoadedModule *mod = &mgr->modules[mgr->module_count];
    memset(mod, 0, sizeof(*mod));
    strncpy(mod->name, name, sizeof(mod->name) - 1);
    mod->sdk_version = img->sdk_version;
    mod->active = true;

    if (map_memory && mapped_size > 0) {
        void *base = plat_vm_reserve(NULL, (size_t)mapped_size);
        if (!base) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to reserve %llu bytes for %s",
                          (unsigned long long)mapped_size, name);
            return false;
        }
        mod->base_addr = (uint64_t)(uintptr_t)base;
        mod->mapped_size = mapped_size;
        mod->entry_addr = mod->base_addr + img->entry_point;

        for (size_t i = 0; i < img->segment_count; ++i) {
            const SelfSegment *s = &img->segments[i];
            if (s->type != PT_LOAD || s->memsz == 0) continue;
            uint64_t seg_start = plat_align_down(s->vaddr, MLB17_HOST_PAGE_SIZE);
            uint64_t seg_end = plat_align_up(s->vaddr + s->memsz, MLB17_HOST_PAGE_SIZE);
            void *seg_ptr = (uint8_t *)base + seg_start;
            if (!plat_vm_commit(seg_ptr, (size_t)(seg_end - seg_start),
                                PLAT_PROT_READ | PLAT_PROT_WRITE)) {
                (void)plat_vm_release(base, (size_t)mapped_size);
                return false;
            }
            if (s->data && s->filesz > 0) {
                memcpy((uint8_t *)base + s->vaddr, s->data, (size_t)s->filesz);
            }
            uint32_t final_prot = PLAT_PROT_NONE;
            if (s->flags & 4u) final_prot |= PLAT_PROT_READ;
            if (s->flags & 2u) final_prot |= PLAT_PROT_WRITE;
            if (s->flags & 1u) final_prot |= PLAT_PROT_EXEC;
            if (final_prot != (PLAT_PROT_READ | PLAT_PROT_WRITE)) {
                (void)plat_vm_protect(seg_ptr, (size_t)(seg_end - seg_start), final_prot);
            }
        }
    }

    if (img->tls_memsz > 0) {
        uint32_t slot = (uint32_t)(mgr->module_count + 1);
        if (slot < MLB17_MAX_TLS_SLOTS) {
            mod->tls_module_id = slot;
            mod->tls_memsz = img->tls_memsz;
            mod->tls_filesz = img->tls_filesz;
        }
    }

    /* Register PRX exported symbols if base address is available */
    if (mod->base_addr != 0) {
        for (size_t i = 0; i < img->symbol_count; ++i) {
            const SelfSymbolRef *sym = &img->symbols[i];
            if (!sym->is_import && sym->value != 0) {
                void *addr = (void *)(uintptr_t)(mod->base_addr + sym->value);
                (void)nid_registry_register(mgr->registry, name, sym->library,
                                            sym->nid, sym->nid, addr, NID_SYM_PRX);
            }
        }
    } else {
        /* Metadata-only registration mode (used by read-only inspection CLI) */
        static uint8_t s_dummy_export_marker = 0;
        for (size_t i = 0; i < img->symbol_count; ++i) {
            const SelfSymbolRef *sym = &img->symbols[i];
            if (!sym->is_import) {
                (void)nid_registry_register(mgr->registry, name, sym->library,
                                            sym->nid, sym->nid, &s_dummy_export_marker, NID_SYM_PRX);
            }
        }
    }

    mgr->module_count++;
    return true;
}

void modmgr_check_imports(ModuleManager *mgr,
                          const SelfImage *img,
                          size_t *out_total,
                          size_t *out_resolved,
                          size_t *out_unresolved,
                          bool log_missing) {
    size_t total = 0, resolved = 0, unresolved = 0;
    if (mgr && mgr->registry && img) {
        for (size_t i = 0; i < img->symbol_count; ++i) {
            const SelfSymbolRef *sym = &img->symbols[i];
            if (!sym->is_import) continue;
            total++;
            const char *rname = NULL;
            void *addr = nid_registry_resolve(mgr->registry, sym->module, sym->library, sym->nid, &rname);
            if (addr) {
                resolved++;
            } else {
                unresolved++;
                if (log_missing) {
                    LOG_DEBUG_MSG(LOG_CAT_LOADER, "Unresolved import: %s::%s %s",
                                  sym->module, sym->library, sym->nid);
                }
            }
        }
    }
    if (out_total) *out_total = total;
    if (out_resolved) *out_resolved = resolved;
    if (out_unresolved) *out_unresolved = unresolved;
}

const LoadedModule *modmgr_find(const ModuleManager *mgr, const char *name) {
    if (!mgr || !name) return NULL;
    for (size_t i = 0; i < mgr->module_count; ++i) {
        if (strcmp(mgr->modules[i].name, name) == 0) return &mgr->modules[i];
    }
    return NULL;
}

void *modmgr_tls_get_addr(const ModuleManager *mgr, uint64_t module_id, uint64_t offset) {
    if (!mgr || module_id == 0 || module_id >= MLB17_MAX_TLS_SLOTS) return NULL;
    const LoadedModule *mod = NULL;
    for (size_t i = 0; i < mgr->module_count; ++i) {
        if (mgr->modules[i].tls_module_id == module_id) {
            mod = &mgr->modules[i];
            break;
        }
    }
    if (!mod || offset >= mod->tls_memsz) return NULL;
    if (!tl_tls_blocks[module_id]) {
        tl_tls_blocks[module_id] = (uint8_t *)calloc(1, (size_t)mod->tls_memsz);
        if (!tl_tls_blocks[module_id]) return NULL;
        if (mod->tls_init_data && mod->tls_filesz > 0) {
            memcpy(tl_tls_blocks[module_id], mod->tls_init_data, (size_t)mod->tls_filesz);
        }
    }
    return tl_tls_blocks[module_id] + offset;
}
