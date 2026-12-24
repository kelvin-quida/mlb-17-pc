#include "gpu/pm4.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"

#include <string.h>

void pm4_init(Pm4Processor *proc) {
    if (!proc) return;
    memset(proc, 0, sizeof(*proc));
}

const char *pm4_opcode_name(uint32_t opcode) {
    switch (opcode) {
    case PM4_IT_NOP:                 return "IT_NOP";
    case PM4_IT_INDIRECT_BUFFER:     return "IT_INDIRECT_BUFFER";
    case PM4_IT_WAIT_REG_MEM:        return "IT_WAIT_REG_MEM";
    case PM4_IT_WRITE_DATA:          return "IT_WRITE_DATA";
    case PM4_IT_DRAW_INDEX_AUTO:     return "IT_DRAW_INDEX_AUTO";
    case PM4_IT_DRAW_INDEX_2:        return "IT_DRAW_INDEX_2";
    case PM4_IT_DRAW_INDEX_INDIRECT: return "IT_DRAW_INDEX_INDIRECT";
    case PM4_IT_DISPATCH_DIRECT:     return "IT_DISPATCH_DIRECT";
    case PM4_IT_DISPATCH_INDIRECT:   return "IT_DISPATCH_INDIRECT";
    case PM4_IT_EVENT_WRITE:         return "IT_EVENT_WRITE";
    case PM4_IT_EVENT_WRITE_EOP:     return "IT_EVENT_WRITE_EOP";
    case PM4_IT_DMA_DATA:            return "IT_DMA_DATA";
    case PM4_IT_SET_CONTEXT_REG:     return "IT_SET_CONTEXT_REG";
    case PM4_IT_SET_SH_REG:          return "IT_SET_SH_REG";
    case PM4_IT_SET_UCONFIG_REG:     return "IT_SET_UCONFIG_REG";
    case PM4_IT_GET_LOD_STATS:       return "IT_GET_LOD_STATS";
    default:                         return "IT_UNKNOWN";
    }
}

static void write_reg_range(uint32_t *bank, size_t bank_cap, uint32_t reg_off,
                            const uint32_t *vals, size_t count, Pm4Stats *st) {
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (size_t)reg_off + i;
        if (idx < bank_cap) {
            bank[idx] = vals[i];
        }
        st->reg_writes++;
    }
}

Pm4Result pm4_process_stream(Pm4Processor *proc, const uint32_t *dwords, size_t dword_count) {
    if (!proc || (!dwords && dword_count > 0)) return PM4_ERR_INVALID_ARG;
    uint64_t t0 = PROF_TIME_NOW();
    uint64_t start_pkts = proc->stats.packets;
    (void)t0;
    (void)start_pkts;

    size_t pos = 0;
    while (pos < dword_count) {
        uint32_t hdr = dwords[pos];
        uint32_t type = (hdr >> 30) & 3u;

        if (type == PM4_TYPE_2) {
            proc->stats.packets++;
            proc->stats.nops++;
            pos++;
            continue;
        }

        if (type == PM4_TYPE_0) {
            uint32_t count = ((hdr >> 16) & 0x3FFFu) + 1u;
            if (pos + 1u + count > dword_count) return PM4_ERR_TRUNCATED;
            proc->stats.packets++;
            proc->stats.reg_writes += count;
            pos += 1u + count;
            continue;
        }

        if (type != PM4_TYPE_3) {
            return PM4_ERR_INVALID_TYPE;
        }

        uint32_t opcode = (hdr >> 8) & 0xFFu;
        uint32_t body_count = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (pos + 1u + body_count > dword_count) {
            return PM4_ERR_TRUNCATED;
        }

        const uint32_t *body = dwords + pos + 1u;
        proc->stats.packets++;
        PROF_BREADCRUMB(0, opcode, 0, (uint64_t)pos, pm4_opcode_name(opcode));

        switch (opcode) {
        case PM4_IT_NOP:
            proc->stats.nops++;
            break;
        case PM4_IT_SET_CONTEXT_REG:
            if (body_count >= 1) {
                write_reg_range(proc->context_regs, 1024, body[0] & 0xFFFFu,
                                body + 1, body_count - 1u, &proc->stats);
            }
            break;
        case PM4_IT_SET_SH_REG:
            if (body_count >= 1) {
                write_reg_range(proc->sh_regs, 512, body[0] & 0xFFFFu,
                                body + 1, body_count - 1u, &proc->stats);
            }
            break;
        case PM4_IT_SET_UCONFIG_REG:
            if (body_count >= 1) {
                write_reg_range(proc->uconfig_regs, 1024, body[0] & 0xFFFFu,
                                body + 1, body_count - 1u, &proc->stats);
            }
            break;
        case PM4_IT_DRAW_INDEX_AUTO:
            if (body_count < 2) return PM4_ERR_TRUNCATED;
            proc->last_draw_verts = body[0];
            proc->last_draw_instances = body[1];
            proc->stats.draw_calls++;
            PROF_ADD_DRAW(1);
            break;
        case PM4_IT_DRAW_INDEX_2:
            if (body_count < 5) return PM4_ERR_TRUNCATED;
            proc->last_draw_verts = body[3];
            proc->stats.draw_calls++;
            PROF_ADD_DRAW(1);
            break;
        case PM4_IT_DRAW_INDEX_INDIRECT:
            proc->stats.draw_calls++;
            PROF_ADD_DRAW(1);
            break;
        case PM4_IT_DISPATCH_DIRECT:
            if (body_count < 3) return PM4_ERR_TRUNCATED;
            proc->last_dispatch_x = body[0];
            proc->last_dispatch_y = body[1];
            proc->last_dispatch_z = body[2];
            proc->stats.compute_dispatches++;
            PROF_ADD_DISPATCH(1);
            break;
        case PM4_IT_DISPATCH_INDIRECT:
            proc->stats.compute_dispatches++;
            PROF_ADD_DISPATCH(1);
            break;
        case PM4_IT_EVENT_WRITE_EOP:
            if (body_count < 5) return PM4_ERR_TRUNCATED;
            proc->last_eop_addr = (uint64_t)body[1] | ((uint64_t)(body[2] & 0xFFFFu) << 32);
            proc->last_eop_data = (uint64_t)body[3] | ((uint64_t)body[4] << 32);
            proc->stats.eop_events++;
            break;
        case PM4_IT_WRITE_DATA:
            proc->stats.write_data_ops++;
            break;
        case PM4_IT_DMA_DATA:
            proc->stats.dma_transfers++;
            break;
        case PM4_IT_GET_LOD_STATS:
            proc->stats.lod_stats_queries++;
            break;
        case PM4_IT_INDIRECT_BUFFER:
            proc->stats.indirect_buffers++;
            break;
        case PM4_IT_EVENT_WRITE:
        case PM4_IT_WAIT_REG_MEM:
            break;
        default:
            proc->stats.unknown_opcodes++;
            LOG_DEBUG_MSG(LOG_CAT_PM4, "Unhandled PM4 Type-3 opcode=0x%02x words=%u",
                          opcode, body_count);
            break;
        }

        pos += 1u + body_count;
    }

    PROF_ADD_PM4(proc->stats.packets - start_pkts, PROF_TIME_NOW() - t0);
    return PM4_OK;
}
