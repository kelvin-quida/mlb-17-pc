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
#define PM4_IT_DISPATCH_DIRECT      0x15u
#define PM4_IT_DISPATCH_INDIRECT    0x16u
#define PM4_IT_DRAW_INDEX_INDIRECT  0x25u
#define PM4_IT_DRAW_INDEX_2         0x27u
#define PM4_IT_INDEX_TYPE           0x2Au
#define PM4_IT_DRAW_INDEX_AUTO      0x2Du
#define PM4_IT_NUM_INSTANCES        0x2Fu
#define PM4_IT_WRITE_DATA           0x37u
#define PM4_IT_WAIT_REG_MEM         0x3Cu
#define PM4_IT_INDIRECT_BUFFER      0x3Fu
#define PM4_IT_EVENT_WRITE          0x46u
#define PM4_IT_EVENT_WRITE_EOP      0x47u
#define PM4_IT_EVENT_WRITE_EOS      0x48u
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

static inline uint32_t pm4_make_type3_header(uint32_t opcode, uint32_t body_dwords) {
    /* count field is (body_dwords - 1) stored in bits [29:16] */
    uint32_t count = (body_dwords > 0) ? (body_dwords - 1u) : 0u;
    return (PM4_TYPE_3 << 30) | ((count & 0x3FFFu) << 16) | ((opcode & 0xFFu) << 8);
}

static inline uint32_t pm4_make_type2_nop(void) {
    return (PM4_TYPE_2 << 30);
}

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
} Pm4Stats;

typedef void (*Pm4CaptureFn)(void *udata, const uint32_t *dwords, size_t dword_count);

typedef struct Pm4Processor {
    uint32_t context_regs[1024];
    uint32_t sh_regs[512];
    uint32_t uconfig_regs[1024];
    Pm4Stats stats;
    uint64_t last_eop_addr;
    uint64_t last_eop_data;
    uint32_t last_dispatch_x;
    uint32_t last_dispatch_y;
    uint32_t last_dispatch_z;
    uint32_t last_draw_verts;
    uint32_t last_draw_instances;
    uint32_t index_type;
    bool execute_memory_ops;
    Pm4CaptureFn capture_fn;
    void *capture_udata;
} Pm4Processor;

typedef enum Pm4Result {
    PM4_OK = 0,
    PM4_ERR_INVALID_ARG = -1,
    PM4_ERR_TRUNCATED = -2,
    PM4_ERR_INVALID_TYPE = -3
} Pm4Result;

void pm4_init(Pm4Processor *proc);
void pm4_set_capture_callback(Pm4Processor *proc, Pm4CaptureFn fn, void *udata);
Pm4Result pm4_process_stream(Pm4Processor *proc, const uint32_t *dwords, size_t dword_count);
const char *pm4_opcode_name(uint32_t opcode);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_PM4_H */
