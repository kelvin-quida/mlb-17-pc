#ifndef MLB17_GCN_DECODER_H
#define MLB17_GCN_DECODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum GcnFormat {
    GCN_FMT_UNKNOWN = 0,
    GCN_FMT_SOP2,
    GCN_FMT_SOPK,
    GCN_FMT_SOP1,
    GCN_FMT_SOPC,
    GCN_FMT_SOPP,
    GCN_FMT_SMRD,
    GCN_FMT_VOP2,
    GCN_FMT_VOP1,
    GCN_FMT_VOPC,
    GCN_FMT_VOP3,
    GCN_FMT_VINTRP,
    GCN_FMT_DS,
    GCN_FMT_MUBUF,
    GCN_FMT_MTBUF,
    GCN_FMT_MIMG,
    GCN_FMT_EXP
} GcnFormat;

typedef struct GcnInstruction {
    GcnFormat format;
    uint32_t opcode;
    uint32_t dst;
    uint32_t src0;
    uint32_t src1;
    uint32_t src2;
    uint32_t raw0;
    uint32_t raw1;
    uint32_t literal;
    uint32_t dword_len; /* 1 or 2 dwords */
    bool has_literal;
    bool is_endpgm;

    /* SMRD fields */
    bool smrd_imm;
    uint32_t smrd_sbase;  /* SGPR index = sbase * 2 */
    uint32_t smrd_offset; /* dword offset (if imm) or SGPR index */

    /* VINTRP fields */
    uint32_t vsrc;
    uint32_t attr;
    uint32_t attr_chan;

    /* VOP3 modifiers */
    uint32_t vop3_abs;
    uint32_t vop3_neg;
    uint32_t vop3_omod;
    bool vop3_clamp;

    /* MUBUF / MTBUF / MIMG fields */
    uint32_t dmask;
    uint32_t srsrc; /* SGPR index = srsrc * 4 */
    uint32_t ssamp; /* SGPR index = ssamp * 4 */
    uint32_t vaddr;
    uint32_t vdata;
    uint32_t mem_offset;
    bool offen;
    bool idxen;

    /* EXP fields */
    uint32_t exp_target;
    uint32_t exp_en;
    bool exp_compr;
    bool exp_done;
    bool exp_vm;
} GcnInstruction;

typedef struct FxbShaderEntry {
    size_t code_offset;
    size_t code_dwords;
    size_t footer_offset;
    uint32_t hash;
    uint32_t flags;
    uint8_t stage_hint; /* low byte of OrbShdr word0 */
} FxbShaderEntry;

/* Decodes a single GCN (GFX7 / Sea Islands) instruction at `code[0..avail-1]`. */
bool gcn_decode_instruction(const uint32_t *code, size_t avail_dwords, GcnInstruction *out);
const char *gcn_format_name(GcnFormat fmt);

/* Decodes until S_ENDPGM (inclusive), capped at max_dwords. Returns 0 if invalid/unterminated. */
size_t gcn_measure_shader_dwords(const uint32_t *code, size_t max_dwords);

/* Decodes a fetch shader until s_setpc_b64 (SOP1 0x20) or S_ENDPGM (inclusive), capped at max_dwords. */
size_t gcn_measure_fetch_shader_dwords(const uint32_t *code, size_t max_dwords);

/* Scans a PS4 .FXBPS4 shader container for "OrbShdr" footers and extracts GCN code slices. */
size_t fxbps4_extract_shaders(const uint8_t *data,
                              size_t size,
                              FxbShaderEntry *out_entries,
                              size_t max_entries);

/* Minimal SPIR-V 1.3 compute emitter testbed:
 * Decodes a tiny GCN compute kernel (extracting an optional SOP2 s_add_u32 / VOP2 v_add_i32
 * literal addend terminated by s_endpgm) and emits a valid Vulkan 1.3 SPIR-V compute shader
 * that performs `data[gl_GlobalInvocationID.x] += addend;` on descriptor (set=0, binding=0). */
bool gcn_translate_simple_add_cs(const uint32_t *gcn_code,
                                 size_t gcn_dwords,
                                 uint32_t *out_spv,
                                 size_t out_cap_words,
                                 size_t *out_word_count);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_GCN_DECODER_H */