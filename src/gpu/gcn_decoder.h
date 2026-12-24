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
    GCN_FMT_MUBUF,
    GCN_FMT_MTBUF,
    GCN_FMT_EXP
} GcnFormat;

typedef struct GcnInstruction {
    GcnFormat format;
    uint32_t opcode;
    uint32_t dst;
    uint32_t src0;
    uint32_t src1;
    uint32_t raw0;
    uint32_t raw1;
    uint32_t literal;
    uint32_t dword_len; /* 1 or 2 dwords */
    bool has_literal;
    bool is_endpgm;
} GcnInstruction;

/* Decodes a single GCN (GFX7 / Sea Islands) instruction at `code[0..avail-1]`. */
bool gcn_decode_instruction(const uint32_t *code, size_t avail_dwords, GcnInstruction *out);
const char *gcn_format_name(GcnFormat fmt);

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
