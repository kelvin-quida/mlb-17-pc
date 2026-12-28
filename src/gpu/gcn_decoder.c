#include "gpu/gcn_decoder.h"

#include <string.h>

const char *gcn_format_name(GcnFormat fmt) {
    switch (fmt) {
    case GCN_FMT_SOP2:   return "SOP2";
    case GCN_FMT_SOPK:   return "SOPK";
    case GCN_FMT_SOP1:   return "SOP1";
    case GCN_FMT_SOPC:   return "SOPC";
    case GCN_FMT_SOPP:   return "SOPP";
    case GCN_FMT_SMRD:   return "SMRD";
    case GCN_FMT_VOP2:   return "VOP2";
    case GCN_FMT_VOP1:   return "VOP1";
    case GCN_FMT_VOPC:   return "VOPC";
    case GCN_FMT_VOP3:   return "VOP3";
    case GCN_FMT_VINTRP: return "VINTRP";
    case GCN_FMT_DS:     return "DS";
    case GCN_FMT_MUBUF:  return "MUBUF";
    case GCN_FMT_MTBUF:  return "MTBUF";
    case GCN_FMT_MIMG:   return "MIMG";
    case GCN_FMT_EXP:    return "EXP";
    default:             return "UNKNOWN";
    }
}

bool gcn_decode_instruction(const uint32_t *code, size_t avail_dwords, GcnInstruction *out) {
    if (!code || avail_dwords == 0 || !out) return false;
    memset(out, 0, sizeof(*out));
    uint32_t w = code[0];
    out->raw0 = w;
    out->dword_len = 1;

    /* 9-bit prefixes for SOP1/SOPC/SOPP */
    if ((w >> 23) == 0x17Du) { /* 0b101111101 */
        out->format = GCN_FMT_SOP1;
        out->opcode = (w >> 8) & 0xFFu;
        out->dst = (w >> 16) & 0x7Fu;
        out->src0 = w & 0xFFu;
        if (out->src0 == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }
    if ((w >> 23) == 0x17Eu) { /* 0b101111110 */
        out->format = GCN_FMT_SOPC;
        out->opcode = (w >> 16) & 0x7Fu;
        out->src0 = w & 0xFFu;
        out->src1 = (w >> 8) & 0xFFu;
        if (out->src0 == 255u || out->src1 == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }
    if ((w >> 23) == 0x17Fu) { /* 0b101111111 */
        out->format = GCN_FMT_SOPP;
        out->opcode = (w >> 16) & 0x7Fu;
        out->src0 = w & 0xFFFFu; /* simm16 */
        out->is_endpgm = (out->opcode == 1u); /* S_ENDPGM */
        return true;
    }

    /* 6-bit prefixes */
    uint32_t p6 = w >> 26;
    if (p6 == 0x30u) { /* SMRD */
        out->format = GCN_FMT_SMRD;
        out->opcode = (w >> 22) & 0x1Fu;
        out->dst = (w >> 15) & 0x7Fu;
        out->smrd_sbase = ((w >> 9) & 0x3Fu) * 2u;
        out->smrd_imm = ((w >> 8) & 1u) != 0u;
        out->smrd_offset = w & 0xFFu;
        out->src0 = (w >> 9) & 0x3Fu;
        out->src1 = w & 0xFFu;
        if (!out->smrd_imm && out->smrd_offset == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }
    if (p6 == 0x32u) { /* VINTRP (32-bit) */
        out->format = GCN_FMT_VINTRP;
        out->opcode = (w >> 16) & 0x3u;
        out->dst = (w >> 18) & 0xFFu;
        out->vsrc = w & 0xFFu;
        out->attr_chan = (w >> 8) & 0x3u;
        out->attr = (w >> 10) & 0x3Fu;
        return true;
    }
    if (p6 == 0x34u) { /* VOP3 (64-bit) */
        if (avail_dwords < 2) return false;
        out->format = GCN_FMT_VOP3;
        out->raw1 = code[1];
        out->opcode = (w >> 17) & 0x1FFu;
        out->dst = w & 0xFFu;
        out->vop3_abs = (w >> 8) & 0x7u;
        out->vop3_clamp = ((w >> 11) & 1u) != 0u;
        out->src0 = code[1] & 0x1FFu;
        out->src1 = (code[1] >> 9) & 0x1FFu;
        out->src2 = (code[1] >> 18) & 0x1FFu;
        out->vop3_omod = (code[1] >> 27) & 0x3u;
        out->vop3_neg = (code[1] >> 29) & 0x7u;
        out->dword_len = 2;
        return true;
    }
    if (p6 == 0x36u) { /* DS (64-bit) */
        if (avail_dwords < 2) return false;
        out->format = GCN_FMT_DS;
        out->raw1 = code[1];
        out->opcode = (w >> 18) & 0xFFu;
        out->vaddr = code[1] & 0xFFu;
        out->vdata = (code[1] >> 8) & 0xFFu;
        out->dst = (code[1] >> 24) & 0xFFu;
        out->dword_len = 2;
        return true;
    }
    if (p6 == 0x38u || p6 == 0x3Au || p6 == 0x3Cu || p6 == 0x3Eu) { /* MUBUF/MTBUF/MIMG/EXP (64-bit) */
        if (avail_dwords < 2) return false;
        out->raw1 = code[1];
        out->dword_len = 2;
        if (p6 == 0x38u) {
            out->format = GCN_FMT_MUBUF;
            out->opcode = (w >> 18) & 0x7Fu;
            out->mem_offset = w & 0xFFFu;
            out->offen = ((w >> 12) & 1u) != 0u;
            out->idxen = ((w >> 13) & 1u) != 0u;
            out->vaddr = code[1] & 0xFFu;
            out->vdata = (code[1] >> 8) & 0xFFu;
            out->srsrc = ((code[1] >> 16) & 0x1Fu) * 4u;
            out->dst = out->vdata;
        } else if (p6 == 0x3Au) {
            out->format = GCN_FMT_MTBUF;
            out->opcode = (w >> 16) & 0x7u;
            out->mem_offset = w & 0xFFFu;
            out->offen = ((w >> 12) & 1u) != 0u;
            out->idxen = ((w >> 13) & 1u) != 0u;
            out->vaddr = code[1] & 0xFFu;
            out->vdata = (code[1] >> 8) & 0xFFu;
            out->srsrc = ((code[1] >> 16) & 0x1Fu) * 4u;
            out->dst = out->vdata;
        } else if (p6 == 0x3Cu) {
            out->format = GCN_FMT_MIMG;
            out->opcode = (w >> 18) & 0x7Fu;
            out->dmask = (w >> 8) & 0xFu;
            out->vaddr = code[1] & 0xFFu;
            out->vdata = (code[1] >> 8) & 0xFFu;
            out->srsrc = ((code[1] >> 16) & 0x1Fu) * 4u;
            out->ssamp = ((code[1] >> 21) & 0x1Fu) * 4u;
            out->dst = out->vdata;
        } else {
            out->format = GCN_FMT_EXP;
            out->exp_en = w & 0xFu;
            out->exp_target = (w >> 4) & 0x3Fu;
            out->exp_compr = ((w >> 10) & 1u) != 0u;
            out->exp_done = ((w >> 11) & 1u) != 0u;
            out->exp_vm = ((w >> 12) & 1u) != 0u;
            out->opcode = out->exp_target;
        }
        return true;
    }

    /* 7-bit prefix: VOP1 / VOPC */
    uint32_t p7 = w >> 25;
    if (p7 == 0x3Fu) { /* VOP1 */
        out->format = GCN_FMT_VOP1;
        out->opcode = (w >> 9) & 0xFFu;
        out->dst = (w >> 17) & 0xFFu;
        out->src0 = w & 0x1FFu;
        if (out->src0 == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }
    if (p7 == 0x3Eu) { /* VOPC */
        out->format = GCN_FMT_VOPC;
        out->opcode = (w >> 17) & 0xFFu;
        out->src0 = w & 0x1FFu;
        out->src1 = (w >> 9) & 0xFFu;
        if (out->src0 == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }

    /* 4-bit prefix: SOPK */
    if ((w >> 28) == 0xBu) {
        out->format = GCN_FMT_SOPK;
        out->opcode = (w >> 23) & 0x1Fu;
        out->dst = (w >> 16) & 0x7Fu;
        out->src0 = w & 0xFFFFu;
        if (out->opcode == 0x15u) { /* S_SETREG_IMM32_B32 */
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }

    /* 2-bit prefix: SOP2 (10) / VOP2 (0) */
    if ((w >> 30) == 0x2u) {
        out->format = GCN_FMT_SOP2;
        out->opcode = (w >> 23) & 0x7Fu;
        out->dst = (w >> 16) & 0x7Fu;
        out->src0 = w & 0xFFu;
        out->src1 = (w >> 8) & 0xFFu;
        if (out->src0 == 255u || out->src1 == 255u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }
    if ((w >> 31) == 0u) {
        out->format = GCN_FMT_VOP2;
        out->opcode = (w >> 25) & 0x3Fu;
        out->dst = (w >> 17) & 0xFFu;
        out->src0 = w & 0x1FFu;
        out->src1 = (w >> 9) & 0xFFu;
        /* V_MADMK_F32 (0x20) and V_MADAK_F32 (0x21) always carry a 32-bit literal constant. */
        if (out->src0 == 255u || out->opcode == 0x20u || out->opcode == 0x21u) {
            if (avail_dwords < 2) return false;
            out->has_literal = true;
            out->literal = code[1];
            out->dword_len = 2;
        }
        return true;
    }

    return true;
}

size_t gcn_measure_shader_dwords(const uint32_t *code, size_t max_dwords) {
    if (!code || max_dwords == 0u) return 0u;
    size_t pos = 0u;
    size_t max_target = 0u;
    size_t last_endpgm = 0u;
    while (pos < max_dwords) {
        GcnInstruction ins;
        if (!gcn_decode_instruction(code + pos, max_dwords - pos, &ins)) {
            return last_endpgm;
        }
        if (ins.format == GCN_FMT_SOPP &&
            (ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u))) {
            int32_t simm = (int16_t)(ins.src0 & 0xFFFFu);
            if (simm > 0) {
                size_t tgt = pos + ins.dword_len + (size_t)simm;
                if (tgt < max_dwords && tgt > max_target) {
                    max_target = tgt;
                }
            }
        }
        pos += ins.dword_len;
        if (ins.format == GCN_FMT_SOPP && ins.is_endpgm) {
            last_endpgm = pos;
            if (pos > max_target) {
                return pos;
            }
        }
    }
    return last_endpgm;
}

size_t gcn_measure_fetch_shader_dwords(const uint32_t *code, size_t max_dwords) {
    if (!code || max_dwords == 0u) return 0u;
    size_t pos = 0u;
    while (pos < max_dwords) {
        GcnInstruction ins;
        if (!gcn_decode_instruction(code + pos, max_dwords - pos, &ins)) {
            return pos;
        }
        pos += ins.dword_len;
        if (ins.format == GCN_FMT_SOP1 && ins.opcode == 0x20u) { /* s_setpc_b64 */
            return pos;
        }
        if (ins.format == GCN_FMT_SOPP && ins.is_endpgm) {
            return pos;
        }
    }
    return pos;
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t fxbps4_extract_shaders(const uint8_t *data,
                              size_t size,
                              FxbShaderEntry *out_entries,
                              size_t max_entries) {
    if (!data || size < 32u || !out_entries || max_entries == 0u) return 0u;
    static const uint8_t k_magic[7] = { 'O', 'r', 'b', 'S', 'h', 'd', 'r' };
    size_t count = 0u;

    for (size_t i = 0; i + 24u <= size && count < max_entries; ++i) {
        if (memcmp(data + i, k_magic, sizeof(k_magic)) != 0) continue;

        uint32_t w0 = read_le32(data + i + 8u);
        uint32_t hash = read_le32(data + i + 16u);
        uint32_t code_len = (w0 >> 8) & 0xFFFFFFu;
        if (code_len == 0u || (code_len & 3u) != 0u || code_len > i || code_len > 262144u) {
            continue;
        }

        /* Find S_ENDPGM (0xBF810000) immediately preceding OrbShdr footer */
        size_t search_start = (i > 256u) ? (i - 256u) : 0u;
        size_t endpgm_off = SIZE_MAX;
        for (size_t j = (i & ~3u); j >= search_start + 4u; j -= 4u) {
            size_t cand = j - 4u;
            if (read_le32(data + cand) == 0xBF810000u) {
                endpgm_off = cand;
                break;
            }
            if (j == 4u) break;
        }
        if (endpgm_off == SIZE_MAX || endpgm_off + 4u < code_len) continue;

        size_t code_start = endpgm_off + 4u - code_len;
        out_entries[count].code_offset = code_start;
        out_entries[count].code_dwords = code_len / 4u;
        out_entries[count].footer_offset = i;
        out_entries[count].hash = hash;
        out_entries[count].flags = w0 & 0xFFu;
        out_entries[count].stage_hint = (uint8_t)(w0 & 0xFFu);
        count++;
        i += 7u;
    }
    return count;
}

typedef struct SpvBuf {
    uint32_t *words;
    size_t cap;
    size_t len;
    bool overflow;
} SpvBuf;

static void spv_push(SpvBuf *b, uint32_t w) {
    if (b->len >= b->cap) {
        b->overflow = true;
        return;
    }
    b->words[b->len++] = w;
}

static void spv_op(SpvBuf *b, uint16_t op, uint16_t word_count) {
    spv_push(b, ((uint32_t)word_count << 16) | (uint32_t)op);
}

bool gcn_translate_simple_add_cs(const uint32_t *gcn_code,
                                 size_t gcn_dwords,
                                 uint32_t *out_spv,
                                 size_t out_cap_words,
                                 size_t *out_word_count) {
    if (!gcn_code || gcn_dwords == 0 || !out_spv || !out_word_count) return false;

    uint32_t addend = 0;
    bool saw_endpgm = false;
    size_t pos = 0;
    while (pos < gcn_dwords) {
        GcnInstruction ins;
        if (!gcn_decode_instruction(gcn_code + pos, gcn_dwords - pos, &ins)) {
            return false;
        }
        if ((ins.format == GCN_FMT_SOP2 && ins.opcode == 0u && ins.has_literal) ||
            (ins.format == GCN_FMT_VOP2 && ins.opcode == 0x25u && ins.has_literal)) {
            addend = ins.literal;
        }
        if (ins.is_endpgm) {
            saw_endpgm = true;
            break;
        }
        pos += ins.dword_len;
    }
    if (!saw_endpgm) return false;

    /* Assign SPIR-V IDs */
    enum {
        ID_VOID = 1,
        ID_FN_VOID,
        ID_U32,
        ID_V3U32,
        ID_CONST_0,
        ID_CONST_ADD,
        ID_PTR_IN_V3U,
        ID_PTR_IN_U,
        ID_RTA_U32,
        ID_BUF_STRUCT,
        ID_PTR_SSBO_STRUCT,
        ID_PTR_SSBO_U32,
        ID_VAR_GID,
        ID_VAR_BUF,
        ID_MAIN,
        ID_LABEL,
        ID_GID_X_PTR,
        ID_IDX,
        ID_ELEM_PTR,
        ID_VAL,
        ID_RES,
        ID_BOUND
    };

    SpvBuf b = { out_spv, out_cap_words, 0, false };

    /* Header: SPIR-V 1.3 */
    spv_push(&b, 0x07230203u); /* magic */
    spv_push(&b, 0x00010300u); /* version 1.3 */
    spv_push(&b, 0u);          /* generator */
    spv_push(&b, ID_BOUND);    /* bound */
    spv_push(&b, 0u);          /* schema */

    /* OpCapability Shader */
    spv_op(&b, 17, 2); spv_push(&b, 1);

    /* OpMemoryModel Logical GLSL450 */
    spv_op(&b, 14, 3); spv_push(&b, 0); spv_push(&b, 1);

    /* OpEntryPoint GLCompute %main "main" %gid */
    spv_op(&b, 15, 6);
    spv_push(&b, 5); /* GLCompute */
    spv_push(&b, ID_MAIN);
    spv_push(&b, 0x6E69616Du); /* "main" */
    spv_push(&b, 0x00000000u);
    spv_push(&b, ID_VAR_GID);

    /* OpExecutionMode %main LocalSize 64 1 1 */
    spv_op(&b, 16, 6);
    spv_push(&b, ID_MAIN); spv_push(&b, 17); spv_push(&b, 64); spv_push(&b, 1); spv_push(&b, 1);

    /* Annotations */
    spv_op(&b, 71, 4); spv_push(&b, ID_VAR_GID);    spv_push(&b, 11); spv_push(&b, 28); /* BuiltIn GlobalInvocationId */
    spv_op(&b, 71, 4); spv_push(&b, ID_RTA_U32);    spv_push(&b, 6);  spv_push(&b, 4);  /* ArrayStride 4 */
    spv_op(&b, 71, 3); spv_push(&b, ID_BUF_STRUCT); spv_push(&b, 2);                    /* Block */
    spv_op(&b, 72, 5); spv_push(&b, ID_BUF_STRUCT); spv_push(&b, 0); spv_push(&b, 35); spv_push(&b, 0); /* Offset 0 */
    spv_op(&b, 71, 4); spv_push(&b, ID_VAR_BUF);    spv_push(&b, 34); spv_push(&b, 0);  /* DescriptorSet 0 */
    spv_op(&b, 71, 4); spv_push(&b, ID_VAR_BUF);    spv_push(&b, 33); spv_push(&b, 0);  /* Binding 0 */

    /* Types & constants */
    spv_op(&b, 19, 2); spv_push(&b, ID_VOID);
    spv_op(&b, 33, 3); spv_push(&b, ID_FN_VOID); spv_push(&b, ID_VOID);
    spv_op(&b, 21, 4); spv_push(&b, ID_U32); spv_push(&b, 32); spv_push(&b, 0);
    spv_op(&b, 23, 4); spv_push(&b, ID_V3U32); spv_push(&b, ID_U32); spv_push(&b, 3);
    spv_op(&b, 43, 4); spv_push(&b, ID_U32); spv_push(&b, ID_CONST_0); spv_push(&b, 0);
    spv_op(&b, 43, 4); spv_push(&b, ID_U32); spv_push(&b, ID_CONST_ADD); spv_push(&b, addend);
    spv_op(&b, 32, 4); spv_push(&b, ID_PTR_IN_V3U); spv_push(&b, 1); spv_push(&b, ID_V3U32);
    spv_op(&b, 32, 4); spv_push(&b, ID_PTR_IN_U); spv_push(&b, 1); spv_push(&b, ID_U32);
    spv_op(&b, 29, 3); spv_push(&b, ID_RTA_U32); spv_push(&b, ID_U32);
    spv_op(&b, 30, 3); spv_push(&b, ID_BUF_STRUCT); spv_push(&b, ID_RTA_U32);
    spv_op(&b, 32, 4); spv_push(&b, ID_PTR_SSBO_STRUCT); spv_push(&b, 12); spv_push(&b, ID_BUF_STRUCT);
    spv_op(&b, 32, 4); spv_push(&b, ID_PTR_SSBO_U32); spv_push(&b, 12); spv_push(&b, ID_U32);

    /* Variables */
    spv_op(&b, 59, 4); spv_push(&b, ID_PTR_IN_V3U); spv_push(&b, ID_VAR_GID); spv_push(&b, 1);
    spv_op(&b, 59, 4); spv_push(&b, ID_PTR_SSBO_STRUCT); spv_push(&b, ID_VAR_BUF); spv_push(&b, 12);

    /* Function main */
    spv_op(&b, 54, 5); spv_push(&b, ID_VOID); spv_push(&b, ID_MAIN); spv_push(&b, 0); spv_push(&b, ID_FN_VOID);
    spv_op(&b, 248, 2); spv_push(&b, ID_LABEL);

    spv_op(&b, 65, 5); spv_push(&b, ID_PTR_IN_U); spv_push(&b, ID_GID_X_PTR); spv_push(&b, ID_VAR_GID); spv_push(&b, ID_CONST_0);
    spv_op(&b, 61, 4); spv_push(&b, ID_U32); spv_push(&b, ID_IDX); spv_push(&b, ID_GID_X_PTR);
    spv_op(&b, 65, 6); spv_push(&b, ID_PTR_SSBO_U32); spv_push(&b, ID_ELEM_PTR); spv_push(&b, ID_VAR_BUF); spv_push(&b, ID_CONST_0); spv_push(&b, ID_IDX);
    spv_op(&b, 61, 4); spv_push(&b, ID_U32); spv_push(&b, ID_VAL); spv_push(&b, ID_ELEM_PTR);
    spv_op(&b, 128, 5); spv_push(&b, ID_U32); spv_push(&b, ID_RES); spv_push(&b, ID_VAL); spv_push(&b, ID_CONST_ADD);
    spv_op(&b, 62, 3); spv_push(&b, ID_ELEM_PTR); spv_push(&b, ID_RES);
    spv_op(&b, 253, 1);
    spv_op(&b, 56, 1);

    if (b.overflow) return false;
    *out_word_count = b.len;
    return true;
}