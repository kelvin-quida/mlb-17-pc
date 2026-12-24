#ifndef MLB17_GCN_RECOMPILER_H
#define MLB17_GCN_RECOMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GcnRecompileInput {
    const uint32_t *code;
    size_t dword_count;
    uint32_t local_size_x;
    uint32_t local_size_y;
    uint32_t local_size_z;
} GcnRecompileInput;

typedef struct GcnRecompileOutput {
    uint32_t *spv_words;
    size_t spv_word_count;
    uint64_t shader_hash;
    uint32_t instruction_count;
    char error[128];
} GcnRecompileOutput;

/* Recompiles a GCN (GFX7) compute kernel into validated SPIR-V 1.3 using Sirit. */
bool gcn_recompile_cs_sirit(const GcnRecompileInput *input, GcnRecompileOutput *output);
void gcn_recompile_output_destroy(GcnRecompileOutput *output);

/* Computes deterministic 64-bit FNV-1a hash of GCN shader bytecode + workgroup shape. */
uint64_t gcn_hash_compute_shader(const GcnRecompileInput *input);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_GCN_RECOMPILER_H */
