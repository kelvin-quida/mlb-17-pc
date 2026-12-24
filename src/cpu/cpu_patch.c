#include "cpu/cpu_patch.h"
#include "core/log.h"

#include <Zydis/Zydis.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER) || (defined(_WIN32) && defined(__clang__))
#include <intrin.h>
static void do_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    int tmp[4] = {0, 0, 0, 0};
    __cpuidex(tmp, (int)leaf, (int)subleaf);
    regs[0] = (uint32_t)tmp[0];
    regs[1] = (uint32_t)tmp[1];
    regs[2] = (uint32_t)tmp[2];
    regs[3] = (uint32_t)tmp[3];
}
#elif defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
static void do_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
}
#else
static void do_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    (void)leaf; (void)subleaf;
    regs[0] = regs[1] = regs[2] = regs[3] = 0;
}
#endif

void cpu_detect_features(CpuFeatures *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    uint32_t r[4] = {0, 0, 0, 0};

    do_cpuid(0, 0, r);
    uint32_t max_basic = r[0];
    memcpy(out->vendor + 0, &r[1], 4);
    memcpy(out->vendor + 4, &r[3], 4);
    memcpy(out->vendor + 8, &r[2], 4);
    out->vendor[12] = '\0';

    if (max_basic >= 1) {
        do_cpuid(1, 0, r);
        out->sse4_1 = ((r[2] >> 19) & 1u) != 0;
        out->sse4_2 = ((r[2] >> 20) & 1u) != 0;
        out->movbe  = ((r[2] >> 22) & 1u) != 0;
        out->popcnt = ((r[2] >> 23) & 1u) != 0;
        out->avx    = ((r[2] >> 28) & 1u) != 0;
        out->f16c   = ((r[2] >> 29) & 1u) != 0;
    }
    if (max_basic >= 7) {
        do_cpuid(7, 0, r);
        out->bmi1 = ((r[1] >> 3) & 1u) != 0;
        out->avx2 = ((r[1] >> 5) & 1u) != 0;
        out->bmi2 = ((r[1] >> 8) & 1u) != 0;
    }
    do_cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000001u) {
        do_cpuid(0x80000001u, 0, r);
        out->lzcnt = ((r[2] >> 5) & 1u) != 0;
        out->sse4a = ((r[2] >> 6) & 1u) != 0;
    }
}

/* ---- AMD APM Vol. 4 bit-exact SSE4a evaluators ---- */
static uint64_t mask_for_len(uint8_t length) {
    uint8_t bits = length & 0x3Fu;
    if (bits == 0) return UINT64_MAX; /* Per AMD spec: length==0 specifies 64 bits */
    return (1ULL << bits) - 1ULL;
}

void cpu_eval_extrq_imm(uint64_t dst[2], uint8_t length, uint8_t index) {
    uint8_t idx = index & 0x3Fu;
    uint64_t mask = mask_for_len(length);
    dst[0] = (dst[0] >> idx) & mask;
    /* Upper 64 bits are architecturally undefined; zero them deterministically. */
    dst[1] = 0;
}

void cpu_eval_extrq_reg(uint64_t dst[2], const uint64_t src[2]) {
    uint8_t length = (uint8_t)(src[0] & 0x3Fu);
    uint8_t index  = (uint8_t)((src[0] >> 8) & 0x3Fu);
    cpu_eval_extrq_imm(dst, length, index);
}

void cpu_eval_insertq_imm(uint64_t dst[2], const uint64_t src[2], uint8_t length, uint8_t index) {
    uint8_t idx = index & 0x3Fu;
    uint64_t base_mask = mask_for_len(length);
    uint64_t shifted_mask = (idx < 64u) ? (base_mask << idx) : 0ULL;
    uint64_t val = (src[0] & base_mask) << idx;
    dst[0] = (dst[0] & ~shifted_mask) | val;
    dst[1] = 0;
}

void cpu_eval_insertq_reg(uint64_t dst[2], const uint64_t src[2]) {
    uint8_t length = (uint8_t)(src[1] & 0x3Fu);
    uint8_t index  = (uint8_t)((src[1] >> 8) & 0x3Fu);
    cpu_eval_insertq_imm(dst, src, length, index);
}

static uint8_t xmm_index_from_reg(ZydisRegister reg) {
    if (reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM15) {
        return (uint8_t)(reg - ZYDIS_REGISTER_XMM0);
    }
    return 0;
}

bool cpu_scan_x64_code(const uint8_t *code, size_t size, CpuScanReport *out) {
    if (!code || !out) return false;
    memset(out, 0, sizeof(*out));

    ZydisDecoder decoder;
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    ZydisDecodedInstruction ins;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    size_t offset = 0;

    while (offset < size) {
        ZyanStatus st = ZydisDecoderDecodeFull(&decoder, code + offset, size - offset, &ins, ops);
        if (!ZYAN_SUCCESS(st)) {
            out->invalid_bytes++;
            offset++;
            continue;
        }
        out->decoded_instructions++;
        switch (ins.mnemonic) {
        case ZYDIS_MNEMONIC_EXTRQ:
            if (ins.operand_count_visible >= 3 &&
                ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                out->extrq_imm++;
            } else {
                out->extrq_reg++;
            }
            break;
        case ZYDIS_MNEMONIC_INSERTQ:
            if (ins.operand_count_visible >= 4 &&
                ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                ops[3].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                out->insertq_imm++;
            } else {
                out->insertq_reg++;
            }
            break;
        case ZYDIS_MNEMONIC_BEXTR:
            out->bextr++;
            break;
        case ZYDIS_MNEMONIC_MOVBE:
            out->movbe++;
            break;
        default:
            break;
        }
        offset += ins.length;
    }
    return true;
}

bool cpu_patch_sse4a_buffer(uint8_t *code, size_t size, bool force_patch, CpuPatchStats *out) {
    if (!code || !out) return false;
    memset(out, 0, sizeof(*out));

    CpuFeatures feats;
    cpu_detect_features(&feats);
    if (feats.sse4a && !force_patch) {
        return true;
    }

    ZydisDecoder decoder;
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    size_t cap = 0;
    ZydisDecodedInstruction ins;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    size_t offset = 0;

    while (offset < size) {
        ZyanStatus st = ZydisDecoderDecodeFull(&decoder, code + offset, size - offset, &ins, ops);
        if (!ZYAN_SUCCESS(st)) {
            offset++;
            continue;
        }

        bool is_sse4a = (ins.mnemonic == ZYDIS_MNEMONIC_EXTRQ ||
                         ins.mnemonic == ZYDIS_MNEMONIC_INSERTQ);
        if (is_sse4a) {
            if (out->sites_count == cap) {
                size_t ncap = cap ? cap * 2 : 16;
                CpuPatchSite *grown = (CpuPatchSite *)realloc(out->sites, ncap * sizeof(CpuPatchSite));
                if (!grown) {
                    cpu_patch_stats_destroy(out);
                    return false;
                }
                out->sites = grown;
                cap = ncap;
            }
            CpuPatchSite *site = &out->sites[out->sites_count++];
            memset(site, 0, sizeof(*site));
            site->offset = (uint64_t)offset;
            site->length = ins.length;
            site->dst_xmm = (ins.operand_count_visible >= 1) ? xmm_index_from_reg(ops[0].reg.value) : 0;

            if (ins.mnemonic == ZYDIS_MNEMONIC_EXTRQ) {
                if (ins.operand_count_visible >= 3 &&
                    ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    site->kind = CPU_PATCH_EXTRQ_IMM;
                    site->imm_len = (uint8_t)ops[1].imm.value.u;
                    site->imm_idx = (uint8_t)ops[2].imm.value.u;
                } else {
                    site->kind = CPU_PATCH_EXTRQ_REG;
                    site->src_xmm = (ins.operand_count_visible >= 2) ? xmm_index_from_reg(ops[1].reg.value) : 0;
                }
            } else {
                site->src_xmm = (ins.operand_count_visible >= 2) ? xmm_index_from_reg(ops[1].reg.value) : 0;
                if (ins.operand_count_visible >= 4 &&
                    ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    ops[3].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    site->kind = CPU_PATCH_INSERTQ_IMM;
                    site->imm_len = (uint8_t)ops[2].imm.value.u;
                    site->imm_idx = (uint8_t)ops[3].imm.value.u;
                } else {
                    site->kind = CPU_PATCH_INSERTQ_REG;
                }
            }

            /* Rewrite with INT3 trap (0xCC) + NOPs preserving instruction boundaries */
            code[offset] = 0xCCu;
            for (uint8_t i = 1; i < ins.length; ++i) {
                code[offset + i] = 0x90u;
            }
            out->sites_patched++;
        }

        offset += ins.length;
    }

    return true;
}

void cpu_patch_stats_destroy(CpuPatchStats *stats) {
    if (!stats) return;
    free(stats->sites);
    memset(stats, 0, sizeof(*stats));
}
