#ifndef MLB17_GCN_RECOMPILER_H
#define MLB17_GCN_RECOMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GCN_STAGE_MAX_SSBOS   16u
#define GCN_VS_SSBO_BASE      0u
#define GCN_PS_SSBO_BASE      16u
#define GCN_MAX_SSBO_BINDINGS 32u
#define GCN_STAGE_MAX_TEX     32u
#define GCN_VS_TEX_BASE       0u
#define GCN_PS_TEX_BASE       32u
#define GCN_MAX_TEX_BINDINGS  64u
#define GCN_MAX_STORAGE_IMGS  4u
#define GCN_CS_GDS_BINDING    (GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + GCN_MAX_STORAGE_IMGS)

typedef enum GcnStage {
    GCN_STAGE_VS = 0,
    GCN_STAGE_PS = 1,
    GCN_STAGE_CS = 2
} GcnStage;

typedef bool (*GcnIsMappedFn)(void *ctx, uintptr_t guest_addr, uint64_t size);

typedef struct GcnDescOrigin {
    uint8_t ind_depth;   /* 0=direct user_data, 1=*(ud[sg])+off0, 2=*(*(ud[sg])+off0)+off1, 3=shader_code_addr+off0 (s_getpc_b64) */
    uint8_t table_sgpr;  /* SGPR pair index in user_data[0..15] */
    uint32_t off0_bytes; /* first deref byte offset */
    uint32_t off1_bytes; /* second deref byte offset */
} GcnDescOrigin;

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
    uint32_t spi_shader_col_format;
    uint32_t spi_ps_input_cntl[32];
    uint32_t spi_ps_input_cntl_mask;
    int32_t embedded_id; /* -1 for real GCN bytecode, >= 0 for embedded PS4 shader */
    uint32_t max_params_hint; /* optional floor for VS outputs or PS inputs */
    bool gl_clip_space;
    bool emit_point_size;
    bool has_subgroup_quad;
    bool has_subgroup_shuffle;
    bool has_storage_img_write_no_fmt;
    uint32_t cs_local_x;
    uint32_t cs_local_y;
    uint32_t cs_local_z;
    uint32_t cs_rsrc2;
    uint32_t cs_max_lds_bytes;
    uint8_t mrt_num_type[8]; /* 0=float, 1=uint, 2=sint */
    bool suppress_color_exports;
    uint64_t tex_uint_mask;  /* bits 0..63: sampled tex slots binding UINT images */
    uint64_t tex_sint_mask;  /* bits 0..63: sampled tex slots binding SINT images */
    uint64_t tex_1d_mask;    /* bits 0..63: sampled tex slots whose T# is 1D / 1D_ARRAY (ttype 8 or 12) */
    uint64_t tex_3d_mask;    /* bits 0..63: sampled tex slots whose T# is 3D (ttype 10) */
    uint64_t tex_cube_mask;  /* bits 0..63: sampled tex slots whose T# is CUBE (ttype 11) */
    uint64_t tex_cmp_mask;   /* bits 0..63: sampled tex slots with valid tex_cmp_func[slot] */
    uint64_t tex_dref_mask;  /* bits 0..63: sampled tex slots backed by depth format (OpImageSampleDref*) */
    uint8_t tex_cmp_func[GCN_MAX_TEX_BINDINGS]; /* AMD DepthCompare 0..7 from ssharp[0] bits [14:12] */
    uint32_t simg_uint_mask; /* bits 0..3: CS storage image slots binding UINT images */
    uint32_t simg_sint_mask; /* bits 0..3: CS storage image slots binding SINT images */
    uint32_t simg_3d_mask;   /* bits 0..3: CS storage image slots binding 3D images (ttype 10) */
} GcnGraphicsRecompileInput;

typedef struct GcnGraphicsRecompileOutput {
    uint32_t *spv_words;
    size_t spv_word_count;
    uint64_t shader_hash;
    uint32_t instruction_count;
    uint32_t unsupported_ops;
    uint32_t used_buffers_mask; /* Set 0 bindings 0..15 (VS/CS: 0..7, PS: 8..15) */
    uint32_t buf_sgpr_base[GCN_MAX_SSBO_BINDINGS];
    bool buf_is_ptr[GCN_MAX_SSBO_BINDINGS]; /* true = 64-bit pointer (s_load), false = V#/C# */
    bool buf_is_writable[GCN_MAX_SSBO_BINDINGS];
    bool buf_is_indirect[GCN_MAX_SSBO_BINDINGS];
    uint32_t buf_indirect_dw_off[GCN_MAX_SSBO_BINDINGS];
    GcnDescOrigin buf_origin[GCN_MAX_SSBO_BINDINGS];
    uint64_t used_textures_mask; /* Set 0 bindings 32..95 (VS/CS: 0..31, PS: 32..63) */
    uint32_t tex_sgpr_base[GCN_MAX_TEX_BINDINGS];
    uint32_t samp_sgpr_base[GCN_MAX_TEX_BINDINGS];
    bool tex_is_indirect[GCN_MAX_TEX_BINDINGS];
    uint32_t tex_indirect_dw_off[GCN_MAX_TEX_BINDINGS];
    bool samp_is_indirect[GCN_MAX_TEX_BINDINGS];
    uint32_t samp_indirect_dw_off[GCN_MAX_TEX_BINDINGS];
    bool tex_is_array[GCN_MAX_TEX_BINDINGS];
    bool tex_is_3d[GCN_MAX_TEX_BINDINGS];
    uint64_t used_cmp_textures_mask; /* bits 0..63: sampled tex slots used by depth-compare MIMG */
    uint64_t used_dref_textures_mask; /* bits 0..63: sampled tex slots using hardware OpImageSampleDref* */
    GcnDescOrigin tex_origin[GCN_MAX_TEX_BINDINGS];
    GcnDescOrigin samp_origin[GCN_MAX_TEX_BINDINGS];
    uint32_t used_storage_imgs_mask; /* CS Set 0 bindings 24..27 */
    uint32_t simg_sgpr_base[GCN_MAX_STORAGE_IMGS];
    bool simg_is_indirect[GCN_MAX_STORAGE_IMGS];
    uint32_t simg_indirect_dw_off[GCN_MAX_STORAGE_IMGS];
    bool simg_is_array[GCN_MAX_STORAGE_IMGS];
    bool simg_is_3d[GCN_MAX_STORAGE_IMGS];
    GcnDescOrigin simg_origin[GCN_MAX_STORAGE_IMGS];
    uint32_t exported_mrt_mask;
    bool exports_depth;
    bool uses_gds;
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

/* Emits a 1-thread SPIR-V 1.3 compute shader that clamps GPU-written indirect dispatch/draw args
 * into a 32-byte destination slot, falling back to CPU-supplied values if implausible. */
bool gcn_emit_indirect_clamp_cs_sirit(GcnRecompileOutput *output);

/* Computes deterministic 64-bit FNV-1a hash of GCN shader bytecode + workgroup shape. */
uint64_t gcn_hash_compute_shader(const GcnRecompileInput *input);

/* Computes deterministic 64-bit FNV-1a hash of a graphics shader stage input. */
uint64_t gcn_hash_graphics_shader(const GcnGraphicsRecompileInput *input);

#define GCN_MAX_STATIC_VSHARP_SITES 32u

typedef struct GcnShaderStaticMeta {
    uint64_t code_hash;
    uint32_t dword_count;
    uint32_t used_attr_mask;
    uint32_t vsharp_site_count;
    GcnDescOrigin vsharp_sites[GCN_MAX_STATIC_VSHARP_SITES];
    uint8_t has_br;
    uint8_t has_swappc;
    uint8_t swappc_sgpr;
    uint8_t overflowed;
} GcnShaderStaticMeta;

/* Pre-analyzes immutable GCN bytecode metadata once per guest shader address. */
bool gcn_analyze_shader_static_meta(const uint32_t *code,
                                    size_t dword_count,
                                    GcnShaderStaticMeta *out);

/* Fast graphics/compute shader hash using pre-analyzed GcnShaderStaticMeta. */
uint64_t gcn_hash_graphics_shader_fast(const GcnGraphicsRecompileInput *input,
                                       const GcnShaderStaticMeta *meta);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_GCN_RECOMPILER_H */