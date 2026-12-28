#ifndef MLB17_PM4_H
#define MLB17_PM4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AMD GCN / Liverpool PM4 packet types */
#define PM4_TYPE_0 0u
#define PM4_TYPE_2 2u
#define PM4_TYPE_3 3u

/* Key PM4 Type-3 opcodes */
#define PM4_IT_NOP                  0x10u
#define PM4_IT_SET_BASE             0x11u
#define PM4_IT_CLEAR_STATE          0x12u
#define PM4_IT_INDEX_BUFFER_SIZE    0x13u
#define PM4_IT_DISPATCH_DIRECT      0x15u
#define PM4_IT_DISPATCH_INDIRECT    0x16u
#define PM4_IT_DRAW_INDIRECT        0x24u
#define PM4_IT_DRAW_INDEX_INDIRECT  0x25u
#define PM4_IT_INDEX_BASE           0x26u
#define PM4_IT_DRAW_INDEX_2         0x27u
#define PM4_IT_DRAW_INDEX_OFFSET    0x29u
#define PM4_IT_INDEX_TYPE           0x2Au
#define PM4_IT_DRAW_INDEX_AUTO      0x2Du
#define PM4_IT_NUM_INSTANCES        0x2Fu
#define PM4_IT_WRITE_DATA           0x37u
#define PM4_IT_WAIT_REG_MEM         0x3Cu
#define PM4_IT_INDIRECT_BUFFER      0x3Fu
#define PM4_IT_PFP_SYNC_ME          0x42u
#define PM4_IT_EVENT_WRITE          0x46u
#define PM4_IT_EVENT_WRITE_EOP      0x47u
#define PM4_IT_EVENT_WRITE_EOS      0x48u
#define PM4_IT_RELEASE_MEM          0x49u
#define PM4_IT_DMA_DATA             0x50u
#define PM4_IT_ACQUIRE_MEM          0x58u
#define PM4_IT_SET_CONTEXT_REG      0x69u
#define PM4_IT_SET_SH_REG           0x76u
#define PM4_IT_SET_UCONFIG_REG      0x79u
#define PM4_IT_GET_LOD_STATS        0x8Eu

/* Register base offsets (in dword register indices) */
#define PM4_CONTEXT_REG_BASE 0x0A000u
#define PM4_SH_REG_BASE      0x02C00u
#define PM4_UCONFIG_REG_BASE 0x0C000u

    /* Named context register offsets (relative to 0x0A000) */
#define PM4_CTX_DB_RENDER_CONTROL       0x0000u
#define PM4_CTX_DB_DEPTH_VIEW           0x0002u
#define PM4_CTX_DB_HTILE_DATA_BASE      0x0005u
#define PM4_CTX_DB_STENCIL_CLEAR        0x000Au
#define PM4_CTX_DB_DEPTH_CLEAR          0x000Bu
#define PM4_CTX_PA_SC_SCREEN_SCISSOR_TL 0x000Cu
#define PM4_CTX_DB_Z_INFO               0x0010u
#define PM4_CTX_DB_STENCIL_INFO         0x0011u
#define PM4_CTX_DB_Z_READ_BASE          0x0012u
#define PM4_CTX_DB_STENCIL_READ_BASE    0x0013u
#define PM4_CTX_DB_Z_WRITE_BASE         0x0014u
#define PM4_CTX_DB_STENCIL_WRITE_BASE   0x0015u
#define PM4_CTX_DB_DEPTH_SIZE           0x0016u
#define PM4_CTX_PA_SC_WINDOW_SCISSOR_TL 0x0081u
#define PM4_CTX_CB_TARGET_MASK          0x008Eu
#define PM4_CTX_CB_SHADER_MASK          0x008Fu
#define PM4_CTX_VGT_INDX_OFFSET         0x0102u
#define PM4_CTX_CB_BLEND_RED            0x0105u
#define PM4_CTX_DB_STENCIL_CONTROL      0x010Bu
#define PM4_CTX_DB_STENCILREFMASK       0x010Cu
#define PM4_CTX_DB_STENCILREFMASK_BF    0x010Du
#define PM4_CTX_PA_CL_VPORT_XSCALE      0x010Fu
#define PM4_CTX_SPI_PS_INPUT_CNTL_0     0x0191u
#define PM4_CTX_SPI_VS_OUT_CONFIG       0x01B1u
#define PM4_CTX_SPI_PS_INPUT_ENA        0x01B3u
#define PM4_CTX_SPI_PS_IN_CONTROL       0x01B6u
#define PM4_CTX_SPI_SHADER_POS_FORMAT   0x01C3u
#define PM4_CTX_SPI_SHADER_COL_FORMAT   0x01C5u
#define PM4_CTX_CB_BLEND0_CONTROL       0x01E0u
#define PM4_CTX_DB_DEPTH_CONTROL        0x0200u
#define PM4_CTX_CB_COLOR_CONTROL        0x0202u
#define PM4_CTX_PA_CL_CLIP_CNTL         0x0204u
#define PM4_CTX_PA_SU_SC_MODE_CNTL      0x0205u
#define PM4_CTX_VGT_MULTI_PRIM_IB_RESET_EN 0x02A5u
#define PM4_CTX_DB_ALPHA_TO_MASK        0x02DCu
#define PM4_CTX_PA_SU_POLY_OFFSET_DB_FMT_CNTL 0x02DEu
#define PM4_CTX_PA_SU_POLY_OFFSET_CLAMP 0x02DFu
#define PM4_CTX_PA_SU_POLY_OFFSET_FRONT_SCALE 0x02E0u
#define PM4_CTX_CB_COLOR0_BASE          0x0318u
#define PM4_CTX_CB_COLOR1_BASE          0x0327u

/* Named SH register offsets (relative to 0x02C00) */
#define PM4_SH_SPI_SHADER_PGM_LO_PS     0x0008u
#define PM4_SH_SPI_SHADER_USER_DATA_PS_0 0x000Cu
#define PM4_SH_SPI_SHADER_USER_DATA_PS_8 0x0014u
#define PM4_SH_SPI_SHADER_PGM_LO_VS     0x0048u
#define PM4_SH_SPI_SHADER_USER_DATA_VS_0 0x004Cu
#define PM4_SH_COMPUTE_NUM_THREAD_X     0x0207u
#define PM4_SH_COMPUTE_PGM_LO           0x020Cu
#define PM4_SH_COMPUTE_PGM_RSRC1        0x0212u
#define PM4_SH_COMPUTE_USER_DATA_0      0x0240u

/* Named Uconfig register offsets (relative to 0x0C000) */
#define PM4_UCFG_VGT_PRIMITIVE_TYPE     0x0242u

/* Sentinel encoded by gnm_driver.c for PS4 embedded shaders */
#define PM4_EMBEDDED_SHADER_BASE        0xFFFFFFFFFF00ULL

#define PM4_PREFETCH_RING_SIZE          64u
#define PM4_RECENT_EOPS                 4u
#define PM4_ERR_CTX_DWORDS              16u

static inline uint32_t pm4_make_type3_header(uint32_t opcode, uint32_t body_dwords) {
    /* count field is (body_dwords - 1) stored in bits [29:16]; 0x3FFF encodes 0 body dwords. */
    uint32_t count = (body_dwords > 0) ? (body_dwords - 1u) : 0x3FFFu;
    return (PM4_TYPE_3 << 30) | ((count & 0x3FFFu) << 16) | ((opcode & 0xFFu) << 8);
}

static inline uint32_t pm4_make_type2_nop(void) {
    return (PM4_TYPE_2 << 30);
}

typedef struct Pm4ColorTarget {
    uint64_t base_addr;
    uint64_t cmask_addr;
    uint32_t pitch_px;
    uint32_t slice_tiles;
    uint32_t height_est;
    uint32_t data_format;
    uint32_t num_format;
    uint32_t comp_swap;
    uint32_t tile_mode;
    uint32_t info;
    uint32_t attrib;
    uint32_t clear_word0;
    uint32_t clear_word1;
    uint16_t slice_start;
    uint16_t slice_max;
    bool enabled;
} Pm4ColorTarget;

typedef struct Pm4Viewport {
    float xscale;
    float xoffset;
    float yscale;
    float yoffset;
    float zscale;
    float zoffset;
    bool valid;
} Pm4Viewport;

typedef struct Pm4Scissor {
    int32_t tl_x;
    int32_t tl_y;
    int32_t br_x;
    int32_t br_y;
} Pm4Scissor;

typedef struct Pm4ShaderStage {
    uint64_t code_addr;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t user_data[16];
    bool embedded;
    uint32_t embedded_id;
} Pm4ShaderStage;

typedef enum Pm4DrawKind {
    PM4_DRAW_INDEX_AUTO = 0,
    PM4_DRAW_INDEX_2 = 1,
    PM4_DRAW_INDEX_INDIRECT = 2,
    PM4_DRAW_INDIRECT = 3
} Pm4DrawKind;

typedef struct Pm4DrawInfo {
    Pm4DrawKind kind;
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t first_index;
    int32_t vertex_offset;
    uint32_t first_instance;
    uint64_t index_addr;
    uint64_t indirect_addr;
    uint32_t index_buffer_size;
    uint32_t index_type;
    uint32_t prim_type;
    Pm4ShaderStage vs;
    Pm4ShaderStage ps;
    Pm4ColorTarget cb[8];
    Pm4Viewport viewport;
    Pm4Scissor scissor;
    Pm4Scissor window_scissor;
    bool window_scissor_valid;
    uint32_t cb_color_control;
    uint32_t cb_target_mask;
    uint32_t cb_shader_mask;
    uint32_t cb_blend[8];
    float cb_blend_constants[4];
    uint8_t cb_clear_valid_mask;
    uint32_t db_render_control;
    uint32_t db_depth_control;
    uint32_t db_z_info;
    uint32_t db_stencil_info;
    uint32_t db_stencil_control;
    uint32_t db_stencil_refmask;
    uint32_t db_stencil_refmask_bf;
    uint64_t db_stencil_write_base;
    uint32_t db_alpha_to_mask;
    uint32_t db_depth_size;
    uint64_t db_z_write_base;
    uint64_t db_htile_base;
    float db_depth_clear;
    bool db_depth_clear_valid;
    uint32_t db_stencil_clear;
    uint16_t db_slice_start;
    uint16_t db_slice_max;
    float poly_offset_clamp;
    float poly_offset_front_scale;
    float poly_offset_front_offset;
    uint32_t pa_cl_clip_cntl;
    bool pa_cl_clip_cntl_valid;
    uint32_t pa_su_sc_mode_cntl;
    bool prim_restart_en;
    uint32_t spi_vs_out_config;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_in_control;
    uint32_t spi_shader_col_format;
    uint32_t spi_ps_input_cntl[32];
    uint32_t spi_ps_input_cntl_mask;
} Pm4DrawInfo;

typedef struct Pm4DispatchInfo {
    uint32_t group_x;
    uint32_t group_y;
    uint32_t group_z;
    uint32_t local_x;
    uint32_t local_y;
    uint32_t local_z;
    uint64_t indirect_addr;
    uint32_t indirect_body_cnt;
    uint32_t indirect_body0;
    uint32_t indirect_body1;
    uint64_t indirect_set_base[4];
    Pm4ShaderStage cs;
} Pm4DispatchInfo;

typedef struct Pm4ShaderPrefetch {
    uint64_t addr;
    uint32_t byte_size;
} Pm4ShaderPrefetch;

typedef struct Pm4Stats {
    uint64_t packets;
    uint64_t nops;
    uint64_t reg_writes;
    uint64_t draw_calls;
    uint64_t compute_dispatches;
    uint64_t eop_events;
    uint64_t eos_events;
    uint64_t acquire_mem_ops;
    uint64_t dma_transfers;
    uint64_t write_data_ops;
    uint64_t lod_stats_queries;
    uint64_t indirect_buffers;
    uint64_t unknown_opcodes;
    uint64_t stream_errors;
    uint64_t zero_pad_dwords;
    /* Phase 4.3 granular draw/context/SH accounting */
    uint64_t index_type_ops;
    uint64_t num_instances_ops;
    uint64_t ctx_reg_writes;
    uint64_t sh_reg_writes;
    uint64_t uconfig_reg_writes;
    uint64_t sh_ps_0c_writes;
    uint64_t sh_ps_14_writes;
    uint64_t sh_vs_4c_writes;
    uint64_t vs_binds;
    uint64_t ps_binds;
    uint64_t cs_binds;
    uint64_t dma_shader_prefetches;
} Pm4Stats;

typedef void (*Pm4CaptureFn)(void *udata, const uint32_t *dwords, size_t dword_count);
typedef void (*Pm4AnomalyFn)(void *udata,
                             const char *reason,
                             uint32_t hdr,
                             const uint32_t *dwords,
                             size_t pos,
                             size_t dword_count);
typedef bool (*Pm4IsMappedFn)(void *ctx, uintptr_t guest_addr, uint64_t size);
typedef void (*Pm4DrawFn)(void *udata, const Pm4DrawInfo *draw);
typedef void (*Pm4DispatchFn)(void *udata, const Pm4DispatchInfo *disp);
typedef void (*Pm4DmaFn)(void *udata, uint64_t src, uint64_t dst, uint32_t byte_cnt,
                         uint32_t src_sel, uint32_t dst_sel, uint32_t fill_data);
typedef void (*Pm4WriteDataFn)(void *udata, uint64_t addr, uint32_t byte_cnt);

typedef struct Pm4Callbacks {
    Pm4DrawFn on_draw;
    Pm4DispatchFn on_dispatch;
    Pm4DmaFn on_dma;
    Pm4WriteDataFn on_write_data;
    void *udata;
} Pm4Callbacks;

typedef struct Pm4EopRecord {
    uint64_t addr;
    uint64_t data;
} Pm4EopRecord;

typedef struct Pm4ErrRecord {
    int32_t rc;
    uint32_t hdr;
    uint32_t pos;
    uint32_t dw_count;
    uint32_t ctx_start;
    uint32_t ctx_len;
    uint32_t ctx[PM4_ERR_CTX_DWORDS];
} Pm4ErrRecord;

typedef struct Pm4Processor {
    uint32_t context_regs[1024];
    uint32_t sh_regs[1024];
    uint32_t uconfig_regs[1024];
    Pm4Stats stats;
    uint64_t last_eop_addr;
    uint64_t last_eop_data;
    Pm4EopRecord recent_eops[PM4_RECENT_EOPS];
    uint32_t recent_eop_head;
    int32_t last_err;
    uint32_t last_err_hdr;
    uint32_t last_err_pos;
    uint32_t last_err_dw;
    Pm4ErrRecord first_err;
    bool has_first_err;
    Pm4ErrRecord last_err_rec;
    uint32_t last_unknown_op;
    uint32_t last_unknown_hdr;
    uint32_t last_dispatch_x;
    uint32_t last_dispatch_y;
    uint32_t last_dispatch_z;
    uint32_t last_draw_verts;
    uint32_t last_draw_instances;
    uint32_t index_type;
    uint64_t set_base_addr[4];
    uint64_t compute_set_base_addr[4];
    uint64_t index_base_addr;
    uint32_t index_buffer_size;
    uint32_t spi_ps_input_cntl_mask;
    bool db_depth_clear_written;
    bool pa_cl_clip_cntl_written;
    bool window_scissor_written;
    uint8_t cb_clear_written_mask;
    bool execute_memory_ops;
    Pm4IsMappedFn is_mapped_fn;
    void *is_mapped_ctx;
    Pm4CaptureFn capture_fn;
    void *capture_udata;
    Pm4AnomalyFn anomaly_fn;
    void *anomaly_udata;
    Pm4Callbacks callbacks;
    Pm4ShaderPrefetch shader_prefetches[PM4_PREFETCH_RING_SIZE];
    uint32_t prefetch_head;
} Pm4Processor;

typedef enum Pm4Result {
    PM4_OK = 0,
    PM4_ERR_INVALID_ARG = -1,
    PM4_ERR_TRUNCATED = -2,
    PM4_ERR_INVALID_TYPE = -3
} Pm4Result;

void pm4_init(Pm4Processor *proc);
void pm4_set_capture_callback(Pm4Processor *proc, Pm4CaptureFn fn, void *udata);
void pm4_set_anomaly_callback(Pm4Processor *proc, Pm4AnomalyFn fn, void *udata);
void pm4_set_callbacks(Pm4Processor *proc, const Pm4Callbacks *cbs);
void pm4_set_mapping_callback(Pm4Processor *proc, Pm4IsMappedFn fn, void *ctx);
Pm4Result pm4_process_stream(Pm4Processor *proc, const uint32_t *dwords, size_t dword_count);
const char *pm4_opcode_name(uint32_t opcode);
uint32_t pm4_lookup_shader_prefetch(const Pm4Processor *proc, uint64_t addr);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_PM4_H */