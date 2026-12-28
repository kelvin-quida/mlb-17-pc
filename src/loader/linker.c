#include "loader/linker.h"
#include "core/diag.h"
#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *linker_error_name(LinkerError err) {
    switch (err) {
    case LINKER_OK:                    return "LINKER_OK";
    case LINKER_ERR_INVALID_ARG:       return "INVALID_ARG";
    case LINKER_ERR_LOAD_FAILED:       return "LOAD_FAILED";
    case LINKER_ERR_MAP_FAILED:        return "MAP_FAILED";
    case LINKER_ERR_UNRESOLVED_SYMBOL: return "UNRESOLVED_SYMBOL";
    case LINKER_ERR_UNSUPPORTED_RELOC: return "UNSUPPORTED_RELOC";
    case LINKER_ERR_OUT_OF_BOUNDS:     return "OUT_OF_BOUNDS";
    case LINKER_ERR_PROTECT_FAILED:    return "PROTECT_FAILED";
    case LINKER_ERR_IO:                return "IO_ERROR";
    case LINKER_ERR_OUT_OF_MEMORY:     return "OUT_OF_MEMORY";
    default:                           return "UNKNOWN_LINKER_ERROR";
    }
}

void linker_options_default(LinkerOptions *opts) {
    if (!opts) return;
    opts->strict_unresolved = true;
    opts->protect_relro = true;
    opts->apply_protections = true;
    opts->log_unresolved = true;
    opts->unresolved_trap_fn = NULL;
}

static bool is_valid_reloc_offset(const LoadedModule *mod, uint64_t r_offset) {
    if (r_offset > UINT64_MAX - 8u) return false;
    uint64_t r_end = r_offset + 8u;
    for (size_t i = 0; i < mod->segment_count; ++i) {
        const LoadedSegment *s = &mod->segments[i];
        if (s->type != PT_LOAD && s->type != PT_SCE_RELRO) continue;
        if (s->memsz == 0 || s->vaddr > UINT64_MAX - s->memsz) continue;
        if (r_offset >= s->vaddr && r_end <= s->vaddr + s->memsz) {
            return true;
        }
    }
    return false;
}

static void add_stats(RelocStats *dst, const RelocStats *src) {
    dst->total             += src->total;
    dst->applied           += src->applied;
    dst->none_count        += src->none_count;
    dst->relative_count    += src->relative_count;
    dst->abs64_count       += src->abs64_count;
    dst->glob_dat_count    += src->glob_dat_count;
    dst->jump_slot_count   += src->jump_slot_count;
    dst->dtpmod64_count    += src->dtpmod64_count;
    dst->dtpoff64_count    += src->dtpoff64_count;
    dst->tpoff64_count     += src->tpoff64_count;
    dst->weak_zero_count   += src->weak_zero_count;
    dst->unresolved_count  += src->unresolved_count;
    dst->unsupported_count += src->unsupported_count;
    dst->oob_count         += src->oob_count;
}

static uint64_t find_tls_mod_id_for_addr(const ModuleManager *mgr, uint64_t addr) {
    for (size_t i = 0; i < mgr->module_count; ++i) {
        const LoadedModule *m = &mgr->modules[i];
        if (!m->active || m->base_addr == 0 || m->mapped_size == 0) continue;
        if (addr >= m->base_addr && addr < m->base_addr + m->mapped_size) {
            return m->tls_module_id;
        }
    }
    return 0;
}

static LinkerError apply_reloc_array(ModuleManager *mgr,
                                     LoadedModule *mod,
                                     const SelfImage *img,
                                     const SelfReloc *entries,
                                     size_t count,
                                     const LinkerOptions *opts,
                                     RelocStats *stats,
                                     LinkerError *first_err) {
    uint8_t *base = (uint8_t *)(uintptr_t)mod->base_addr;

    for (size_t i = 0; i < count; ++i) {
        const SelfReloc *r = &entries[i];
        stats->total++;

        if (r->type == R_X86_64_NONE) {
            stats->none_count++;
            continue;
        }

        if (!is_valid_reloc_offset(mod, r->offset)) {
            stats->oob_count++;
            LOG_ERROR_MSG(LOG_CAT_LOADER,
                          "Reloc OOB in %s: type=%u r_offset=0x%llx sym=%u",
                          mod->name, r->type, (unsigned long long)r->offset, r->sym_index);
            if (*first_err == LINKER_OK) *first_err = LINKER_ERR_OUT_OF_BOUNDS;
            continue;
        }

        uint64_t *slot = (uint64_t *)(base + r->offset);

        if (r->type == R_X86_64_RELATIVE) {
            *slot = (uint64_t)((int64_t)mod->base_addr + r->addend);
            stats->relative_count++;
            stats->applied++;
            continue;
        }

        const SelfRawSym *sym = NULL;
        if (r->sym_index < img->raw_symbol_count) {
            sym = &img->raw_symbols[r->sym_index];
        } else {
            stats->oob_count++;
            LOG_ERROR_MSG(LOG_CAT_LOADER,
                          "Reloc sym_index OOB in %s: sym=%u >= %zu (type=%u r_offset=0x%llx)",
                          mod->name, r->sym_index, img->raw_symbol_count,
                          r->type, (unsigned long long)r->offset);
            if (*first_err == LINKER_OK) *first_err = LINKER_ERR_OUT_OF_BOUNDS;
            continue;
        }

        uint8_t bind = (uint8_t)(sym->info >> 4);
        bool is_weak = (bind == 2u); /* STB_WEAK */
        bool is_defined = (sym->shndx != 0);

        if (r->type == R_X86_64_DTPMOD64) {
            uint64_t tls_mod_id = 0;
            if (is_defined || !sym->has_nid) {
                /* PS4 libc/Fios2 emit DTPMOD64 against sym_idx=1 (STT_SECTION, empty name, shndx=0)
                 * referring to the module's own TLS slot. */
                tls_mod_id = mod->tls_module_id;
            } else {
                const char *rname = NULL;
                void *resolved = nid_registry_resolve(mgr->registry, sym->module,
                                                      sym->library, sym->nid, &rname);
                if (resolved) {
                    tls_mod_id = find_tls_mod_id_for_addr(mgr, (uint64_t)(uintptr_t)resolved);
                    if (tls_mod_id == 0) tls_mod_id = mod->tls_module_id;
                } else if (is_weak) {
                    stats->weak_zero_count++;
                } else {
                    stats->unresolved_count++;
                    if (opts->log_unresolved) {
                        LOG_ERROR_MSG(LOG_CAT_LOADER,
                                      "Unresolved DTPMOD64 in %s: %s::%s %s r_offset=0x%llx",
                                      mod->name, sym->module, sym->library, sym->nid,
                                      (unsigned long long)r->offset);
                    }
                    if (opts->strict_unresolved && *first_err == LINKER_OK) {
                        *first_err = LINKER_ERR_UNRESOLVED_SYMBOL;
                    }
                    continue;
                }
            }

            if (tls_mod_id == 0 && !is_weak) {
                stats->unresolved_count++;
                LOG_ERROR_MSG(LOG_CAT_LOADER,
                              "DTPMOD64 in %s has no TLS module ID (r_offset=0x%llx)",
                              mod->name, (unsigned long long)r->offset);
                if (*first_err == LINKER_OK) *first_err = LINKER_ERR_UNRESOLVED_SYMBOL;
                continue;
            }

            /* Preserve adjacent qword at slot[1] (static ti_offset). */
            *slot = tls_mod_id;
            stats->dtpmod64_count++;
            stats->applied++;
            continue;
        }

        if (r->type == R_X86_64_DTPOFF64 || r->type == R_X86_64_TPOFF64) {
            if (!is_defined) {
                stats->unresolved_count++;
                if (opts->log_unresolved) {
                    LOG_ERROR_MSG(LOG_CAT_LOADER,
                                  "Unresolved TLS offset reloc type=%u in %s: %s::%s %s r_offset=0x%llx",
                                  r->type, mod->name, sym->module, sym->library, sym->nid,
                                  (unsigned long long)r->offset);
                }
                if (opts->strict_unresolved && *first_err == LINKER_OK) {
                    *first_err = LINKER_ERR_UNRESOLVED_SYMBOL;
                }
                continue;
            }
            int64_t val = (int64_t)sym->value + r->addend;
            *slot = (uint64_t)val;
            if (r->type == R_X86_64_DTPOFF64) stats->dtpoff64_count++;
            else stats->tpoff64_count++;
            stats->applied++;
            continue;
        }

        if (r->type == R_X86_64_64 ||
            r->type == R_X86_64_GLOB_DAT ||
            r->type == R_X86_64_JUMP_SLOT) {
            uint64_t sym_addr = 0;
            bool resolved_ok = false;

            if (is_defined) {
                sym_addr = mod->base_addr + sym->value;
                resolved_ok = true;
            } else if (sym->has_nid) {
                const char *rname = NULL;
                void *addr = nid_registry_resolve(mgr->registry, sym->module,
                                                  sym->library, sym->nid, &rname);
                if (addr) {
                    sym_addr = (uint64_t)(uintptr_t)addr;
                    resolved_ok = true;
                }
            }

            if (!resolved_ok) {
                diag_api_record_missing(mod->name,
                                        sym->has_nid ? sym->module : "<none>",
                                        sym->has_nid ? sym->library : "<none>",
                                        sym->has_nid ? sym->nid : "<non-nid>",
                                        r->offset,
                                        is_weak);
                if (is_weak) {
                    sym_addr = 0;
                    stats->weak_zero_count++;
                } else {
                    stats->unresolved_count++;
                    if (opts->log_unresolved) {
                        LOG_ERROR_MSG(LOG_CAT_LOADER,
                                      "Unresolved reloc in %s: %s::%s %s type=%u r_offset=0x%llx",
                                      mod->name,
                                      sym->has_nid ? sym->module : "<none>",
                                      sym->has_nid ? sym->library : "<none>",
                                      sym->has_nid ? sym->nid : "<non-nid>",
                                      r->type,
                                      (unsigned long long)r->offset);
                    }
                    if (!opts->strict_unresolved && opts->unresolved_trap_fn) {
                        sym_addr = (uint64_t)(uintptr_t)opts->unresolved_trap_fn;
                    } else {
                        if (opts->strict_unresolved && *first_err == LINKER_OK) {
                            *first_err = LINKER_ERR_UNRESOLVED_SYMBOL;
                        }
                        continue;
                    }
                }
            }

            if (r->type == R_X86_64_64) {
                *slot = (uint64_t)((int64_t)sym_addr + r->addend);
                stats->abs64_count++;
            } else if (r->type == R_X86_64_GLOB_DAT) {
                *slot = sym_addr;
                stats->glob_dat_count++;
            } else {
                *slot = sym_addr;
                stats->jump_slot_count++;
            }
            stats->applied++;
            continue;
        }

        stats->unsupported_count++;
        LOG_ERROR_MSG(LOG_CAT_LOADER,
                      "Unsupported reloc type=%u in %s r_offset=0x%llx sym=%u",
                      r->type, mod->name, (unsigned long long)r->offset, r->sym_index);
        if (*first_err == LINKER_OK) *first_err = LINKER_ERR_UNSUPPORTED_RELOC;
    }

    return *first_err;
}

LinkerError linker_apply_relocations(ModuleManager *mgr,
                                     LoadedModule *mod,
                                     const SelfImage *img,
                                     const LinkerOptions *opts,
                                     RelocStats *out_stats) {
    if (!mgr || !mgr->registry || !mod || !img || !mod->active || mod->base_addr == 0) {
        return LINKER_ERR_INVALID_ARG;
    }

    LinkerOptions effective_opts;
    if (opts) effective_opts = *opts;
    else linker_options_default(&effective_opts);

    RelocStats stats;
    memset(&stats, 0, sizeof(stats));
    LinkerError first_err = LINKER_OK;

    if (img->rela_entries && img->rela_count > 0) {
        (void)apply_reloc_array(mgr, mod, img, img->rela_entries, img->rela_count,
                                &effective_opts, &stats, &first_err);
    }
    if (img->jmprel_entries && img->jmprel_count > 0) {
        (void)apply_reloc_array(mgr, mod, img, img->jmprel_entries, img->jmprel_count,
                                &effective_opts, &stats, &first_err);
    }

    if (out_stats) *out_stats = stats;

    if (first_err != LINKER_OK) {
        return first_err;
    }

    mod->relocations_applied = true;

    if (effective_opts.apply_protections) {
        if (!modmgr_protect_module(mod, effective_opts.protect_relro)) {
            return LINKER_ERR_PROTECT_FAILED;
        }
    }

    return LINKER_OK;
}

LinkerError linker_load_and_link_batch(ModuleManager *mgr,
                                       const LinkedModuleSpec *specs,
                                       size_t spec_count,
                                       const LinkerOptions *opts,
                                       LinkPlanResult *out_result) {
    if (!mgr || !mgr->registry || !specs || spec_count == 0 || spec_count > MLB17_MAX_MODULES) {
        return LINKER_ERR_INVALID_ARG;
    }

    if (out_result) memset(out_result, 0, sizeof(*out_result));

    LinkerOptions effective_opts;
    if (opts) effective_opts = *opts;
    else linker_options_default(&effective_opts);

    SelfImage *images = (SelfImage *)calloc(spec_count, sizeof(SelfImage));
    LoadedModule **mods = (LoadedModule **)calloc(spec_count, sizeof(LoadedModule *));
    if (!images || !mods) {
        free(images);
        free(mods);
        return LINKER_ERR_OUT_OF_MEMORY;
    }

    LinkerError err = LINKER_OK;

    /* Pass 1: parse, map RW, and register all PRX exports with real mapped addresses. */
    for (size_t i = 0; i < spec_count; ++i) {
        if (!specs[i].name || !specs[i].path) {
            err = LINKER_ERR_INVALID_ARG;
            goto cleanup;
        }
        LoaderError lerr = self_load_file(specs[i].path, &images[i]);
        if (lerr != LOADER_OK) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to load %s (%s): %s",
                          specs[i].name, specs[i].path, loader_error_name(lerr));
            err = LINKER_ERR_LOAD_FAILED;
            goto cleanup;
        }
        if (!modmgr_register_image(mgr, specs[i].name, &images[i], true)) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to map %s", specs[i].name);
            err = LINKER_ERR_MAP_FAILED;
            goto cleanup;
        }
        mods[i] = modmgr_find_mut(mgr, specs[i].name);
        if (!mods[i]) {
            err = LINKER_ERR_MAP_FAILED;
            goto cleanup;
        }
    }

    /* Pass 2: apply relocations across all modules and lock segment protections. */
    for (size_t i = 0; i < spec_count; ++i) {
        RelocStats stats;
        memset(&stats, 0, sizeof(stats));
        LinkerError rerr = linker_apply_relocations(mgr, mods[i], &images[i],
                                                    &effective_opts, &stats);
        if (out_result) {
            out_result->per_module[i] = stats;
            add_stats(&out_result->totals, &stats);
        }
        if (rerr != LINKER_OK) {
            if (err == LINKER_OK) err = rerr;
        } else if (out_result) {
            out_result->modules_linked++;
        }
    }

cleanup:
    for (size_t i = 0; i < spec_count; ++i) {
        self_image_destroy(&images[i]);
    }
    free(images);
    free(mods);
    return err;
}

LinkerError linker_write_manifest(const ModuleManager *mgr,
                                  const LinkPlanResult *res,
                                  const char *output_path) {
    if (!mgr || !res || !output_path || !*output_path) {
        return LINKER_ERR_INVALID_ARG;
    }

    FILE *fp = fopen(output_path, "wb");
    if (!fp) return LINKER_ERR_IO;

    fprintf(fp, "# MLB17 Offline Link Manifest\n");
    fprintf(fp, "modules_linked=%zu\n", res->modules_linked);
    fprintf(fp, "totals.total=%zu totals.applied=%zu totals.relative=%zu totals.abs64=%zu "
                "totals.glob_dat=%zu totals.jump_slot=%zu totals.dtpmod64=%zu "
                "totals.dtpoff64=%zu totals.tpoff64=%zu totals.weak_zero=%zu "
                "totals.unresolved=%zu totals.unsupported=%zu totals.oob=%zu\n\n",
            res->totals.total, res->totals.applied, res->totals.relative_count,
            res->totals.abs64_count, res->totals.glob_dat_count, res->totals.jump_slot_count,
            res->totals.dtpmod64_count, res->totals.dtpoff64_count, res->totals.tpoff64_count,
            res->totals.weak_zero_count, res->totals.unresolved_count,
            res->totals.unsupported_count, res->totals.oob_count);

    for (size_t i = 0; i < mgr->module_count; ++i) {
        const LoadedModule *m = &mgr->modules[i];
        const RelocStats *s = (i < MLB17_MAX_MODULES) ? &res->per_module[i] : NULL;
        fprintf(fp, "[module:%s]\n", m->name);
        fprintf(fp, "  sdk=0x%08x base=0x%llx mapped_size=0x%llx entry=0x%llx\n",
                m->sdk_version,
                (unsigned long long)m->base_addr,
                (unsigned long long)m->mapped_size,
                (unsigned long long)m->entry_addr);
        fprintf(fp, "  relro_protected=%d relocations_applied=%d segments=%zu\n",
                m->relro_protected ? 1 : 0,
                m->relocations_applied ? 1 : 0,
                m->segment_count);
        for (size_t j = 0; j < m->segment_count; ++j) {
            const LoadedSegment *seg = &m->segments[j];
            fprintf(fp, "    seg[%zu]: type=0x%x flags=%u vaddr=0x%llx filesz=0x%llx memsz=0x%llx\n",
                    j, seg->type, seg->elf_flags,
                    (unsigned long long)seg->vaddr,
                    (unsigned long long)seg->filesz,
                    (unsigned long long)seg->memsz);
        }
        fprintf(fp, "  tls: id=%u filesz=0x%llx memsz=0x%llx align=0x%llx\n",
                m->tls_module_id,
                (unsigned long long)m->tls_filesz,
                (unsigned long long)m->tls_memsz,
                (unsigned long long)m->tls_align);
        fprintf(fp, "  init: has_init=%d addr=0x%llx has_fini=%d addr=0x%llx "
                    "preinit=%llu@0x%llx init_arr=%llu@0x%llx fini_arr=%llu@0x%llx\n",
                m->has_init ? 1 : 0, (unsigned long long)m->init_addr,
                m->has_fini ? 1 : 0, (unsigned long long)m->fini_addr,
                (unsigned long long)m->preinit_array_count,
                (unsigned long long)m->preinit_array_addr,
                (unsigned long long)m->init_array_count,
                (unsigned long long)m->init_array_addr,
                (unsigned long long)m->fini_array_count,
                (unsigned long long)m->fini_array_addr);
        fprintf(fp, "  params: proc_param=0x%llx mod_param=0x%llx eh_frame_hdr=0x%llx sz=0x%llx pltgot=0x%llx\n",
                (unsigned long long)m->proc_param_addr,
                (unsigned long long)m->module_param_addr,
                (unsigned long long)m->eh_frame_hdr_addr,
                (unsigned long long)m->eh_frame_hdr_size,
                (unsigned long long)m->pltgot_addr);
        if (s) {
            fprintf(fp, "  relocs: total=%zu applied=%zu rel=%zu abs64=%zu glob=%zu jmp=%zu "
                        "dtpmod=%zu dtpoff=%zu tpoff=%zu weak0=%zu unres=%zu unsup=%zu oob=%zu\n",
                    s->total, s->applied, s->relative_count, s->abs64_count,
                    s->glob_dat_count, s->jump_slot_count, s->dtpmod64_count,
                    s->dtpoff64_count, s->tpoff64_count, s->weak_zero_count,
                    s->unresolved_count, s->unsupported_count, s->oob_count);
        }
        fprintf(fp, "\n");
    }

    int close_rc = fclose(fp);
    return (close_rc == 0) ? LINKER_OK : LINKER_ERR_IO;
}
