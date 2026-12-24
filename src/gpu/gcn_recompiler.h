#ifndef MLB17_GCN_RECOMPILER_H
#define MLB17_GCN_RECOMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GCN_STAGE_MAX_SSBOS   8u
#define GCN_VS_SSBO_BASE      0u
#define GCN_PS_SSBO_BASE      8u
#define GCN_MAX_SSBO_BINDINGS 16u
#define GCN_MAX_TEX_BINDINGS  8u

typedef enum GcnStage {
    GCN_STAGE_VS = 0,
    GCN_STAGE_PS = 1,
    GCN_STAGE_CS = 2
} GcnStage;

typedef bool (*GcnIsMappedFn)(void *ctx, uintptr_t guest_addr, uint64_t size);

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

typedef struct GcnGraphicsRecompileInput {
    GcnStage stage;
    const uint32_t *code;
    size_t dword_count;
    uint32_t user_data[16];
    GcnIsMappedFn is_mapped_fn;
    void *is_mapped_ctx;
    uint32_t spi_ps_input_ena;
    uint32_t spi_vs_out_config;
    int32_t embedded_id; /* -1 for real GCN bytecode, >= 0 for embedded PS4 shader */
    uint32_t max_params_hint; /* optional floor for VS outputs or PS inputs */
} GcnGraphicsRecompileInput;

typedef struct GcnGraphicsRecompileOutput {
    uint32_t *spv_words;
    size_t spv_word_count;
    uint64_t shader_hash;
    uint32_t instruction_count;
    uint32_t unsupported_ops;
    uint32_t used_buffers_mask; /* bits 0..3 -> Set 0 bindings 0..3 (VS: 0..1, PS: 2..3) */
    uint32_t buf_sgpr_base[GCN_MAX_SSBO_BINDINGS];
    bool buf_is_ptr[GCN_MAX_SSBO_BINDINGS]; /* true = 64-bit pointer (s_load), false = V#/C# */
    bool buf_is_indirect[GCN_MAX_SSBO_BINDINGS];
    uint32_t buf_indirect_dw_off[GCN_MAX_SSBO_BINDINGS];
    uint32_t used_textures_mask; /* bits 0..3 -> Set 0 bindings 4..7 */
    uint32_t tex_sgpr_base[GCN_MAX_TEX_BINDINGS];
    uint32_t samp_sgpr_base[GCN_MAX_TEX_BINDINGS];
    bool tex_is_indirect[GCN_MAX_TEX_BINDINGS];
    uint32_t tex_indirect_dw_off[GCN_MAX_TEX_BINDINGS];
    bool samp_is_indirect[GCN_MAX_TEX_BINDINGS];
    uint32_t samp_indirect_dw_off[GCN_MAX_TEX_BINDINGS];
    uint32_t num_params_out; /* VS: highest param location + 1 */
    uint32_t num_params_in;  /* PS: highest param location + 1 */
    char error[128];
} GcnGraphicsRecompileOutput;

/* Recompiles a GCN (GFX7) compute kernel into validated SPIR-V 1.3 using Sirit. */
bool gcn_recompile_cs_sirit(const GcnRecompileInput *input, GcnRecompileOutput *output);
void gcn_recompile_output_destroy(GcnRecompileOutput *output);

/* Recompiles a GCN (GFX7) VS/PS (or embedded PS4 shader) into validated SPIR-V 1.3 using Sirit. */
bool gcn_recompile_graphics_sirit(const GcnGraphicsRecompileInput *input,
                                  GcnGraphicsRecompileOutput *output);
void gcn_graphics_output_destroy(GcnGraphicsRecompileOutput *output);

/* Emits a SPIR-V 1.3 Geometry Shader converting 3-vertex DI_PT_RECTLIST into a 4-vertex strip. */
bool gcn_emit_rectlist_gs_sirit(uint32_t num_params, GcnRecompileOutput *output);

/* Computes deterministic 64-bit FNV-1a hash of GCN shader bytecode + workgroup shape. */
uint64_t gcn_hash_compute_shader(const GcnRecompileInput *input);

/* Computes deterministic 64-bit FNV-1a hash of a graphics shader stage input. */
uint64_t gcn_hash_graphics_shader(const GcnGraphicsRecompileInput *input);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_GCN_RECOMPILER_H */