#include "loader/module_manager.h"
#include "core/log.h"
#include "core/platform.h"

#include <stdlib.h>
#include <string.h>

static _Thread_local uint8_t *tl_tls_raw[MLB17_MAX_TLS_SLOTS];
static _Thread_local uint8_t *tl_tls_blocks[MLB17_MAX_TLS_SLOTS];

void modmgr_tls_reset_current_thread(void) {
    for (size_t i = 0; i < MLB17_MAX_TLS_SLOTS; ++i) {
        free(tl_tls_raw[i]);
        tl_tls_raw[i] = NULL;
        tl_tls_blocks[i] = NULL;
    }
}

bool modmgr_init(ModuleManager *mgr, NidRegistry *registry) {
    if (!mgr || !registry) return false;
    memset(mgr, 0, sizeof(*mgr));
    mgr->registry = registry;
    mgr->demand_page_bss = false;
    return true;
}

void modmgr_set_demand_page_bss(ModuleManager *mgr, bool enabled) {
    if (!mgr) return;
    mgr->demand_page_bss = enabled;
}

static _Thread_local uintptr_t tl_bss_race_page = 0;
static _Thread_local uint32_t tl_bss_race_streak = 0;

bool modmgr_handle_page_fault(const ModuleManager *mgr, uintptr_t fault_addr, bool is_write) {
    if (!mgr || !mgr->demand_page_bss) return false;

    for (size_t i = 0; i < mgr->module_count; ++i) {
        const LoadedModule *m = &mgr->modules[i];
        if (!m->active || m->base_addr == 0) continue;
        if (fault_addr < m->base_addr || fault_addr >= m->base_addr + m->mapped_size) continue;

        uint64_t rel = (uint64_t)(fault_addr - m->base_addr);
        for (size_t s = 0; s < m->segment_count; ++s) {
            const LoadedSegment *seg = &m->segments[s];
            if (seg->type != PT_LOAD || (seg->elf_flags & 2u) == 0 || seg->memsz == 0) continue;
            uint64_t seg_start = plat_align_down(seg->vaddr, MLB17_HOST_PAGE_SIZE);
            uint64_t seg_end = plat_align_up(seg->vaddr + seg->memsz, MLB17_HOST_PAGE_SIZE);
            if (rel >= seg_start && rel < seg_end) {
                PlatVmRegionInfo vi;
                if (!plat_vm_query((const void *)fault_addr, &vi)) return false;
                if (vi.committed) {
                    bool perm_ok = is_write ? ((vi.prot & PLAT_PROT_WRITE) != 0)
                                            : ((vi.prot & PLAT_PROT_READ) != 0);
                    if (!perm_ok) return false;
                    uintptr_t page = fault_addr & ~(uintptr_t)(MLB17_HOST_PAGE_SIZE - 1u);
                    if (page == tl_bss_race_page) {
                        if (++tl_bss_race_streak > 8u) return false;
                    } else {
                        tl_bss_race_page = page;
                        tl_bss_race_streak = 1u;
                    }
                    return true;
                }
                if (!vi.reserved) return false;

                uint64_t chunk_start = plat_align_down(rel, MLB17_PS4_PAGE_SIZE);
                if (chunk_start < seg_start) chunk_start = seg_start;
                uint64_t chunk_end = chunk_start + MLB17_PS4_PAGE_SIZE;
                if (chunk_end > seg_end) chunk_end = seg_end;
                if (plat_vm_commit((void *)(uintptr_t)(m->base_addr + chunk_start),
                                   (size_t)(chunk_end - chunk_start),
                                   PLAT_PROT_READ | PLAT_PROT_WRITE)) {
                    tl_bss_race_page = 0;
                    tl_bss_race_streak = 0;
                    return true;
                }
                return false;
            }
        }
    }
    return false;
}

bool modmgr_ensure_committed(const ModuleManager *mgr, const void *addr, uint64_t size, bool is_write) {
    (void)is_write;
    if (!mgr || !mgr->demand_page_bss || !addr || size == 0) return true;
    uint64_t start = (uint64_t)(uintptr_t)addr;
    uint64_t end = start + size;
    if (end < start) return false;

    for (size_t i = 0; i < mgr->module_count; ++i) {
        const LoadedModule *m = &mgr->modules[i];
        if (!m->active || m->base_addr == 0) continue;
        uint64_t mod_end = m->base_addr + m->mapped_size;
        if (end <= m->base_addr || start >= mod_end) continue;

        for (size_t s = 0; s < m->segment_count; ++s) {
            const LoadedSegment *seg = &m->segments[s];
            if (seg->type != PT_LOAD || (seg->elf_flags & 2u) == 0 || seg->memsz <= seg->filesz) continue;
            uint64_t bss_start = m->base_addr + plat_align_down(seg->vaddr + seg->filesz, MLB17_HOST_PAGE_SIZE);
            uint64_t bss_end = m->base_addr + plat_align_up(seg->vaddr + seg->memsz, MLB17_HOST_PAGE_SIZE);
            if (end <= bss_start || start >= bss_end) continue;

            uint64_t cstart = plat_align_down((start > bss_start) ? start : bss_start, MLB17_HOST_PAGE_SIZE);
            uint64_t cend = plat_align_up((end < bss_end) ? end : bss_end, MLB17_HOST_PAGE_SIZE);
            if (cstart < bss_start) cstart = bss_start;
            if (cend > bss_end) cend = bss_end;

            uint64_t cur = cstart;
            while (cur < cend) {
                PlatVmRegionInfo vi;
                if (!plat_vm_query((const void *)(uintptr_t)cur, &vi) || vi.size == 0) return false;
                uint64_t reg_end = vi.base + vi.size;
                if (reg_end > cend) reg_end = cend;
                if (reg_end <= cur) return false;
                if (!vi.committed && vi.reserved) {
                    if (!plat_vm_commit((void *)(uintptr_t)cur, (size_t)(reg_end - cur),
                                        PLAT_PROT_READ | PLAT_PROT_WRITE)) {
                        return false;
                    }
                }
                cur = reg_end;
            }
        }
    }
    return true;
}

void modmgr_destroy(ModuleManager *mgr) {
    if (!mgr) return;
    modmgr_tls_reset_current_thread();
    for (size_t i = 0; i < mgr->module_count; ++i) {
        LoadedModule *m = &mgr->modules[i];
        if (m->active && m->base_addr != 0 && m->mapped_size != 0) {
            (void)plat_vm_release((void *)(uintptr_t)m->base_addr, (size_t)m->mapped_size);
        }
    }
    memset(mgr, 0, sizeof(*mgr));
}

static bool is_loadable_segment(uint32_t type) {
    return type == PT_LOAD || type == PT_SCE_RELRO;
}

bool modmgr_protect_module(LoadedModule *mod, bool protect_relro) {
    if (!mod || !mod->active || mod->base_addr == 0) return false;
    uint8_t *base = (uint8_t *)(uintptr_t)mod->base_addr;
    bool ok = true;
    for (size_t i = 0; i < mod->segment_count; ++i) {
        const LoadedSegment *s = &mod->segments[i];
        if (s->memsz == 0) continue;
        uint64_t seg_start = plat_align_down(s->vaddr, MLB17_HOST_PAGE_SIZE);
        uint64_t seg_end = plat_align_up(s->vaddr + s->memsz, MLB17_HOST_PAGE_SIZE);
        if (s->type == PT_LOAD && (s->elf_flags & 2u) != 0 && (s->elf_flags & 1u) == 0) {
            /* Writable data/BSS segment stays RW; uncommitted BSS tail keeps MEM_RESERVE. */
            continue;
        }
        uint32_t final_prot = PLAT_PROT_NONE;
        if (s->type == PT_SCE_RELRO) {
            final_prot = protect_relro ? PLAT_PROT_READ : (PLAT_PROT_READ | PLAT_PROT_WRITE);
        } else {
            if (s->elf_flags & 4u) final_prot |= PLAT_PROT_READ;
            if (s->elf_flags & 2u) final_prot |= PLAT_PROT_WRITE;
            if (s->elf_flags & 1u) final_prot |= PLAT_PROT_EXEC;
        }
        if (final_prot != (PLAT_PROT_READ | PLAT_PROT_WRITE)) {
            if (!plat_vm_protect(base + seg_start, (size_t)(seg_end - seg_start), final_prot)) {
                LOG_ERROR_MSG(LOG_CAT_LOADER,
                              "plat_vm_protect failed for %s seg[%zu] type=0x%x vaddr=0x%llx",
                              mod->name, i, s->type, (unsigned long long)s->vaddr);
                ok = false;
            }
        }
    }
    if (ok && protect_relro) {
        mod->relro_protected = true;
    }
    return ok;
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
        if (is_loadable_segment(s->type)) {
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
        /* Reserve module images below 1 TiB (40-bit GPU VA limit) so embedded
         * shaders, rodata, and static buffers remain GPU-addressable on PS4/GCN. */
        void *base = NULL;
        const uint64_t mod_va_limit = 0x0000001000000000ULL; /* 64 GiB (below Vmem arena) */
        for (uint64_t hint = 0x0000000200000000ULL;
             hint + mapped_size <= mod_va_limit;
             hint += 0x0000000010000000ULL) {
            base = plat_vm_reserve((void *)(uintptr_t)hint, (size_t)mapped_size);
            if (base) break;
        }
        if (!base) {
            base = plat_vm_reserve(NULL, (size_t)mapped_size);
        }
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
            if (!is_loadable_segment(s->type) || s->memsz == 0) continue;
            uint64_t seg_start = plat_align_down(s->vaddr, MLB17_HOST_PAGE_SIZE);
            uint64_t seg_end = plat_align_up(s->vaddr + s->memsz, MLB17_HOST_PAGE_SIZE);
            uint64_t commit_end = seg_end;
            if (mgr->demand_page_bss && s->type == PT_LOAD && (s->flags & 2u) != 0 &&
                s->memsz > s->filesz) {
                uint64_t file_end = plat_align_up(s->vaddr + s->filesz, MLB17_PS4_PAGE_SIZE);
                if (file_end < commit_end) commit_end = file_end;
            }
            void *seg_ptr = (uint8_t *)base + seg_start;
            if (!plat_vm_commit(seg_ptr, (size_t)(commit_end - seg_start),
                                PLAT_PROT_READ | PLAT_PROT_WRITE)) {
                (void)plat_vm_release(base, (size_t)mapped_size);
                memset(mod, 0, sizeof(*mod));
                return false;
            }
            if (s->data && s->filesz > 0) {
                memcpy((uint8_t *)base + s->vaddr, s->data, (size_t)s->filesz);
            }
            if (mod->segment_count < MLB17_MAX_SEGMENTS) {
                LoadedSegment *ls = &mod->segments[mod->segment_count++];
                ls->type = s->type;
                ls->elf_flags = s->flags;
                ls->vaddr = s->vaddr;
                ls->memsz = s->memsz;
                ls->filesz = s->filesz;
            }
        }

        if (img->has_proc_param) mod->proc_param_addr = mod->base_addr + img->proc_param_vaddr;
        if (img->has_module_param) mod->module_param_addr = mod->base_addr + img->module_param_vaddr;
        if (img->eh_frame_hdr_size > 0) {
            mod->eh_frame_hdr_addr = mod->base_addr + img->eh_frame_hdr_vaddr;
            mod->eh_frame_hdr_size = img->eh_frame_hdr_size;
        }
        mod->has_init = img->has_init;
        if (img->has_init) mod->init_addr = mod->base_addr + img->init_vaddr;
        mod->has_fini = img->has_fini;
        if (img->has_fini) mod->fini_addr = mod->base_addr + img->fini_vaddr;
        if (img->preinit_array_size > 0) {
            mod->preinit_array_addr = mod->base_addr + img->preinit_array_vaddr;
            mod->preinit_array_count = img->preinit_array_size / sizeof(uint64_t);
        }
        if (img->init_array_size > 0) {
            mod->init_array_addr = mod->base_addr + img->init_array_vaddr;
            mod->init_array_count = img->init_array_size / sizeof(uint64_t);
        }
        if (img->fini_array_size > 0) {
            mod->fini_array_addr = mod->base_addr + img->fini_array_vaddr;
            mod->fini_array_count = img->fini_array_size / sizeof(uint64_t);
        }
        if (img->pltgot_vaddr != 0) {
            mod->pltgot_addr = mod->base_addr + img->pltgot_vaddr;
        }
    }

    if (img->tls_memsz > 0) {
        uint32_t slot = (uint32_t)(mgr->module_count + 1);
        if (slot < MLB17_MAX_TLS_SLOTS) {
            mod->tls_module_id = slot;
            mod->tls_memsz = img->tls_memsz;
            mod->tls_filesz = img->tls_filesz;
            mod->tls_align = (img->tls_align > 0u) ? img->tls_align : 1u;
            if (map_memory && mod->base_addr != 0 && img->tls_filesz > 0) {
                mod->tls_init_data = (const uint8_t *)(uintptr_t)(mod->base_addr + img->tls_vaddr);
            }
        }
    }

    /* Register PRX exported symbols if base address is available */
    if (mod->base_addr != 0) {
        for (size_t i = 0; i < img->symbol_count; ++i) {
            const SelfSymbolRef *sym = &img->symbols[i];
            if (!sym->is_import) {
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

LoadedModule *modmgr_find_mut(ModuleManager *mgr, const char *name) {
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
        uint64_t align = (mod->tls_align >= 16u) ? mod->tls_align : 16u;
        uint8_t *raw = (uint8_t *)calloc(1, (size_t)(mod->tls_memsz + align));
        if (!raw) return NULL;
        uint8_t *aligned = (uint8_t *)(uintptr_t)plat_align_up((uintptr_t)raw, align);
        if (mod->tls_init_data && mod->tls_filesz > 0) {
            size_t copy_sz = (mod->tls_filesz <= mod->tls_memsz)
                ? (size_t)mod->tls_filesz
                : (size_t)mod->tls_memsz;
            memcpy(aligned, mod->tls_init_data, copy_sz);
        }
        tl_tls_raw[module_id] = raw;
        tl_tls_blocks[module_id] = aligned;
    }
    return tl_tls_blocks[module_id] + offset;
}
