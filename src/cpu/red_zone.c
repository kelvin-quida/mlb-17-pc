/* Windows System V ABI Red Zone protection.
 *
 * PS4 guest code (System V AMD64 ABI) keeps locals in the 128 bytes below RSP
 * inside leaf functions without adjusting RSP. On Windows x64, exception
 * frames (including AVX/XSAVE state) are written directly below RSP during
 * VEH dispatch, clobbering those locals when GPU page-tracker or demand-paging
 * faults occur.
 *
 * Before guest code runs (after FS->GS and SSE4a patches), each module's
 * .eh_frame_hdr is parsed to locate functions that reference memory below RSP
 * (or below their frame under RBP) and make no calls. Faultable memory accesses
 * inside those functions are redirected to nearby (+/- 2 GiB) thunks wrapped
 * with `lea rsp, [rsp - 128]` / `lea rsp, [rsp + 128]` so exception frames land
 * safely below the red zone. */
#include "cpu/red_zone.h"
#include "core/log.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <Zydis/Zydis.h>
#include <windows.h>

enum {
    RZ_REGION_ITEMS = 6,
    RZ_REGION_MAX   = 256,
    RZ_CHUNK_SIZE   = 1u << 20
};

static const uint64_t RZ_REL32_REACH = 0x7ff00000ULL;

typedef struct RzFunction {
    uint64_t start;
    uint64_t end;
    int has_lsda;
} RzFunction;

typedef struct RzItem {
    uint64_t at;
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    int access;
    int uses_rsp;
} RzItem;

typedef struct RzCodeBuf {
    uint8_t *ptr;
    size_t len;
} RzCodeBuf;

typedef struct RzPatchCtx {
    CpuRedZone *rz;
    const char *module_name;
    uint8_t *img;
    uint64_t img_size;
    uint64_t max_exec_end;
    const CpuRedZoneSegment *segs;
    size_t seg_count;
    ZydisDecoder decoder;
    int listing;
} RzPatchCtx;

static const char *rz_env_mode(void) {
    const char *mode = getenv("MLB17_RED_ZONE");
    if (mode && mode[0] != '\0') return mode;
    mode = getenv("BB_RED_ZONE");
    if (mode && mode[0] != '\0') return mode;
    return NULL;
}

static const CpuRedZoneSegment *rz_segment_of_mem(const RzPatchCtx *ctx, uint64_t offset) {
    for (size_t i = 0; i < ctx->seg_count; ++i) {
        const CpuRedZoneSegment *seg = &ctx->segs[i];
        if (offset >= seg->address && offset - seg->address < seg->mem_size) {
            return seg;
        }
    }
    return NULL;
}

static const CpuRedZoneSegment *rz_segment_of_file(const RzPatchCtx *ctx, uint64_t offset) {
    for (size_t i = 0; i < ctx->seg_count; ++i) {
        const CpuRedZoneSegment *seg = &ctx->segs[i];
        if (offset >= seg->address && offset - seg->address < seg->file_size) {
            return seg;
        }
    }
    return NULL;
}

static int rz_bit_get(const uint8_t *bits, uint64_t offset) {
    return (bits[offset >> 3] >> (offset & 7u)) & 1;
}

static void rz_bit_set(uint8_t *bits, uint64_t max_limit, uint64_t offset) {
    if (offset < max_limit) {
        bits[offset >> 3] |= (uint8_t)(1u << (offset & 7u));
    }
}

static uint64_t rz_read_uleb(const uint8_t **ptr, const uint8_t *end) {
    uint64_t val = 0;
    for (unsigned shift = 0; *ptr < end && shift < 64u; shift += 7u) {
        uint8_t b = *(*ptr)++;
        val |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) break;
    }
    return val;
}

static unsigned rz_encoded_size(unsigned encoding) {
    switch (encoding & 0x0fu) {
    case 0x00:
    case 0x04:
    case 0x0c:
        return 8u;
    case 0x02:
    case 0x0a:
        return 2u;
    case 0x03:
    case 0x0b:
        return 4u;
    default:
        return 0u;
    }
}

static uint64_t rz_read_val(const uint8_t *ptr, unsigned width) {
    uint64_t val = 0;
    memcpy(&val, ptr, width);
    return val;
}

typedef struct RzCie {
    unsigned fde_encoding;
    unsigned lsda_encoding;
    int augmented;
    int has_lsda;
} RzCie;

static int rz_parse_cie(const uint8_t *img, uint64_t data_limit,
                        const uint8_t *cie, RzCie *out) {
    const uint8_t *limit = img + data_limit;
    if (cie < img || cie + 8 > limit) return 0;
    uint32_t rec_len = 0, cie_id = 0;
    memcpy(&rec_len, cie, 4);
    memcpy(&cie_id, cie + 4, 4);
    if (rec_len == 0 || rec_len == 0xffffffffu || cie_id != 0 ||
        (uint64_t)(limit - cie) < (uint64_t)rec_len + 4u) {
        return 0;
    }
    const uint8_t *p = cie + 8;
    const uint8_t *end = cie + 4 + rec_len;
    unsigned version = *p++;
    const char *aug = (const char *)p;
    size_t aug_len = strnlen(aug, (size_t)(end - p));
    if (p + aug_len >= end || strchr(aug, 'e') != NULL) return 0;
    p += aug_len + 1;
    (void)rz_read_uleb(&p, end); /* code alignment factor */
    (void)rz_read_uleb(&p, end); /* data alignment factor */
    if (version == 1u) {
        if (p >= end) return 0;
        ++p;
    } else {
        (void)rz_read_uleb(&p, end); /* return address register */
    }
    out->fde_encoding = 0u;
    out->lsda_encoding = 0xffu;
    out->augmented = (aug[0] == 'z');
    out->has_lsda = 0;
    if (!out->augmented) return 1;
    (void)rz_read_uleb(&p, end); /* augmentation data length */
    for (const char *a = aug + 1; *a; ++a) {
        if (p >= end) return 0;
        if (*a == 'R') {
            out->fde_encoding = *p++;
        } else if (*a == 'L') {
            out->has_lsda = 1;
            out->lsda_encoding = *p++;
        } else if (*a == 'P') {
            unsigned wsz = rz_encoded_size(*p++);
            if (!wsz || (size_t)(end - p) < wsz) return 0;
            p += wsz;
        } else if (*a != 'S' && *a != 'B') {
            return 0;
        }
    }
    return 1;
}

static int rz_parse_fde(const RzPatchCtx *ctx, uint64_t fde_off,
                        uint64_t *out_range, int *out_lsda) {
    const CpuRedZoneSegment *seg = rz_segment_of_file(ctx, fde_off);
    if (!seg || (seg->elf_flags & 4u) == 0u) return 0;
    uint64_t seg_end = seg->address + seg->file_size;
    if (fde_off + 8u > seg_end) return 0;

    const uint8_t *fde = ctx->img + fde_off;
    uint32_t rec_len = 0, cie_back = 0;
    memcpy(&rec_len, fde, 4);
    memcpy(&cie_back, fde + 4, 4);
    if (rec_len == 0 || rec_len == 0xffffffffu || cie_back == 0 ||
        fde_off + 4u + (uint64_t)rec_len > seg_end) {
        return 0;
    }
    if ((uint64_t)cie_back > fde_off + 4u - seg->address) return 0;

    RzCie cie;
    const uint8_t *cie_ptr = fde + 4 - cie_back;
    if (!rz_parse_cie(ctx->img, seg_end, cie_ptr, &cie)) return 0;

    unsigned fde_sz = rz_encoded_size(cie.fde_encoding);
    const uint8_t *p = fde + 8 + fde_sz;
    const uint8_t *end = fde + 4 + rec_len;
    if (!fde_sz || (size_t)(end - p) < fde_sz) return 0;

    *out_range = rz_read_val(p, fde_sz);
    p += fde_sz;
    *out_lsda = 0;
    if (cie.augmented && cie.has_lsda && cie.lsda_encoding != 0xffu) {
        (void)rz_read_uleb(&p, end);
        unsigned lsda_sz = rz_encoded_size(cie.lsda_encoding);
        *out_lsda = (!lsda_sz || (size_t)(end - p) < lsda_sz ||
                     rz_read_val(p, lsda_sz) != 0);
    }
    return 1;
}

static bool rz_parse_eh_frame_hdr_at(const RzPatchCtx *ctx,
                                     uint64_t hdr_off,
                                     uint64_t hdr_limit,
                                     RzFunction **funcs,
                                     size_t *func_count,
                                     size_t *func_cap) {
    if (hdr_off + 12u > hdr_limit) return false;
    const uint8_t *h = ctx->img + hdr_off;
    if (h[0] != 1u || h[1] != 0x1bu || h[2] != 0x03u || h[3] != 0x3bu) {
        return false;
    }
    uint32_t entries = 0;
    memcpy(&entries, h + 8, 4);
    if (entries == 0 || hdr_off + 12u + (uint64_t)entries * 8u > hdr_limit) {
        return false;
    }

    size_t saved_n = *func_count;
    uint64_t prev_start = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        int32_t loc_rel = 0, fde_rel = 0;
        memcpy(&loc_rel, h + 12 + (uint64_t)i * 8u, 4);
        memcpy(&fde_rel, h + 16 + (uint64_t)i * 8u, 4);
        int64_t start_s = (int64_t)hdr_off + (int64_t)loc_rel;
        int64_t fde_s   = (int64_t)hdr_off + (int64_t)fde_rel;
        if (start_s < 0 || fde_s < 0) {
            *func_count = saved_n;
            return false;
        }
        uint64_t fn_start = (uint64_t)start_s;
        const CpuRedZoneSegment *code = rz_segment_of_file(ctx, fn_start);
        uint64_t fn_range = 0;
        int has_lsda = 0;
        if (!code || (code->elf_flags & 1u) == 0u || fn_start < prev_start ||
            !rz_parse_fde(ctx, (uint64_t)fde_s, &fn_range, &has_lsda)) {
            *func_count = saved_n;
            return false;
        }
        prev_start = fn_start;
        if (*func_count == *func_cap) {
            size_t ncap = *func_cap ? (*func_cap * 2u) : 4096u;
            RzFunction *grown = (RzFunction *)realloc(*funcs, ncap * sizeof(RzFunction));
            if (!grown) {
                *func_count = saved_n;
                return false;
            }
            *funcs = grown;
            *func_cap = ncap;
        }
        uint64_t code_limit = code->address + code->file_size;
        uint64_t fn_end = (fn_range < code_limit - fn_start) ? (fn_start + fn_range) : code_limit;
        (*funcs)[(*func_count)++] = (RzFunction){ fn_start, fn_end, has_lsda };
    }
    return true;
}

static RzFunction *rz_find_functions(const RzPatchCtx *ctx,
                                     uint64_t eh_off,
                                     uint64_t eh_size,
                                     size_t *out_count) {
    RzFunction *funcs = NULL;
    size_t n = 0, cap = 0;

    if (eh_off != 0 && eh_size >= 12u) {
        const CpuRedZoneSegment *seg = rz_segment_of_file(ctx, eh_off);
        if (seg && (seg->elf_flags & 4u) != 0u) {
            uint64_t seg_end = seg->address + seg->file_size;
            uint64_t hdr_limit = (eh_off + eh_size <= seg_end) ? (eh_off + eh_size) : seg_end;
            if (rz_parse_eh_frame_hdr_at(ctx, eh_off, hdr_limit, &funcs, &n, &cap)) {
                *out_count = n;
                return funcs;
            }
        }
        free(funcs);
        funcs = NULL;
        n = 0;
        cap = 0;
    }

    /* Fallback: scan readable non-writable committed segment data only. */
    for (size_t s = 0; s < ctx->seg_count; ++s) {
        const CpuRedZoneSegment *seg = &ctx->segs[s];
        if ((seg->elf_flags & 4u) == 0u || (seg->elf_flags & 2u) != 0u) continue;
        uint64_t seg_end = seg->address + seg->file_size;
        for (uint64_t at = (seg->address + 3u) & ~(uint64_t)3u; at + 12u <= seg_end; at += 4u) {
            if (rz_parse_eh_frame_hdr_at(ctx, at, seg_end, &funcs, &n, &cap)) {
                const uint8_t *h = ctx->img + at;
                uint32_t entries = 0;
                memcpy(&entries, h + 8, 4);
                at += 12u + (uint64_t)entries * 8u - 4u;
            }
        }
    }
    *out_count = n;
    return funcs;
}

static bool rz_in_reach(uint64_t base, uint64_t img_sz, uint64_t at, uint64_t len) {
    if (at >= base) {
        return (at + len >= at) && (at + len - base < RZ_REL32_REACH);
    }
    return at >= 0x10000ULL && (base + img_sz - at < RZ_REL32_REACH);
}

static uint8_t *rz_find_near(uint64_t base, uint64_t img_sz, size_t len, bool commit) {
    DWORD alloc_type = commit ? (MEM_RESERVE | MEM_COMMIT) : MEM_RESERVE;
    DWORD prot = commit ? PAGE_EXECUTE_READWRITE : PAGE_NOACCESS;
    uint64_t starts[2] = {
        (base + img_sz + (64ULL << 20) + 0xffffULL) & ~(uint64_t)0xffffULL,
        (base + img_sz + 0xffffULL) & ~(uint64_t)0xffffULL
    };
    for (int s = 0; s < 2; ++s) {
        for (uint64_t at = starts[s]; rz_in_reach(base, img_sz, at, len); at += (1ULL << 16)) {
            if (s == 1 && at >= starts[0]) break;
            void *p = VirtualAlloc((void *)(uintptr_t)at, len, alloc_type, prot);
            if (p) return (uint8_t *)p;
        }
    }
    if (base >= len + 0x10000ULL) {
        for (uint64_t at = (base - len) & ~(uint64_t)0xffffULL;
             rz_in_reach(base, img_sz, at, len);
             at -= (1ULL << 16)) {
            void *p = VirtualAlloc((void *)(uintptr_t)at, len, alloc_type, prot);
            if (p) return (uint8_t *)p;
            if (at < (1ULL << 16) + 0x10000ULL) break;
        }
    }
    return NULL;
}

static bool rz_record_extra_chunk(CpuRedZone *rz, uint8_t *ptr) {
    if (rz->extra_chunk_count == rz->extra_chunk_cap) {
        size_t ncap = rz->extra_chunk_cap ? (rz->extra_chunk_cap * 2u) : 8u;
        uint8_t **grown = (uint8_t **)realloc(rz->extra_chunks, ncap * sizeof(uint8_t *));
        if (!grown) return false;
        rz->extra_chunks = grown;
        rz->extra_chunk_cap = ncap;
    }
    rz->extra_chunks[rz->extra_chunk_count++] = ptr;
    return true;
}

static uint8_t *rz_thunk_reserve(const RzPatchCtx *ctx) {
    CpuRedZone *rz = ctx->rz;
    uint64_t base = (uint64_t)(uintptr_t)ctx->img;
    if (rz->active_chunk &&
        rz->active_chunk_used + RZ_REGION_MAX <= RZ_CHUNK_SIZE &&
        rz_in_reach(base, ctx->img_size, (uint64_t)(uintptr_t)rz->active_chunk, RZ_CHUNK_SIZE)) {
        return rz->active_chunk + rz->active_chunk_used;
    }

    uint8_t *next = NULL;
    if (rz->reserved_base && rz->reserved_used + RZ_CHUNK_SIZE <= rz->reserved_size) {
        uint8_t *cand = rz->reserved_base + rz->reserved_used;
        if (rz_in_reach(base, ctx->img_size, (uint64_t)(uintptr_t)cand, RZ_CHUNK_SIZE)) {
            void *p = VirtualAlloc(cand, RZ_CHUNK_SIZE, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) {
                rz->reserved_used += RZ_CHUNK_SIZE;
                next = (uint8_t *)p;
            }
        }
    }
    if (!next) {
        next = rz_find_near(base, ctx->img_size, RZ_CHUNK_SIZE, true);
        if (!next) return NULL;
        if (!rz_record_extra_chunk(rz, next)) {
            (void)VirtualFree(next, 0, MEM_RELEASE);
            return NULL;
        }
    }
    rz->active_chunk = next;
    rz->active_chunk_used = 0;
    return next;
}

static void rz_note_unprotected(const RzPatchCtx *ctx,
                                uint64_t start_off, uint64_t end_off,
                                const char *why) {
    CpuRedZone *rz = ctx->rz;
    if (rz->unprotected_count == rz->unprotected_cap) {
        size_t ncap = rz->unprotected_cap ? (rz->unprotected_cap * 2u) : 256u;
        CpuRedZoneUnprotected *grown = (CpuRedZoneUnprotected *)realloc(
            rz->unprotected, ncap * sizeof(CpuRedZoneUnprotected));
        if (!grown) return;
        rz->unprotected = grown;
        rz->unprotected_cap = ncap;
    }
    uint64_t base = (uint64_t)(uintptr_t)ctx->img;
    CpuRedZoneUnprotected *u = &rz->unprotected[rz->unprotected_count++];
    u->start_va = base + start_off;
    u->end_va = base + end_off;
    u->mod_base = base;
    strncpy(u->module_name, ctx->module_name, sizeof(u->module_name) - 1);
    u->module_name[sizeof(u->module_name) - 1] = '\0';
    u->why = why;
}

static int rz_is_rsp(ZydisRegister reg) {
    return reg != ZYDIS_REGISTER_NONE &&
           ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg) == ZYDIS_REGISTER_RSP;
}

static int rz_is_rip_relative(const ZydisDecodedInstruction *in) {
    return (in->attributes & ZYDIS_ATTRIB_HAS_MODRM) &&
           in->raw.modrm.mod == 0 && in->raw.modrm.rm == 5;
}

static int rz_movable(const RzItem *it) {
    const ZydisDecodedInstruction *in = &it->in;
    if (in->meta.branch_type != ZYDIS_BRANCH_TYPE_NONE ||
        in->raw.imm[0].is_relative || in->raw.imm[1].is_relative) {
        return 0;
    }
    switch (in->meta.category) {
    case ZYDIS_CATEGORY_COND_BR:
    case ZYDIS_CATEGORY_UNCOND_BR:
    case ZYDIS_CATEGORY_CALL:
    case ZYDIS_CATEGORY_RET:
    case ZYDIS_CATEGORY_INTERRUPT:
    case ZYDIS_CATEGORY_SYSCALL:
    case ZYDIS_CATEGORY_SYSTEM:
        return 0;
    default:
        break;
    }
    switch (in->mnemonic) {
    case ZYDIS_MNEMONIC_UD0:
    case ZYDIS_MNEMONIC_UD1:
    case ZYDIS_MNEMONIC_UD2:
    case ZYDIS_MNEMONIC_HLT:
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_LZCNT:
    case ZYDIS_MNEMONIC_TZCNT:
    case ZYDIS_MNEMONIC_ANDN:
    case ZYDIS_MNEMONIC_BEXTR:
    case ZYDIS_MNEMONIC_BLSI:
    case ZYDIS_MNEMONIC_BLSMSK:
    case ZYDIS_MNEMONIC_BLSR:
    case ZYDIS_MNEMONIC_MOVBE:
        return 0;
    default:
        break;
    }
    return !rz_is_rip_relative(in) || in->raw.disp.size == 32;
}

static void rz_classify(const RzPatchCtx *ctx, RzItem *it, int64_t frame, int *has_red) {
    it->access = 0;
    it->uses_rsp = 0;
    int ignored = (it->in.meta.category == ZYDIS_CATEGORY_NOP ||
                   it->in.meta.category == ZYDIS_CATEGORY_WIDENOP ||
                   it->in.meta.category == ZYDIS_CATEGORY_PREFETCH ||
                   it->in.meta.category == ZYDIS_CATEGORY_PREFETCHWT1);
    for (unsigned i = 0; i < it->in.operand_count; ++i) {
        const ZydisDecodedOperand *op = &it->ops[i];
        if (op->type == ZYDIS_OPERAND_TYPE_REGISTER) {
            if (rz_is_rsp(op->reg.value)) it->uses_rsp = 1;
            continue;
        }
        if (op->type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
        int64_t disp = op->mem.disp.value;
        if (rz_is_rsp(op->mem.base) || rz_is_rsp(op->mem.index)) {
            it->uses_rsp = 1;
            if (op->visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT && disp < 0) {
                *has_red = 1;
            }
            continue;
        }
        if (op->visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT &&
            frame >= 0 && op->mem.base == ZYDIS_REGISTER_RBP && -disp > frame) {
            *has_red = 1;
        }
        if (op->mem.type != ZYDIS_MEMOP_TYPE_MEM && op->mem.type != ZYDIS_MEMOP_TYPE_VSIB) {
            continue;
        }
        if (ignored ||
            op->mem.segment == ZYDIS_REGISTER_FS ||
            op->mem.segment == ZYDIS_REGISTER_GS) {
            continue;
        }
        if (op->mem.base == ZYDIS_REGISTER_RIP) {
            const CpuRedZoneSegment *data = rz_segment_of_mem(
                ctx, it->at + it->in.length + (uint64_t)disp);
            if (data && (data->elf_flags & 2u) == 0u) {
                continue; /* read-only image data */
            }
        }
        it->access = 1;
    }
}

static void rz_put(RzCodeBuf *cb, const void *bytes, size_t n) {
    memcpy(cb->ptr + cb->len, bytes, n);
    cb->len += n;
}

static bool rz_emit_item(const RzPatchCtx *ctx, RzCodeBuf *cb, const RzItem *it) {
    unsigned ilen = it->in.length;
    rz_put(cb, ctx->img + it->at, ilen);
    if (rz_is_rip_relative(&it->in)) {
        int32_t disp = 0;
        uint8_t *disp_ptr = cb->ptr + cb->len - ilen + it->in.raw.disp.offset;
        memcpy(&disp, disp_ptr, 4);
        int64_t target_va = (int64_t)(uintptr_t)(ctx->img + it->at + ilen) + (int64_t)disp;
        int64_t next_va = (int64_t)(uintptr_t)(cb->ptr + cb->len);
        int64_t rel = target_va - next_va;
        if (rel != (int32_t)rel) return false;
        int32_t rel32 = (int32_t)rel;
        memcpy(disp_ptr, &rel32, 4);
    }
    return true;
}

static uint8_t *rz_emit_thunk(const RzPatchCtx *ctx, const RzItem *items, size_t item_count) {
    static const uint8_t k_lower[] = { 0x48, 0x8d, 0x64, 0x24, 0x80 };
    static const uint8_t k_raise[] = { 0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00 };
    uint8_t *thunk = rz_thunk_reserve(ctx);
    if (!thunk) return NULL;

    RzCodeBuf cb = { thunk, 0 };
    int lowered = 0;
    for (size_t i = 0; i < item_count; ++i) {
        if (items[i].access != lowered) {
            if (lowered) rz_put(&cb, k_raise, sizeof(k_raise));
            else         rz_put(&cb, k_lower, sizeof(k_lower));
            lowered = !lowered;
        }
        if (!rz_emit_item(ctx, &cb, &items[i])) return NULL;
    }
    if (lowered) rz_put(&cb, k_raise, sizeof(k_raise));

    const RzItem *last = &items[item_count - 1u];
    int64_t ret_va = (int64_t)(uintptr_t)(ctx->img + last->at + last->in.length);
    int64_t jmp_next_va = (int64_t)(uintptr_t)(thunk + cb.len + 5u);
    int64_t rel = ret_va - jmp_next_va;
    if (rel != (int32_t)rel) return NULL;

    uint8_t jmp_op = 0xe9u;
    int32_t rel32 = (int32_t)rel;
    rz_put(&cb, &jmp_op, 1);
    rz_put(&cb, &rel32, 4);

    CpuRedZone *rz = ctx->rz;
    if (rz->region_count == rz->region_cap) {
        size_t ncap = rz->region_cap ? (rz->region_cap * 2u) : 1024u;
        CpuRedZoneRegion *grown = (CpuRedZoneRegion *)realloc(
            rz->regions, ncap * sizeof(CpuRedZoneRegion));
        if (!grown) return NULL;
        rz->regions = grown;
        rz->region_cap = ncap;
    }
    CpuRedZoneRegion *reg = &rz->regions[rz->region_count++];
    reg->thunk_start = (uint64_t)(uintptr_t)thunk;
    reg->thunk_end = reg->thunk_start + (uint64_t)cb.len;
    reg->site_offset = items[0].at;
    strncpy(reg->module_name, ctx->module_name, sizeof(reg->module_name) - 1);
    reg->module_name[sizeof(reg->module_name) - 1] = '\0';
    atomic_init(&reg->seen, 0u);

    rz->active_chunk_used += (cb.len + 15u) & ~(size_t)15u;
    return thunk;
}

static void rz_patch_function(const RzPatchCtx *ctx,
                              const RzFunction *fn,
                              const uint8_t *targets,
                              RzItem **items_buf,
                              size_t *items_cap,
                              CpuRedZoneStats *st) {
    size_t n = 0;
    int has_red = 0, has_calls = 0, has_indirect = 0;
    uint64_t undecoded = 0;
    int64_t frame = -1;

    for (uint64_t at = fn->start; at < fn->end;) {
        if (n == *items_cap) {
            size_t ncap = *items_cap ? (*items_cap * 2u) : 1024u;
            RzItem *grown = (RzItem *)realloc(*items_buf, ncap * sizeof(RzItem));
            if (!grown) {
                ++st->skipped_undecodable;
                return;
            }
            *items_buf = grown;
            *items_cap = ncap;
        }
        RzItem *it = &(*items_buf)[n];
        it->at = at;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(
                &ctx->decoder, ctx->img + at, (ZyanUSize)(fn->end - at), &it->in, it->ops))) {
            undecoded = at;
            break;
        }

        if (it->in.mnemonic == ZYDIS_MNEMONIC_MOV &&
            it->ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            it->ops[0].reg.value == ZYDIS_REGISTER_RBP &&
            it->ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            it->ops[1].reg.value == ZYDIS_REGISTER_RSP) {
            frame = 0;
        } else if (frame >= 0 && it->in.mnemonic == ZYDIS_MNEMONIC_PUSH) {
            frame += 8;
        } else if (frame >= 0 && it->in.mnemonic == ZYDIS_MNEMONIC_SUB &&
                   it->ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   it->ops[0].reg.value == ZYDIS_REGISTER_RSP &&
                   it->ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            frame += (int64_t)it->ops[1].imm.value.u;
        } else if (frame >= 0 && it->in.mnemonic != ZYDIS_MNEMONIC_SUB &&
                   it->in.mnemonic != ZYDIS_MNEMONIC_PUSH) {
            for (unsigned i = 0; i < it->in.operand_count_visible; ++i) {
                if (it->ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    it->ops[i].reg.value == ZYDIS_REGISTER_RSP &&
                    (it->ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                    frame = INT64_MAX;
                }
            }
        }

        rz_classify(ctx, it, (frame == INT64_MAX) ? -1 : frame, &has_red);
        if (it->in.meta.category == ZYDIS_CATEGORY_CALL) {
            has_calls = 1;
        }
        if ((it->in.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
             it->in.meta.category == ZYDIS_CATEGORY_COND_BR) &&
            !it->in.raw.imm[0].is_relative) {
            has_indirect = 1;
        }
        at += it->in.length;
        ++n;
    }

    if (!has_red) return;
    ++st->red_zone_functions;

    if (fn->has_lsda || has_calls || has_indirect || undecoded) {
        const char *why = fn->has_lsda ? "exception table"
                        : has_calls    ? "calls"
                        : has_indirect ? "indirect jump"
                                       : "data in its code";
        if (ctx->listing) {
            LOG_INFO_MSG(LOG_CAT_LOADER,
                         "RedZone [%s] function 0x%llx-0x%llx: left alone (%s)",
                         ctx->module_name,
                         (unsigned long long)fn->start,
                         (unsigned long long)fn->end,
                         why);
        }
        if (fn->has_lsda)      ++st->skipped_lsda;
        else if (has_calls)    ++st->skipped_calls;
        else if (has_indirect) ++st->skipped_indirect;
        else                   ++st->skipped_undecodable;
        rz_note_unprotected(ctx, fn->start, fn->end, why);
        return;
    }

    uint32_t before_patched = st->accesses_patched;
    uint32_t before_left = st->accesses_left;
    RzItem *v = *items_buf;
    uint64_t covered = 0;

    for (size_t i = 0; i < n; ++i) {
        if (!v[i].access || v[i].at < covered) continue;
        if (v[i].uses_rsp || !rz_movable(&v[i])) {
            if (ctx->listing) {
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "RedZone [%s]   access at 0x%llx left (%s)",
                             ctx->module_name,
                             (unsigned long long)v[i].at,
                             v[i].uses_rsp ? "uses rsp" : "not movable");
            }
            ++st->accesses_left;
            rz_note_unprotected(ctx, v[i].at, v[i].at + v[i].in.length,
                                v[i].uses_rsp ? "an access that uses rsp"
                                              : "an access that cannot move");
            continue;
        }

        size_t a = i;
        size_t b = i + 1u;
        unsigned span = v[i].in.length;
        while (span < 5u && b < n && (b - a) < RZ_REGION_ITEMS &&
               rz_movable(&v[b]) && !rz_bit_get(targets, v[b].at)) {
            span += v[b++].in.length;
        }
        while (span >= 5u && b < n && (b - a) < RZ_REGION_ITEMS &&
               v[b].access && !v[b].uses_rsp &&
               rz_movable(&v[b]) && !rz_bit_get(targets, v[b].at)) {
            span += v[b++].in.length;
        }
        if (span < 5u) {
            b = i + 1u;
            span = v[i].in.length;
            if (!rz_bit_get(targets, v[i].at) && i > 0 &&
                v[i - 1u].at >= covered && rz_movable(&v[i - 1u])) {
                a = i - 1u;
                span += v[a].in.length;
                if (span < 5u && !rz_bit_get(targets, v[a].at) && a > 0 &&
                    v[a - 1u].at >= covered && rz_movable(&v[a - 1u])) {
                    --a;
                    span += v[a].in.length;
                }
            }
        }
        if (span < 5u) {
            if (ctx->listing) {
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "RedZone [%s]   access at 0x%llx left (no room for jump)",
                             ctx->module_name,
                             (unsigned long long)v[i].at);
            }
            ++st->accesses_left;
            rz_note_unprotected(ctx, v[i].at, v[i].at + v[i].in.length,
                                "an access without room for a jump");
            continue;
        }

        for (size_t k = a; k < b; ++k) {
            if (v[k].uses_rsp) v[k].access = 0;
        }
        uint8_t *thunk = rz_emit_thunk(ctx, v + a, b - a);
        if (!thunk) {
            ++st->accesses_left;
            rz_note_unprotected(ctx, v[i].at, v[i].at + v[i].in.length,
                                "an access without thunk memory");
            continue;
        }

        uint8_t *site = ctx->img + v[a].at;
        int64_t rel = (int64_t)(uintptr_t)thunk - (int64_t)(uintptr_t)(site + 5);
        int32_t rel32 = (int32_t)rel;
        site[0] = 0xe9u;
        memcpy(site + 1, &rel32, 4);
        if (span > 5u) {
            memset(site + 5, 0xccu, span - 5u);
        }

        for (size_t k = a; k < b; ++k) {
            st->accesses_patched += (uint32_t)v[k].access;
        }
        ++st->jumps_emitted;
        st->neighbours_moved += (uint32_t)(b - a - 1u);
        covered = v[a].at + span;
        i = b - 1u;
    }

    if (ctx->listing) {
        LOG_INFO_MSG(LOG_CAT_LOADER,
                     "RedZone [%s] function 0x%llx-0x%llx: %u accesses lowered, %u left",
                     ctx->module_name,
                     (unsigned long long)fn->start,
                     (unsigned long long)fn->end,
                     st->accesses_patched - before_patched,
                     st->accesses_left - before_left);
    }
}

static void rz_scan_branch_targets(const RzPatchCtx *ctx,
                                   uint64_t start,
                                   uint64_t end,
                                   bool stop_on_invalid,
                                   uint8_t *targets) {
    ZydisDecodedInstruction in;
    ZydisDecoderContext dctx;
    for (uint64_t at = start; at < end;) {
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(
                &ctx->decoder, &dctx, ctx->img + at, (ZyanUSize)(end - at), &in))) {
            if (stop_on_invalid) return;
            ++at;
            continue;
        }
        if (in.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE && in.raw.imm[0].is_relative) {
            int64_t target_s = (int64_t)at + (int64_t)in.length + in.raw.imm[0].value.s;
            if (target_s >= 0 && (uint64_t)target_s < ctx->max_exec_end) {
                rz_bit_set(targets, ctx->max_exec_end, (uint64_t)target_s);
            } else if (in.mnemonic == ZYDIS_MNEMONIC_JMP) {
                uint64_t after = at + in.length;
                while (after < end && (ctx->img[after] == 0x90u || ctx->img[after] == 0xccu)) {
                    ++after;
                }
                rz_bit_set(targets, ctx->max_exec_end, after);
            }
        }
        at += in.length;
    }
}

static int rz_cmp_region(const void *a, const void *b) {
    uint64_t x = ((const CpuRedZoneRegion *)a)->thunk_start;
    uint64_t y = ((const CpuRedZoneRegion *)b)->thunk_start;
    return (x > y) - (x < y);
}

static int rz_cmp_unprotected(const void *a, const void *b) {
    uint64_t x = ((const CpuRedZoneUnprotected *)a)->start_va;
    uint64_t y = ((const CpuRedZoneUnprotected *)b)->start_va;
    return (x > y) - (x < y);
}

static size_t rz_find_region(const CpuRedZone *rz, uint64_t addr) {
    size_t lo = 0, hi = rz->region_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (rz->regions[mid].thunk_end <= addr) lo = mid + 1u;
        else hi = mid;
    }
    if (lo < rz->region_count && addr >= rz->regions[lo].thunk_start) {
        return lo;
    }
    return SIZE_MAX;
}
#endif /* _WIN32 */

void cpu_red_zone_init(CpuRedZone *rz) {
    if (!rz) return;
    memset(rz, 0, sizeof(*rz));
    atomic_init(&rz->faults_kept, 0u);
    atomic_init(&rz->unprotected_faults, 0u);
    rz->initialized = true;
}

void cpu_red_zone_destroy(CpuRedZone *rz) {
    if (!rz) return;
#ifdef _WIN32
    if (rz->reserved_base) {
        (void)VirtualFree(rz->reserved_base, 0, MEM_RELEASE);
    }
    for (size_t i = 0; i < rz->extra_chunk_count; ++i) {
        if (rz->extra_chunks[i]) {
            (void)VirtualFree(rz->extra_chunks[i], 0, MEM_RELEASE);
        }
    }
#endif
    free(rz->extra_chunks);
    free(rz->regions);
    free(rz->unprotected);
    memset(rz, 0, sizeof(*rz));
}

void cpu_red_zone_reserve_hint(CpuRedZone *rz, uint64_t hint_va, size_t reserve_bytes) {
    if (!rz || !rz->initialized || reserve_bytes == 0) return;
#ifdef _WIN32
    const char *mode = rz_env_mode();
    if (mode && strcmp(mode, "0") == 0) return;
    if (rz->reserved_base) return;

    uint64_t start = (hint_va + 0xffffULL) & ~(uint64_t)0xffffULL;
    uint64_t limit = start + 0x10000000ULL;
    for (uint64_t at = start; at < limit; at += (1ULL << 16)) {
        void *p = VirtualAlloc((void *)(uintptr_t)at, reserve_bytes, MEM_RESERVE, PAGE_NOACCESS);
        if (p) {
            rz->reserved_base = (uint8_t *)p;
            rz->reserved_size = reserve_bytes;
            rz->reserved_used = 0;
            LOG_INFO_MSG(LOG_CAT_LOADER,
                         "RedZone: reserved %zu MiB thunk pool at %p",
                         reserve_bytes >> 20, p);
            return;
        }
    }
    LOG_WARN_MSG(LOG_CAT_LOADER,
                 "RedZone: unable to reserve %zu MiB thunk pool near 0x%llx",
                 reserve_bytes >> 20, (unsigned long long)hint_va);
#else
    (void)hint_va;
#endif
}

bool cpu_red_zone_patch_module(CpuRedZone *rz,
                               const char *module_name,
                               uint8_t *image,
                               uint64_t image_size,
                               const CpuRedZoneSegment *segments,
                               size_t segment_count,
                               uint64_t eh_frame_hdr_offset,
                               uint64_t eh_frame_hdr_size,
                               CpuRedZoneStats *out_stats) {
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    if (!rz || !rz->initialized || !image || image_size == 0 || !segments || segment_count == 0) {
        return false;
    }
#ifdef _WIN32
    const char *mode = rz_env_mode();
    if (mode && strcmp(mode, "0") == 0) {
        LOG_INFO_MSG(LOG_CAT_LOADER,
                     "RedZone [%s]: disabled via env (MLB17_RED_ZONE/BB_RED_ZONE=0)",
                     module_name ? module_name : "?");
        return true;
    }

    uint64_t max_exec_end = 0;
    for (size_t i = 0; i < segment_count; ++i) {
        if ((segments[i].elf_flags & 1u) != 0u && segments[i].file_size > 0) {
            uint64_t end = segments[i].address + segments[i].file_size;
            if (end > max_exec_end && end <= image_size) {
                max_exec_end = end;
            }
        }
    }
    if (max_exec_end == 0) return true;

    RzPatchCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rz = rz;
    ctx.module_name = module_name ? module_name : "module";
    ctx.img = image;
    ctx.img_size = image_size;
    ctx.max_exec_end = max_exec_end;
    ctx.segs = segments;
    ctx.seg_count = segment_count;
    ctx.listing = (mode && strcmp(mode, "list") == 0) ? 1 : 0;

    if (!ZYAN_SUCCESS(ZydisDecoderInit(&ctx.decoder,
                                       ZYDIS_MACHINE_MODE_LONG_64,
                                       ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    size_t func_count = 0;
    RzFunction *funcs = rz_find_functions(&ctx, eh_frame_hdr_offset, eh_frame_hdr_size, &func_count);
    uint8_t *targets = (uint8_t *)calloc((size_t)(max_exec_end / 8u) + 1u, 1u);
    if (!funcs || !targets) {
        LOG_WARN_MSG(LOG_CAT_LOADER,
                     "RedZone [%s]: no .eh_frame_hdr function table found; skipping",
                     ctx.module_name);
        free(funcs);
        free(targets);
        return true;
    }

    for (size_t s = 0; s < segment_count; ++s) {
        if ((segments[s].elf_flags & 1u) != 0u && segments[s].file_size > 0) {
            uint64_t seg_end = segments[s].address + segments[s].file_size;
            if (seg_end > max_exec_end) seg_end = max_exec_end;
            rz_scan_branch_targets(&ctx, segments[s].address, seg_end, false, targets);
        }
    }
    for (size_t i = 0; i < func_count; ++i) {
        rz_scan_branch_targets(&ctx, funcs[i].start, funcs[i].end, true, targets);
    }

    CpuRedZoneStats st;
    memset(&st, 0, sizeof(st));
    st.functions_scanned = (uint32_t)func_count;

    RzItem *items = NULL;
    size_t items_cap = 0;
    for (size_t i = 0; i < func_count; ++i) {
        rz_patch_function(&ctx, &funcs[i], targets, &items, &items_cap, &st);
    }

    if (rz->region_count > 1u) {
        qsort(rz->regions, rz->region_count, sizeof(CpuRedZoneRegion), rz_cmp_region);
    }
    if (rz->unprotected_count > 1u) {
        qsort(rz->unprotected, rz->unprotected_count, sizeof(CpuRedZoneUnprotected), rz_cmp_unprotected);
    }

    (void)FlushInstructionCache(GetCurrentProcess(), image, (SIZE_T)max_exec_end);

    LOG_INFO_MSG(LOG_CAT_LOADER,
                 "RedZone %s: %u/%u funcs use red zone; %u accesses patched (%u jumps, %u moved), "
                 "%u left; skipped: %u calls, %u indirect, %u lsda, %u data (pool=%zu/%zu MiB, extra=%zu MiB)",
                 ctx.module_name,
                 st.red_zone_functions, st.functions_scanned,
                 st.accesses_patched, st.jumps_emitted, st.neighbours_moved,
                 st.accesses_left,
                 st.skipped_calls, st.skipped_indirect, st.skipped_lsda, st.skipped_undecodable,
                 rz->reserved_used >> 20, rz->reserved_size >> 20,
                 rz->extra_chunk_count);

    free(items);
    free(targets);
    free(funcs);
    if (out_stats) *out_stats = st;
    return true;
#else
    (void)module_name;
    (void)eh_frame_hdr_offset;
    (void)eh_frame_hdr_size;
    return true;
#endif
}

bool cpu_red_zone_lookup_thunk(const CpuRedZone *rz,
                               uint64_t addr,
                               const char **out_module,
                               uint64_t *out_site_offset) {
#ifdef _WIN32
    if (!rz || !rz->regions || rz->region_count == 0) return false;
    size_t idx = rz_find_region(rz, addr);
    if (idx == SIZE_MAX) return false;
    if (out_module) *out_module = rz->regions[idx].module_name;
    if (out_site_offset) *out_site_offset = rz->regions[idx].site_offset;
    return true;
#else
    (void)rz;
    (void)addr;
    (void)out_module;
    (void)out_site_offset;
    return false;
#endif
}

void cpu_red_zone_on_fault_handled(CpuRedZone *rz, uint64_t rip) {
#ifdef _WIN32
    if (!rz) return;
    if (rz->regions && rz->region_count > 0) {
        size_t idx = rz_find_region(rz, rip);
        if (idx != SIZE_MAX) {
            uint64_t n = atomic_fetch_add_explicit(&rz->faults_kept, 1u, memory_order_relaxed) + 1u;
            CpuRedZoneRegion *reg = &rz->regions[idx];
            uint8_t was_seen = atomic_exchange_explicit(&reg->seen, 1u, memory_order_relaxed);
            if (!was_seen) {
                LOG_DEBUG_MSG(LOG_CAT_LOADER,
                              "RedZone: fault #%llu inside %s+0x%llx thunk; red zone preserved",
                              (unsigned long long)n, reg->module_name,
                              (unsigned long long)reg->site_offset);
            }
            if (n == 1u || n == 1000u || n == 10000u || n == 100000u) {
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "RedZone: %llu faults kept safe inside red-zone thunks (latest %s+0x%llx)",
                             (unsigned long long)n, reg->module_name,
                             (unsigned long long)reg->site_offset);
            }
            return;
        }
    }

    if (rz->unprotected && rz->unprotected_count > 0) {
        size_t lo = 0, hi = rz->unprotected_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2u;
            if (rz->unprotected[mid].end_va <= rip) lo = mid + 1u;
            else hi = mid;
        }
        if (lo < rz->unprotected_count && rip >= rz->unprotected[lo].start_va) {
            const CpuRedZoneUnprotected *u = &rz->unprotected[lo];
            uint64_t n = atomic_fetch_add_explicit(&rz->unprotected_faults, 1u, memory_order_relaxed) + 1u;
            if (n <= 20u || n == 100u || n == 1000u || n == 10000u) {
                LOG_WARN_MSG(LOG_CAT_LOADER,
                             "RedZone: fault #%llu at %s+0x%llx (unprotected: %s)",
                             (unsigned long long)n, u->module_name,
                             (unsigned long long)(rip - u->mod_base),
                             u->why ? u->why : "unknown");
            }
        }
    }
#else
    (void)rz;
    (void)rip;
#endif
}
