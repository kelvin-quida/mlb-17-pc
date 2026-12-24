#include "gpu/pm4.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"

#include <string.h>

void pm4_init(Pm4Processor *proc) {
    if (!proc) return;
    memset(proc, 0, sizeof(*proc));
    proc->last_draw_instances = 1u;
}

void pm4_set_capture_callback(Pm4Processor *proc, Pm4CaptureFn fn, void *udata) {
    if (!proc) return;
    proc->capture_fn = fn;
    proc->capture_udata = udata;
}

void pm4_set_callbacks(Pm4Processor *proc, const Pm4Callbacks *cbs) {
    if (!proc) return;
    if (cbs) {
        proc->callbacks = *cbs;
    } else {
        memset(&proc->callbacks, 0, sizeof(proc->callbacks));
    }
}

uint32_t pm4_lookup_shader_prefetch(const Pm4Processor *proc, uint64_t addr) {
    if (!proc || addr == 0u) return 0u;
    for (uint32_t i = 0; i < PM4_PREFETCH_RING_SIZE; ++i) {
        uint32_t idx = (proc->prefetch_head + PM4_PREFETCH_RING_SIZE - 1u - i) % PM4_PREFETCH_RING_SIZE;
        if (proc->shader_prefetches[idx].addr == addr) {
            return proc->shader_prefetches[idx].byte_size;
        }
    }
    return 0u;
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
    case PM4_IT_INDEX_TYPE:          return "IT_INDEX_TYPE";
    case PM4_IT_NUM_INSTANCES:       return "IT_NUM_INSTANCES";
    case PM4_IT_DISPATCH_DIRECT:     return "IT_DISPATCH_DIRECT";
    case PM4_IT_DISPATCH_INDIRECT:   return "IT_DISPATCH_INDIRECT";
    case PM4_IT_EVENT_WRITE:         return "IT_EVENT_WRITE";
    case PM4_IT_EVENT_WRITE_EOP:     return "IT_EVENT_WRITE_EOP";
    case PM4_IT_EVENT_WRITE_EOS:     return "IT_EVENT_WRITE_EOS";
    case PM4_IT_ACQUIRE_MEM:         return "IT_ACQUIRE_MEM";
    case PM4_IT_DMA_DATA:            return "IT_DMA_DATA";
    case PM4_IT_SET_CONTEXT_REG:     return "IT_SET_CONTEXT_REG";
    case PM4_IT_SET_SH_REG:          return "IT_SET_SH_REG";
    case PM4_IT_SET_UCONFIG_REG:     return "IT_SET_UCONFIG_REG";
    case PM4_IT_GET_LOD_STATS:       return "IT_GET_LOD_STATS";
    default:                         return "IT_UNKNOWN";
    }
}

static bool range_overlaps(uint32_t start, uint32_t count, uint32_t reg) {
    return reg >= start && reg < start + count;
}

static float u32_as_f32(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void decode_color_target(const uint32_t *ctx_regs, uint32_t base_off, Pm4ColorTarget *out) {
    memset(out, 0, sizeof(*out));
    const uint32_t *cb = ctx_regs + base_off;
    uint64_t base_addr = (uint64_t)cb[0] << 8;
    uint32_t pitch_tile_max = cb[1] & 0x7FFu;
    uint32_t slice_tile_max = cb[2] & 0x3FFFFFu;
    uint32_t info = cb[4];
    uint32_t attrib = cb[5];
    uint32_t pitch_px = (pitch_tile_max + 1u) * 8u;
    uint32_t total_px = (slice_tile_max + 1u) * 64u;
    uint32_t height_est = (pitch_px > 0u) ? (total_px / pitch_px) : 0u;

    out->base_addr = base_addr;
    out->cmask_addr = (uint64_t)cb[7] << 8;
    out->pitch_px = pitch_px;
    out->slice_tiles = slice_tile_max + 1u;
    out->height_est = height_est;
    out->data_format = (info >> 2) & 0x1Fu;
    out->num_format = (info >> 8) & 0x7u;
    out->comp_swap = (info >> 11) & 0x3u;
    out->tile_mode = attrib & 0x1Fu;
    out->info = info;
    out->attrib = attrib;
    out->enabled = (base_addr >= 0x10000ULL && out->data_format != 0u && pitch_px > 0u);
}

static void decode_shader_stage(const uint32_t *sh_regs,
                                uint32_t pgm_off,
                                uint32_t ud_off,
                                Pm4ShaderStage *out) {
    memset(out, 0, sizeof(*out));
    uint32_t lo = sh_regs[pgm_off + 0u];
    uint32_t hi = sh_regs[pgm_off + 1u];
    out->rsrc1 = sh_regs[pgm_off + 2u];
    out->rsrc2 = sh_regs[pgm_off + 3u];
    for (uint32_t i = 0; i < 16u; ++i) {
        if (ud_off + i < 1024u) {
            out->user_data[i] = sh_regs[ud_off + i];
        }
    }
    if ((lo & 0xFFFFFF00u) == 0xFFFFFF00u && hi == 0xFFu) {
        out->embedded = true;
        out->embedded_id = lo & 0xFFu;
        out->code_addr = PM4_EMBEDDED_SHADER_BASE | (uint64_t)(lo & 0xFFu);
    } else {
        out->code_addr = ((uint64_t)lo << 8) | ((uint64_t)(hi & 0xFFu) << 40);
    }
}

static void decode_draw_info(const Pm4Processor *proc,
                             Pm4DrawKind kind,
                             uint32_t index_count,
                             uint64_t index_addr,
                             Pm4DrawInfo *out) {
    memset(out, 0, sizeof(*out));
    out->kind = kind;
    out->index_count = index_count;
    out->instance_count = proc->last_draw_instances ? proc->last_draw_instances : 1u;
    out->index_addr = index_addr;
    out->index_type = proc->index_type;
    out->prim_type = proc->uconfig_regs[PM4_UCFG_VGT_PRIMITIVE_TYPE] & 0x3Fu;

    decode_shader_stage(proc->sh_regs, PM4_SH_SPI_SHADER_PGM_LO_VS,
                        PM4_SH_SPI_SHADER_USER_DATA_VS_0, &out->vs);
    decode_shader_stage(proc->sh_regs, PM4_SH_SPI_SHADER_PGM_LO_PS,
                        PM4_SH_SPI_SHADER_USER_DATA_PS_0, &out->ps);

    decode_color_target(proc->context_regs, PM4_CTX_CB_COLOR0_BASE, &out->cb[0]);
    decode_color_target(proc->context_regs, PM4_CTX_CB_COLOR1_BASE, &out->cb[1]);

    out->viewport.xscale = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 0u]);
    out->viewport.xoffset = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 1u]);
    out->viewport.yscale = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 2u]);
    out->viewport.yoffset = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 3u]);
    out->viewport.zscale = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 4u]);
    out->viewport.zoffset = u32_as_f32(proc->context_regs[PM4_CTX_PA_CL_VPORT_XSCALE + 5u]);
    out->viewport.valid = (out->viewport.xscale != 0.0f && out->viewport.yscale != 0.0f);

    uint32_t tl = proc->context_regs[PM4_CTX_PA_SC_SCREEN_SCISSOR_TL + 0u];
    uint32_t br = proc->context_regs[PM4_CTX_PA_SC_SCREEN_SCISSOR_TL + 1u];
    out->scissor.tl_x = (int32_t)(tl & 0x7FFFu);
    out->scissor.tl_y = (int32_t)((tl >> 16) & 0x7FFFu);
    out->scissor.br_x = (int32_t)(br & 0x7FFFu);
    out->scissor.br_y = (int32_t)((br >> 16) & 0x7FFFu);

    out->cb_color_control = proc->context_regs[PM4_CTX_CB_COLOR_CONTROL];
    out->cb_target_mask = proc->context_regs[PM4_CTX_CB_TARGET_MASK];
    out->cb_shader_mask = proc->context_regs[PM4_CTX_CB_SHADER_MASK];
    out->cb_blend0 = proc->context_regs[PM4_CTX_CB_BLEND0_CONTROL];
    out->db_depth_control = proc->context_regs[PM4_CTX_DB_DEPTH_CONTROL];
    out->db_z_info = proc->context_regs[PM4_CTX_DB_Z_INFO];
    out->db_z_write_base = (uint64_t)proc->context_regs[PM4_CTX_DB_Z_WRITE_BASE] << 8;
    out->db_htile_base = (uint64_t)proc->context_regs[PM4_CTX_DB_HTILE_DATA_BASE] << 8;
    out->spi_vs_out_config = proc->context_regs[PM4_CTX_SPI_VS_OUT_CONFIG];
    out->spi_ps_input_ena = proc->context_regs[PM4_CTX_SPI_PS_INPUT_ENA];
    out->spi_ps_in_control = proc->context_regs[PM4_CTX_SPI_PS_IN_CONTROL];
    out->spi_shader_col_format = proc->context_regs[PM4_CTX_SPI_SHADER_COL_FORMAT];
}

static void decode_dispatch_info(const Pm4Processor *proc,
                                 uint32_t gx, uint32_t gy, uint32_t gz,
                                 Pm4DispatchInfo *out) {
    memset(out, 0, sizeof(*out));
    out->group_x = gx;
    out->group_y = gy;
    out->group_z = gz;
    out->local_x = proc->sh_regs[PM4_SH_COMPUTE_NUM_THREAD_X + 0u] & 0xFFFFu;
    out->local_y = proc->sh_regs[PM4_SH_COMPUTE_NUM_THREAD_X + 1u] & 0xFFFFu;
    out->local_z = proc->sh_regs[PM4_SH_COMPUTE_NUM_THREAD_X + 2u] & 0xFFFFu;
    if (out->local_x == 0u) out->local_x = 64u;
    if (out->local_y == 0u) out->local_y = 1u;
    if (out->local_z == 0u) out->local_z = 1u;

    uint32_t lo = proc->sh_regs[PM4_SH_COMPUTE_PGM_LO + 0u];
    uint32_t hi = proc->sh_regs[PM4_SH_COMPUTE_PGM_LO + 1u];
    out->cs.code_addr = ((uint64_t)lo << 8) | ((uint64_t)(hi & 0xFFu) << 40);
    out->cs.rsrc1 = proc->sh_regs[PM4_SH_COMPUTE_PGM_RSRC1 + 0u];
    out->cs.rsrc2 = proc->sh_regs[PM4_SH_COMPUTE_PGM_RSRC1 + 1u];
    for (uint32_t i = 0; i < 16u; ++i) {
        out->cs.user_data[i] = proc->sh_regs[PM4_SH_COMPUTE_USER_DATA_0 + i];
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

static Pm4Result pm4_process_stream_depth(Pm4Processor *proc,
                                          const uint32_t *dwords,
                                          size_t dword_count,
                                          int depth) {
    if (!proc || (!dwords && dword_count > 0)) return PM4_ERR_INVALID_ARG;
    if (depth > 8) return PM4_ERR_INVALID_ARG;
    if (depth == 0 && proc->capture_fn && dwords && dword_count > 0) {
        proc->capture_fn(proc->capture_udata, dwords, dword_count);
    }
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
                uint32_t reg = body[0] & 0xFFFFu;
                uint32_t val_cnt = body_count - 1u;
                write_reg_range(proc->context_regs, 1024, reg, body + 1, val_cnt, &proc->stats);
                proc->stats.ctx_reg_writes += val_cnt;
            }
            break;
        case PM4_IT_SET_SH_REG:
            if (body_count >= 1) {
                uint32_t reg = body[0] & 0xFFFFu;
                uint32_t val_cnt = body_count - 1u;
                write_reg_range(proc->sh_regs, 1024, reg, body + 1, val_cnt, &proc->stats);
                proc->stats.sh_reg_writes += val_cnt;
                if (range_overlaps(reg, val_cnt, PM4_SH_SPI_SHADER_USER_DATA_PS_0)) {
                    proc->stats.sh_ps_0c_writes++;
                }
                if (range_overlaps(reg, val_cnt, PM4_SH_SPI_SHADER_USER_DATA_PS_8)) {
                    proc->stats.sh_ps_14_writes++;
                }
                if (range_overlaps(reg, val_cnt, PM4_SH_SPI_SHADER_USER_DATA_VS_0)) {
                    proc->stats.sh_vs_4c_writes++;
                }
                if (range_overlaps(reg, val_cnt, PM4_SH_SPI_SHADER_PGM_LO_PS)) {
                    proc->stats.ps_binds++;
                }
                if (range_overlaps(reg, val_cnt, PM4_SH_SPI_SHADER_PGM_LO_VS)) {
                    proc->stats.vs_binds++;
                }
                if (range_overlaps(reg, val_cnt, PM4_SH_COMPUTE_PGM_LO)) {
                    proc->stats.cs_binds++;
                }
            }
            break;
        case PM4_IT_SET_UCONFIG_REG:
            if (body_count >= 1) {
                uint32_t reg = body[0] & 0xFFFFu;
                uint32_t val_cnt = body_count - 1u;
                write_reg_range(proc->uconfig_regs, 1024, reg, body + 1, val_cnt, &proc->stats);
                proc->stats.uconfig_reg_writes += val_cnt;
            }
            break;
        case PM4_IT_DRAW_INDEX_AUTO:
            if (body_count < 2) return PM4_ERR_TRUNCATED;
            proc->last_draw_verts = body[0];
            if (proc->last_draw_instances == 0u) proc->last_draw_instances = 1u;
            proc->stats.draw_calls++;
            PROF_ADD_DRAW(1);
            if (proc->callbacks.on_draw) {
                Pm4DrawInfo info;
                decode_draw_info(proc, PM4_DRAW_INDEX_AUTO, body[0], 0u, &info);
                proc->callbacks.on_draw(proc->callbacks.udata, &info);
            }
            break;
        case PM4_IT_DRAW_INDEX_2:
            if (body_count < 5) return PM4_ERR_TRUNCATED;
            {
                uint64_t idx_addr = (uint64_t)body[1] | ((uint64_t)(body[2] & 0xFFFFu) << 32);
                proc->last_draw_verts = body[3];
                proc->stats.draw_calls++;
                PROF_ADD_DRAW(1);
                if (proc->callbacks.on_draw) {
                    Pm4DrawInfo info;
                    decode_draw_info(proc, PM4_DRAW_INDEX_2, body[3], idx_addr, &info);
                    proc->callbacks.on_draw(proc->callbacks.udata, &info);
                }
            }
            break;
        case PM4_IT_DRAW_INDEX_INDIRECT:
            proc->stats.draw_calls++;
            PROF_ADD_DRAW(1);
            if (proc->callbacks.on_draw) {
                Pm4DrawInfo info;
                decode_draw_info(proc, PM4_DRAW_INDEX_INDIRECT, 0u, 0u, &info);
                proc->callbacks.on_draw(proc->callbacks.udata, &info);
            }
            break;
        case PM4_IT_INDEX_TYPE:
            if (body_count >= 1) proc->index_type = body[0];
            proc->stats.index_type_ops++;
            break;
        case PM4_IT_NUM_INSTANCES:
            if (body_count >= 1) proc->last_draw_instances = body[0] ? body[0] : 1u;
            proc->stats.num_instances_ops++;
            break;
        case PM4_IT_DISPATCH_DIRECT:
            if (body_count < 3) return PM4_ERR_TRUNCATED;
            proc->last_dispatch_x = body[0];
            proc->last_dispatch_y = body[1];
            proc->last_dispatch_z = body[2];
            proc->stats.compute_dispatches++;
            PROF_ADD_DISPATCH(1);
            if (proc->callbacks.on_dispatch) {
                Pm4DispatchInfo dinfo;
                decode_dispatch_info(proc, body[0], body[1], body[2], &dinfo);
                proc->callbacks.on_dispatch(proc->callbacks.udata, &dinfo);
            }
            break;
        case PM4_IT_DISPATCH_INDIRECT:
            proc->stats.compute_dispatches++;
            PROF_ADD_DISPATCH(1);
            break;
        case PM4_IT_EVENT_WRITE_EOP:
            if (body_count < 5) return PM4_ERR_TRUNCATED;
            {
                uint64_t addr = (uint64_t)(body[1] & ~3u) |
                                ((uint64_t)(body[2] & 0xFFFFu) << 32);
                uint32_t data_sel = (body[2] >> 29) & 7u;
                uint64_t data = (uint64_t)body[3] | ((uint64_t)body[4] << 32);
                proc->last_eop_addr = addr;
                proc->last_eop_data = data;
                proc->stats.eop_events++;
                if (proc->execute_memory_ops && addr >= 0x10000ULL) {
                    if (data_sel == 1u) {
                        *(volatile uint32_t *)(uintptr_t)addr = body[3];
                    } else if (data_sel == 2u) {
                        *(volatile uint64_t *)(uintptr_t)addr = data;
                    } else if (data_sel == 3u) {
                        *(volatile uint64_t *)(uintptr_t)addr = plat_tsc_read();
                    } else if (data_sel == 4u) {
                        *(volatile uint64_t *)(uintptr_t)addr = plat_time_ns();
                    }
                }
            }
            break;
        case PM4_IT_EVENT_WRITE_EOS:
            if (body_count < 4) return PM4_ERR_TRUNCATED;
            {
                /* AMD GCN EVENT_WRITE_EOS encodes a 40-bit GPU VA (addr_hi = bits [7:0]). */
                uint64_t addr = (uint64_t)(body[1] & ~3u) |
                                ((uint64_t)(body[2] & 0xFFu) << 32);
                uint32_t cmd = (body[2] >> 29) & 7u;
                proc->stats.eos_events++;
                if (proc->execute_memory_ops && addr >= 0x10000ULL && cmd == 2u) {
                    *(volatile uint32_t *)(uintptr_t)addr = body[3];
                } else if (cmd != 2u) {
                    LOG_DEBUG_MSG(LOG_CAT_PM4,
                                  "IT_EVENT_WRITE_EOS cmd=%u addr=0x%llx data=0x%x",
                                  cmd, (unsigned long long)addr, body[3]);
                }
            }
            break;
        case PM4_IT_WRITE_DATA:
            proc->stats.write_data_ops++;
            if (body_count >= 4) {
                uint32_t dst_sel = (body[0] >> 8) & 0xFu;
                uint32_t no_incr = (body[0] >> 16) & 1u;
                uint64_t addr = (uint64_t)(body[1] & ~3u) |
                                ((uint64_t)(body[2] & 0xFFFFu) << 32);
                if (proc->execute_memory_ops && (dst_sel == 2u || dst_sel == 5u) &&
                    addr >= 0x10000ULL) {
                    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)addr;
                    for (uint32_t k = 0; k < body_count - 3u; ++k) {
                        dst[no_incr ? 0u : k] = body[3u + k];
                    }
                }
            }
            break;
        case PM4_IT_DMA_DATA:
            proc->stats.dma_transfers++;
            if (body_count >= 6u) {
                uint64_t src = (uint64_t)body[1] | ((uint64_t)(body[2] & 0xFFFFu) << 32);
                uint64_t dst = (uint64_t)body[3] | ((uint64_t)(body[4] & 0xFFFFu) << 32);
                uint32_t byte_cnt = body[5] & 0x1FFFFFu;
                if (dst == 0x3022cULL && src >= 0x10000ULL && byte_cnt > 0u) {
                    uint32_t slot = proc->prefetch_head % PM4_PREFETCH_RING_SIZE;
                    proc->shader_prefetches[slot].addr = src;
                    proc->shader_prefetches[slot].byte_size = byte_cnt;
                    proc->prefetch_head++;
                    proc->stats.dma_shader_prefetches++;
                }
            }
            break;
        case PM4_IT_ACQUIRE_MEM:
            proc->stats.acquire_mem_ops++;
            break;
        case PM4_IT_GET_LOD_STATS:
            proc->stats.lod_stats_queries++;
            break;
        case PM4_IT_INDIRECT_BUFFER:
            proc->stats.indirect_buffers++;
            if (body_count >= 3 && proc->execute_memory_ops && depth < 8) {
                uint64_t ib_addr = (uint64_t)(body[0] & ~3u) |
                                   ((uint64_t)(body[1] & 0xFFFFu) << 32);
                uint32_t ib_dw = body[2] & 0xFFFFFu;
                if (ib_addr >= 0x10000ULL && ib_dw > 0) {
                    Pm4Result ib_rc = pm4_process_stream_depth(
                        proc, (const uint32_t *)(uintptr_t)ib_addr, ib_dw, depth + 1);
                    if (ib_rc != PM4_OK) return ib_rc;
                }
            }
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

Pm4Result pm4_process_stream(Pm4Processor *proc, const uint32_t *dwords, size_t dword_count) {
    return pm4_process_stream_depth(proc, dwords, dword_count, 0);
}