#include "loader/self_elf.h"
#include "loader/nid.h"
#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

const char *loader_error_name(LoaderError err) {
    switch (err) {
    case LOADER_OK:                       return "LOADER_OK";
    case LOADER_ERR_INVALID_ARG:          return "INVALID_ARG";
    case LOADER_ERR_IO:                   return "IO_ERROR";
    case LOADER_ERR_BAD_MAGIC:            return "BAD_MAGIC";
    case LOADER_ERR_TRUNCATED:            return "TRUNCATED";
    case LOADER_ERR_ENCRYPTED_SEGMENT:    return "ENCRYPTED_SEGMENT";
    case LOADER_ERR_COMPRESSED_UNSUPPORTED: return "COMPRESSED_UNSUPPORTED";
    case LOADER_ERR_OUT_OF_MEMORY:        return "OUT_OF_MEMORY";
    case LOADER_ERR_UNSUPPORTED_ARCH:     return "UNSUPPORTED_ARCH";
    default:                              return "UNKNOWN_LOADER_ERROR";
    }
}

typedef struct SelfSegMeta {
    uint64_t offset;
    uint64_t filesz;
    uint64_t memsz;
    uint16_t seg_id;
    bool encrypted;
    bool deflated;
    bool has_blocks;
} SelfSegMeta;

static const char *lookup_id_name(const SelfIdName *list, size_t count, uint16_t id) {
    for (size_t i = 0; i < count; ++i) {
        if (list[i].id == id) return list[i].name;
    }
    return "unknown";
}

static bool append_id_name(SelfIdName **list, size_t *count, uint16_t id, const char *name) {
    SelfIdName *grown = (SelfIdName *)realloc(*list, (*count + 1) * sizeof(SelfIdName));
    if (!grown) return false;
    *list = grown;
    SelfIdName *dst = &grown[*count];
    dst->id = id;
    dst->name[0] = '\0';
    if (name) {
        strncpy(dst->name, name, sizeof(dst->name) - 1);
        dst->name[sizeof(dst->name) - 1] = '\0';
    }
    (*count)++;
    return true;
}

static const uint8_t *resolve_segment_bytes(bool is_self,
                                            const uint8_t *raw, size_t raw_size,
                                            const SelfSegMeta *metas, size_t meta_count,
                                            size_t ph_idx, uint64_t p_off, uint64_t p_filesz,
                                            LoaderError *out_err) {
    if (out_err) *out_err = LOADER_OK;
    if (p_filesz == 0) return NULL;
    if (!is_self) {
        if (p_off > raw_size || p_filesz > raw_size - p_off) {
            if (out_err) *out_err = LOADER_ERR_TRUNCATED;
            return NULL;
        }
        return raw + p_off;
    }
    for (size_t i = 0; i < meta_count; ++i) {
        if (metas[i].seg_id == ph_idx && metas[i].has_blocks) {
            if (metas[i].encrypted) {
                if (out_err) *out_err = LOADER_ERR_ENCRYPTED_SEGMENT;
                return NULL;
            }
            if (metas[i].deflated) {
                if (out_err) *out_err = LOADER_ERR_COMPRESSED_UNSUPPORTED;
                return NULL;
            }
            if (metas[i].offset > raw_size || metas[i].filesz > raw_size - metas[i].offset) {
                if (out_err) *out_err = LOADER_ERR_TRUNCATED;
                return NULL;
            }
            return raw + metas[i].offset;
        }
    }
    return NULL;
}

static void parse_dynamic_table(SelfImage *out,
                                const uint8_t *dyn, size_t dyn_sz,
                                const uint8_t *dld, size_t dld_sz) {
    uint64_t strtab_off = 0, strtab_sz = 0;
    uint64_t symtab_off = 0, symtab_sz = 0;
    uint64_t rela_off = 0, rela_sz = 0;
    uint64_t jmprel_off = 0, jmprel_sz = 0;

    for (size_t o = 0; o + 16 <= dyn_sz; o += 16) {
        uint64_t tag = rd64(dyn + o);
        uint64_t val = rd64(dyn + o + 8);
        if (tag == DT_NULL) break;
        switch (tag) {
        case DT_INIT:            out->has_init = true; out->init_vaddr = val; break;
        case DT_FINI:            out->has_fini = true; out->fini_vaddr = val; break;
        case DT_PREINIT_ARRAY:   out->preinit_array_vaddr = val; break;
        case DT_PREINIT_ARRAYSZ: out->preinit_array_size = val; break;
        case DT_INIT_ARRAY:      out->init_array_vaddr = val; break;
        case DT_INIT_ARRAYSZ:    out->init_array_size = val; break;
        case DT_FINI_ARRAY:      out->fini_array_vaddr = val; break;
        case DT_FINI_ARRAYSZ:    out->fini_array_size = val; break;
        case DT_SCE_PLTGOT:      out->pltgot_vaddr = val; break;
        case DT_SCE_RELA:        rela_off = val; break;
        case DT_SCE_RELASZ:      rela_sz = val; break;
        case DT_SCE_JMPREL:      jmprel_off = val; break;
        case DT_SCE_PLTRELSZ:    jmprel_sz = val; break;
        case DT_SCE_STRTAB:      strtab_off = val; break;
        case DT_SCE_STRSZ:       strtab_sz = val; break;
        case DT_SCE_SYMTAB:      symtab_off = val; break;
        case DT_SCE_SYMTABSZ:    symtab_sz = val; break;
        default: break;
        }
    }

    if (!dld || strtab_off >= dld_sz) return;
    if (strtab_sz == 0 || strtab_off + strtab_sz > dld_sz) {
        strtab_sz = dld_sz - strtab_off;
    }
    const char *strtab = (const char *)(dld + strtab_off);

    for (size_t o = 0; o + 16 <= dyn_sz; o += 16) {
        uint64_t tag = rd64(dyn + o);
        uint64_t val = rd64(dyn + o + 8);
        if (tag == DT_NULL) break;
        if (tag == DT_SCE_NEEDED_MODULE || tag == DT_SCE_IMPORT_LIB || tag == DT_SCE_EXPORT_LIB) {
            uint16_t id = (uint16_t)((val >> 48) & 0xFFFFu);
            uint32_t soff = (uint32_t)(val & 0xFFFFFFFFu);
            if (soff >= strtab_sz) continue;
            const char *name = strtab + soff;
            if (tag == DT_SCE_NEEDED_MODULE) {
                (void)append_id_name(&out->needed_modules, &out->needed_module_count, id, name);
            } else if (tag == DT_SCE_IMPORT_LIB) {
                (void)append_id_name(&out->import_libs, &out->import_lib_count, id, name);
            } else {
                (void)append_id_name(&out->export_libs, &out->export_lib_count, id, name);
            }
        }
    }

    if (symtab_off < dld_sz && symtab_sz > 0 && symtab_off + symtab_sz <= dld_sz) {
        size_t max_syms = (size_t)(symtab_sz / 24u);
        out->raw_symbols = (SelfRawSym *)calloc(max_syms, sizeof(SelfRawSym));
        out->symbols = (SelfSymbolRef *)calloc(max_syms, sizeof(SelfSymbolRef));
        if (out->raw_symbols) {
            out->raw_symbol_count = max_syms;
        }

        size_t sym_out = 0;
        for (size_t idx = 0; idx < max_syms; ++idx) {
            const uint8_t *s = dld + symtab_off + idx * 24u;
            uint32_t st_name = rd32(s + 0);
            uint8_t st_info = s[4];
            uint16_t st_shndx = rd16(s + 6);
            uint64_t st_value = rd64(s + 8);
            uint64_t st_size = rd64(s + 16);

            SelfRawSym *raw = out->raw_symbols ? &out->raw_symbols[idx] : NULL;
            if (raw) {
                raw->info = st_info;
                raw->shndx = st_shndx;
                raw->value = st_value;
                raw->size = st_size;
                raw->has_nid = false;
            }

            if (st_name == 0 || st_name >= strtab_sz) continue;

            const char *sname = strtab + st_name;
            char nid[16], ltok[16], mtok[16];
            if (!nid_split_symbol(sname, nid, ltok, mtok)) continue;

            uint16_t lid = 0, mid = 0;
            if (!nid_decode_b64_id(ltok, &lid) || !nid_decode_b64_id(mtok, &mid)) continue;

            const char *mod_name = (st_shndx == 0)
                ? lookup_id_name(out->needed_modules, out->needed_module_count, mid)
                : lookup_id_name(out->export_libs, out->export_lib_count, lid);
            const char *lib_name = (st_shndx == 0)
                ? lookup_id_name(out->import_libs, out->import_lib_count, lid)
                : lookup_id_name(out->export_libs, out->export_lib_count, lid);

            if (raw) {
                raw->has_nid = true;
                strncpy(raw->nid, nid, sizeof(raw->nid) - 1);
                strncpy(raw->module, mod_name, sizeof(raw->module) - 1);
                strncpy(raw->library, lib_name, sizeof(raw->library) - 1);
            }

            if (out->symbols) {
                SelfSymbolRef *dst = &out->symbols[sym_out++];
                strncpy(dst->nid, nid, sizeof(dst->nid) - 1);
                dst->info = st_info;
                dst->value = st_value;
                dst->is_import = (st_shndx == 0);
                strncpy(dst->module, mod_name, sizeof(dst->module) - 1);
                strncpy(dst->library, lib_name, sizeof(dst->library) - 1);
            }
        }
        out->symbol_count = sym_out;
    }

    if (rela_sz > 0 && rela_off < dld_sz && rela_sz <= dld_sz - rela_off) {
        size_t count = (size_t)(rela_sz / 24u);
        out->rela_entries = (SelfReloc *)calloc(count, sizeof(SelfReloc));
        if (out->rela_entries) {
            out->rela_count = count;
            for (size_t i = 0; i < count; ++i) {
                const uint8_t *r = dld + rela_off + i * 24u;
                uint64_t r_info = rd64(r + 8);
                out->rela_entries[i].offset    = rd64(r + 0);
                out->rela_entries[i].type      = (uint32_t)(r_info & 0xFFFFFFFFULL);
                out->rela_entries[i].sym_index = (uint32_t)(r_info >> 32);
                out->rela_entries[i].addend    = (int64_t)rd64(r + 16);
            }
        }
    }

    if (jmprel_sz > 0 && jmprel_off < dld_sz && jmprel_sz <= dld_sz - jmprel_off) {
        size_t count = (size_t)(jmprel_sz / 24u);
        out->jmprel_entries = (SelfReloc *)calloc(count, sizeof(SelfReloc));
        if (out->jmprel_entries) {
            out->jmprel_count = count;
            for (size_t i = 0; i < count; ++i) {
                const uint8_t *r = dld + jmprel_off + i * 24u;
                uint64_t r_info = rd64(r + 8);
                out->jmprel_entries[i].offset    = rd64(r + 0);
                out->jmprel_entries[i].type      = (uint32_t)(r_info & 0xFFFFFFFFULL);
                out->jmprel_entries[i].sym_index = (uint32_t)(r_info >> 32);
                out->jmprel_entries[i].addend    = (int64_t)rd64(r + 16);
            }
        }
    }
}

LoaderError self_parse_memory(const uint8_t *data, size_t size, SelfImage *out) {
    if (!data || !out || size < 64) return LOADER_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    size_t elf_off = 0;
    SelfSegMeta *metas = NULL;
    size_t meta_count = 0;

    uint32_t magic = rd32(data);
    if (magic == SELF_MAGIC_PS4) {
        out->is_self = true;
        if (size < 0x20) return LOADER_ERR_TRUNCATED;
        uint16_t num_entries = rd16(data + 0x18);
        size_t table_end = 0x20 + (size_t)num_entries * 32;
        if (table_end + 64 > size) return LOADER_ERR_TRUNCATED;

        if (num_entries > 0) {
            metas = (SelfSegMeta *)calloc(num_entries, sizeof(SelfSegMeta));
            if (!metas) return LOADER_ERR_OUT_OF_MEMORY;
            meta_count = num_entries;
            for (uint16_t i = 0; i < num_entries; ++i) {
                const uint8_t *e = data + 0x20 + (size_t)i * 32;
                uint64_t props = rd64(e + 0);
                metas[i].offset     = rd64(e + 8);
                metas[i].filesz     = rd64(e + 16);
                metas[i].memsz      = rd64(e + 24);
                metas[i].encrypted  = ((props >> 1) & 1u) != 0;
                metas[i].deflated   = ((props >> 3) & 1u) != 0;
                metas[i].has_blocks = ((props >> 11) & 1u) != 0;
                metas[i].seg_id     = (uint16_t)((props >> 20) & 0xFFFu);
                if (metas[i].encrypted) {
                    out->has_encrypted_segment = true;
                }
            }
        }
        elf_off = table_end;
    } else if (data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') {
        out->is_self = false;
        elf_off = 0;
    } else {
        return LOADER_ERR_BAD_MAGIC;
    }

    if (out->has_encrypted_segment) {
        free(metas);
        return LOADER_ERR_ENCRYPTED_SEGMENT;
    }

    const uint8_t *elf = data + elf_off;
    size_t elf_avail = size - elf_off;
    if (elf_avail < 64 || elf[0] != 0x7F || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        free(metas);
        return LOADER_ERR_BAD_MAGIC;
    }

    out->elf_type    = rd16(elf + 16);
    out->elf_machine = rd16(elf + 18);
    out->entry_point = rd64(elf + 24);
    uint64_t phoff   = rd64(elf + 32);
    uint16_t phentsz = rd16(elf + 54);
    uint16_t phnum   = rd16(elf + 56);

    if (out->elf_machine != 0x3Eu) { /* EM_X86_64 */
        free(metas);
        return LOADER_ERR_UNSUPPORTED_ARCH;
    }
    if (phentsz < 56 || phoff > elf_avail || (size_t)phnum * phentsz > elf_avail - phoff) {
        free(metas);
        return LOADER_ERR_TRUNCATED;
    }

    out->segments = (SelfSegment *)calloc(phnum, sizeof(SelfSegment));
    if (!out->segments) {
        free(metas);
        return LOADER_ERR_OUT_OF_MEMORY;
    }
    out->segment_count = phnum;

    int dyn_idx = -1;
    int dld_idx = -1;
    int proc_idx = -1;
    int mod_idx = -1;

    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t *ph = elf + phoff + (size_t)i * phentsz;
        SelfSegment *seg = &out->segments[i];
        seg->type   = rd32(ph + 0);
        seg->flags  = rd32(ph + 4);
        seg->offset = rd64(ph + 8);
        seg->vaddr  = rd64(ph + 16);
        seg->filesz = rd64(ph + 32);
        seg->memsz  = rd64(ph + 40);
        seg->align  = rd64(ph + 48);

        LoaderError serr = LOADER_OK;
        seg->data = resolve_segment_bytes(out->is_self, data, size,
                                          metas, meta_count, i,
                                          seg->offset, seg->filesz, &serr);
        if (serr != LOADER_OK && (seg->type == PT_LOAD || seg->type == PT_SCE_RELRO)) {
            free(metas);
            self_image_destroy(out);
            return serr;
        }

        if (seg->type == PT_DYNAMIC) dyn_idx = (int)i;
        else if (seg->type == PT_SCE_DYNLIBDATA) dld_idx = (int)i;
        else if (seg->type == PT_SCE_PROC_PARAM) {
            proc_idx = (int)i;
            out->proc_param_vaddr = seg->vaddr;
        } else if (seg->type == PT_SCE_MODULE_PARAM) {
            mod_idx = (int)i;
            out->module_param_vaddr = seg->vaddr;
        } else if (seg->type == PT_GNU_EH_FRAME) {
            out->eh_frame_hdr_vaddr = seg->vaddr;
            out->eh_frame_hdr_size = seg->memsz ? seg->memsz : seg->filesz;
        } else if (seg->type == PT_TLS) {
            out->tls_vaddr = seg->vaddr;
            out->tls_filesz = seg->filesz;
            out->tls_memsz = seg->memsz;
            out->tls_align = seg->align;
        }
    }

    /* Extract SDK version from PROC_PARAM or MODULE_PARAM */
    int param_idx = (proc_idx >= 0) ? proc_idx : mod_idx;
    if (param_idx >= 0) {
        out->has_proc_param = (proc_idx >= 0);
        out->has_module_param = (mod_idx >= 0);
        uint64_t pv = out->segments[param_idx].vaddr;
        for (size_t i = 0; i < out->segment_count; ++i) {
            const SelfSegment *ls = &out->segments[i];
            if ((ls->type == PT_LOAD || ls->type == PT_SCE_RELRO) && ls->data &&
                pv >= ls->vaddr && pv + 20 <= ls->vaddr + ls->filesz) {
                const uint8_t *pp = ls->data + (pv - ls->vaddr);
                out->sdk_version = rd32(pp + 16);
                break;
            }
        }
    }

    /* Parse dynamic table; PS4 ELFs often embed PT_DYNAMIC inside PT_SCE_DYNLIBDATA */
    const uint8_t *dld_ptr = (dld_idx >= 0) ? out->segments[dld_idx].data : NULL;
    size_t dld_sz = (dld_idx >= 0 && dld_ptr) ? (size_t)out->segments[dld_idx].filesz : 0;

    if (dyn_idx >= 0) {
        const SelfSegment *ds = &out->segments[dyn_idx];
        const uint8_t *dyn_ptr = ds->data;
        if (!dyn_ptr) {
            for (size_t j = 0; j < out->segment_count; ++j) {
                const SelfSegment *cand = &out->segments[j];
                if (!cand->data || j == (size_t)dyn_idx) continue;
                if (ds->offset >= cand->offset &&
                    ds->offset + ds->filesz <= cand->offset + cand->filesz) {
                    dyn_ptr = cand->data + (ds->offset - cand->offset);
                    break;
                }
            }
        }
        if (dyn_ptr && ds->filesz > 0) {
            parse_dynamic_table(out, dyn_ptr, (size_t)ds->filesz, dld_ptr, dld_sz);
        }
    }

    free(metas);
    return LOADER_OK;
}

LoaderError self_load_file(const char *path, SelfImage *out) {
    if (!path || !out) return LOADER_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    FILE *fp = fopen(path, "rb");
    if (!fp) return LOADER_ERR_IO;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return LOADER_ERR_IO;
    }
    long sz = ftell(fp);
    if (sz < 64) {
        fclose(fp);
        return LOADER_ERR_TRUNCATED;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return LOADER_ERR_OUT_OF_MEMORY;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free(buf);
        return LOADER_ERR_IO;
    }

    LoaderError err = self_parse_memory(buf, (size_t)sz, out);
    if (err != LOADER_OK) {
        free(buf);
        return err;
    }
    out->backing_buffer = buf;
    out->backing_size = (size_t)sz;
    return LOADER_OK;
}

void self_image_destroy(SelfImage *img) {
    if (!img) return;
    free(img->segments);
    free(img->needed_modules);
    free(img->import_libs);
    free(img->export_libs);
    free(img->symbols);
    free(img->raw_symbols);
    free(img->rela_entries);
    free(img->jmprel_entries);
    free(img->backing_buffer);
    memset(img, 0, sizeof(*img));
}
