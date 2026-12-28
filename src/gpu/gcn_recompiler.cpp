#include "gpu/gcn_recompiler.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "gpu/gcn_decoder.h"

#if defined(__clang__) || defined(__GNUC__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include <sirit/sirit.h>
#if defined(__clang__) || defined(__GNUC__)
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

static inline uint64_t fnv1a_u32(uint64_t h, uint32_t w) {
    for (int b = 0; b < 4; ++b) {
        h ^= (w >> (b * 8)) & 0xFFu;
        h *= 1099511628211ULL;
    }
    return h;
}

static inline uint64_t fnv1a_u64(uint64_t h, uint64_t v) {
    h = fnv1a_u32(h, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    return fnv1a_u32(h, static_cast<uint32_t>(v >> 32));
}

uint64_t gcn_hash_compute_shader(const GcnRecompileInput *input) {
    if (!input || !input->code) return 0;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < input->dword_count; ++i) {
        h = fnv1a_u32(h, input->code[i]);
    }
    const uint32_t shape[3] = {
        input->local_size_x ? input->local_size_x : 64u,
        input->local_size_y ? input->local_size_y : 1u,
        input->local_size_z ? input->local_size_z : 1u
    };
    for (uint32_t s : shape) h = fnv1a_u32(h, s);
    return h;
}

namespace {

struct SgprOrigin {
    bool valid = false;
    uint8_t ind_depth = 0;   /* 0=direct user_data sgpr, 1=*(ud[tbl])+off0, 2=*(*(ud[tbl])+off0)+off1 */
    uint8_t table_sgpr = 0;
    uint32_t off0_bytes = 0;
    uint32_t off1_bytes = 0;

    bool operator==(const SgprOrigin &o) const {
        if (!valid && !o.valid) return true;
        return valid == o.valid && ind_depth == o.ind_depth &&
               table_sgpr == o.table_sgpr && off0_bytes == o.off0_bytes &&
               off1_bytes == o.off1_bytes;
    }
};

static bool is_sopp_branch_op(uint32_t op) {
    return op == 2u || (op >= 4u && op <= 9u);
}

static bool eval_sgpr_const_u32(uint32_t src, bool has_lit, uint32_t lit, uint32_t *out_val) {
    if (src == 255u && has_lit) { *out_val = lit; return true; }
    if (src >= 128u && src <= 192u) { *out_val = src - 128u; return true; }
    if (src >= 193u && src <= 208u) {
        *out_val = static_cast<uint32_t>(-static_cast<int32_t>(src - 192u));
        return true;
    }
    return false;
}

static inline SgprOrigin add_origin_const(SgprOrigin o, uint32_t c) {
    if (!o.valid) return {};
    if (o.ind_depth == 0u || o.ind_depth == 3u) {
        o.off0_bytes += c;
        return o;
    }
    if (o.ind_depth == 1u) {
        o.off1_bytes += c;
        return o;
    }
    return {};
}

static void step_sgpr_origin(const GcnInstruction &ins, std::array<SgprOrigin, 104> &origins, size_t abs_pc = 0u) {
    switch (ins.format) {
    case GCN_FMT_SOP1:
        if (ins.opcode == 0x03u) { /* s_mov_b32 */
            if (ins.dst < 104u) {
                origins[ins.dst] = (ins.src0 < 104u && origins[ins.src0].valid)
                    ? origins[ins.src0] : SgprOrigin{};
            }
        } else if (ins.opcode == 0x04u) { /* s_mov_b64 */
            if (ins.dst < 104u) {
                origins[ins.dst] = (ins.src0 < 103u && origins[ins.src0].valid)
                    ? origins[ins.src0] : SgprOrigin{};
            }
            if (ins.dst + 1u < 104u) {
                origins[ins.dst + 1u] = (ins.src0 < 103u && origins[ins.src0 + 1u].valid)
                    ? origins[ins.src0 + 1u] : SgprOrigin{};
            }
        } else if (ins.opcode == 0x1Fu) { /* s_getpc_b64 */
            uint32_t next_off = static_cast<uint32_t>((abs_pc + ins.dword_len) * 4u);
            if (ins.dst < 104u) origins[ins.dst] = { true, 3u, 0u, next_off, 0u };
            if (ins.dst + 1u < 104u) origins[ins.dst + 1u] = { true, 3u, 0u, next_off, 0u };
        } else if (ins.opcode == 0x06u || ins.opcode == 0x08u || ins.opcode == 0x0Au ||
                   ins.opcode == 0x1Cu ||
                   (ins.opcode >= 0x24u && ins.opcode <= 0x2Bu)) {
            if (ins.dst < 104u) origins[ins.dst] = {};
            if (ins.dst + 1u < 104u) origins[ins.dst + 1u] = {};
        } else if (ins.opcode != 0x20u && ins.opcode != 0x21u) {
            if (ins.dst < 104u) origins[ins.dst] = {};
        }
        break;
    case GCN_FMT_SOPK:
        if (ins.opcode == 0x0Fu && ins.dst < 104u) {
            uint32_t add = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(ins.src0 & 0xFFFFu)));
            origins[ins.dst] = add_origin_const(origins[ins.dst], add);
        } else if ((ins.opcode == 0x00u || ins.opcode == 0x10u) && ins.dst < 104u) {
            origins[ins.dst] = {};
        }
        break;
    case GCN_FMT_SOP2:
        if ((ins.opcode == 0x00u || ins.opcode == 0x02u) && ins.dst < 104u) {
            uint32_t c = 0u;
            if (ins.src0 < 104u && origins[ins.src0].valid &&
                eval_sgpr_const_u32(ins.src1, ins.has_literal, ins.literal, &c)) {
                origins[ins.dst] = add_origin_const(origins[ins.src0], c);
            } else if (ins.src1 < 104u && origins[ins.src1].valid &&
                       eval_sgpr_const_u32(ins.src0, ins.has_literal, ins.literal, &c)) {
                origins[ins.dst] = add_origin_const(origins[ins.src1], c);
            } else {
                origins[ins.dst] = {};
            }
        } else if (ins.opcode == 0x04u && ins.dst < 104u) { /* s_addc_u32 */
            uint32_t c = 0u;
            if (ins.src0 < 104u && origins[ins.src0].valid &&
                eval_sgpr_const_u32(ins.src1, ins.has_literal, ins.literal, &c) && c == 0u) {
                origins[ins.dst] = origins[ins.src0];
            } else if (ins.src1 < 104u && origins[ins.src1].valid &&
                       eval_sgpr_const_u32(ins.src0, ins.has_literal, ins.literal, &c) && c == 0u) {
                origins[ins.dst] = origins[ins.src1];
            } else {
                origins[ins.dst] = {};
            }
        } else if (ins.opcode == 0x0Bu || ins.opcode == 0x0Fu || ins.opcode == 0x11u ||
                   ins.opcode == 0x13u || ins.opcode == 0x15u || ins.opcode == 0x17u ||
                   ins.opcode == 0x19u || ins.opcode == 0x1Bu || ins.opcode == 0x1Du) {
            if (ins.dst < 104u) origins[ins.dst] = {};
            if (ins.dst + 1u < 104u) origins[ins.dst + 1u] = {};
        } else if (ins.dst < 104u) {
            origins[ins.dst] = {};
        }
        break;
    case GCN_FMT_SMRD: {
        uint32_t count = 1u;
        bool is_buf = false;
        if (ins.opcode <= 0x04u) { count = 1u << ins.opcode; is_buf = false; }
        else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) { count = 1u << (ins.opcode - 8u); is_buf = true; }
        else return;
        bool smrd_const = ins.smrd_imm || (!ins.smrd_imm && ins.smrd_offset == 255u && ins.has_literal);
        uint32_t const_dw = ins.smrd_imm ? ins.smrd_offset : ins.literal;
        SgprOrigin base_o = (ins.smrd_sbase < 104u) ? origins[ins.smrd_sbase] : SgprOrigin{};
        for (uint32_t k = 0; k < count && ins.dst + k < 104u; ++k) {
            if (!is_buf && smrd_const && base_o.valid) {
                uint32_t byte_off = (const_dw + k) * 4u;
                if (base_o.ind_depth == 0u) {
                    origins[ins.dst + k] = { true, 1u, base_o.table_sgpr, base_o.off0_bytes + byte_off, 0u };
                } else if (base_o.ind_depth == 1u) {
                    origins[ins.dst + k] = { true, 2u, base_o.table_sgpr, base_o.off0_bytes, base_o.off1_bytes + byte_off };
                } else {
                    origins[ins.dst + k] = {};
                }
            } else {
                origins[ins.dst + k] = {};
            }
        }
        break;
    }
    case GCN_FMT_VOP1:
        if (ins.opcode == 0x02u && ins.dst < 104u) origins[ins.dst] = {};
        break;
    case GCN_FMT_VOP2:
        if (ins.opcode == 0x01u && ins.dst < 104u) origins[ins.dst] = {};
        break;
    case GCN_FMT_VOP3:
        if (ins.opcode < 0x100u) {
            if (ins.dst < 104u) origins[ins.dst] = {};
            if (ins.dst + 1u < 104u) origins[ins.dst + 1u] = {};
        } else if (ins.opcode == 0x101u || ins.opcode == 0x182u) {
            if (ins.dst < 104u) origins[ins.dst] = {};
        } else if ((ins.opcode >= 0x125u && ins.opcode <= 0x12Au) || ins.opcode == 0x176u) {
            uint32_t sdst = (ins.raw0 >> 8) & 0x7Fu;
            if (sdst < 104u) origins[sdst] = {};
            if (sdst + 1u < 104u) origins[sdst + 1u] = {};
        }
        break;
    default:
        break;
    }
}

static std::vector<uint32_t> collect_cfg_blocks(const uint32_t *code, size_t dwords, bool split_barriers = false) {
    std::vector<uint32_t> block_pcs;
    block_pcs.push_back(0u);
    size_t pos = 0;
    while (pos < dwords) {
        GcnInstruction ins{};
        if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
        size_t next_pos = pos + ins.dword_len;
        if (ins.format == GCN_FMT_SOPP &&
            (is_sopp_branch_op(ins.opcode) || ins.is_endpgm || (split_barriers && ins.opcode == 0x0Au))) {
            if (split_barriers && ins.opcode == 0x0Au) {
                block_pcs.push_back(static_cast<uint32_t>(pos));
            }
            if (is_sopp_branch_op(ins.opcode)) {
                int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
                int64_t tgt_s = static_cast<int64_t>(next_pos) + simm;
                if (tgt_s >= 0 && tgt_s < static_cast<int64_t>(dwords)) {
                    block_pcs.push_back(static_cast<uint32_t>(tgt_s));
                }
            }
            if (next_pos < dwords) {
                block_pcs.push_back(static_cast<uint32_t>(next_pos));
            }
        }
        pos = next_pos;
    }
    std::sort(block_pcs.begin(), block_pcs.end());
    block_pcs.erase(std::unique(block_pcs.begin(), block_pcs.end()), block_pcs.end());
    return block_pcs;
}

struct CfgLoopInterval {
    size_t first_bi = 0;
    size_t last_bi = 0;
    bool has_barrier = false;
};

static bool is_barrier_block_at(const uint32_t *code, size_t dwords,
                                const std::vector<uint32_t> &block_pcs, size_t bi) {
    if (bi >= block_pcs.size()) return false;
    uint32_t p = block_pcs[bi];
    if (p >= dwords) return false;
    GcnInstruction ins{};
    return gcn_decode_instruction(code + p, dwords - p, &ins) &&
           ins.format == GCN_FMT_SOPP && ins.opcode == 0x0Au;
}

static std::vector<CfgLoopInterval> find_cfg_loop_intervals(
    const uint32_t *code, size_t dwords,
    const std::vector<uint32_t> &block_pcs, bool is_cs) {
    std::vector<CfgLoopInterval> raw;
    const size_t nb = block_pcs.size();
    for (size_t bi = 0; bi < nb; ++bi) {
        size_t p = block_pcs[bi];
        size_t bend = (bi + 1u < nb) ? block_pcs[bi + 1u] : dwords;
        while (p < bend) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + p, dwords - p, &ins)) break;
            size_t next_pos = p + ins.dword_len;
            if (ins.format == GCN_FMT_SOPP && is_sopp_branch_op(ins.opcode)) {
                int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
                int64_t tgt_s = static_cast<int64_t>(next_pos) + simm;
                if (tgt_s >= 0 && tgt_s < static_cast<int64_t>(next_pos)) {
                    uint32_t tgt_pc = static_cast<uint32_t>(tgt_s);
                    auto it = std::lower_bound(block_pcs.begin(), block_pcs.end(), tgt_pc);
                    size_t bi_tgt = (it != block_pcs.end()) ? static_cast<size_t>(it - block_pcs.begin()) : (nb - 1u);
                    if (bi_tgt >= nb || block_pcs[bi_tgt] > tgt_pc) {
                        if (bi_tgt > 0u) bi_tgt--;
                    }
                    if (bi_tgt > bi) bi_tgt = bi;
                    raw.push_back({ bi_tgt, bi, false });
                }
            }
            p = next_pos;
        }
    }
    if (raw.empty()) return {};
    std::sort(raw.begin(), raw.end(), [](const CfgLoopInterval &a, const CfgLoopInterval &b) {
        if (a.first_bi != b.first_bi) return a.first_bi < b.first_bi;
        return a.last_bi < b.last_bi;
    });
    std::vector<CfgLoopInterval> merged;
    for (const auto &iv : raw) {
        if (!merged.empty() && iv.first_bi <= merged.back().last_bi) {
            merged.back().last_bi = std::max(merged.back().last_bi, iv.last_bi);
        } else {
            merged.push_back(iv);
        }
    }
    if (is_cs) {
        for (auto &iv : merged) {
            for (size_t k = iv.first_bi; k <= iv.last_bi; ++k) {
                if (is_barrier_block_at(code, dwords, block_pcs, k)) {
                    iv.has_barrier = true;
                    break;
                }
            }
        }
    }
    return merged;
}

static void compute_cfg_sgpr_origins(const uint32_t *code,
                                     size_t dwords,
                                     const std::vector<uint32_t> &block_pcs,
                                     std::vector<std::array<SgprOrigin, 104>> &out_block_in) {
    const size_t nb = block_pcs.size();
    out_block_in.assign(nb, {});
    if (nb == 0u) return;

    /* 3-state lattice per (block, sgpr): 0=UNDEF, 1=KNOWN, 2=CONFLICT */
    std::vector<std::array<uint8_t, 104>> in_state(nb);
    std::vector<std::array<SgprOrigin, 104>> in_val(nb);
    std::vector<bool> visited(nb, false);
    for (size_t b = 0; b < nb; ++b) in_state[b].fill(0u);

    for (uint32_t i = 0; i < 16u; ++i) {
        in_state[0][i] = 1u;
        in_val[0][i] = { true, 0u, static_cast<uint8_t>(i), 0u, 0u };
    }
    for (uint32_t i = 16u; i < 104u; ++i) {
        in_state[0][i] = 2u;
    }
    visited[0] = true;

    auto find_block = [&](uint32_t pc) -> size_t {
        auto it = std::lower_bound(block_pcs.begin(), block_pcs.end(), pc);
        if (it != block_pcs.end() && *it == pc) {
            return static_cast<size_t>(it - block_pcs.begin());
        }
        return nb;
    };

    std::vector<size_t> worklist;
    worklist.push_back(0u);

    while (!worklist.empty()) {
        size_t bi = worklist.back();
        worklist.pop_back();

        std::array<SgprOrigin, 104> cur{};
        for (uint32_t r = 0; r < 104u; ++r) {
            if (in_state[bi][r] == 1u) cur[r] = in_val[bi][r];
        }

        uint32_t bstart = block_pcs[bi];
        uint32_t bend = (bi + 1u < nb) ? block_pcs[bi + 1u] : static_cast<uint32_t>(dwords);
        size_t p = bstart;
        bool term_endpgm = false;
        bool term_uncond = false;
        bool term_cond = false;
        size_t branch_tgt = nb;

        while (p < bend) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + p, dwords - p, &ins)) break;
            if (ins.format == GCN_FMT_SOPP) {
                if (ins.is_endpgm) {
                    term_endpgm = true;
                    break;
                }
                if (is_sopp_branch_op(ins.opcode)) {
                    int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
                    int64_t tgt_s = static_cast<int64_t>(p) + ins.dword_len + simm;
                    if (tgt_s >= 0 && tgt_s < static_cast<int64_t>(dwords)) {
                        branch_tgt = find_block(static_cast<uint32_t>(tgt_s));
                    }
                    if (ins.opcode == 2u) term_uncond = true;
                    else term_cond = true;
                    break;
                }
            }
            step_sgpr_origin(ins, cur, p);
            p += ins.dword_len;
        }

        size_t succs[2];
        size_t nsucc = 0u;
        if (!term_endpgm) {
            if (term_uncond) {
                if (branch_tgt < nb) succs[nsucc++] = branch_tgt;
            } else if (term_cond) {
                if (branch_tgt < nb) succs[nsucc++] = branch_tgt;
                if (bi + 1u < nb) succs[nsucc++] = bi + 1u;
            } else {
                if (bi + 1u < nb) succs[nsucc++] = bi + 1u;
            }
        }

        for (size_t si = 0; si < nsucc; ++si) {
            size_t succ = succs[si];
            if (!visited[succ]) {
                for (uint32_t r = 0; r < 104u; ++r) {
                    if (cur[r].valid) {
                        in_state[succ][r] = 1u;
                        in_val[succ][r] = cur[r];
                    } else {
                        in_state[succ][r] = 2u;
                        in_val[succ][r] = {};
                    }
                }
                visited[succ] = true;
                worklist.push_back(succ);
            } else {
                bool changed = false;
                for (uint32_t r = 0; r < 104u; ++r) {
                    if (in_state[succ][r] == 1u &&
                        (!cur[r].valid || !(in_val[succ][r] == cur[r]))) {
                        in_state[succ][r] = 2u;
                        in_val[succ][r] = {};
                        changed = true;
                    }
                }
                if (changed) worklist.push_back(succ);
            }
        }
    }

    for (size_t bi = 0; bi < nb; ++bi) {
        if (visited[bi]) {
            for (uint32_t r = 0; r < 104u; ++r) {
                out_block_in[bi][r] = (in_state[bi][r] == 1u) ? in_val[bi][r] : SgprOrigin{};
            }
        } else {
            for (uint32_t r = 0; r < 16u; ++r) {
                out_block_in[bi][r] = { true, 0u, static_cast<uint8_t>(r), 0u, 0u };
            }
        }
    }
}

static bool resolve_origin_addr(const GcnGraphicsRecompileInput *in,
                                const SgprOrigin &o,
                                uint64_t byte_len,
                                uint64_t *out_addr) {
    if (!in || !in->is_mapped_fn || !o.valid || o.ind_depth == 0u) return false;
    if (o.table_sgpr + 1u >= 16u) return false;
    uint64_t base = static_cast<uint64_t>(in->user_data[o.table_sgpr]) |
                    (static_cast<uint64_t>(in->user_data[o.table_sgpr + 1u] & 0xFFFFu) << 32);
    if (base < 0x10000ULL) return false;
    uint64_t addr = base + o.off0_bytes;
    if (o.ind_depth == 2u) {
        if (!in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(addr), 8u)) return false;
        uint64_t ptr2 = 0u;
        std::memcpy(&ptr2, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), 8u);
        ptr2 &= 0x0000FFFFFFFFFFFFULL;
        if (ptr2 < 0x10000ULL) return false;
        addr = ptr2 + o.off1_bytes;
    }
    if (!in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(addr), byte_len)) return false;
    *out_addr = addr;
    return true;
}

static bool read_vsharp_from_origin(const GcnGraphicsRecompileInput *in,
                                    const SgprOrigin &o,
                                    uint32_t out_vsharp[4]) {
    if (!in || !o.valid) return false;
    if (o.ind_depth == 3u) {
        out_vsharp[0] = 0u;
        out_vsharp[1] = 0u;
        out_vsharp[2] = 4096u;
        out_vsharp[3] = 0u;
        return true;
    }
    if (o.ind_depth > 0u) {
        uint64_t addr = 0u;
        if (!resolve_origin_addr(in, o, 16u, &addr)) return false;
        std::memcpy(out_vsharp, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), 16u);
        return true;
    }
    if (o.off0_bytes == 0u && o.table_sgpr + 3u < 16u) {
        std::memcpy(out_vsharp, &in->user_data[o.table_sgpr], 16u);
        return true;
    }
    return false;
}

static bool read_vsharp_from_input(const GcnGraphicsRecompileInput *in,
                                   const std::array<SgprOrigin, 104> &origins,
                                   uint32_t srsrc,
                                   uint32_t out_vsharp[4]) {
    if (!in) return false;
    if (srsrc < 104u && origins[srsrc].valid) {
        if (read_vsharp_from_origin(in, origins[srsrc], out_vsharp)) return true;
        if (origins[srsrc].ind_depth > 0u) return false;
    }
    if (srsrc + 3u < 16u) {
        std::memcpy(out_vsharp, &in->user_data[srsrc], 16u);
        return true;
    }
    return false;
}

} /* namespace */

bool gcn_analyze_shader_static_meta(const uint32_t *code,
                                    size_t dword_count,
                                    GcnShaderStaticMeta *out) {
    if (!code || dword_count == 0u || !out) return false;
    std::memset(out, 0, sizeof(*out));
    out->dword_count = static_cast<uint32_t>(dword_count);

    uint64_t ch = 14695981039346656037ULL;
    bool has_br = false;
    uint32_t used_attr_mask = 0u;
    size_t pos = 0u;
    while (pos < dword_count) {
        GcnInstruction ins{};
        if (!gcn_decode_instruction(code + pos, dword_count - pos, &ins)) {
            ch = fnv1a_u32(ch, code[pos]);
            pos++;
            continue;
        }
        for (uint32_t d = 0; d < ins.dword_len && pos + d < dword_count; ++d) {
            ch = fnv1a_u32(ch, code[pos + d]);
        }
        if (ins.format == GCN_FMT_SOPP && is_sopp_branch_op(ins.opcode)) {
            has_br = true;
        } else if (ins.format == GCN_FMT_VINTRP && ins.attr < 32u) {
            used_attr_mask |= (1u << ins.attr);
        } else if (ins.format == GCN_FMT_SOP1 && ins.opcode == 0x21u && !out->has_swappc) {
            out->has_swappc = 1u;
            out->swappc_sgpr = static_cast<uint8_t>(ins.src0 & 0xFFu);
        }
        pos += ins.dword_len;
        if (ins.format == GCN_FMT_SOPP && ins.is_endpgm && pos >= dword_count) break;
    }
    out->code_hash = ch;
    out->has_br = has_br ? 1u : 0u;
    out->used_attr_mask = used_attr_mask;

    std::array<SgprOrigin, 104> origins{};
    for (uint32_t i = 0; i < 16u; ++i) {
        origins[i] = { true, 0u, static_cast<uint8_t>(i), 0u, 0u };
    }
    std::vector<uint32_t> cfg_blocks;
    std::vector<std::array<SgprOrigin, 104>> cfg_block_in;
    size_t next_bi = 0u;
    if (has_br) {
        cfg_blocks = collect_cfg_blocks(code, dword_count);
        compute_cfg_sgpr_origins(code, dword_count, cfg_blocks, cfg_block_in);
    }

    auto add_site = [&](const SgprOrigin &o) {
        if (!o.valid) return;
        GcnDescOrigin gd{};
        gd.ind_depth = o.ind_depth;
        gd.table_sgpr = o.table_sgpr;
        gd.off0_bytes = o.off0_bytes;
        gd.off1_bytes = o.off1_bytes;
        for (uint32_t i = 0; i < out->vsharp_site_count; ++i) {
            const GcnDescOrigin &e = out->vsharp_sites[i];
            if (e.ind_depth == gd.ind_depth && e.table_sgpr == gd.table_sgpr &&
                e.off0_bytes == gd.off0_bytes && e.off1_bytes == gd.off1_bytes) {
                return;
            }
        }
        if (out->vsharp_site_count < GCN_MAX_STATIC_VSHARP_SITES) {
            out->vsharp_sites[out->vsharp_site_count++] = gd;
        } else {
            out->overflowed = 1u;
        }
    };

    pos = 0u;
    while (pos < dword_count) {
        if (has_br && next_bi < cfg_blocks.size() && pos == cfg_blocks[next_bi]) {
            origins = cfg_block_in[next_bi];
            next_bi++;
        }
        GcnInstruction ins{};
        if (!gcn_decode_instruction(code + pos, dword_count - pos, &ins)) {
            pos++;
            continue;
        }
        if (ins.format == GCN_FMT_MUBUF || ins.format == GCN_FMT_MTBUF) {
            if (ins.srsrc < 104u && origins[ins.srsrc].valid) {
                add_site(origins[ins.srsrc]);
            } else if (ins.srsrc + 3u < 16u) {
                SgprOrigin direct{ true, 0u, static_cast<uint8_t>(ins.srsrc), 0u, 0u };
                add_site(direct);
            }
        } else if (!(ins.format == GCN_FMT_SOP1 && ins.opcode == 0x21u)) {
            step_sgpr_origin(ins, origins, pos);
        }
        pos += ins.dword_len;
        if (ins.format == GCN_FMT_SOPP && ins.is_endpgm && pos >= dword_count) break;
    }
    return true;
}

uint64_t gcn_hash_graphics_shader_fast(const GcnGraphicsRecompileInput *input,
                                       const GcnShaderStaticMeta *meta) {
    if (!input) return 0u;
    if (input->embedded_id >= 0 || !meta || meta->overflowed || !input->code) {
        return gcn_hash_graphics_shader(input);
    }
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_u32(h, static_cast<uint32_t>(input->stage));
    h = fnv1a_u32(h, static_cast<uint32_t>(input->embedded_id));
    h = fnv1a_u32(h, input->max_params_hint);
    uint32_t flags = (input->gl_clip_space ? 1u : 0u) |
                     (input->emit_point_size ? 2u : 0u) |
                     (input->has_subgroup_quad ? 4u : 0u) |
                     (input->has_storage_img_write_no_fmt ? 8u : 0u) |
                     (input->suppress_color_exports ? 16u : 0u) |
                     (input->has_subgroup_shuffle ? 32u : 0u);
    h = fnv1a_u32(h, flags);
    if (input->stage == GCN_STAGE_PS) {
        uint32_t mrt_pack = 0u;
        for (uint32_t i = 0; i < 8u; ++i) {
            mrt_pack |= static_cast<uint32_t>(input->mrt_num_type[i] & 0x3u) << (i * 2u);
        }
        h = fnv1a_u32(h, mrt_pack);
        h = fnv1a_u32(h, input->spi_ps_input_ena);
        h = fnv1a_u32(h, input->spi_shader_col_format);
        if (input->spi_ps_input_cntl_mask != 0u) {
            uint32_t active_mask = meta->used_attr_mask & input->spi_ps_input_cntl_mask;
            h = fnv1a_u32(h, active_mask);
            for (uint32_t a = 0u; a < 32u; ++a) {
                if ((active_mask & (1u << a)) != 0u) {
                    h = fnv1a_u32(h, input->spi_ps_input_cntl[a]);
                }
            }
        }
    }
    h = fnv1a_u64(h, input->tex_uint_mask);
    h = fnv1a_u64(h, input->tex_sint_mask);
    h = fnv1a_u64(h, input->tex_1d_mask);
    h = fnv1a_u64(h, input->tex_3d_mask);
    h = fnv1a_u64(h, input->tex_cube_mask);
    h = fnv1a_u64(h, input->tex_cmp_mask);
    h = fnv1a_u64(h, input->tex_dref_mask);
    if (input->tex_cmp_mask != 0u) {
        for (uint32_t s = 0u; s < GCN_MAX_TEX_BINDINGS; ++s) {
            if ((input->tex_cmp_mask & (1ULL << s)) != 0u) {
                h = fnv1a_u32(h, input->tex_cmp_func[s]);
            }
        }
    }
    if (input->stage == GCN_STAGE_CS) {
        h = fnv1a_u32(h, input->cs_local_x);
        h = fnv1a_u32(h, input->cs_local_y);
        h = fnv1a_u32(h, input->cs_local_z);
        h = fnv1a_u32(h, input->cs_rsrc2);
        h = fnv1a_u32(h, input->cs_max_lds_bytes);
        h = fnv1a_u32(h, input->simg_uint_mask);
        h = fnv1a_u32(h, input->simg_sint_mask);
        h = fnv1a_u32(h, input->simg_3d_mask);
    }
    h = fnv1a_u32(h, static_cast<uint32_t>(meta->code_hash & 0xFFFFFFFFULL));
    h = fnv1a_u32(h, static_cast<uint32_t>(meta->code_hash >> 32));
    for (uint32_t i = 0; i < meta->vsharp_site_count; ++i) {
        const GcnDescOrigin &gd = meta->vsharp_sites[i];
        SgprOrigin o{ true, gd.ind_depth, gd.table_sgpr, gd.off0_bytes, gd.off1_bytes };
        uint32_t vsharp[4]{};
        if (read_vsharp_from_origin(input, o, vsharp)) {
            uint32_t stride_bytes = (vsharp[1] >> 16) & 0x3FFFu;
            h = fnv1a_u32(h, stride_bytes);
            h = fnv1a_u32(h, vsharp[3]);
        }
    }
    if (meta->has_swappc && input->is_mapped_fn && meta->swappc_sgpr + 1u < 16u) {
        uint64_t faddr = static_cast<uint64_t>(input->user_data[meta->swappc_sgpr]) |
                         (static_cast<uint64_t>(input->user_data[meta->swappc_sgpr + 1u]) << 32);
        if (faddr >= 0x10000ULL &&
            input->is_mapped_fn(input->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
            const uint32_t *fcode = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr));
            std::array<SgprOrigin, 104> forigins{};
            for (uint32_t i = 0; i < 16u; ++i) {
                forigins[i] = { true, 0u, static_cast<uint8_t>(i), 0u, 0u };
            }
            size_t fp = 0u;
            while (fp < 256u) {
                GcnInstruction fins{};
                if (!gcn_decode_instruction(fcode + fp, 256u - fp, &fins)) break;
                for (uint32_t d = 0; d < fins.dword_len && fp + d < 256u; ++d) {
                    h = fnv1a_u32(h, fcode[fp + d]);
                }
                if (fins.format == GCN_FMT_MUBUF || fins.format == GCN_FMT_MTBUF) {
                    uint32_t vsharp[4]{};
                    if (read_vsharp_from_input(input, forigins, fins.srsrc, vsharp)) {
                        uint32_t stride_bytes = (vsharp[1] >> 16) & 0x3FFFu;
                        h = fnv1a_u32(h, stride_bytes);
                        h = fnv1a_u32(h, vsharp[3]);
                    }
                } else {
                    step_sgpr_origin(fins, forigins, fp);
                }
                fp += fins.dword_len;
                if (fins.format == GCN_FMT_SOP1 && fins.opcode == 0x20u) break;
                if (fins.format == GCN_FMT_SOPP && fins.is_endpgm) break;
            }
        }
    }
    return h;
}

uint64_t gcn_hash_graphics_shader(const GcnGraphicsRecompileInput *input) {
    if (!input) return 0;
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_u32(h, static_cast<uint32_t>(input->stage));
    h = fnv1a_u32(h, static_cast<uint32_t>(input->embedded_id));
    h = fnv1a_u32(h, input->max_params_hint);
    uint32_t flags = (input->gl_clip_space ? 1u : 0u) |
                     (input->emit_point_size ? 2u : 0u) |
                     (input->has_subgroup_quad ? 4u : 0u) |
                     (input->has_storage_img_write_no_fmt ? 8u : 0u) |
                     (input->suppress_color_exports ? 16u : 0u) |
                     (input->has_subgroup_shuffle ? 32u : 0u);
    h = fnv1a_u32(h, flags);
    if (input->stage == GCN_STAGE_PS) {
        uint32_t mrt_pack = 0u;
        for (uint32_t i = 0; i < 8u; ++i) {
            mrt_pack |= static_cast<uint32_t>(input->mrt_num_type[i] & 0x3u) << (i * 2u);
        }
        h = fnv1a_u32(h, mrt_pack);
        h = fnv1a_u32(h, input->spi_ps_input_ena);
        h = fnv1a_u32(h, input->spi_shader_col_format);
        if (input->spi_ps_input_cntl_mask != 0u && input->embedded_id < 0 && input->code) {
            uint32_t used_attr_mask = 0u;
            size_t sp = 0u;
            while (sp < input->dword_count) {
                GcnInstruction ins{};
                if (!gcn_decode_instruction(input->code + sp, input->dword_count - sp, &ins)) break;
                if (ins.format == GCN_FMT_VINTRP && ins.attr < 32u) {
                    used_attr_mask |= (1u << ins.attr);
                }
                sp += ins.dword_len;
            }
            uint32_t active_mask = used_attr_mask & input->spi_ps_input_cntl_mask;
            h = fnv1a_u32(h, active_mask);
            for (uint32_t a = 0u; a < 32u; ++a) {
                if ((active_mask & (1u << a)) != 0u) {
                    h = fnv1a_u32(h, input->spi_ps_input_cntl[a]);
                }
            }
        }
    }
    h = fnv1a_u64(h, input->tex_uint_mask);
    h = fnv1a_u64(h, input->tex_sint_mask);
    h = fnv1a_u64(h, input->tex_1d_mask);
    h = fnv1a_u64(h, input->tex_3d_mask);
    h = fnv1a_u64(h, input->tex_cube_mask);
    h = fnv1a_u64(h, input->tex_cmp_mask);
    h = fnv1a_u64(h, input->tex_dref_mask);
    if (input->tex_cmp_mask != 0u) {
        for (uint32_t s = 0u; s < GCN_MAX_TEX_BINDINGS; ++s) {
            if ((input->tex_cmp_mask & (1ULL << s)) != 0u) {
                h = fnv1a_u32(h, input->tex_cmp_func[s]);
            }
        }
    }
    if (input->stage == GCN_STAGE_CS) {
        h = fnv1a_u32(h, input->cs_local_x);
        h = fnv1a_u32(h, input->cs_local_y);
        h = fnv1a_u32(h, input->cs_local_z);
        h = fnv1a_u32(h, input->cs_rsrc2);
        h = fnv1a_u32(h, input->cs_max_lds_bytes);
        h = fnv1a_u32(h, input->simg_uint_mask);
        h = fnv1a_u32(h, input->simg_sint_mask);
        h = fnv1a_u32(h, input->simg_3d_mask);
    }
    if (input->embedded_id < 0 && input->code) {
        std::array<SgprOrigin, 104> hash_origins{};
        for (uint32_t i = 0; i < 16u; ++i) {
            hash_origins[i] = { true, 0u, static_cast<uint8_t>(i), 0u, 0u };
        }
        bool has_br = false;
        {
            size_t sp = 0;
            while (sp < input->dword_count) {
                GcnInstruction ins{};
                if (!gcn_decode_instruction(input->code + sp, input->dword_count - sp, &ins)) break;
                if (ins.format == GCN_FMT_SOPP && is_sopp_branch_op(ins.opcode)) { has_br = true; break; }
                sp += ins.dword_len;
            }
        }
        std::vector<uint32_t> cfg_blocks;
        std::vector<std::array<SgprOrigin, 104>> cfg_block_in;
        size_t next_bi = 0u;
        if (has_br) {
            cfg_blocks = collect_cfg_blocks(input->code, input->dword_count);
            compute_cfg_sgpr_origins(input->code, input->dword_count, cfg_blocks, cfg_block_in);
        }
        auto track_meta = [&](const GcnInstruction &ins, size_t cur_pc) {
            if (ins.format == GCN_FMT_MUBUF || ins.format == GCN_FMT_MTBUF) {
                uint32_t vsharp[4]{};
                if (read_vsharp_from_input(input, hash_origins, ins.srsrc, vsharp)) {
                    uint32_t stride_bytes = (vsharp[1] >> 16) & 0x3FFFu;
                    h = fnv1a_u32(h, stride_bytes);
                    h = fnv1a_u32(h, vsharp[3]);
                }
            } else {
                step_sgpr_origin(ins, hash_origins, cur_pc);
            }
        };

        size_t pos = 0;
        while (pos < input->dword_count) {
            if (has_br && next_bi < cfg_blocks.size() && pos == cfg_blocks[next_bi]) {
                hash_origins = cfg_block_in[next_bi];
                next_bi++;
            }
            GcnInstruction ins{};
            if (!gcn_decode_instruction(input->code + pos, input->dword_count - pos, &ins)) {
                h = fnv1a_u32(h, input->code[pos]);
                pos++;
                continue;
            }
            for (uint32_t d = 0; d < ins.dword_len && pos + d < input->dword_count; ++d) {
                h = fnv1a_u32(h, input->code[pos + d]);
            }
            if (ins.format == GCN_FMT_SOP1 && ins.opcode == 0x21u && input->is_mapped_fn) {
                /* s_swappc_b64: hash fetch shader bytecode and V# metadata hints (not base addrs). */
                if (ins.src0 + 1u < 16u) {
                    uint64_t faddr = static_cast<uint64_t>(input->user_data[ins.src0]) |
                                     (static_cast<uint64_t>(input->user_data[ins.src0 + 1u]) << 32);
                    if (faddr >= 0x10000ULL &&
                        input->is_mapped_fn(input->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
                        const uint32_t *fcode = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr));
                        size_t fp = 0;
                        while (fp < 256u) {
                            GcnInstruction fins{};
                            if (!gcn_decode_instruction(fcode + fp, 256u - fp, &fins)) break;
                            for (uint32_t d = 0; d < fins.dword_len && fp + d < 256u; ++d) {
                                h = fnv1a_u32(h, fcode[fp + d]);
                            }
                            track_meta(fins, fp);
                            fp += fins.dword_len;
                            if (fins.format == GCN_FMT_SOP1 && fins.opcode == 0x20u) break;
                            if (fins.format == GCN_FMT_SOPP && fins.is_endpgm) break;
                        }
                    }
                }
            } else {
                track_meta(ins, pos);
            }
            pos += ins.dword_len;
            if (ins.format == GCN_FMT_SOPP && ins.is_endpgm && pos >= input->dword_count) break;
        }
    }
    return h;
}

static void set_err(char *buf, size_t cap, const char *msg) {
    std::snprintf(buf, cap, "%s", msg);
}

static bool copy_spv_out(const std::vector<uint32_t> &spv, uint32_t **out_words, size_t *out_count) {
    if (spv.empty()) return false;
    auto *heap = static_cast<uint32_t *>(std::malloc(spv.size() * sizeof(uint32_t)));
    if (!heap) return false;
    std::memcpy(heap, spv.data(), spv.size() * sizeof(uint32_t));
    *out_words = heap;
    *out_count = spv.size();
    return true;
}

/* =========================== COMPUTE TESTBED =========================== */

static Sirit::Id resolve_src_u32_cs(Sirit::Module &mod,
                                    const Sirit::Id t_u32,
                                    const std::array<Sirit::Id, 16> &sgprs,
                                    const std::array<Sirit::Id, 16> &vgprs,
                                    uint32_t src,
                                    bool has_lit,
                                    uint32_t lit) {
    if (src == 255u && has_lit) return mod.Constant(t_u32, lit);
    if (src >= 128u && src <= 192u) return mod.Constant(t_u32, src - 128u);
    if (src >= 193u && src <= 208u) {
        int32_t neg = -static_cast<int32_t>(src - 192u);
        return mod.Constant(t_u32, static_cast<uint32_t>(neg));
    }
    if (src >= 256u && src < 272u) return vgprs[src - 256u];
    if (src < 16u) return sgprs[src];
    return mod.Constant(t_u32, 0u);
}

bool gcn_recompile_cs_sirit(const GcnRecompileInput *input, GcnRecompileOutput *output) {
    if (!output) return false;
    std::memset(output, 0, sizeof(*output));
    if (!input || !input->code || input->dword_count == 0) {
        set_err(output->error, sizeof(output->error), "invalid input buffer");
        return false;
    }

    uint64_t t0 = PROF_TIME_NOW();
    (void)t0;

    uint32_t lx = input->local_size_x ? input->local_size_x : 64u;
    uint32_t ly = input->local_size_y ? input->local_size_y : 1u;
    uint32_t lz = input->local_size_z ? input->local_size_z : 1u;
    output->shader_hash = gcn_hash_compute_shader(input);

    Sirit::Module mod(0x00010300u);
    mod.AddCapability(spv::Capability::Shader);
    mod.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

    const Sirit::Id t_void = mod.TypeVoid();
    const Sirit::Id t_fn   = mod.TypeFunction(t_void);
    const Sirit::Id t_u32  = mod.TypeUInt(32);
    const Sirit::Id t_v3u  = mod.TypeVector(t_u32, 3);
    const Sirit::Id c_0    = mod.Constant(t_u32, 0u);

    const Sirit::Id t_ptr_in_v3u = mod.TypePointer(spv::StorageClass::Input, t_v3u);
    const Sirit::Id t_ptr_in_u   = mod.TypePointer(spv::StorageClass::Input, t_u32);
    const Sirit::Id t_rta        = mod.TypeRuntimeArray(t_u32);
    const Sirit::Id t_buf_struct = mod.TypeStruct(t_rta);
    const Sirit::Id t_ptr_ssbo   = mod.TypePointer(spv::StorageClass::StorageBuffer, t_buf_struct);
    const Sirit::Id t_ptr_elem   = mod.TypePointer(spv::StorageClass::StorageBuffer, t_u32);

    const Sirit::Id v_gid = mod.AddGlobalVariable(t_ptr_in_v3u, spv::StorageClass::Input);
    const Sirit::Id v_buf = mod.AddGlobalVariable(t_ptr_ssbo, spv::StorageClass::StorageBuffer);

    mod.Decorate(v_gid, spv::Decoration::BuiltIn, spv::BuiltIn::GlobalInvocationId);
    mod.Decorate(t_rta, spv::Decoration::ArrayStride, 4u);
    mod.Decorate(t_buf_struct, spv::Decoration::Block);
    mod.MemberDecorate(t_buf_struct, 0u, spv::Decoration::Offset, 0u);
    mod.Decorate(v_buf, spv::Decoration::DescriptorSet, 0u);
    mod.Decorate(v_buf, spv::Decoration::Binding, 0u);

    const Sirit::Id fn_main = mod.OpFunction(t_void, spv::FunctionControlMask::MaskNone, t_fn);
    mod.AddLabel();

    const Sirit::Id gid_x_ptr = mod.OpAccessChain(t_ptr_in_u, v_gid, c_0);
    const Sirit::Id gid_x = mod.OpLoad(t_u32, gid_x_ptr);

    std::array<Sirit::Id, 16> sgprs{};
    std::array<Sirit::Id, 16> vgprs{};
    for (size_t i = 0; i < 16; ++i) {
        sgprs[i] = c_0;
        vgprs[i] = c_0;
    }
    vgprs[0] = gid_x;

    bool saw_endpgm = false;
    size_t pos = 0;
    while (pos < input->dword_count) {
        GcnInstruction ins{};
        if (!gcn_decode_instruction(input->code + pos, input->dword_count - pos, &ins)) {
            set_err(output->error, sizeof(output->error), "failed to decode GCN instruction");
            return false;
        }
        output->instruction_count++;

        if (ins.format == GCN_FMT_SOPP) {
            if (ins.is_endpgm) {
                saw_endpgm = true;
                break;
            }
        } else if (ins.format == GCN_FMT_SOPK && ins.opcode == 0u && ins.dst < 16u) {
            int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
            sgprs[ins.dst] = mod.Constant(t_u32, static_cast<uint32_t>(simm));
        } else if (ins.format == GCN_FMT_SOP2 && ins.dst < 16u) {
            Sirit::Id a = resolve_src_u32_cs(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            Sirit::Id b = resolve_src_u32_cs(mod, t_u32, sgprs, vgprs, ins.src1, ins.has_literal, ins.literal);
            switch (ins.opcode) {
            case 0x00u: sgprs[ins.dst] = mod.OpIAdd(t_u32, a, b); break;
            case 0x01u: sgprs[ins.dst] = mod.OpISub(t_u32, a, b); break;
            case 0x0Eu: sgprs[ins.dst] = mod.OpBitwiseAnd(t_u32, a, b); break;
            case 0x10u: sgprs[ins.dst] = mod.OpBitwiseOr(t_u32, a, b); break;
            case 0x12u: sgprs[ins.dst] = mod.OpBitwiseXor(t_u32, a, b); break;
            default:
                set_err(output->error, sizeof(output->error), "unsupported SOP2 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_VOP1 && ins.dst < 16u) {
            if (ins.opcode == 0x01u) {
                vgprs[ins.dst] = resolve_src_u32_cs(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            } else {
                set_err(output->error, sizeof(output->error), "unsupported VOP1 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_VOP2 && ins.dst < 16u) {
            Sirit::Id a = resolve_src_u32_cs(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            uint32_t vsrc1 = 256u + (ins.src1 & 0xFu);
            Sirit::Id b = resolve_src_u32_cs(mod, t_u32, sgprs, vgprs, vsrc1, false, 0u);
            switch (ins.opcode) {
            case 0x09u: vgprs[ins.dst] = mod.OpIMul(t_u32, a, b); break;
            case 0x16u: vgprs[ins.dst] = mod.OpShiftRightLogical(t_u32, b, a); break;
            case 0x1Au: vgprs[ins.dst] = mod.OpShiftLeftLogical(t_u32, b, a); break;
            case 0x1Bu: vgprs[ins.dst] = mod.OpBitwiseAnd(t_u32, a, b); break;
            case 0x1Cu: vgprs[ins.dst] = mod.OpBitwiseOr(t_u32, a, b); break;
            case 0x1Du: vgprs[ins.dst] = mod.OpBitwiseXor(t_u32, a, b); break;
            case 0x25u: vgprs[ins.dst] = mod.OpIAdd(t_u32, a, b); break;
            case 0x26u: vgprs[ins.dst] = mod.OpISub(t_u32, a, b); break;
            default:
                set_err(output->error, sizeof(output->error), "unsupported VOP2 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_MUBUF) {
            uint32_t vaddr_reg = ins.raw1 & 0xFFu;
            uint32_t vdata_reg = (ins.raw1 >> 8) & 0xFFu;
            if (vaddr_reg >= 16u || vdata_reg >= 16u) {
                set_err(output->error, sizeof(output->error), "MUBUF VGPR out of testbed range");
                return false;
            }
            const Sirit::Id ptr = mod.OpAccessChain(t_ptr_elem, v_buf, c_0, vgprs[vaddr_reg]);
            if (ins.opcode == 0x14u) {
                vgprs[vdata_reg] = mod.OpLoad(t_u32, ptr);
            } else if (ins.opcode == 0x1Cu) {
                mod.OpStore(ptr, vgprs[vdata_reg]);
            } else {
                set_err(output->error, sizeof(output->error), "unsupported MUBUF opcode");
                return false;
            }
        } else {
            set_err(output->error, sizeof(output->error), "unsupported GCN instruction format");
            return false;
        }

        pos += ins.dword_len;
    }

    if (!saw_endpgm) {
        set_err(output->error, sizeof(output->error), "missing s_endpgm terminator");
        return false;
    }

    mod.OpReturn();
    mod.OpFunctionEnd();
    mod.AddEntryPoint(spv::ExecutionModel::GLCompute, fn_main, "main", v_gid);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::LocalSize, lx, ly, lz);

    if (!copy_spv_out(mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
        set_err(output->error, sizeof(output->error), "Sirit assemble failed");
        return false;
    }
    PROF_ADD_SHADER_COMPILE(PROF_TIME_NOW() - t0);
    return true;
}

void gcn_recompile_output_destroy(GcnRecompileOutput *output) {
    if (!output) return;
    std::free(output->spv_words);
    std::memset(output, 0, sizeof(*output));
}

void gcn_graphics_output_destroy(GcnGraphicsRecompileOutput *output) {
    if (!output) return;
    std::free(output->spv_words);
    std::memset(output, 0, sizeof(*output));
}

/* =========================== RECTLIST GEOMETRY SHADER =========================== */

bool gcn_emit_rectlist_gs_sirit(uint32_t num_params, GcnRecompileOutput *output) {
    if (!output) return false;
    std::memset(output, 0, sizeof(*output));
    if (num_params > 32u) num_params = 32u;

    Sirit::Module mod(0x00010300u);
    mod.AddCapability(spv::Capability::Shader);
    mod.AddCapability(spv::Capability::Geometry);
    mod.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

    const Sirit::Id t_void = mod.TypeVoid();
    const Sirit::Id t_fn   = mod.TypeFunction(t_void);
    const Sirit::Id t_u32  = mod.TypeUInt(32);
    const Sirit::Id t_f32  = mod.TypeFloat(32);
    const Sirit::Id t_v4f  = mod.TypeVector(t_f32, 4);
    const Sirit::Id c_3    = mod.Constant(t_u32, 3u);
    const Sirit::Id c_0    = mod.Constant(t_u32, 0u);
    const Sirit::Id c_1    = mod.Constant(t_u32, 1u);
    const Sirit::Id c_2    = mod.Constant(t_u32, 2u);

    const Sirit::Id t_arr_v4f = mod.TypeArray(t_v4f, c_3);
    const Sirit::Id t_per_vtx_blk = mod.TypeStruct(t_v4f);
    mod.Decorate(t_per_vtx_blk, spv::Decoration::Block);
    mod.MemberDecorate(t_per_vtx_blk, 0u, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::Position));
    const Sirit::Id t_in_blk_arr = mod.TypeArray(t_per_vtx_blk, c_3);
    const Sirit::Id t_ptr_in_blk_arr = mod.TypePointer(spv::StorageClass::Input, t_in_blk_arr);
    const Sirit::Id t_ptr_in_v4f     = mod.TypePointer(spv::StorageClass::Input, t_v4f);
    const Sirit::Id t_ptr_in_arr_v4f = mod.TypePointer(spv::StorageClass::Input, t_arr_v4f);
    const Sirit::Id t_ptr_out_blk    = mod.TypePointer(spv::StorageClass::Output, t_per_vtx_blk);
    const Sirit::Id t_ptr_out_v4f    = mod.TypePointer(spv::StorageClass::Output, t_v4f);

    std::vector<Sirit::Id> iface;
    const Sirit::Id v_in_pos = mod.AddGlobalVariable(t_ptr_in_blk_arr, spv::StorageClass::Input);
    const Sirit::Id v_out_pos = mod.AddGlobalVariable(t_ptr_out_blk, spv::StorageClass::Output);
    iface.push_back(v_in_pos);
    iface.push_back(v_out_pos);

    std::vector<Sirit::Id> v_in_params, v_out_params;
    for (uint32_t p = 0; p < num_params; ++p) {
        Sirit::Id vin = mod.AddGlobalVariable(t_ptr_in_arr_v4f, spv::StorageClass::Input);
        Sirit::Id vout = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
        mod.Decorate(vin, spv::Decoration::Location, p);
        mod.Decorate(vout, spv::Decoration::Location, p);
        v_in_params.push_back(vin);
        v_out_params.push_back(vout);
        iface.push_back(vin);
        iface.push_back(vout);
    }

    const Sirit::Id fn_main = mod.OpFunction(t_void, spv::FunctionControlMask::MaskNone, t_fn);
    mod.AddLabel();

    auto load_pos = [&](Sirit::Id idx) {
        return mod.OpLoad(t_v4f, mod.OpAccessChain(t_ptr_in_v4f, v_in_pos, idx, c_0));
    };
    Sirit::Id p0 = load_pos(c_0);
    Sirit::Id p1 = load_pos(c_1);
    Sirit::Id p2 = load_pos(c_2);
    Sirit::Id p3 = mod.OpFSub(t_v4f, mod.OpFAdd(t_v4f, p1, p2), p0);

    std::vector<std::array<Sirit::Id, 4>> param_vals(num_params);
    for (uint32_t p = 0; p < num_params; ++p) {
        Sirit::Id a0 = mod.OpLoad(t_v4f, mod.OpAccessChain(t_ptr_in_v4f, v_in_params[p], c_0));
        Sirit::Id a1 = mod.OpLoad(t_v4f, mod.OpAccessChain(t_ptr_in_v4f, v_in_params[p], c_1));
        Sirit::Id a2 = mod.OpLoad(t_v4f, mod.OpAccessChain(t_ptr_in_v4f, v_in_params[p], c_2));
        Sirit::Id a3 = mod.OpFSub(t_v4f, mod.OpFAdd(t_v4f, a1, a2), a0);
        param_vals[p] = { a0, a1, a2, a3 };
    }

    const Sirit::Id pos_arr[4] = { p0, p1, p2, p3 };
    const Sirit::Id out_pos_ptr = mod.OpAccessChain(t_ptr_out_v4f, v_out_pos, c_0);
    for (int v = 0; v < 4; ++v) {
        mod.OpStore(out_pos_ptr, pos_arr[v]);
        for (uint32_t p = 0; p < num_params; ++p) {
            mod.OpStore(v_out_params[p], param_vals[p][v]);
        }
        mod.OpEmitVertex();
    }
    mod.OpEndPrimitive();
    mod.OpReturn();
    mod.OpFunctionEnd();

    mod.AddEntryPoint(spv::ExecutionModel::Geometry, fn_main, "main", iface);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::Triangles);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::Invocations, 1u);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::OutputTriangleStrip);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::OutputVertices, 4u);

    output->shader_hash = fnv1a_u32(0x524543544C495354ULL, num_params);
    if (!copy_spv_out(mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
        set_err(output->error, sizeof(output->error), "failed to assemble rectlist GS");
        return false;
    }
    return true;
}

/* =========================== INDIRECT CLAMP COMPUTE SHADER =========================== */

bool gcn_emit_indirect_clamp_cs_sirit(GcnRecompileOutput *output) {
    if (!output) return false;
    std::memset(output, 0, sizeof(*output));

    Sirit::Module mod(0x00010300u);
    mod.AddCapability(spv::Capability::Shader);
    mod.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

    const Sirit::Id t_void = mod.TypeVoid();
    const Sirit::Id t_fn   = mod.TypeFunction(t_void);
    const Sirit::Id t_bool = mod.TypeBool();
    const Sirit::Id t_u32  = mod.TypeUInt(32);
    const Sirit::Id c_0    = mod.Constant(t_u32, 0u);
    const Sirit::Id c_1    = mod.Constant(t_u32, 1u);
    const Sirit::Id c_2    = mod.Constant(t_u32, 2u);
    const Sirit::Id c_3    = mod.Constant(t_u32, 3u);
    const Sirit::Id c_4    = mod.Constant(t_u32, 4u);
    const Sirit::Id c_65535 = mod.Constant(t_u32, 65535u);
    const Sirit::Id c_65536 = mod.Constant(t_u32, 65536u);
    const Sirit::Id c_262144 = mod.Constant(t_u32, 262144u);
    const Sirit::Id c_4194304 = mod.Constant(t_u32, 4194304u);
    const Sirit::Id c_16777216 = mod.Constant(t_u32, 16777216u);

    const Sirit::Id t_arr_u32 = mod.TypeRuntimeArray(t_u32);
    mod.Decorate(t_arr_u32, spv::Decoration::ArrayStride, 4u);

    const Sirit::Id t_ssbo_blk = mod.TypeStruct(t_arr_u32);
    mod.Decorate(t_ssbo_blk, spv::Decoration::Block);
    mod.MemberDecorate(t_ssbo_blk, 0u, spv::Decoration::Offset, 0u);

    const Sirit::Id t_pc_blk = mod.TypeStruct(t_u32, t_u32, t_u32, t_u32, t_u32, t_u32, t_u32, t_u32, t_u32);
    mod.Decorate(t_pc_blk, spv::Decoration::Block);
    for (uint32_t i = 0; i < 9u; ++i) {
        mod.MemberDecorate(t_pc_blk, i, spv::Decoration::Offset, i * 4u);
    }

    const Sirit::Id t_ptr_ssbo_blk = mod.TypePointer(spv::StorageClass::StorageBuffer, t_ssbo_blk);
    const Sirit::Id t_ptr_ssbo_u32 = mod.TypePointer(spv::StorageClass::StorageBuffer, t_u32);
    const Sirit::Id t_ptr_pc_blk = mod.TypePointer(spv::StorageClass::PushConstant, t_pc_blk);
    const Sirit::Id t_ptr_pc_u32 = mod.TypePointer(spv::StorageClass::PushConstant, t_u32);

    const Sirit::Id v_src = mod.AddGlobalVariable(t_ptr_ssbo_blk, spv::StorageClass::StorageBuffer);
    mod.Decorate(v_src, spv::Decoration::DescriptorSet, 0u);
    mod.Decorate(v_src, spv::Decoration::Binding, 0u);
    mod.Decorate(v_src, spv::Decoration::NonWritable);

    const Sirit::Id v_dst = mod.AddGlobalVariable(t_ptr_ssbo_blk, spv::StorageClass::StorageBuffer);
    mod.Decorate(v_dst, spv::Decoration::DescriptorSet, 0u);
    mod.Decorate(v_dst, spv::Decoration::Binding, 1u);

    const Sirit::Id v_pc = mod.AddGlobalVariable(t_ptr_pc_blk, spv::StorageClass::PushConstant);

    const Sirit::Id fn_main = mod.OpFunction(t_void, spv::FunctionControlMask::MaskNone, t_fn);
    mod.AddLabel();

    auto load_pc = [&](uint32_t idx) {
        return mod.OpLoad(t_u32, mod.OpAccessChain(t_ptr_pc_u32, v_pc, mod.Constant(t_u32, idx)));
    };
    auto load_src = [&](Sirit::Id idx) {
        return mod.OpLoad(t_u32, mod.OpAccessChain(t_ptr_ssbo_u32, v_src, c_0, idx));
    };
    auto store_dst = [&](Sirit::Id idx, Sirit::Id val) {
        mod.OpStore(mod.OpAccessChain(t_ptr_ssbo_u32, v_dst, c_0, idx), val);
    };

    const Sirit::Id src_off = load_pc(0u);
    const Sirit::Id dst_off = load_pc(1u);
    const Sirit::Id mode    = load_pc(2u);
    const Sirit::Id max_x   = load_pc(3u);
    Sirit::Id fb[5];
    for (uint32_t i = 0; i < 5u; ++i) fb[i] = load_pc(4u + i);

    const Sirit::Id is_mode0 = mod.OpIEqual(t_bool, mode, c_0);
    const Sirit::Id has_v3   = mod.OpUGreaterThanEqual(t_bool, mode, c_1);
    const Sirit::Id has_v4   = mod.OpUGreaterThanEqual(t_bool, mode, c_2);

    const Sirit::Id v0 = load_src(src_off);
    const Sirit::Id v1 = load_src(mod.OpIAdd(t_u32, src_off, c_1));
    const Sirit::Id v2 = load_src(mod.OpIAdd(t_u32, src_off, c_2));
    const Sirit::Id off3 = mod.OpSelect(t_u32, has_v3, c_3, c_0);
    const Sirit::Id off4 = mod.OpSelect(t_u32, has_v4, c_4, c_0);
    const Sirit::Id v3 = load_src(mod.OpIAdd(t_u32, src_off, off3));
    const Sirit::Id v4 = load_src(mod.OpIAdd(t_u32, src_off, off4));

    const Sirit::Id safe_v1 = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, v1, c_0), c_1, v1);
    const Sirit::Id safe_v2 = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, v2, c_0), c_1, v2);
    const Sirit::Id p01 = mod.OpIMul(t_u32, v0, v1);

    /* Dispatch check: v0<=max_x && v1<=65535 && v2<=65535 && p01<=262144 && p01<=262144/safe_v2 */
    const Sirit::Id dx_ok = mod.OpULessThanEqual(t_bool, v0, max_x);
    const Sirit::Id dy_ok = mod.OpULessThanEqual(t_bool, v1, c_65535);
    const Sirit::Id dz_ok = mod.OpULessThanEqual(t_bool, v2, c_65535);
    const Sirit::Id p01_ok = mod.OpULessThanEqual(t_bool, p01, c_262144);
    const Sirit::Id tot_ok = mod.OpULessThanEqual(t_bool, p01, mod.OpUDiv(t_u32, c_262144, safe_v2));
    const Sirit::Id disp_ok = mod.OpLogicalAnd(t_bool,
        mod.OpLogicalAnd(t_bool, mod.OpLogicalAnd(t_bool, dx_ok, dy_ok), dz_ok),
        mod.OpLogicalAnd(t_bool, p01_ok, tot_ok));

    /* Draw check: v0<=4194304 && v1<=65536 && v0<=16777216/safe_v1 */
    const Sirit::Id idx_ok = mod.OpULessThanEqual(t_bool, v0, c_4194304);
    const Sirit::Id ins_ok = mod.OpULessThanEqual(t_bool, v1, c_65536);
    const Sirit::Id dr_tot_ok = mod.OpULessThanEqual(t_bool, v0, mod.OpUDiv(t_u32, c_16777216, safe_v1));
    const Sirit::Id draw_ok = mod.OpLogicalAnd(t_bool, mod.OpLogicalAnd(t_bool, idx_ok, ins_ok), dr_tot_ok);

    const Sirit::Id ok = mod.OpSelect(t_bool, is_mode0, disp_ok, draw_ok);
    const Sirit::Id vs[5] = { v0, v1, v2, v3, v4 };
    for (uint32_t i = 0; i < 5u; ++i) {
        Sirit::Id chosen = mod.OpSelect(t_u32, ok, vs[i], fb[i]);
        Sirit::Id d_idx = (i == 0u) ? dst_off : mod.OpIAdd(t_u32, dst_off, mod.Constant(t_u32, i));
        store_dst(d_idx, chosen);
    }

    const Sirit::Id was_clamped = mod.OpLogicalAnd(t_bool, mod.OpLogicalNot(t_bool, ok), mod.OpIEqual(t_bool, fb[0], c_0));
    const Sirit::Id inc = mod.OpSelect(t_u32, was_clamped, c_1, c_0);
    mod.OpAtomicIAdd(t_u32,
                     mod.OpAccessChain(t_ptr_ssbo_u32, v_dst, c_0, c_0),
                     mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Device)),
                     mod.Constant(t_u32, static_cast<uint32_t>(spv::MemorySemanticsMask::MaskNone)),
                     inc);

    mod.OpReturn();
    mod.OpFunctionEnd();

    mod.AddEntryPoint(spv::ExecutionModel::GLCompute, fn_main, "main");
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::LocalSize, 1u, 1u, 1u);

    output->shader_hash = 0x494E44434C4D5031ULL; /* "INDCLMP1" */
    if (!copy_spv_out(mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
        set_err(output->error, sizeof(output->error), "failed to assemble indirect clamp CS");
        return false;
    }
    return true;
}

/* =========================== GRAPHICS RECOMPILER =========================== */

namespace {

struct GcnGfxCtx {
    Sirit::Module mod;
    const GcnGraphicsRecompileInput *in;
    GcnGraphicsRecompileOutput *out;

    Sirit::Id t_void{};
    Sirit::Id t_bool{};
    Sirit::Id t_u32{};
    Sirit::Id t_i32{};
    Sirit::Id t_f32{};
    Sirit::Id t_v2f{};
    Sirit::Id t_v3f{};
    Sirit::Id t_v4f{};
    Sirit::Id t_v2u{};
    Sirit::Id t_v3u{};
    Sirit::Id t_v4u{};
    Sirit::Id t_v2i{};
    Sirit::Id t_v3i{};
    Sirit::Id t_v4i{};
    Sirit::Id t_img2d{};
    Sirit::Id t_img2d_arr{};
    Sirit::Id t_sampled_img2d{};
    Sirit::Id t_sampled_img2d_arr{};
    Sirit::Id t_img2d_dref{};
    Sirit::Id t_img2d_arr_dref{};
    Sirit::Id t_sampled_img2d_dref{};
    Sirit::Id t_sampled_img2d_arr_dref{};
    Sirit::Id t_simg2d{};
    Sirit::Id t_simg2d_arr{};
    Sirit::Id t_uimg2d{};
    Sirit::Id t_uimg2d_arr{};
    Sirit::Id t_sampled_uimg2d{};
    Sirit::Id t_sampled_uimg2d_arr{};
    Sirit::Id t_suimg2d{};
    Sirit::Id t_suimg2d_arr{};
    Sirit::Id t_iimg2d{};
    Sirit::Id t_iimg2d_arr{};
    Sirit::Id t_sampled_iimg2d{};
    Sirit::Id t_sampled_iimg2d_arr{};
    Sirit::Id t_siimg2d{};
    Sirit::Id t_siimg2d_arr{};
    Sirit::Id t_img3d{};
    Sirit::Id t_sampled_img3d{};
    Sirit::Id t_simg3d{};
    Sirit::Id t_uimg3d{};
    Sirit::Id t_sampled_uimg3d{};
    Sirit::Id t_suimg3d{};
    Sirit::Id t_iimg3d{};
    Sirit::Id t_sampled_iimg3d{};
    Sirit::Id t_siimg3d{};

    Sirit::Id c_u0{}, c_u1{}, c_i0{}, c_f0{}, c_f1{};
    Sirit::Id c_true{}, c_false{};

    Sirit::Id t_ptr_ssbo_u32{};
    Sirit::Id t_ptr_ssbo_blk_ro{};
    Sirit::Id t_ptr_ssbo_blk_rw{};
    Sirit::Id t_ptr_pc_u32{};
    Sirit::Id t_ptr_in_v4f{};
    Sirit::Id t_ptr_out_v4f{};
    Sirit::Id t_ptr_out_v4u{};
    Sirit::Id t_ptr_out_v4i{};
    Sirit::Id t_ptr_out_f32{};
    Sirit::Id t_ptr_in_u32{};
    Sirit::Id t_ptr_in_bool{};
    Sirit::Id t_ptr_in_v3u{};
    Sirit::Id t_ptr_lds_u32{};
    Sirit::Id v_lds{};

    Sirit::Id v_pos{};     /* BuiltIn::Position (VS Output) */
    Sirit::Id v_pointsize{}; /* BuiltIn::PointSize (VS Output when POINT_LIST) */
    Sirit::Id v_vid{};     /* BuiltIn::VertexIndex (VS Input) */
    Sirit::Id v_iid{};     /* BuiltIn::InstanceIndex (VS Input) */
    Sirit::Id v_fragpos{}; /* BuiltIn::FragCoord (PS Input) */
    Sirit::Id v_frontface{}; /* BuiltIn::FrontFacing (PS Input) */
    Sirit::Id v_fragdepth{}; /* BuiltIn::FragDepth (PS Output) */
    Sirit::Id v_wgid{};    /* BuiltIn::WorkgroupId (CS Input) */
    Sirit::Id v_lid{};     /* BuiltIn::LocalInvocationId (CS Input) */
    Sirit::Id v_sg_lane{}; /* BuiltIn::SubgroupLocalInvocationId (PS quad swizzle) */
    Sirit::Id v_pc{};      /* PushConstant struct { uint32_t ud[32]; } */
    Sirit::Id ssbo_vars[GCN_MAX_SSBO_BINDINGS]{};
    Sirit::Id tex_vars[GCN_MAX_TEX_BINDINGS]{};
    Sirit::Id simg_vars[GCN_MAX_STORAGE_IMGS]{};
    Sirit::Id param_in[32]{};
    bool param_in_flat[32]{};
    Sirit::Id param_out[32]{};
    Sirit::Id mrt_out[8]{};
    std::vector<Sirit::Id> iface;
    std::vector<uint32_t> writelane_keys;
    std::unordered_map<uint32_t, Sirit::Id> writelane_vars;
    bool cap_image_query = false;
    bool cap_subgroup_basic = false;
    bool cap_subgroup_quad = false;
    bool cap_subgroup_shuffle = false;
    bool cap_storage_img_nofmt = false;
    bool cap_image_gather_ext = false;
    bool shader_has_ssbo_writes = false;
    bool uses_lds = false;
    uint32_t lds_dwords = 0;

    static DiagShaderStage diag_stage(GcnStage st) {
        if (st == GCN_STAGE_VS) return DIAG_SH_VS;
        if (st == GCN_STAGE_CS) return DIAG_SH_CS;
        return DIAG_SH_PS;
    }

    static bool desc_origin_eq(const GcnDescOrigin &a, const GcnDescOrigin &b) {
        return a.ind_depth == b.ind_depth && a.table_sgpr == b.table_sgpr &&
               a.off0_bytes == b.off0_bytes && a.off1_bytes == b.off1_bytes;
    }

    static GcnDescOrigin make_desc_origin(const SgprOrigin &o, uint32_t fallback_sgpr) {
        GcnDescOrigin d{};
        if (o.valid) {
            d.ind_depth = o.ind_depth;
            d.table_sgpr = o.table_sgpr;
            d.off0_bytes = o.off0_bytes;
            d.off1_bytes = o.off1_bytes;
        } else {
            d.ind_depth = 0u;
            d.table_sgpr = static_cast<uint8_t>(fallback_sgpr & 0xFFu);
            d.off0_bytes = 0u;
            d.off1_bytes = 0u;
        }
        return d;
    }

    struct TexPairKey {
        GcnDescOrigin tex{};
        GcnDescOrigin samp{};
        bool is_array = false;
        bool is_3d = false;
        bool is_dref = false;
        bool operator==(const TexPairKey &o) const {
            return desc_origin_eq(tex, o.tex) && desc_origin_eq(samp, o.samp) &&
                   is_array == o.is_array && is_3d == o.is_3d && is_dref == o.is_dref;
        }
    };
    struct SimgKey {
        GcnDescOrigin img{};
        bool is_array = false;
        bool is_3d = false;
        bool operator==(const SimgKey &o) const {
            return desc_origin_eq(img, o.img) && is_array == o.is_array && is_3d == o.is_3d;
        }
    };

    std::array<Sirit::Id, 104> sgprs{};
    std::array<SgprOrigin, 104> sgpr_origin{};
    std::array<Sirit::Id, 256> vgprs{};
    Sirit::Id vcc_lo{};
    Sirit::Id vcc_hi{};
    Sirit::Id scc{};
    Sirit::Id exec{};
    Sirit::Id m0_val{};
    Sirit::Id v_gds{};
    bool uses_gds = false;

    /* Structured CFG state (activated only when shader contains SOPP branches) */
    bool cfg_mode = false;
    bool cfg_barrier_mode = false;
    bool cfg_in_barrier_loop = false;
    bool exec_modified = false;
    std::array<bool, 104> used_sgpr{};
    std::array<bool, 256> used_vgpr{};
    Sirit::Id t_ptr_fn_u32{};
    Sirit::Id t_ptr_fn_bool{};
    Sirit::Id pc_var{};
    Sirit::Id iter_var{};
    Sirit::Id at_bar_var{};
    Sirit::Id v_wg_ctrl{};
    Sirit::Id vcc_lo_var{};
    Sirit::Id vcc_hi_var{};
    Sirit::Id scc_var{};
    Sirit::Id exec_var{};
    Sirit::Id m0_var{};
    std::array<Sirit::Id, 104> sgpr_vars{};
    std::array<Sirit::Id, 256> vgpr_vars{};
    uint32_t cfg_fallthrough_pc = 0xFFFFFFFFu;
    uint32_t cfg_dwords = 0u;
    bool cfg_block_terminated = false;

    Sirit::Id get_sgpr(uint32_t r) {
        if (r >= 104u) return c_u0;
        if (cfg_mode && sgpr_vars[r].value != 0u) return mod.OpLoad(t_u32, sgpr_vars[r]);
        return sgprs[r];
    }
    void set_sgpr(uint32_t r, Sirit::Id v) {
        if (r >= 104u) return;
        if (cfg_mode) {
            if (sgpr_vars[r].value != 0u) mod.OpStore(sgpr_vars[r], v);
        } else {
            sgprs[r] = v;
        }
    }
    Sirit::Id get_vgpr(uint32_t r) {
        if (r >= 256u) return c_u0;
        if (cfg_mode && vgpr_vars[r].value != 0u) return mod.OpLoad(t_u32, vgpr_vars[r]);
        return vgprs[r];
    }
    void set_vgpr(uint32_t r, Sirit::Id v) {
        if (r >= 256u) return;
        if (cfg_mode) {
            if (vgpr_vars[r].value != 0u) mod.OpStore(vgpr_vars[r], v);
        } else {
            vgprs[r] = v;
        }
    }
    Sirit::Id get_vcc_lo() { return cfg_mode ? mod.OpLoad(t_u32, vcc_lo_var) : vcc_lo; }
    void set_vcc_lo(Sirit::Id v) { if (cfg_mode) mod.OpStore(vcc_lo_var, v); else vcc_lo = v; }
    Sirit::Id get_vcc_hi() { return cfg_mode ? mod.OpLoad(t_u32, vcc_hi_var) : vcc_hi; }
    void set_vcc_hi(Sirit::Id v) { if (cfg_mode) mod.OpStore(vcc_hi_var, v); else vcc_hi = v; }
    Sirit::Id get_vcc() { return mod.OpINotEqual(t_bool, get_vcc_lo(), c_u0); }
    void set_vcc(Sirit::Id b) {
        set_vcc_lo(mod.OpSelect(t_u32, b, c_u1, c_u0));
        set_vcc_hi(c_u0);
    }
    Sirit::Id get_scc() { return cfg_mode ? mod.OpLoad(t_bool, scc_var) : scc; }
    void set_scc(Sirit::Id b) { if (cfg_mode) mod.OpStore(scc_var, b); else scc = b; }
    Sirit::Id get_exec() { return cfg_mode ? mod.OpLoad(t_bool, exec_var) : exec; }
    void set_exec(Sirit::Id b) { if (cfg_mode) mod.OpStore(exec_var, b); else exec = b; }
    Sirit::Id get_m0() { return cfg_mode ? mod.OpLoad(t_u32, m0_var) : m0_val; }
    void set_m0(Sirit::Id v) { if (cfg_mode) mod.OpStore(m0_var, v); else m0_val = v; }

    uint32_t ssbo_stage_count = 0;
    uint32_t tex_stage_count = 0;
    uint32_t simg_count = 0;
    struct SsboKey {
        GcnDescOrigin orig{};
        bool operator==(const SsboKey &o) const { return desc_origin_eq(orig, o.orig); }
    };
    SsboKey ssbo_keys[GCN_MAX_SSBO_BINDINGS]{};
    TexPairKey tex_for_pair[GCN_MAX_TEX_BINDINGS]{};
    uint8_t tex_num_type[GCN_MAX_TEX_BINDINGS]{};
    SimgKey simg_keys[GCN_MAX_STORAGE_IMGS]{};
    uint8_t simg_num_type[GCN_MAX_STORAGE_IMGS]{};
    bool in_fetch_shader = false;
    uint32_t current_vsrc_param_mask = 0;
    uint32_t interp_p1_attr[256]{};
    uint32_t interp_p1_chan[256]{};
    bool interp_p1_valid[256]{};

    GcnGfxCtx(const GcnGraphicsRecompileInput *inp, GcnGraphicsRecompileOutput *outp)
        : mod(0x00010300u), in(inp), out(outp) {
        std::memset(interp_p1_valid, 0, sizeof(interp_p1_valid));
        mod.AddCapability(spv::Capability::Shader);
        mod.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

        t_void = mod.TypeVoid();
        t_bool = mod.TypeBool();
        t_u32  = mod.TypeUInt(32);
        t_i32  = mod.TypeSInt(32);
        t_f32  = mod.TypeFloat(32);
        t_v2f  = mod.TypeVector(t_f32, 2);
        t_v3f  = mod.TypeVector(t_f32, 3);
        t_v4f  = mod.TypeVector(t_f32, 4);
        t_v2u  = mod.TypeVector(t_u32, 2);
        t_v3u  = mod.TypeVector(t_u32, 3);
        t_v4u  = mod.TypeVector(t_u32, 4);
        t_v2i  = mod.TypeVector(t_i32, 2);
        t_v3i  = mod.TypeVector(t_i32, 3);
        t_v4i  = mod.TypeVector(t_i32, 4);
        t_img2d = mod.TypeImage(t_f32, spv::Dim::Dim2D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_img2d_arr = mod.TypeImage(t_f32, spv::Dim::Dim2D, 0, true, false, 1, spv::ImageFormat::Unknown);
        t_sampled_img2d = mod.TypeSampledImage(t_img2d);
        t_sampled_img2d_arr = mod.TypeSampledImage(t_img2d_arr);
        t_img2d_dref = mod.TypeImage(t_f32, spv::Dim::Dim2D, 1, false, false, 1, spv::ImageFormat::Unknown);
        t_img2d_arr_dref = mod.TypeImage(t_f32, spv::Dim::Dim2D, 1, true, false, 1, spv::ImageFormat::Unknown);
        t_sampled_img2d_dref = mod.TypeSampledImage(t_img2d_dref);
        t_sampled_img2d_arr_dref = mod.TypeSampledImage(t_img2d_arr_dref);
        t_simg2d = mod.TypeImage(t_f32, spv::Dim::Dim2D, 0, false, false, 2, spv::ImageFormat::Unknown);
        t_simg2d_arr = mod.TypeImage(t_f32, spv::Dim::Dim2D, 0, true, false, 2, spv::ImageFormat::Unknown);
        t_uimg2d = mod.TypeImage(t_u32, spv::Dim::Dim2D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_uimg2d_arr = mod.TypeImage(t_u32, spv::Dim::Dim2D, 0, true, false, 1, spv::ImageFormat::Unknown);
        t_sampled_uimg2d = mod.TypeSampledImage(t_uimg2d);
        t_sampled_uimg2d_arr = mod.TypeSampledImage(t_uimg2d_arr);
        t_suimg2d = mod.TypeImage(t_u32, spv::Dim::Dim2D, 0, false, false, 2, spv::ImageFormat::Unknown);
        t_suimg2d_arr = mod.TypeImage(t_u32, spv::Dim::Dim2D, 0, true, false, 2, spv::ImageFormat::Unknown);
        t_iimg2d = mod.TypeImage(t_i32, spv::Dim::Dim2D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_iimg2d_arr = mod.TypeImage(t_i32, spv::Dim::Dim2D, 0, true, false, 1, spv::ImageFormat::Unknown);
        t_sampled_iimg2d = mod.TypeSampledImage(t_iimg2d);
        t_sampled_iimg2d_arr = mod.TypeSampledImage(t_iimg2d_arr);
        t_siimg2d = mod.TypeImage(t_i32, spv::Dim::Dim2D, 0, false, false, 2, spv::ImageFormat::Unknown);
        t_siimg2d_arr = mod.TypeImage(t_i32, spv::Dim::Dim2D, 0, true, false, 2, spv::ImageFormat::Unknown);
        t_img3d = mod.TypeImage(t_f32, spv::Dim::Dim3D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_sampled_img3d = mod.TypeSampledImage(t_img3d);
        t_simg3d = mod.TypeImage(t_f32, spv::Dim::Dim3D, 0, false, false, 2, spv::ImageFormat::Unknown);
        t_uimg3d = mod.TypeImage(t_u32, spv::Dim::Dim3D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_sampled_uimg3d = mod.TypeSampledImage(t_uimg3d);
        t_suimg3d = mod.TypeImage(t_u32, spv::Dim::Dim3D, 0, false, false, 2, spv::ImageFormat::Unknown);
        t_iimg3d = mod.TypeImage(t_i32, spv::Dim::Dim3D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_sampled_iimg3d = mod.TypeSampledImage(t_iimg3d);
        t_siimg3d = mod.TypeImage(t_i32, spv::Dim::Dim3D, 0, false, false, 2, spv::ImageFormat::Unknown);

        c_u0 = mod.Constant(t_u32, 0u);
        c_u1 = mod.Constant(t_u32, 1u);
        c_i0 = mod.Constant(t_i32, 0);
        c_f0 = mod.Constant(t_f32, 0.0f);
        c_f1 = mod.Constant(t_f32, 1.0f);
        c_true = mod.ConstantTrue(t_bool);
        c_false = mod.ConstantFalse(t_bool);

        t_ptr_ssbo_u32 = mod.TypePointer(spv::StorageClass::StorageBuffer, t_u32);
        t_ptr_in_v4f   = mod.TypePointer(spv::StorageClass::Input, t_v4f);
        t_ptr_out_v4f  = mod.TypePointer(spv::StorageClass::Output, t_v4f);
        t_ptr_out_v4u  = mod.TypePointer(spv::StorageClass::Output, t_v4u);
        t_ptr_out_v4i  = mod.TypePointer(spv::StorageClass::Output, t_v4i);
        t_ptr_out_f32  = mod.TypePointer(spv::StorageClass::Output, t_f32);
        t_ptr_in_u32   = mod.TypePointer(spv::StorageClass::Input, t_u32);
        t_ptr_in_bool  = mod.TypePointer(spv::StorageClass::Input, t_bool);
        t_ptr_in_v3u   = mod.TypePointer(spv::StorageClass::Input, t_v3u);
        t_ptr_fn_u32   = mod.TypePointer(spv::StorageClass::Function, t_u32);
        t_ptr_fn_bool  = mod.TypePointer(spv::StorageClass::Function, t_bool);

        sgprs.fill(c_u0);
        vgprs.fill(c_u0);
        for (uint32_t i = 0; i < 16u; ++i) {
            sgpr_origin[i] = { true, 0u, static_cast<uint8_t>(i), 0u, 0u };
        }
        vcc_lo = c_u0;
        vcc_hi = c_u0;
        scc = c_false;
        exec = c_true;
        m0_val = c_u0;
    }

    void ensure_image_query_cap() {
        if (!cap_image_query) { mod.AddCapability(spv::Capability::ImageQuery); cap_image_query = true; }
    }
    void ensure_subgroup_basic_cap() {
        if (!cap_subgroup_basic) {
            mod.AddCapability(spv::Capability::GroupNonUniform);
            cap_subgroup_basic = true;
        }
    }
    void ensure_subgroup_quad_cap() {
        if (!cap_subgroup_quad) {
            ensure_subgroup_basic_cap();
            mod.AddCapability(spv::Capability::GroupNonUniformQuad);
            cap_subgroup_quad = true;
        }
    }
    void ensure_subgroup_shuffle_cap() {
        if (!cap_subgroup_shuffle) {
            ensure_subgroup_basic_cap();
            mod.AddCapability(spv::Capability::GroupNonUniformShuffle);
            cap_subgroup_shuffle = true;
        }
    }
    void ensure_storage_img_nofmt_cap() {
        if (!cap_storage_img_nofmt) {
            mod.AddCapability(spv::Capability::StorageImageWriteWithoutFormat);
            cap_storage_img_nofmt = true;
        }
    }
    void ensure_lds_var() {
        if (v_lds.value != 0u) return;
        uses_lds = true;
        if (in->stage == GCN_STAGE_CS) {
            uint32_t max_bytes = (in->cs_max_lds_bytes >= 4096u)
                ? std::min(in->cs_max_lds_bytes, 65536u)
                : 32768u;
            if (cfg_barrier_mode && max_bytes > 4096u) {
                max_bytes -= 4u; /* Reserve 4 bytes for Workgroup v_wg_ctrl barrier state */
            }
            /* Preserve full 32 KiB LDS (8191 dwords when barrier state uses 4 bytes) instead of rounding down to 16 KiB. */
            lds_dwords = std::max<uint32_t>(1024u, max_bytes / 4u);
            Sirit::Id t_arr = mod.TypeArray(t_u32, mod.Constant(t_u32, lds_dwords));
            Sirit::Id t_ptr_arr = mod.TypePointer(spv::StorageClass::Workgroup, t_arr);
            t_ptr_lds_u32 = mod.TypePointer(spv::StorageClass::Workgroup, t_u32);
            v_lds = mod.AddGlobalVariable(t_ptr_arr, spv::StorageClass::Workgroup);
        } else {
            lds_dwords = 256u;
            Sirit::Id t_arr = mod.TypeArray(t_u32, mod.Constant(t_u32, lds_dwords));
            Sirit::Id t_ptr_arr = mod.TypePointer(spv::StorageClass::Private, t_arr);
            t_ptr_lds_u32 = mod.TypePointer(spv::StorageClass::Private, t_u32);
            v_lds = mod.AddGlobalVariable(t_ptr_arr, spv::StorageClass::Private);
        }
    }
    void ensure_gds_var() {
        if (v_gds.value != 0u) return;
        uses_gds = true;
        out->uses_gds = true;
        if (t_ptr_ssbo_blk_rw.value == 0u) {
            Sirit::Id t_rta = mod.TypeRuntimeArray(t_u32);
            Sirit::Id t_blk = mod.TypeStruct(t_rta);
            mod.Decorate(t_rta, spv::Decoration::ArrayStride, 4u);
            mod.Decorate(t_blk, spv::Decoration::Block);
            mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
            t_ptr_ssbo_blk_rw = mod.TypePointer(spv::StorageClass::StorageBuffer, t_blk);
        }
        v_gds = mod.AddGlobalVariable(t_ptr_ssbo_blk_rw, spv::StorageClass::StorageBuffer);
        mod.Decorate(v_gds, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(v_gds, spv::Decoration::Binding, GCN_CS_GDS_BINDING);
    }
    void ensure_sg_lane() {
        if (v_sg_lane.value != 0u) return;
        ensure_subgroup_basic_cap();
        v_sg_lane = mod.AddGlobalVariable(t_ptr_in_u32, spv::StorageClass::Input);
        mod.Decorate(v_sg_lane, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupLocalInvocationId);
        if (in->stage == GCN_STAGE_PS) {
            mod.Decorate(v_sg_lane, spv::Decoration::Flat);
        }
        iface.push_back(v_sg_lane);
    }
    void ensure_fragdepth() {
        if (v_fragdepth.value != 0u) return;
        v_fragdepth = mod.AddGlobalVariable(t_ptr_out_f32, spv::StorageClass::Output);
        mod.Decorate(v_fragdepth, spv::Decoration::BuiltIn, spv::BuiltIn::FragDepth);
        iface.push_back(v_fragdepth);
        out->exports_depth = true;
    }
    void ensure_pointsize() {
        if (v_pointsize.value != 0u) return;
        v_pointsize = mod.AddGlobalVariable(t_ptr_out_f32, spv::StorageClass::Output);
        mod.Decorate(v_pointsize, spv::Decoration::BuiltIn, spv::BuiltIn::PointSize);
        iface.push_back(v_pointsize);
    }
    void ensure_frontface() {
        if (v_frontface.value != 0u) return;
        v_frontface = mod.AddGlobalVariable(t_ptr_in_bool, spv::StorageClass::Input);
        mod.Decorate(v_frontface, spv::Decoration::BuiltIn, spv::BuiltIn::FrontFacing);
        iface.push_back(v_frontface);
    }

    Sirit::Id as_f32(Sirit::Id u) { return mod.OpBitcast(t_f32, u); }
    Sirit::Id as_u32(Sirit::Id f) { return mod.OpBitcast(t_u32, f); }

    void ensure_push_constants() {
        if (v_pc.value != 0u) return;
        uint32_t pc_dws = (in->stage == GCN_STAGE_CS) ? 16u : 32u;
        Sirit::Id c_sz = mod.Constant(t_u32, pc_dws);
        Sirit::Id t_arr = mod.TypeArray(t_u32, c_sz);
        Sirit::Id t_blk = mod.TypeStruct(t_arr);
        mod.Decorate(t_arr, spv::Decoration::ArrayStride, 4u);
        mod.Decorate(t_blk, spv::Decoration::Block);
        mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
        Sirit::Id t_ptr_blk = mod.TypePointer(spv::StorageClass::PushConstant, t_blk);
        t_ptr_pc_u32 = mod.TypePointer(spv::StorageClass::PushConstant, t_u32);
        v_pc = mod.AddGlobalVariable(t_ptr_blk, spv::StorageClass::PushConstant);
    }

    Sirit::Id get_or_add_ssbo(uint32_t sbase_sgpr, bool is_ptr, bool writable = false) {
        const uint32_t base = (in->stage == GCN_STAGE_PS) ? GCN_PS_SSBO_BASE : GCN_VS_SSBO_BASE;
        const uint32_t max_ssbos = (in->stage == GCN_STAGE_CS) ? GCN_MAX_SSBO_BINDINGS : GCN_STAGE_MAX_SSBOS;
        /* Keep SPIR-V NonWritable omission conservative for VVL cleanliness, but only mark
         * out->buf_is_writable when this instruction actually writes to the binding. */
        const bool spv_rw = writable || shader_has_ssbo_writes || (in->stage == GCN_STAGE_CS);
        GcnDescOrigin orig = (sbase_sgpr < 104u)
            ? make_desc_origin(sgpr_origin[sbase_sgpr], sbase_sgpr)
            : make_desc_origin({}, sbase_sgpr);
        SsboKey key{ orig };
        for (uint32_t i = 0; i < ssbo_stage_count; ++i) {
            if (ssbo_keys[base + i] == key) {
                if (writable) out->buf_is_writable[base + i] = true;
                return ssbo_vars[base + i];
            }
        }
        if (ssbo_stage_count >= max_ssbos) {
            if (writable) out->buf_is_writable[base] = true;
            return ssbo_vars[base];
        }
        uint32_t binding = base + (ssbo_stage_count++);
        ssbo_keys[binding] = key;
        out->used_buffers_mask |= (1u << binding);
        out->buf_sgpr_base[binding] = orig.table_sgpr;
        out->buf_is_ptr[binding] = is_ptr;
        out->buf_is_writable[binding] = writable;
        out->buf_is_indirect[binding] = (orig.ind_depth > 0u);
        out->buf_indirect_dw_off[binding] = orig.off0_bytes / 4u;
        out->buf_origin[binding] = orig;

        Sirit::Id ptr_blk;
        if (spv_rw) {
            if (t_ptr_ssbo_blk_rw.value == 0u) {
                Sirit::Id t_rta = mod.TypeRuntimeArray(t_u32);
                Sirit::Id t_blk = mod.TypeStruct(t_rta);
                mod.Decorate(t_rta, spv::Decoration::ArrayStride, 4u);
                mod.Decorate(t_blk, spv::Decoration::Block);
                mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
                t_ptr_ssbo_blk_rw = mod.TypePointer(spv::StorageClass::StorageBuffer, t_blk);
            }
            ptr_blk = t_ptr_ssbo_blk_rw;
        } else {
            if (t_ptr_ssbo_blk_ro.value == 0u) {
                Sirit::Id t_rta = mod.TypeRuntimeArray(t_u32);
                Sirit::Id t_blk = mod.TypeStruct(t_rta);
                mod.Decorate(t_rta, spv::Decoration::ArrayStride, 4u);
                mod.Decorate(t_blk, spv::Decoration::Block);
                mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
                mod.MemberDecorate(t_blk, 0u, spv::Decoration::NonWritable);
                t_ptr_ssbo_blk_ro = mod.TypePointer(spv::StorageClass::StorageBuffer, t_blk);
            }
            ptr_blk = t_ptr_ssbo_blk_ro;
        }
        Sirit::Id var = mod.AddGlobalVariable(ptr_blk, spv::StorageClass::StorageBuffer);
        mod.Decorate(var, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(var, spv::Decoration::Binding, binding);
        ssbo_vars[binding] = var;
        return var;
    }

    Sirit::Id img_type_for(bool is_arr, uint8_t nt, bool is_storage, bool is_3d = false) const {
        if (is_3d) {
            if (is_storage) {
                if (nt == 1u) return t_suimg3d;
                if (nt == 2u) return t_siimg3d;
                return t_simg3d;
            }
            if (nt == 1u) return t_uimg3d;
            if (nt == 2u) return t_iimg3d;
            return t_img3d;
        }
        if (is_storage) {
            if (nt == 1u) return is_arr ? t_suimg2d_arr : t_suimg2d;
            if (nt == 2u) return is_arr ? t_siimg2d_arr : t_siimg2d;
            return is_arr ? t_simg2d_arr : t_simg2d;
        }
        if (nt == 1u) return is_arr ? t_uimg2d_arr : t_uimg2d;
        if (nt == 2u) return is_arr ? t_iimg2d_arr : t_iimg2d;
        return is_arr ? t_img2d_arr : t_img2d;
    }
    Sirit::Id sampled_img_type_for(bool is_arr, uint8_t nt, bool is_3d = false, bool is_dref = false) const {
        if (is_3d) {
            if (nt == 1u) return t_sampled_uimg3d;
            if (nt == 2u) return t_sampled_iimg3d;
            return t_sampled_img3d;
        }
        if (is_dref && nt == 0u) return is_arr ? t_sampled_img2d_arr_dref : t_sampled_img2d_dref;
        if (nt == 1u) return is_arr ? t_sampled_uimg2d_arr : t_sampled_uimg2d;
        if (nt == 2u) return is_arr ? t_sampled_iimg2d_arr : t_sampled_iimg2d;
        return is_arr ? t_sampled_img2d_arr : t_sampled_img2d;
    }
    Sirit::Id vec4_type_for(uint8_t nt) const {
        if (nt == 1u) return t_v4u;
        if (nt == 2u) return t_v4i;
        return t_v4f;
    }

    Sirit::Id get_or_add_tex(uint32_t tex_sgpr, uint32_t samp_sgpr, bool is_array,
                             bool *out_actual_arr, uint8_t *out_num_type,
                             uint32_t *out_slot = nullptr, bool *out_is_3d = nullptr,
                             bool is_dref = false) {
        const uint32_t base = (in->stage == GCN_STAGE_PS) ? GCN_PS_TEX_BASE : GCN_VS_TEX_BASE;
        GcnDescOrigin t_orig = (tex_sgpr < 104u)
            ? make_desc_origin(sgpr_origin[tex_sgpr], tex_sgpr)
            : make_desc_origin({}, tex_sgpr);
        GcnDescOrigin s_orig = (samp_sgpr < 104u)
            ? make_desc_origin(sgpr_origin[samp_sgpr], samp_sgpr)
            : make_desc_origin({}, samp_sgpr);

        for (uint32_t i = 0; i < tex_stage_count; ++i) {
            uint32_t cand = base + i;
            bool cand_3d = ((in->tex_3d_mask >> cand) & 1ULL) != 0ULL;
            bool cand_cube = !cand_3d && ((in->tex_cube_mask >> cand) & 1ULL) != 0ULL;
            bool eff_arr = cand_3d ? false : (is_array || cand_cube);
            bool cand_dref = is_dref && !cand_3d && (tex_num_type[cand] == 0u) &&
                             (((in->tex_dref_mask >> cand) & 1ULL) != 0ULL);
            if (desc_origin_eq(tex_for_pair[cand].tex, t_orig) &&
                desc_origin_eq(tex_for_pair[cand].samp, s_orig) &&
                tex_for_pair[cand].is_array == eff_arr &&
                tex_for_pair[cand].is_3d == cand_3d &&
                tex_for_pair[cand].is_dref == cand_dref) {
                if (out_actual_arr) *out_actual_arr = tex_for_pair[cand].is_array;
                if (out_num_type) *out_num_type = tex_num_type[cand];
                if (out_slot) *out_slot = cand;
                if (out_is_3d) *out_is_3d = tex_for_pair[cand].is_3d;
                return tex_vars[cand];
            }
        }
        if (tex_stage_count >= GCN_STAGE_MAX_TEX) {
            uint32_t pick = base;
            for (uint32_t i = 0; i < tex_stage_count; ++i) {
                bool cand_dref = is_dref && !tex_for_pair[base + i].is_3d && (tex_num_type[base + i] == 0u) &&
                                 (((in->tex_dref_mask >> (base + i)) & 1ULL) != 0ULL);
                if (tex_for_pair[base + i].is_array == is_array &&
                    !tex_for_pair[base + i].is_3d &&
                    tex_for_pair[base + i].is_dref == cand_dref) {
                    pick = base + i;
                    break;
                }
            }
            if (out_actual_arr) *out_actual_arr = tex_for_pair[pick].is_array;
            if (out_num_type) *out_num_type = tex_num_type[pick];
            if (out_slot) *out_slot = pick;
            if (out_is_3d) *out_is_3d = tex_for_pair[pick].is_3d;
            return tex_vars[pick];
        }
        uint32_t slot = base + (tex_stage_count++);
        bool is_3d = ((in->tex_3d_mask >> slot) & 1ULL) != 0ULL;
        bool is_cube = !is_3d && ((in->tex_cube_mask >> slot) & 1ULL) != 0ULL;
        bool eff_arr = is_3d ? false : (is_array || is_cube);
        uint8_t nt = ((in->tex_uint_mask >> slot) & 1ULL) ? 1u
                   : (((in->tex_sint_mask >> slot) & 1ULL) ? 2u : 0u);
        bool eff_dref = is_dref && !is_3d && (nt == 0u) && (((in->tex_dref_mask >> slot) & 1ULL) != 0ULL);
        TexPairKey key{ t_orig, s_orig, eff_arr, is_3d, eff_dref };
        tex_for_pair[slot] = key;
        tex_num_type[slot] = nt;
        out->used_textures_mask |= (1ULL << slot);
        out->tex_sgpr_base[slot] = t_orig.table_sgpr;
        out->samp_sgpr_base[slot] = s_orig.table_sgpr;
        out->tex_is_indirect[slot] = (t_orig.ind_depth > 0u);
        out->tex_indirect_dw_off[slot] = t_orig.off0_bytes / 4u;
        out->samp_is_indirect[slot] = (s_orig.ind_depth > 0u);
        out->samp_indirect_dw_off[slot] = s_orig.off0_bytes / 4u;
        out->tex_is_array[slot] = eff_arr;
        out->tex_is_3d[slot] = is_3d;
        out->tex_origin[slot] = t_orig;
        out->samp_origin[slot] = s_orig;

        Sirit::Id sampled_t = sampled_img_type_for(eff_arr, nt, is_3d, eff_dref);
        Sirit::Id t_ptr = mod.TypePointer(spv::StorageClass::UniformConstant, sampled_t);
        Sirit::Id var = mod.AddGlobalVariable(t_ptr, spv::StorageClass::UniformConstant);
        mod.Decorate(var, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(var, spv::Decoration::Binding, GCN_MAX_SSBO_BINDINGS + slot);
        tex_vars[slot] = var;
        if (out_actual_arr) *out_actual_arr = eff_arr;
        if (out_num_type) *out_num_type = nt;
        if (out_slot) *out_slot = slot;
        if (out_is_3d) *out_is_3d = is_3d;
        return var;
    }

    Sirit::Id get_or_add_storage_img(uint32_t tex_sgpr, bool is_array,
                                     bool *out_actual_arr, uint8_t *out_num_type,
                                     bool *out_is_3d = nullptr) {
        GcnDescOrigin orig = (tex_sgpr < 104u)
            ? make_desc_origin(sgpr_origin[tex_sgpr], tex_sgpr)
            : make_desc_origin({}, tex_sgpr);
        for (uint32_t i = 0; i < simg_count; ++i) {
            bool cand_3d = ((in->simg_3d_mask >> i) & 1u) != 0u;
            bool eff_arr = cand_3d ? false : is_array;
            if (desc_origin_eq(simg_keys[i].img, orig) &&
                simg_keys[i].is_array == eff_arr &&
                simg_keys[i].is_3d == cand_3d) {
                if (out_actual_arr) *out_actual_arr = simg_keys[i].is_array;
                if (out_num_type) *out_num_type = simg_num_type[i];
                if (out_is_3d) *out_is_3d = simg_keys[i].is_3d;
                return simg_vars[i];
            }
        }
        if (simg_count >= GCN_MAX_STORAGE_IMGS) {
            uint32_t pick = 0u;
            for (uint32_t i = 0; i < simg_count; ++i) {
                if (simg_keys[i].is_array == is_array && !simg_keys[i].is_3d) {
                    pick = i;
                    break;
                }
            }
            if (out_actual_arr) *out_actual_arr = simg_keys[pick].is_array;
            if (out_num_type) *out_num_type = simg_num_type[pick];
            if (out_is_3d) *out_is_3d = simg_keys[pick].is_3d;
            return simg_vars[pick];
        }
        uint32_t slot = simg_count++;
        bool is_3d = ((in->simg_3d_mask >> slot) & 1u) != 0u;
        bool eff_arr = is_3d ? false : is_array;
        SimgKey key{ orig, eff_arr, is_3d };
        uint8_t nt = ((in->simg_uint_mask >> slot) & 1u) ? 1u
                   : (((in->simg_sint_mask >> slot) & 1u) ? 2u : 0u);
        simg_keys[slot] = key;
        simg_num_type[slot] = nt;
        out->used_storage_imgs_mask |= (1u << slot);
        out->simg_sgpr_base[slot] = orig.table_sgpr;
        out->simg_is_indirect[slot] = (orig.ind_depth > 0u);
        out->simg_indirect_dw_off[slot] = orig.off0_bytes / 4u;
        out->simg_is_array[slot] = eff_arr;
        out->simg_is_3d[slot] = is_3d;
        out->simg_origin[slot] = orig;

        Sirit::Id img_t = img_type_for(eff_arr, nt, true, is_3d);
        Sirit::Id t_ptr = mod.TypePointer(spv::StorageClass::UniformConstant, img_t);
        Sirit::Id var = mod.AddGlobalVariable(t_ptr, spv::StorageClass::UniformConstant);
        mod.Decorate(var, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(var, spv::Decoration::Binding, GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + slot);
        simg_vars[slot] = var;
        if (out_actual_arr) *out_actual_arr = eff_arr;
        if (out_num_type) *out_num_type = nt;
        if (out_is_3d) *out_is_3d = is_3d;
        return var;
    }

    static bool is_lds_ds_op(uint32_t op) {
        if (op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x36u || op == 0x37u || op == 0x38u ||
            op == 0x4Du || op == 0x4Eu || op == 0x4Fu ||
            op == 0x76u || op == 0x77u || op == 0x78u) {
            return true;
        }
        uint32_t base = op & 0x1Fu;
        bool is_atomic_range = (op <= 0x0Bu) || (op >= 0x20u && op <= 0x2Bu);
        return is_atomic_range && (base == 0x00u || base == 0x01u || (base >= 0x05u && base <= 0x0Bu));
    }

    void resolve_ps_attr(uint32_t attr, uint32_t *out_loc, bool *out_use_default,
                         uint32_t *out_def_val, bool *out_flat) const {
        if (attr < 32u && ((in->spi_ps_input_cntl_mask >> attr) & 1u) != 0u) {
            uint32_t c = in->spi_ps_input_cntl[attr];
            *out_loc = c & 0x1Fu;
            *out_use_default = ((c >> 5) & 1u) != 0u;
            *out_def_val = (c >> 8) & 3u;
            *out_flat = ((c >> 10) & 1u) != 0u;
        } else {
            *out_loc = attr;
            *out_use_default = false;
            *out_def_val = 0u;
            *out_flat = false;
        }
    }

    void record_writelane_key(uint32_t vgpr, uint32_t lane) {
        uint32_t key = ((vgpr & 0xFFu) << 8) | (lane & 0x3Fu);
        if (std::find(writelane_keys.begin(), writelane_keys.end(), key) == writelane_keys.end()) {
            writelane_keys.push_back(key);
        }
    }

    void ensure_param_in(uint32_t loc, bool flat = false) {
        if (loc >= 32u) return;
        if (param_in[loc].value == 0u) {
            Sirit::Id var = mod.AddGlobalVariable(t_ptr_in_v4f, spv::StorageClass::Input);
            mod.Decorate(var, spv::Decoration::Location, loc);
            param_in[loc] = var;
            iface.push_back(var);
        }
        if (flat && !param_in_flat[loc]) {
            mod.Decorate(param_in[loc], spv::Decoration::Flat);
            param_in_flat[loc] = true;
        }
        if (loc + 1u > out->num_params_in) out->num_params_in = loc + 1u;
    }

    void ensure_param_out(uint32_t loc) {
        if (loc >= 32u) return;
        if (param_out[loc].value == 0u) {
            Sirit::Id var = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
            mod.Decorate(var, spv::Decoration::Location, loc);
            param_out[loc] = var;
            iface.push_back(var);
        }
        if (loc + 1u > out->num_params_out) out->num_params_out = loc + 1u;
    }

    void ensure_mrt_out(uint32_t idx) {
        if (idx >= 8u || in->suppress_color_exports) return;
        if (mrt_out[idx].value == 0u) {
            uint8_t nt = in->mrt_num_type[idx];
            Sirit::Id ptr_t = (nt == 1u) ? t_ptr_out_v4u : ((nt == 2u) ? t_ptr_out_v4i : t_ptr_out_v4f);
            Sirit::Id var = mod.AddGlobalVariable(ptr_t, spv::StorageClass::Output);
            mod.Decorate(var, spv::Decoration::Location, idx);
            mrt_out[idx] = var;
            iface.push_back(var);
        }
        out->exported_mrt_mask |= (1u << idx);
    }

    void setup_stage_io() {
        if (in->stage == GCN_STAGE_VS) {
            v_pos = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
            mod.Decorate(v_pos, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
            iface.push_back(v_pos);
            if (in->emit_point_size) ensure_pointsize();

            v_vid = mod.AddGlobalVariable(t_ptr_in_u32, spv::StorageClass::Input);
            mod.Decorate(v_vid, spv::Decoration::BuiltIn, spv::BuiltIn::VertexIndex);
            iface.push_back(v_vid);

            v_iid = mod.AddGlobalVariable(t_ptr_in_u32, spv::StorageClass::Input);
            mod.Decorate(v_iid, spv::Decoration::BuiltIn, spv::BuiltIn::InstanceIndex);
            iface.push_back(v_iid);
        } else if (in->stage == GCN_STAGE_PS) {
            v_fragpos = mod.AddGlobalVariable(t_ptr_in_v4f, spv::StorageClass::Input);
            mod.Decorate(v_fragpos, spv::Decoration::BuiltIn, spv::BuiltIn::FragCoord);
            iface.push_back(v_fragpos);
        } else if (in->stage == GCN_STAGE_CS) {
            v_wgid = mod.AddGlobalVariable(t_ptr_in_v3u, spv::StorageClass::Input);
            mod.Decorate(v_wgid, spv::Decoration::BuiltIn, spv::BuiltIn::WorkgroupId);
            iface.push_back(v_wgid);

            v_lid = mod.AddGlobalVariable(t_ptr_in_v3u, spv::StorageClass::Input);
            mod.Decorate(v_lid, spv::Decoration::BuiltIn, spv::BuiltIn::LocalInvocationId);
            iface.push_back(v_lid);
        }
    }

    void predeclare_used_io(const uint32_t *code, size_t dwords, bool allow_fetch_scan) {
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            if (ins.format == GCN_FMT_SOP1 && ins.opcode == 0x20u && !allow_fetch_scan) break;

            if (in->stage == GCN_STAGE_VS && ins.format == GCN_FMT_EXP && ins.exp_target >= 32u && ins.exp_target < 64u) {
                ensure_param_out(ins.exp_target - 32u);
            } else if (in->stage == GCN_STAGE_PS) {
                if (ins.format == GCN_FMT_VINTRP && ins.attr < 32u) {
                    uint32_t loc = ins.attr;
                    bool use_default = false, flat = false;
                    uint32_t def_val = 0u;
                    resolve_ps_attr(ins.attr, &loc, &use_default, &def_val, &flat);
                    if (ins.opcode == 2u) flat = true;
                    if (!use_default) ensure_param_in(loc, flat);
                } else if (ins.format == GCN_FMT_EXP && ins.exp_target < 8u) {
                    ensure_mrt_out(ins.exp_target);
                } else if (ins.format == GCN_FMT_EXP && ins.exp_target == 8u) {
                    ensure_fragdepth();
                }
            } else if (in->stage == GCN_STAGE_VS && ins.format == GCN_FMT_SOP1 &&
                       ins.opcode == 0x21u && allow_fetch_scan && in->is_mapped_fn) {
                /* Check if fetch shader pointer is valid */
                if (ins.src0 + 1u < 16u) {
                    uint64_t faddr = static_cast<uint64_t>(in->user_data[ins.src0]) |
                                     (static_cast<uint64_t>(in->user_data[ins.src0 + 1u]) << 32);
                    if (faddr >= 0x10000ULL && in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
                        const uint32_t *fcode = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr));
                        size_t fdw = gcn_measure_fetch_shader_dwords(fcode, 256u);
                        if (fdw > 0u) predeclare_used_io(fcode, fdw, false);
                    }
                }
            }
            if ((ins.format == GCN_FMT_MUBUF &&
                 ((ins.opcode >= 0x04u && ins.opcode <= 0x07u) ||
                  (ins.opcode >= 0x18u && ins.opcode <= 0x1Fu) ||
                  (ins.opcode >= 0x30u && ins.opcode <= 0x3Fu))) ||
                (ins.format == GCN_FMT_MTBUF &&
                 (ins.opcode >= 0x04u && ins.opcode <= 0x07u))) {
                shader_has_ssbo_writes = true;
            }
            if (ins.format == GCN_FMT_DS) {
                bool ds_gds = ((ins.raw0 >> 17) & 1u) != 0u && (in->stage == GCN_STAGE_CS);
                if (ds_gds) {
                    ensure_gds_var();
                } else if (is_lds_ds_op(ins.opcode)) {
                    ensure_lds_var();
                }
            }
            if (((ins.format == GCN_FMT_VOP2 && ins.opcode == 0x02u) ||
                 (ins.format == GCN_FMT_VOP3 && ins.opcode == 0x102u)) &&
                ins.src1 >= 128u && ins.src1 <= 191u && ins.dst < 256u) {
                record_writelane_key(ins.dst, ins.src1 - 128u);
            }
            if ((in->stage == GCN_STAGE_PS || in->stage == GCN_STAGE_CS) &&
                (in->has_subgroup_quad || in->has_subgroup_shuffle) &&
                ins.format == GCN_FMT_DS && ins.opcode == 0x35u) {
                ensure_sg_lane();
            }
            pos += ins.dword_len;
        }
        /* Honor hint for VS/PS interface matching (e.g. RectList GS or linked stages) */
        for (uint32_t p = 0; p < in->max_params_hint && p < 32u; ++p) {
            if (in->stage == GCN_STAGE_VS) ensure_param_out(p);
            else if (in->stage == GCN_STAGE_PS) ensure_param_in(p);
        }
    }

    Sirit::Id inline_float_const(uint32_t src) {
        float f = 0.0f;
        switch (src) {
        case 240u: f = 0.5f; break;
        case 241u: f = -0.5f; break;
        case 242u: f = 1.0f; break;
        case 243u: f = -1.0f; break;
        case 244u: f = 2.0f; break;
        case 245u: f = -2.0f; break;
        case 246u: f = 4.0f; break;
        case 247u: f = -4.0f; break;
        case 248u: f = 0.15915494f; break; /* 1 / (2*pi) */
        default:   f = 0.0f; break;
        }
        return mod.Constant(t_f32, f);
    }

    Sirit::Id read_src_u32(uint32_t src, bool has_lit, uint32_t lit) {
        if (src == 255u && has_lit) return mod.Constant(t_u32, lit);
        if (src >= 128u && src <= 192u) return mod.Constant(t_u32, src - 128u);
        if (src >= 193u && src <= 208u) {
            int32_t neg = -static_cast<int32_t>(src - 192u);
            return mod.Constant(t_u32, static_cast<uint32_t>(neg));
        }
        if (src >= 240u && src <= 248u) return as_u32(inline_float_const(src));
        if (src >= 256u && src < 512u) return get_vgpr(src - 256u);
        if (src < 104u) return get_sgpr(src);
        if (src == 106u) return get_vcc_lo();
        if (src == 107u) return get_vcc_hi();
        if (src == 124u) return get_m0(); /* m0 */
        if (src == 126u) return mod.OpSelect(t_u32, get_exec(), c_u1, c_u0);
        if (src == 253u) return mod.OpSelect(t_u32, get_scc(), c_u1, c_u0);
        return c_u0;
    }

    Sirit::Id read_src_hi_u32(uint32_t src) {
        if (src < 103u) return get_sgpr(src + 1u);
        if (src == 106u) return get_vcc_hi();
        if (src == 126u) return mod.OpSelect(t_u32, get_exec(), c_u1, c_u0);
        if (src == 253u) return mod.OpSelect(t_u32, get_scc(), c_u1, c_u0);
        return c_u0;
    }

    Sirit::Id read_src_f32(uint32_t src, bool has_lit, uint32_t lit, bool is_abs = false, bool is_neg = false) {
        Sirit::Id val;
        if (src >= 240u && src <= 248u) val = inline_float_const(src);
        else val = as_f32(read_src_u32(src, has_lit, lit));
        if (is_abs) val = mod.OpFAbs(t_f32, val);
        if (is_neg) val = mod.OpFNegate(t_f32, val);
        return val;
    }

    void write_sdst(uint32_t dst, Sirit::Id val) {
        if (dst < 104u) set_sgpr(dst, val);
        else if (dst == 106u) set_vcc_lo(val);
        else if (dst == 107u) set_vcc_hi(val);
        else if (dst == 124u) set_m0(val);
        else if (dst == 126u) {
            set_exec(mod.OpINotEqual(t_bool, val, c_u0));
            exec_modified = true;
        }
    }

    void write_sdst_hi(uint32_t dst, Sirit::Id val) {
        if (dst < 103u) set_sgpr(dst + 1u, val);
        else if (dst == 106u) set_vcc_hi(val);
    }

    void write_vdst(uint32_t dst, Sirit::Id val) {
        if (dst >= 256u) return;
        if (exec_modified) {
            val = mod.OpSelect(t_u32, get_exec(), val, get_vgpr(dst));
        }
        set_vgpr(dst, val);
    }

    template <typename Fn>
    void emit_if_exec(Fn &&body) {
        if (!exec_modified) {
            body();
            return;
        }
        Sirit::Id cond = get_exec();
        Sirit::Id lbl_body = mod.OpLabel();
        Sirit::Id lbl_after = mod.OpLabel();
        mod.OpSelectionMerge(lbl_after, spv::SelectionControlMask::MaskNone);
        mod.OpBranchConditional(cond, lbl_body, lbl_after);
        mod.AddLabel(lbl_body);
        body();
        mod.OpBranch(lbl_after);
        mod.AddLabel(lbl_after);
    }

    Sirit::Id apply_clamp_f32(Sirit::Id v, bool clamp, uint32_t omod = 0u) {
        if (omod == 1u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 2.0f));
        else if (omod == 2u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 4.0f));
        else if (omod == 3u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 0.5f));
        if (clamp) v = mod.OpNClamp(t_f32, v, c_f0, c_f1);
        return v;
    }

    Sirit::Id emit_mul_legacy_f32(Sirit::Id a, Sirit::Id b) {
        Sirit::Id az = mod.OpFOrdEqual(t_bool, a, c_f0);
        Sirit::Id bz = mod.OpFOrdEqual(t_bool, b, c_f0);
        return mod.OpSelect(t_f32, mod.OpLogicalOr(t_bool, az, bz), c_f0, mod.OpFMul(t_f32, a, b));
    }

    Sirit::Id load_ssbo_dw(Sirit::Id ssbo, Sirit::Id dw_idx) {
        Sirit::Id ptr = mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw_idx);
        return mod.OpLoad(t_u32, ptr);
    }

    void emit_vop1(uint32_t op, uint32_t dst, uint32_t src0, bool has_lit, uint32_t lit,
                   bool abs0 = false, bool neg0 = false, bool clamp = false, uint32_t omod = 0u) {
        Sirit::Id res = c_u0;
        bool is_float = false;
        switch (op) {
        case 0x00u: return; /* v_nop */
        case 0x01u: res = read_src_u32(src0, has_lit, lit); if (abs0 || neg0 || clamp || omod != 0u) { res = read_src_f32(src0, has_lit, lit, abs0, neg0); is_float = true; } break; /* v_mov_b32 */
        case 0x02u: write_sdst(dst, read_src_u32(src0, has_lit, lit)); return; /* v_readfirstlane_b32 */
        case 0x05u: res = mod.OpConvertSToF(t_f32, read_src_u32(src0, has_lit, lit)); is_float = true; break; /* v_cvt_f32_i32 */
        case 0x06u: res = mod.OpConvertUToF(t_f32, read_src_u32(src0, has_lit, lit)); is_float = true; break; /* v_cvt_f32_u32 */
        case 0x07u: res = mod.OpConvertFToU(t_u32, read_src_f32(src0, has_lit, lit, abs0, neg0)); break; /* v_cvt_u32_f32 */
        case 0x08u: res = mod.OpConvertFToS(t_i32, read_src_f32(src0, has_lit, lit, abs0, neg0)); res = mod.OpBitcast(t_u32, res); break; /* v_cvt_i32_f32 */
        case 0x0Bu: res = mod.OpCompositeExtract(t_f32, mod.OpUnpackHalf2x16(t_v2f, read_src_u32(src0, has_lit, lit)), 0u); is_float = true; break; /* v_cvt_f32_f16 */
        case 0x0Au: {
            Sirit::Id v2 = mod.OpCompositeConstruct(t_v2f, read_src_f32(src0, has_lit, lit, abs0, neg0), c_f0);
            res = mod.OpPackHalf2x16(t_u32, v2);
            break;
        }
        case 0x11u: /* v_cvt_f32_ubyte0 */
        case 0x12u: /* v_cvt_f32_ubyte1 */
        case 0x13u: /* v_cvt_f32_ubyte2 */
        case 0x14u: { /* v_cvt_f32_ubyte3 */
            uint32_t sh = (op - 0x11u) * 8u;
            Sirit::Id byte_u = mod.OpBitFieldUExtract(t_u32, read_src_u32(src0, has_lit, lit),
                                                      mod.Constant(t_u32, sh), mod.Constant(t_u32, 8u));
            res = mod.OpConvertUToF(t_f32, byte_u);
            is_float = true;
            break;
        }
        case 0x20u: res = mod.OpFract(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x21u: res = mod.OpTrunc(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x22u: res = mod.OpCeil(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x23u: res = mod.OpRoundEven(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x24u: res = mod.OpFloor(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x25u: res = mod.OpExp2(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break;
        case 0x27u: {
            Sirit::Id x = mod.OpFMax(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0),
                                     mod.Constant(t_f32, 1.17549435e-38f));
            res = mod.OpLog2(t_f32, x);
            is_float = true;
            break;
        }
        case 0x28u: { /* v_rcp_clamp_f32 */
            Sirit::Id x = read_src_f32(src0, has_lit, lit, abs0, neg0);
            Sirit::Id r = mod.OpFDiv(t_f32, c_f1, x);
            Sirit::Id cl = mod.OpNClamp(t_f32, r, mod.Constant(t_f32, -3.4028234e38f), mod.Constant(t_f32, 3.4028234e38f));
            res = mod.OpSelect(t_f32, mod.OpIsNan(t_bool, x), x, cl);
            is_float = true;
            break;
        }
        case 0x29u: { /* v_rcp_legacy_f32 */
            Sirit::Id x = read_src_f32(src0, has_lit, lit, abs0, neg0);
            Sirit::Id zero_or_inf = mod.OpLogicalOr(t_bool, mod.OpFOrdEqual(t_bool, x, c_f0), mod.OpIsInf(t_bool, x));
            res = mod.OpSelect(t_f32, zero_or_inf, c_f0, mod.OpFDiv(t_f32, c_f1, x));
            is_float = true;
            break;
        }
        case 0x2Au: /* v_rcp_f32 */
        case 0x2Bu: res = mod.OpFDiv(t_f32, c_f1, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break; /* v_rcp_iflag_f32 */
        case 0x2Cu: { /* v_rsq_clamp_f32 (GFX7) */
            Sirit::Id x = mod.OpNMax(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 1.17549435e-38f));
            res = mod.OpNMin(t_f32, mod.OpInverseSqrt(t_f32, x), mod.Constant(t_f32, 3.4028234e38f));
            is_float = true;
            break;
        }
        case 0x2Du: { /* v_rsq_legacy_f32 (GFX7) */
            Sirit::Id raw_x = read_src_f32(src0, has_lit, lit, abs0, neg0);
            Sirit::Id x = mod.OpNMax(t_f32, raw_x, mod.Constant(t_f32, 1.17549435e-38f));
            res = mod.OpSelect(t_f32, mod.OpIsInf(t_bool, raw_x), c_f0, mod.OpInverseSqrt(t_f32, x));
            is_float = true;
            break;
        }
        case 0x2Eu: { /* v_rsq_f32 (GFX7) */
            Sirit::Id x = mod.OpNMax(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 1.17549435e-38f));
            res = mod.OpInverseSqrt(t_f32, x);
            is_float = true;
            break;
        }
        case 0x33u: res = mod.OpSqrt(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break; /* v_sqrt_f32 */
        case 0x35u: res = mod.OpSin(t_f32, mod.OpFMul(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 6.2831853f))); is_float = true; break;
        case 0x36u: res = mod.OpCos(t_f32, mod.OpFMul(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 6.2831853f))); is_float = true; break;
        case 0x37u: res = mod.OpNot(t_u32, read_src_u32(src0, has_lit, lit)); break;
        case 0x38u: res = mod.OpBitReverse(t_u32, read_src_u32(src0, has_lit, lit)); break;
        case 0x39u: { /* v_ffbh_u32: count leading zeros */
            Sirit::Id x = read_src_u32(src0, has_lit, lit);
            Sirit::Id msb = mod.OpFindUMsb(t_u32, x);
            res = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, x, c_u0),
                               mod.Constant(t_u32, 0xFFFFFFFFu),
                               mod.OpISub(t_u32, mod.Constant(t_u32, 31u), msb));
            break;
        }
        case 0x3Au: res = mod.OpFindILsb(t_u32, read_src_u32(src0, has_lit, lit)); break; /* v_ffbl_b32 */
        case 0x3Bu: { /* v_ffbh_i32 */
            Sirit::Id x = read_src_u32(src0, has_lit, lit);
            Sirit::Id msb = mod.OpFindSMsb(t_i32, mod.OpBitcast(t_i32, x));
            Sirit::Id msb_u = mod.OpBitcast(t_u32, msb);
            res = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, msb_u, mod.Constant(t_u32, 0xFFFFFFFFu)),
                               msb_u, mod.OpISub(t_u32, mod.Constant(t_u32, 31u), msb_u));
            break;
        }
        case 0x42u: { /* v_movreld_b32: VGPR[dst + M0] = src0 */
            Sirit::Id val = read_src_u32(src0, has_lit, lit);
            Sirit::Id m0 = get_m0();
            for (uint32_t k = 0u; k < 16u && (dst + k) < 256u; ++k) {
                Sirit::Id hit = mod.OpIEqual(t_bool, m0, mod.Constant(t_u32, k));
                Sirit::Id cur = get_vgpr(dst + k);
                write_vdst(dst + k, mod.OpSelect(t_u32, hit, val, cur));
            }
            return;
        }
        case 0x43u: { /* v_movrels_b32: VGPR[dst] = VGPR[src0 + M0] */
            if (src0 >= 256u && src0 < 512u) {
                uint32_t base_v = src0 - 256u;
                Sirit::Id m0 = get_m0();
                Sirit::Id acc = get_vgpr(base_v);
                for (uint32_t k = 1u; k < 16u && (base_v + k) < 256u; ++k) {
                    Sirit::Id hit = mod.OpIEqual(t_bool, m0, mod.Constant(t_u32, k));
                    acc = mod.OpSelect(t_u32, hit, get_vgpr(base_v + k), acc);
                }
                res = acc;
            } else {
                res = read_src_u32(src0, has_lit, lit);
            }
            break;
        }
        case 0x44u: { /* v_movrelsd_b32: VGPR[dst + M0] = VGPR[src0 + M0] */
            Sirit::Id m0 = get_m0();
            Sirit::Id val = read_src_u32(src0, has_lit, lit);
            if (src0 >= 256u && src0 < 512u) {
                uint32_t base_v = src0 - 256u;
                Sirit::Id acc = get_vgpr(base_v);
                for (uint32_t k = 1u; k < 16u && (base_v + k) < 256u; ++k) {
                    Sirit::Id hit = mod.OpIEqual(t_bool, m0, mod.Constant(t_u32, k));
                    acc = mod.OpSelect(t_u32, hit, get_vgpr(base_v + k), acc);
                }
                val = acc;
            }
            for (uint32_t k = 0u; k < 16u && (dst + k) < 256u; ++k) {
                Sirit::Id hit = mod.OpIEqual(t_bool, m0, mod.Constant(t_u32, k));
                Sirit::Id cur = get_vgpr(dst + k);
                write_vdst(dst + k, mod.OpSelect(t_u32, hit, val, cur));
            }
            return;
        }
        default:
            out->unsupported_ops++;
            diag_shader_record_unsupported_op(
                diag_stage(in->stage),
                (uint32_t)GCN_FMT_VOP1, op, out->shader_hash,
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in->code)));
            res = read_src_u32(src0, has_lit, lit);
            break;
        }
        if (is_float) res = as_u32(apply_clamp_f32(res, clamp, omod));
        write_vdst(dst, res);
    }

    void emit_vop2(uint32_t op, uint32_t dst, uint32_t src0, uint32_t src1,
                   bool has_lit, uint32_t lit,
                   uint32_t abs_m = 0u, uint32_t neg_m = 0u, bool clamp = false, uint32_t omod = 0u,
                   bool is_vop3 = false, uint32_t src2 = 106u, uint32_t vop3_sdst = 106u) {
        auto rf0 = [&]() { return read_src_f32(src0, has_lit, lit, (abs_m & 1u) != 0, (neg_m & 1u) != 0); };
        auto rf1 = [&]() { return read_src_f32(src1, false, 0u, (abs_m & 2u) != 0, (neg_m & 2u) != 0); };
        auto ru0 = [&]() { return read_src_u32(src0, has_lit, lit); };
        auto ru1 = [&]() { return read_src_u32(src1, false, 0u); };
        auto read_cond = [&](uint32_t s) -> Sirit::Id {
            if (s == 106u) return get_vcc();
            if (s == 253u) return get_scc();
            return mod.OpINotEqual(t_bool, read_src_u32(s, false, 0u), c_u0);
        };
        auto write_carry = [&](Sirit::Id b) {
            if (!is_vop3 || vop3_sdst == 106u) {
                set_vcc(b);
            } else {
                write_sdst(vop3_sdst, mod.OpSelect(t_u32, b, c_u1, c_u0));
                write_sdst_hi(vop3_sdst, c_u0);
            }
        };

        Sirit::Id res = c_u0;
        bool is_float = false;
        switch (op) {
        case 0x00u: { /* v_cndmask_b32: src1 if cond else src0 */
            Sirit::Id v0 = ru0();
            if ((abs_m & 1u) != 0u) v0 = mod.OpBitwiseAnd(t_u32, v0, mod.Constant(t_u32, 0x7FFFFFFFu));
            if ((neg_m & 1u) != 0u) v0 = mod.OpBitwiseXor(t_u32, v0, mod.Constant(t_u32, 0x80000000u));
            Sirit::Id v1 = ru1();
            if ((abs_m & 2u) != 0u) v1 = mod.OpBitwiseAnd(t_u32, v1, mod.Constant(t_u32, 0x7FFFFFFFu));
            if ((neg_m & 2u) != 0u) v1 = mod.OpBitwiseXor(t_u32, v1, mod.Constant(t_u32, 0x80000000u));
            res = mod.OpSelect(t_u32, is_vop3 ? read_cond(src2) : get_vcc(), v1, v0);
            break;
        }
        case 0x01u: { /* v_readlane_b32: writes SGPR */
            Sirit::Id val = ru0();
            if (src0 >= 256u && src0 < 512u && src1 >= 128u && src1 <= 191u) {
                uint32_t key = ((src0 - 256u) << 8) | (src1 - 128u);
                auto it = writelane_vars.find(key);
                if (it != writelane_vars.end()) {
                    val = mod.OpLoad(t_u32, it->second);
                }
            }
            write_sdst(dst, val);
            if (dst < 104u) sgpr_origin[dst] = {};
            return;
        }
        case 0x02u: { /* v_writelane_b32: writes scalar lane of VGPR (ignores EXEC) */
            Sirit::Id val = ru0();
            if (src1 >= 128u && src1 <= 191u && dst < 256u) {
                uint32_t key = (dst << 8) | (src1 - 128u);
                auto it = writelane_vars.find(key);
                if (it != writelane_vars.end()) {
                    mod.OpStore(it->second, val);
                }
                if (src1 == 128u) {
                    write_vdst(dst, val);
                }
            } else {
                write_vdst(dst, val);
            }
            return;
        }
        case 0x03u: res = mod.OpFAdd(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x04u: res = mod.OpFSub(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x05u: res = mod.OpFSub(t_f32, rf1(), rf0()); is_float = true; break;
        case 0x07u: res = emit_mul_legacy_f32(rf0(), rf1()); is_float = true; break;
        case 0x08u: res = mod.OpFMul(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x09u: { /* v_mul_i32_i24: sign-extend low 24 bits before multiply */
            Sirit::Id c8 = mod.Constant(t_u32, 8u);
            Sirit::Id a = mod.OpShiftRightArithmetic(t_u32, mod.OpShiftLeftLogical(t_u32, ru0(), c8), c8);
            Sirit::Id b = mod.OpShiftRightArithmetic(t_u32, mod.OpShiftLeftLogical(t_u32, ru1(), c8), c8);
            res = mod.OpIMul(t_u32, a, b);
            break;
        }
        case 0x0Bu: { /* v_mul_u32_u24: mask low 24 bits before multiply */
            Sirit::Id m24 = mod.Constant(t_u32, 0xFFFFFFu);
            res = mod.OpIMul(t_u32, mod.OpBitwiseAnd(t_u32, ru0(), m24), mod.OpBitwiseAnd(t_u32, ru1(), m24));
            break;
        }
        case 0x0Du: /* v_min_legacy_f32 */
        case 0x0Fu: res = mod.OpNMin(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x0Eu: /* v_max_legacy_f32 */
        case 0x10u: res = mod.OpNMax(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x11u: res = mod.OpSMin(t_u32, ru0(), ru1()); break;
        case 0x12u: res = mod.OpSMax(t_u32, ru0(), ru1()); break;
        case 0x13u: res = mod.OpUMin(t_u32, ru0(), ru1()); break;
        case 0x14u: res = mod.OpUMax(t_u32, ru0(), ru1()); break;
        case 0x15u: res = mod.OpShiftRightLogical(t_u32, ru0(), mod.OpBitwiseAnd(t_u32, ru1(), mod.Constant(t_u32, 31u))); break;
        case 0x16u: res = mod.OpShiftRightLogical(t_u32, ru1(), mod.OpBitwiseAnd(t_u32, ru0(), mod.Constant(t_u32, 31u))); break;
        case 0x17u: res = mod.OpShiftRightArithmetic(t_u32, ru0(), mod.OpBitwiseAnd(t_u32, ru1(), mod.Constant(t_u32, 31u))); break;
        case 0x18u: res = mod.OpShiftRightArithmetic(t_u32, ru1(), mod.OpBitwiseAnd(t_u32, ru0(), mod.Constant(t_u32, 31u))); break;
        case 0x19u: res = mod.OpShiftLeftLogical(t_u32, ru0(), mod.OpBitwiseAnd(t_u32, ru1(), mod.Constant(t_u32, 31u))); break;
        case 0x1Au: res = mod.OpShiftLeftLogical(t_u32, ru1(), mod.OpBitwiseAnd(t_u32, ru0(), mod.Constant(t_u32, 31u))); break;
        case 0x1Bu: res = mod.OpBitwiseAnd(t_u32, ru0(), ru1()); break;
        case 0x1Cu: res = mod.OpBitwiseOr(t_u32, ru0(), ru1()); break;
        case 0x1Du: res = mod.OpBitwiseXor(t_u32, ru0(), ru1()); break;
        case 0x1Eu: res = mod.OpFAdd(t_f32, emit_mul_legacy_f32(rf0(), rf1()), as_f32(get_vgpr(dst < 256u ? dst : 0u))); is_float = true; break; /* v_mac_legacy_f32 */
        case 0x1Fu: res = mod.OpFma(t_f32, rf0(), rf1(), as_f32(get_vgpr(dst < 256u ? dst : 0u))); is_float = true; break; /* v_mac_f32 */
        case 0x20u: res = mod.OpFma(t_f32, rf0(), as_f32(mod.Constant(t_u32, lit)), rf1()); is_float = true; break; /* v_madmk_f32 */
        case 0x21u: res = mod.OpFma(t_f32, rf0(), rf1(), as_f32(mod.Constant(t_u32, lit))); is_float = true; break; /* v_madak_f32 */
        case 0x23u: { /* v_mbcnt_lo_u32_b32 */
            ensure_sg_lane();
            Sirit::Id lane = mod.OpLoad(t_u32, v_sg_lane);
            Sirit::Id c32 = mod.Constant(t_u32, 32u);
            Sirit::Id c31 = mod.Constant(t_u32, 31u);
            Sirit::Id lt32 = mod.OpULessThan(t_bool, lane, c32);
            Sirit::Id sh = mod.OpShiftLeftLogical(t_u32, c_u1, mod.OpBitwiseAnd(t_u32, lane, c31));
            Sirit::Id lo_m = mod.OpISub(t_u32, sh, c_u1);
            Sirit::Id mask = mod.OpSelect(t_u32, lt32, lo_m, mod.Constant(t_u32, 0xFFFFFFFFu));
            Sirit::Id cnt = mod.OpBitCount(t_u32, mod.OpBitwiseAnd(t_u32, ru0(), mask));
            res = mod.OpIAdd(t_u32, cnt, ru1());
            break;
        }
        case 0x24u: { /* v_mbcnt_hi_u32_b32 */
            ensure_sg_lane();
            Sirit::Id lane = mod.OpLoad(t_u32, v_sg_lane);
            Sirit::Id c32 = mod.Constant(t_u32, 32u);
            Sirit::Id c31 = mod.Constant(t_u32, 31u);
            Sirit::Id ge32 = mod.OpUGreaterThanEqual(t_bool, lane, c32);
            Sirit::Id rel = mod.OpBitwiseAnd(t_u32, mod.OpISub(t_u32, lane, c32), c31);
            Sirit::Id hi_m = mod.OpISub(t_u32, mod.OpShiftLeftLogical(t_u32, c_u1, rel), c_u1);
            Sirit::Id mask = mod.OpSelect(t_u32, ge32, hi_m, c_u0);
            Sirit::Id cnt = mod.OpBitCount(t_u32, mod.OpBitwiseAnd(t_u32, ru0(), mask));
            res = mod.OpIAdd(t_u32, cnt, ru1());
            break;
        }
        case 0x25u: { /* v_add_i32 + carry out */
            Sirit::Id a = ru0(), b = ru1();
            res = mod.OpIAdd(t_u32, a, b);
            write_carry(mod.OpULessThan(t_bool, res, a));
            break;
        }
        case 0x26u: { /* v_sub_i32 + borrow out */
            Sirit::Id a = ru0(), b = ru1();
            res = mod.OpISub(t_u32, a, b);
            write_carry(mod.OpULessThan(t_bool, a, b));
            break;
        }
        case 0x27u: { /* v_subrev_i32 + borrow out */
            Sirit::Id a = ru0(), b = ru1();
            res = mod.OpISub(t_u32, b, a);
            write_carry(mod.OpULessThan(t_bool, b, a));
            break;
        }
        case 0x28u: { /* v_addc_u32 */
            Sirit::Id a = ru0(), b = ru1();
            Sirit::Id cin = mod.OpSelect(t_u32, is_vop3 ? read_cond(src2) : get_vcc(), c_u1, c_u0);
            Sirit::Id s0 = mod.OpIAdd(t_u32, a, b);
            res = mod.OpIAdd(t_u32, s0, cin);
            Sirit::Id c0 = mod.OpULessThan(t_bool, s0, a);
            Sirit::Id c1 = mod.OpULessThan(t_bool, res, s0);
            write_carry(mod.OpLogicalOr(t_bool, c0, c1));
            break;
        }
        case 0x29u: { /* v_subb_u32 */
            Sirit::Id a = ru0(), b = ru1();
            Sirit::Id bin = mod.OpSelect(t_u32, is_vop3 ? read_cond(src2) : get_vcc(), c_u1, c_u0);
            Sirit::Id d0 = mod.OpISub(t_u32, a, b);
            res = mod.OpISub(t_u32, d0, bin);
            Sirit::Id br0 = mod.OpULessThan(t_bool, a, b);
            Sirit::Id br1 = mod.OpULessThan(t_bool, d0, bin);
            write_carry(mod.OpLogicalOr(t_bool, br0, br1));
            break;
        }
        case 0x2Au: { /* v_subbrev_u32 */
            Sirit::Id a = ru0(), b = ru1();
            Sirit::Id bin = mod.OpSelect(t_u32, is_vop3 ? read_cond(src2) : get_vcc(), c_u1, c_u0);
            Sirit::Id d0 = mod.OpISub(t_u32, b, a);
            res = mod.OpISub(t_u32, d0, bin);
            Sirit::Id br0 = mod.OpULessThan(t_bool, b, a);
            Sirit::Id br1 = mod.OpULessThan(t_bool, d0, bin);
            write_carry(mod.OpLogicalOr(t_bool, br0, br1));
            break;
        }
        case 0x2Fu: { /* v_cvt_pkrtz_f16_f32 */
            Sirit::Id v2 = mod.OpCompositeConstruct(t_v2f, rf0(), rf1());
            res = mod.OpPackHalf2x16(t_u32, v2);
            break;
        }
        case 0x30u: { /* v_cvt_pknorm_i16_f32 */
            Sirit::Id v2 = mod.OpCompositeConstruct(t_v2f, rf0(), rf1());
            res = mod.OpPackSnorm2x16(t_u32, v2);
            break;
        }
        case 0x31u: { /* v_cvt_pknorm_u16_f32 */
            Sirit::Id v2 = mod.OpCompositeConstruct(t_v2f, rf0(), rf1());
            res = mod.OpPackUnorm2x16(t_u32, v2);
            break;
        }
        case 0x32u: { /* v_cvt_pk_u16_u32 */
            Sirit::Id lo = mod.OpUMin(t_u32, ru0(), mod.Constant(t_u32, 0xFFFFu));
            Sirit::Id hi = mod.OpUMin(t_u32, ru1(), mod.Constant(t_u32, 0xFFFFu));
            res = mod.OpBitwiseOr(t_u32, lo, mod.OpShiftLeftLogical(t_u32, hi, mod.Constant(t_u32, 16u)));
            break;
        }
        case 0x33u: { /* v_cvt_pk_i16_i32 */
            Sirit::Id c_lo = mod.Constant(t_u32, static_cast<uint32_t>(-32768));
            Sirit::Id c_hi = mod.Constant(t_u32, 32767u);
            Sirit::Id lo = mod.OpBitwiseAnd(t_u32, mod.OpSMin(t_u32, mod.OpSMax(t_u32, ru0(), c_lo), c_hi), mod.Constant(t_u32, 0xFFFFu));
            Sirit::Id hi = mod.OpSMin(t_u32, mod.OpSMax(t_u32, ru1(), c_lo), c_hi);
            res = mod.OpBitwiseOr(t_u32, lo, mod.OpShiftLeftLogical(t_u32, hi, mod.Constant(t_u32, 16u)));
            break;
        }
        default:
            out->unsupported_ops++;
            diag_shader_record_unsupported_op(
                diag_stage(in->stage),
                (uint32_t)GCN_FMT_VOP2, op, out->shader_hash,
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in->code)));
            res = ru0();
            break;
        }
        if (is_float) res = as_u32(apply_clamp_f32(res, clamp, omod));
        write_vdst(dst, res);
    }

    Sirit::Id eval_vopc(uint32_t op, uint32_t src0, uint32_t src1, bool has_lit, uint32_t lit,
                        uint32_t abs_m = 0u, uint32_t neg_m = 0u) {
        if (op == 0x88u || op == 0x98u) { /* v_cmp_class_f32 / v_cmpx_class_f32 */
            Sirit::Id bits = read_src_u32(src0, has_lit, lit);
            if ((abs_m & 1u) != 0u) {
                bits = mod.OpBitwiseAnd(t_u32, bits, mod.Constant(t_u32, 0x7FFFFFFFu));
            }
            if ((neg_m & 1u) != 0u) {
                bits = mod.OpBitwiseXor(t_u32, bits, mod.Constant(t_u32, 0x80000000u));
            }
            Sirit::Id cmask = read_src_u32(src1, false, 0u);
            Sirit::Id sign = mod.OpShiftRightLogical(t_u32, bits, mod.Constant(t_u32, 31u));
            Sirit::Id exp = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, bits, mod.Constant(t_u32, 23u)),
                                             mod.Constant(t_u32, 0xFFu));
            Sirit::Id mant = mod.OpBitwiseAnd(t_u32, bits, mod.Constant(t_u32, 0x007FFFFFu));
            Sirit::Id exp_ff = mod.OpIEqual(t_bool, exp, mod.Constant(t_u32, 0xFFu));
            Sirit::Id exp_zero = mod.OpIEqual(t_bool, exp, c_u0);
            Sirit::Id mant_zero = mod.OpIEqual(t_bool, mant, c_u0);
            Sirit::Id mant_nz = mod.OpLogicalNot(t_bool, mant_zero);
            Sirit::Id is_neg = mod.OpINotEqual(t_bool, sign, c_u0);
            Sirit::Id is_pos = mod.OpLogicalNot(t_bool, is_neg);
            Sirit::Id is_nan = mod.OpLogicalAnd(t_bool, exp_ff, mant_nz);
            Sirit::Id is_qnan_bit = mod.OpINotEqual(t_bool,
                                        mod.OpBitwiseAnd(t_u32, mant, mod.Constant(t_u32, 0x00400000u)), c_u0);
            Sirit::Id is_snan = mod.OpLogicalAnd(t_bool, is_nan, mod.OpLogicalNot(t_bool, is_qnan_bit));
            Sirit::Id is_qnan = mod.OpLogicalAnd(t_bool, is_nan, is_qnan_bit);
            Sirit::Id is_inf = mod.OpLogicalAnd(t_bool, exp_ff, mant_zero);
            Sirit::Id is_sub = mod.OpLogicalAnd(t_bool, exp_zero, mant_nz);
            Sirit::Id is_zero = mod.OpLogicalAnd(t_bool, exp_zero, mant_zero);
            Sirit::Id is_norm = mod.OpLogicalAnd(t_bool, mod.OpLogicalNot(t_bool, exp_ff),
                                                 mod.OpLogicalNot(t_bool, exp_zero));
            Sirit::Id cls = c_u0;
            auto add_cls = [&](Sirit::Id cond, uint32_t bit) {
                cls = mod.OpBitwiseOr(t_u32, cls, mod.OpSelect(t_u32, cond, mod.Constant(t_u32, 1u << bit), c_u0));
            };
            add_cls(is_snan, 0u);
            add_cls(is_qnan, 1u);
            add_cls(mod.OpLogicalAnd(t_bool, is_neg, is_inf), 2u);
            add_cls(mod.OpLogicalAnd(t_bool, is_neg, is_norm), 3u);
            add_cls(mod.OpLogicalAnd(t_bool, is_neg, is_sub), 4u);
            add_cls(mod.OpLogicalAnd(t_bool, is_neg, is_zero), 5u);
            add_cls(mod.OpLogicalAnd(t_bool, is_pos, is_zero), 6u);
            add_cls(mod.OpLogicalAnd(t_bool, is_pos, is_sub), 7u);
            add_cls(mod.OpLogicalAnd(t_bool, is_pos, is_norm), 8u);
            add_cls(mod.OpLogicalAnd(t_bool, is_pos, is_inf), 9u);
            return mod.OpINotEqual(t_bool, mod.OpBitwiseAnd(t_u32, cmask, cls), c_u0);
        }
        if (op < 0x80u) {
            /* Float comparisons: 0x00..0x1F (F32), 0x40..0x5F (F32 sig), etc. */
            Sirit::Id a = read_src_f32(src0, has_lit, lit, (abs_m & 1u) != 0, (neg_m & 1u) != 0);
            Sirit::Id b = read_src_f32(src1, false, 0u, (abs_m & 2u) != 0, (neg_m & 2u) != 0);
            switch (op & 0xFu) {
            case 0u:  return c_false;                                /* F */
            case 1u:  return mod.OpFOrdLessThan(t_bool, a, b);       /* LT */
            case 2u:  return mod.OpFOrdEqual(t_bool, a, b);          /* EQ */
            case 3u:  return mod.OpFOrdLessThanEqual(t_bool, a, b);  /* LE */
            case 4u:  return mod.OpFOrdGreaterThan(t_bool, a, b);    /* GT */
            case 5u:  return mod.OpFOrdNotEqual(t_bool, a, b);       /* LG */
            case 6u:  return mod.OpFOrdGreaterThanEqual(t_bool, a, b); /* GE */
            case 7u:  return mod.OpLogicalAnd(t_bool,
                                 mod.OpFOrdEqual(t_bool, a, a),
                                 mod.OpFOrdEqual(t_bool, b, b));     /* O */
            case 8u:  return mod.OpLogicalOr(t_bool,
                                 mod.OpFUnordNotEqual(t_bool, a, a),
                                 mod.OpFUnordNotEqual(t_bool, b, b)); /* U */
            case 9u:  return mod.OpFUnordLessThan(t_bool, a, b);     /* NGE */
            case 10u: return mod.OpFUnordEqual(t_bool, a, b);        /* NLG */
            case 11u: return mod.OpFUnordLessThanEqual(t_bool, a, b); /* NGT */
            case 12u: return mod.OpFUnordGreaterThan(t_bool, a, b);  /* NLE */
            case 13u: return mod.OpFUnordNotEqual(t_bool, a, b);     /* NEQ */
            case 14u: return mod.OpFUnordGreaterThanEqual(t_bool, a, b); /* NLT */
            case 15u: return c_true;                                 /* TRU */
            }
        }
        Sirit::Id a = read_src_u32(src0, has_lit, lit);
        Sirit::Id b = read_src_u32(src1, false, 0u);
        bool is_unsigned = ((op & 0x40u) != 0u);
        switch (op & 0x7u) {
        case 0u: return c_false;
        case 1u: return is_unsigned ? mod.OpULessThan(t_bool, a, b) : mod.OpSLessThan(t_bool, a, b);
        case 2u: return mod.OpIEqual(t_bool, a, b);
        case 3u: return is_unsigned ? mod.OpULessThanEqual(t_bool, a, b) : mod.OpSLessThanEqual(t_bool, a, b);
        case 4u: return is_unsigned ? mod.OpUGreaterThan(t_bool, a, b) : mod.OpSGreaterThan(t_bool, a, b);
        case 5u: return mod.OpINotEqual(t_bool, a, b);
        case 6u: return is_unsigned ? mod.OpUGreaterThanEqual(t_bool, a, b) : mod.OpSGreaterThanEqual(t_bool, a, b);
        case 7u: return c_true;
        }
        return c_false;
    }

    static bool is_sopp_branch(uint32_t op) {
        return is_sopp_branch_op(op);
    }

    void mark_used_regs(const uint32_t *code, size_t dwords, bool allow_swappc) {
        auto ms = [&](uint32_t r) { if (r < 104u) used_sgpr[r] = true; };
        auto mv = [&](uint32_t r) { if (r < 256u) used_vgpr[r] = true; };
        auto msrc = [&](uint32_t s) {
            if (s < 104u) used_sgpr[s] = true;
            else if (s >= 256u && s < 512u) used_vgpr[s - 256u] = true;
        };
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            switch (ins.format) {
            case GCN_FMT_SOP1: {
                bool is64 = (ins.opcode == 0x04u || ins.opcode == 0x06u || ins.opcode == 0x08u ||
                             ins.opcode == 0x0Au || ins.opcode == 0x1Cu || ins.opcode == 0x1Fu);
                if (ins.dst < 104u) { ms(ins.dst); if (is64) ms(ins.dst + 1u); }
                else if (ins.dst == 126u && !(ins.opcode == 0x0Au && ins.src0 == 126u)) exec_modified = true;
                if (ins.opcode >= 0x24u && ins.opcode <= 0x2Bu) exec_modified = true;
                msrc(ins.src0);
                if (is64 && ins.src0 < 103u) ms(ins.src0 + 1u);
                if (ins.opcode == 0x20u && !allow_swappc) return;
                if (ins.opcode == 0x21u && allow_swappc && in->is_mapped_fn && ins.src0 + 1u < 16u) {
                    uint64_t faddr = static_cast<uint64_t>(in->user_data[ins.src0]) |
                                     (static_cast<uint64_t>(in->user_data[ins.src0 + 1u]) << 32);
                    if (faddr >= 0x10000ULL &&
                        in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
                        mark_used_regs(reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr)), 256u, false);
                    }
                }
                break;
            }
            case GCN_FMT_SOPK:
                ms(ins.dst);
                break;
            case GCN_FMT_SOP2: {
                bool is64 = (ins.opcode == 0x0Bu || ins.opcode == 0x0Fu || ins.opcode == 0x11u ||
                             ins.opcode == 0x13u || ins.opcode == 0x15u || ins.opcode == 0x17u ||
                             ins.opcode == 0x19u || ins.opcode == 0x1Bu || ins.opcode == 0x1Du);
                ms(ins.dst);
                if (is64) ms(ins.dst + 1u);
                if (ins.dst == 126u) exec_modified = true;
                msrc(ins.src0);
                msrc(ins.src1);
                if (is64 && ins.src0 < 103u) ms(ins.src0 + 1u);
                if (is64 && ins.src1 < 103u) ms(ins.src1 + 1u);
                break;
            }
            case GCN_FMT_SOPC:
                msrc(ins.src0);
                msrc(ins.src1);
                break;
            case GCN_FMT_SMRD: {
                uint32_t cnt = 1u;
                if (ins.opcode <= 0x04u) cnt = 1u << ins.opcode;
                else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) cnt = 1u << (ins.opcode - 8u);
                for (uint32_t k = 0; k < cnt; ++k) ms(ins.dst + k);
                if (!ins.smrd_imm && ins.smrd_offset != 255u) msrc(ins.smrd_offset);
                ms(ins.smrd_sbase);
                break;
            }
            case GCN_FMT_VOP1:
                if (ins.opcode == 0x02u) {
                    ms(ins.dst);
                } else if (ins.opcode == 0x42u || ins.opcode == 0x44u) {
                    for (uint32_t k = 0u; k < 16u && (ins.dst + k) < 256u; ++k) mv(ins.dst + k);
                } else {
                    mv(ins.dst);
                }
                if ((ins.opcode == 0x43u || ins.opcode == 0x44u) && ins.src0 >= 256u && ins.src0 < 512u) {
                    uint32_t bv = ins.src0 - 256u;
                    for (uint32_t k = 0u; k < 16u && (bv + k) < 256u; ++k) mv(bv + k);
                } else {
                    msrc(ins.src0);
                }
                break;
            case GCN_FMT_VOP2:
                if (ins.opcode == 0x01u) ms(ins.dst);
                else mv(ins.dst);
                msrc(ins.src0);
                if (ins.opcode == 0x02u) msrc(ins.src1);
                else mv(ins.src1);
                break;
            case GCN_FMT_VOPC:
                if ((ins.opcode & 0x10u) != 0u) exec_modified = true;
                msrc(ins.src0); mv(ins.src1); break;
            case GCN_FMT_VOP3:
                if (ins.opcode < 0x100u) {
                    ms(ins.dst);
                    ms(ins.dst + 1u);
                    if ((ins.opcode & 0x10u) != 0u) exec_modified = true;
                } else if (ins.opcode == 0x101u || ins.opcode == 0x182u) {
                    ms(ins.dst);
                } else if (ins.opcode == 0x176u || (ins.opcode >= 0x125u && ins.opcode <= 0x12Au)) {
                    mv(ins.dst);
                    if (ins.opcode == 0x176u) mv((ins.dst + 1u) & 0xFFu);
                    uint32_t sdst = (ins.raw0 >> 8) & 0x7Fu;
                    ms(sdst);
                    ms(sdst + 1u);
                    if (ins.opcode == 0x176u) {
                        if (ins.src2 < 103u) ms(ins.src2 + 1u);
                        else if (ins.src2 >= 256u && ins.src2 < 511u) mv(ins.src2 - 256u + 1u);
                    }
                } else if (ins.opcode == 0x1C2u || ins.opcode == 0x1C4u) {
                    for (uint32_t k = 0u; k < 16u && (ins.dst + k) < 256u; ++k) mv(ins.dst + k);
                } else {
                    mv(ins.dst);
                }
                if ((ins.opcode == 0x1C3u || ins.opcode == 0x1C4u) && ins.src0 >= 256u && ins.src0 < 512u) {
                    uint32_t bv = ins.src0 - 256u;
                    for (uint32_t k = 0u; k < 16u && (bv + k) < 256u; ++k) mv(bv + k);
                } else {
                    msrc(ins.src0);
                }
                msrc(ins.src1); msrc(ins.src2);
                break;
            case GCN_FMT_VINTRP:
                mv(ins.dst); break;
            case GCN_FMT_DS: {
                uint32_t d1 = (ins.raw1 >> 16) & 0xFFu;
                for (uint32_t k = 0u; k < 4u; ++k) mv((ins.dst + k) & 0xFFu);
                mv(ins.vaddr);
                mv(ins.vdata); mv((ins.vdata + 1u) & 0xFFu);
                mv(d1); mv((d1 + 1u) & 0xFFu);
                break;
            }
            case GCN_FMT_MUBUF:
            case GCN_FMT_MTBUF:
                for (uint32_t k = 0; k < 4u; ++k) mv(ins.vdata + k);
                mv(ins.vaddr); mv((ins.vaddr + 1u) & 0xFFu);
                msrc((ins.raw1 >> 24) & 0xFFu);
                break;
            case GCN_FMT_MIMG:
                for (uint32_t k = 0; k < 4u; ++k) mv(ins.vdata + k);
                for (uint32_t k = 0; k < 8u; ++k) mv((ins.vaddr + k) & 0xFFu);
                break;
            case GCN_FMT_EXP:
                mv(ins.raw1 & 0xFFu);
                mv((ins.raw1 >> 8) & 0xFFu);
                mv((ins.raw1 >> 16) & 0xFFu);
                mv((ins.raw1 >> 24) & 0xFFu);
                break;
            default:
                break;
            }
            pos += ins.dword_len;
        }
    }

    void emit_instruction(const GcnInstruction &ins, size_t abs_pc, bool allow_swappc, bool *out_stop) {
        *out_stop = false;
        out->instruction_count++;
        switch (ins.format) {
        case GCN_FMT_SOPP:
            if (ins.is_endpgm) {
                if (cfg_mode) {
                    mod.OpStore(pc_var, mod.Constant(t_u32, 0xFFFFFFFFu));
                    cfg_block_terminated = true;
                }
                *out_stop = true;
                return;
            }
            if (ins.opcode == 0x0Au && in->stage == GCN_STAGE_CS) { /* s_barrier */
                if (cfg_in_barrier_loop) {
                    mod.OpStore(at_bar_var, c_true);
                    mod.OpStore(pc_var, mod.Constant(t_u32, cfg_fallthrough_pc));
                    cfg_block_terminated = true;
                    *out_stop = true;
                    return;
                }
                mod.OpControlBarrier(
                    mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Workgroup)),
                    mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Workgroup)),
                    mod.Constant(t_u32, static_cast<uint32_t>(spv::MemorySemanticsMask::AcquireRelease |
                                                              spv::MemorySemanticsMask::WorkgroupMemory)));
                break;
            }
            if (cfg_mode && is_sopp_branch(ins.opcode)) {
                int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
                int64_t tgt_s = static_cast<int64_t>(abs_pc) + ins.dword_len + simm;
                uint32_t tgt_u = (tgt_s >= 0 && tgt_s < static_cast<int64_t>(cfg_dwords))
                                     ? static_cast<uint32_t>(tgt_s)
                                     : 0xFFFFFFFFu;
                Sirit::Id c_tgt = mod.Constant(t_u32, tgt_u);
                if (ins.opcode == 2u) { /* s_branch */
                    mod.OpStore(pc_var, c_tgt);
                } else {
                    Sirit::Id cond = c_false;
                    switch (ins.opcode) {
                    case 4u: cond = mod.OpLogicalNot(t_bool, get_scc()); break;
                    case 5u: cond = get_scc(); break;
                    case 6u: cond = mod.OpLogicalNot(t_bool, get_vcc()); break;
                    case 7u: cond = get_vcc(); break;
                    case 8u: cond = mod.OpLogicalNot(t_bool, get_exec()); break;
                    case 9u: cond = get_exec(); break;
                    default: break;
                    }
                    Sirit::Id c_ft = mod.Constant(t_u32, cfg_fallthrough_pc);
                    mod.OpStore(pc_var, mod.OpSelect(t_u32, cond, c_tgt, c_ft));
                }
                cfg_block_terminated = true;
                *out_stop = true;
                return;
            }
            break;

        case GCN_FMT_SOP1:
            if (ins.opcode == 0x03u) { /* s_mov_b32 */
                write_sdst(ins.dst, read_src_u32(ins.src0, ins.has_literal, ins.literal));
            } else if (ins.opcode == 0x04u) { /* s_mov_b64 */
                write_sdst(ins.dst, read_src_u32(ins.src0, ins.has_literal, ins.literal));
                write_sdst_hi(ins.dst, read_src_hi_u32(ins.src0));
            } else if (ins.opcode == 0x05u) { /* s_cmov_b32 */
                Sirit::Id s = read_src_u32(ins.src0, ins.has_literal, ins.literal);
                Sirit::Id cur = read_src_u32(ins.dst, false, 0u);
                write_sdst(ins.dst, mod.OpSelect(t_u32, get_scc(), s, cur));
            } else if (ins.opcode == 0x06u) { /* s_cmov_b64 */
                Sirit::Id cond = get_scc();
                Sirit::Id lo = mod.OpSelect(t_u32, cond, read_src_u32(ins.src0, ins.has_literal, ins.literal), read_src_u32(ins.dst, false, 0u));
                Sirit::Id hi = mod.OpSelect(t_u32, cond, read_src_hi_u32(ins.src0), read_src_hi_u32(ins.dst));
                write_sdst(ins.dst, lo);
                write_sdst_hi(ins.dst, hi);
            } else if (ins.opcode == 0x07u) { /* s_not_b32 */
                Sirit::Id r = mod.OpNot(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal));
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
            } else if (ins.opcode == 0x08u) { /* s_not_b64 */
                Sirit::Id cond = mod.OpIEqual(t_bool, read_src_u32(ins.src0, ins.has_literal, ins.literal), c_u0);
                write_sdst(ins.dst, mod.OpSelect(t_u32, cond, c_u1, c_u0));
                write_sdst_hi(ins.dst, c_u0);
                set_scc(cond);
            } else if (ins.opcode == 0x09u) { /* s_wqm_b32 */
                Sirit::Id r = read_src_u32(ins.src0, ins.has_literal, ins.literal);
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
            } else if (ins.opcode == 0x0Au) { /* s_wqm_b64 (0x0A on Sea Islands) */
                if (ins.dst == 126u && ins.src0 == 126u) {
                    set_scc(get_exec());
                } else {
                    Sirit::Id r = read_src_u32(ins.src0, ins.has_literal, ins.literal);
                    write_sdst(ins.dst, r);
                    write_sdst_hi(ins.dst, read_src_hi_u32(ins.src0));
                    set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                }
            } else if (ins.opcode == 0x1Bu) { /* s_bitset0_b32 */
                Sirit::Id bit = mod.OpBitwiseAnd(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal), mod.Constant(t_u32, 31u));
                Sirit::Id mask = mod.OpNot(t_u32, mod.OpShiftLeftLogical(t_u32, c_u1, bit));
                write_sdst(ins.dst, mod.OpBitwiseAnd(t_u32, read_src_u32(ins.dst, false, 0u), mask));
            } else if (ins.opcode == 0x1Cu) { /* s_bitset0_b64 */
                Sirit::Id b = mod.OpBitwiseAnd(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal), mod.Constant(t_u32, 63u));
                Sirit::Id is_hi = mod.OpUGreaterThanEqual(t_bool, b, mod.Constant(t_u32, 32u));
                Sirit::Id m32 = mod.OpNot(t_u32, mod.OpShiftLeftLogical(t_u32, c_u1, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))));
                Sirit::Id lo = read_src_u32(ins.dst, false, 0u);
                Sirit::Id hi = read_src_hi_u32(ins.dst);
                write_sdst(ins.dst, mod.OpSelect(t_u32, is_hi, lo, mod.OpBitwiseAnd(t_u32, lo, m32)));
                write_sdst_hi(ins.dst, mod.OpSelect(t_u32, is_hi, mod.OpBitwiseAnd(t_u32, hi, m32), hi));
            } else if (ins.opcode == 0x1Du) { /* s_bitset1_b32 */
                Sirit::Id bit = mod.OpBitwiseAnd(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal), mod.Constant(t_u32, 31u));
                Sirit::Id mask = mod.OpShiftLeftLogical(t_u32, c_u1, bit);
                write_sdst(ins.dst, mod.OpBitwiseOr(t_u32, read_src_u32(ins.dst, false, 0u), mask));
            } else if (ins.opcode == 0x1Eu) { /* s_bitset1_b64 */
                Sirit::Id b = mod.OpBitwiseAnd(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal), mod.Constant(t_u32, 63u));
                Sirit::Id is_hi = mod.OpUGreaterThanEqual(t_bool, b, mod.Constant(t_u32, 32u));
                Sirit::Id m32 = mod.OpShiftLeftLogical(t_u32, c_u1, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u)));
                Sirit::Id lo = read_src_u32(ins.dst, false, 0u);
                Sirit::Id hi = read_src_hi_u32(ins.dst);
                write_sdst(ins.dst, mod.OpSelect(t_u32, is_hi, lo, mod.OpBitwiseOr(t_u32, lo, m32)));
                write_sdst_hi(ins.dst, mod.OpSelect(t_u32, is_hi, mod.OpBitwiseOr(t_u32, hi, m32), hi));
            } else if (ins.opcode == 0x1Fu) { /* s_getpc_b64 */
                write_sdst(ins.dst, c_u0);
                write_sdst_hi(ins.dst, c_u0);
            } else if (ins.opcode >= 0x24u && ins.opcode <= 0x2Bu) { /* s_*_saveexec_b64 */
                Sirit::Id old_e = get_exec();
                Sirit::Id src_b = mod.OpINotEqual(t_bool, read_src_u32(ins.src0, ins.has_literal, ins.literal), c_u0);
                write_sdst(ins.dst, mod.OpSelect(t_u32, old_e, c_u1, c_u0));
                write_sdst_hi(ins.dst, c_u0);
                Sirit::Id new_e = old_e;
                switch (ins.opcode) {
                case 0x24u: new_e = mod.OpLogicalAnd(t_bool, old_e, src_b); break; /* AND */
                case 0x25u: new_e = mod.OpLogicalOr(t_bool, old_e, src_b); break;  /* OR */
                case 0x26u: new_e = mod.OpLogicalNotEqual(t_bool, old_e, src_b); break; /* XOR */
                case 0x27u: new_e = mod.OpLogicalAnd(t_bool, src_b, mod.OpLogicalNot(t_bool, old_e)); break; /* ANDN2 */
                case 0x28u: new_e = mod.OpLogicalOr(t_bool, src_b, mod.OpLogicalNot(t_bool, old_e)); break;  /* ORN2 */
                case 0x29u: new_e = mod.OpLogicalNot(t_bool, mod.OpLogicalAnd(t_bool, old_e, src_b)); break; /* NAND */
                case 0x2Au: new_e = mod.OpLogicalNot(t_bool, mod.OpLogicalOr(t_bool, old_e, src_b)); break;  /* NOR */
                case 0x2Bu: new_e = mod.OpLogicalEqual(t_bool, old_e, src_b); break; /* XNOR */
                }
                set_exec(new_e);
                set_scc(new_e);
                exec_modified = true;
            } else if (ins.opcode == 0x20u && !allow_swappc) { /* s_setpc_b64 (end of fetch shader) */
                *out_stop = true;
                return;
            } else if (ins.opcode == 0x21u && allow_swappc && in->is_mapped_fn) { /* s_swappc_b64 */
                if (ins.src0 + 1u < 16u) {
                    uint64_t faddr = static_cast<uint64_t>(in->user_data[ins.src0]) |
                                     (static_cast<uint64_t>(in->user_data[ins.src0 + 1u]) << 32);
                    if (faddr >= 0x10000ULL &&
                        in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
                        const uint32_t *fcode = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr));
                        in_fetch_shader = true;
                        translate_stream(fcode, 256u, false);
                        in_fetch_shader = false;
                    }
                }
            }
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;

        case GCN_FMT_SOPK: {
            int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
            uint32_t uimm = ins.src0 & 0xFFFFu;
            Sirit::Id c_simm = mod.Constant(t_u32, static_cast<uint32_t>(simm));
            Sirit::Id c_uimm = mod.Constant(t_u32, uimm);
            Sirit::Id cur = read_src_u32(ins.dst, false, 0u);
            if (ins.opcode == 0x00u) write_sdst(ins.dst, c_simm); /* s_movk_i32 */
            else if (ins.opcode == 0x02u) set_scc(mod.OpIEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x03u) set_scc(mod.OpINotEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x04u) set_scc(mod.OpSGreaterThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x05u) set_scc(mod.OpSGreaterThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x06u) set_scc(mod.OpSLessThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x07u) set_scc(mod.OpSLessThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x08u) set_scc(mod.OpIEqual(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x09u) set_scc(mod.OpINotEqual(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x0Au) set_scc(mod.OpUGreaterThan(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x0Bu) set_scc(mod.OpUGreaterThanEqual(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x0Cu) set_scc(mod.OpULessThan(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x0Du) set_scc(mod.OpULessThanEqual(t_bool, cur, c_uimm));
            else if (ins.opcode == 0x0Fu) write_sdst(ins.dst, mod.OpIAdd(t_u32, cur, c_simm));
            else if (ins.opcode == 0x10u) write_sdst(ins.dst, mod.OpIMul(t_u32, cur, c_simm));
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;
        }

        case GCN_FMT_SOPC: {
            Sirit::Id a = read_src_u32(ins.src0, ins.has_literal, ins.literal);
            Sirit::Id b = read_src_u32(ins.src1, ins.has_literal, ins.literal);
            switch (ins.opcode) {
            case 0x00u: set_scc(mod.OpIEqual(t_bool, a, b)); break;
            case 0x01u: set_scc(mod.OpINotEqual(t_bool, a, b)); break;
            case 0x02u: set_scc(mod.OpSGreaterThan(t_bool, a, b)); break;
            case 0x03u: set_scc(mod.OpSGreaterThanEqual(t_bool, a, b)); break;
            case 0x04u: set_scc(mod.OpSLessThan(t_bool, a, b)); break;
            case 0x05u: set_scc(mod.OpSLessThanEqual(t_bool, a, b)); break;
            case 0x06u: set_scc(mod.OpIEqual(t_bool, a, b)); break;
            case 0x07u: set_scc(mod.OpINotEqual(t_bool, a, b)); break;
            case 0x08u: set_scc(mod.OpUGreaterThan(t_bool, a, b)); break;
            case 0x09u: set_scc(mod.OpUGreaterThanEqual(t_bool, a, b)); break;
            case 0x0Au: set_scc(mod.OpULessThan(t_bool, a, b)); break;
            case 0x0Bu: set_scc(mod.OpULessThanEqual(t_bool, a, b)); break;
            case 0x0Cu: { /* s_bitcmp0_b32 */
                Sirit::Id bit = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, a, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))), c_u1);
                set_scc(mod.OpIEqual(t_bool, bit, c_u0));
                break;
            }
            case 0x0Du: { /* s_bitcmp1_b32 */
                Sirit::Id bit = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, a, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))), c_u1);
                set_scc(mod.OpINotEqual(t_bool, bit, c_u0));
                break;
            }
            default: break;
            }
            break;
        }

        case GCN_FMT_SOP2: {
            Sirit::Id a = read_src_u32(ins.src0, ins.has_literal, ins.literal);
            Sirit::Id b = read_src_u32(ins.src1, ins.has_literal, ins.literal);
            Sirit::Id ba = mod.OpINotEqual(t_bool, a, c_u0);
            Sirit::Id bb = mod.OpINotEqual(t_bool, b, c_u0);
            auto mask_res = [&](Sirit::Id cond) {
                Sirit::Id r = mod.OpSelect(t_u32, cond, c_u1, c_u0);
                write_sdst(ins.dst, r);
                write_sdst_hi(ins.dst, c_u0);
                set_scc(cond);
            };
            switch (ins.opcode) {
            case 0x00u: { /* s_add_u32 */
                Sirit::Id r = mod.OpIAdd(t_u32, a, b);
                write_sdst(ins.dst, r);
                set_scc(mod.OpULessThan(t_bool, r, a));
                break;
            }
            case 0x01u: { Sirit::Id r = mod.OpISub(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpUGreaterThan(t_bool, b, a)); break; }
            case 0x02u: { /* s_add_i32 */
                Sirit::Id r = mod.OpIAdd(t_u32, a, b);
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                break;
            }
            case 0x03u: { Sirit::Id r = mod.OpISub(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x04u: { /* s_addc_u32 */
                Sirit::Id cin = mod.OpSelect(t_u32, get_scc(), c_u1, c_u0);
                Sirit::Id s0 = mod.OpIAdd(t_u32, a, b);
                Sirit::Id r = mod.OpIAdd(t_u32, s0, cin);
                write_sdst(ins.dst, r);
                set_scc(mod.OpLogicalOr(t_bool, mod.OpULessThan(t_bool, s0, a), mod.OpULessThan(t_bool, r, s0)));
                break;
            }
            case 0x05u: { /* s_subb_u32 */
                Sirit::Id bin = mod.OpSelect(t_u32, get_scc(), c_u1, c_u0);
                Sirit::Id d0 = mod.OpISub(t_u32, a, b);
                Sirit::Id r = mod.OpISub(t_u32, d0, bin);
                write_sdst(ins.dst, r);
                set_scc(mod.OpLogicalOr(t_bool, mod.OpULessThan(t_bool, a, b), mod.OpULessThan(t_bool, d0, bin)));
                break;
            }
            case 0x06u: { Sirit::Id r = mod.OpSMin(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpSLessThan(t_bool, a, b)); break; }
            case 0x07u: { Sirit::Id r = mod.OpUMin(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpULessThan(t_bool, a, b)); break; }
            case 0x08u: { Sirit::Id r = mod.OpSMax(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpSGreaterThan(t_bool, a, b)); break; }
            case 0x09u: { Sirit::Id r = mod.OpUMax(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpUGreaterThan(t_bool, a, b)); break; }
            case 0x0Au: write_sdst(ins.dst, mod.OpSelect(t_u32, get_scc(), a, b)); break;
            case 0x0Bu: { /* s_cselect_b64 */
                Sirit::Id cond = get_scc();
                write_sdst(ins.dst, mod.OpSelect(t_u32, cond, a, b));
                write_sdst_hi(ins.dst, mod.OpSelect(t_u32, cond, read_src_hi_u32(ins.src0), read_src_hi_u32(ins.src1)));
                break;
            }
            case 0x0Eu: { Sirit::Id r = mod.OpBitwiseAnd(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x0Fu: mask_res(mod.OpLogicalAnd(t_bool, ba, bb)); break;
            case 0x10u: { Sirit::Id r = mod.OpBitwiseOr(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x11u: mask_res(mod.OpLogicalOr(t_bool, ba, bb)); break;
            case 0x12u: { Sirit::Id r = mod.OpBitwiseXor(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x13u: mask_res(mod.OpLogicalNotEqual(t_bool, ba, bb)); break;
            case 0x15u: mask_res(mod.OpLogicalAnd(t_bool, ba, mod.OpLogicalNot(t_bool, bb))); break;
            case 0x17u: mask_res(mod.OpLogicalOr(t_bool, ba, mod.OpLogicalNot(t_bool, bb))); break;
            case 0x19u: mask_res(mod.OpLogicalNot(t_bool, mod.OpLogicalAnd(t_bool, ba, bb))); break;
            case 0x1Bu: mask_res(mod.OpLogicalNot(t_bool, mod.OpLogicalOr(t_bool, ba, bb))); break;
            case 0x1Du: mask_res(mod.OpLogicalEqual(t_bool, ba, bb)); break;
            case 0x1Eu: { Sirit::Id r = mod.OpShiftLeftLogical(t_u32, a, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x20u: { Sirit::Id r = mod.OpShiftRightLogical(t_u32, a, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x22u: { Sirit::Id r = mod.OpShiftRightArithmetic(t_u32, a, mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u))); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x24u: { /* s_bfm_b32 */
                Sirit::Id cnt = mod.OpBitwiseAnd(t_u32, a, mod.Constant(t_u32, 31u));
                Sirit::Id off = mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u));
                Sirit::Id mask = mod.OpISub(t_u32, mod.OpShiftLeftLogical(t_u32, c_u1, cnt), c_u1);
                write_sdst(ins.dst, mod.OpShiftLeftLogical(t_u32, mask, off));
                break;
            }
            case 0x26u: write_sdst(ins.dst, mod.OpIMul(t_u32, a, b)); break; /* s_mul_i32 */
            case 0x27u: { /* s_bfe_u32 */
                Sirit::Id off = mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u));
                Sirit::Id raw_w = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, b, mod.Constant(t_u32, 16u)), mod.Constant(t_u32, 0x7Fu));
                Sirit::Id max_w = mod.OpISub(t_u32, mod.Constant(t_u32, 32u), off);
                Sirit::Id w = mod.OpUMin(t_u32, raw_w, max_w);
                Sirit::Id r = mod.OpBitFieldUExtract(t_u32, a, off, w);
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                break;
            }
            case 0x28u: { /* s_bfe_i32 */
                Sirit::Id off = mod.OpBitwiseAnd(t_u32, b, mod.Constant(t_u32, 31u));
                Sirit::Id raw_w = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, b, mod.Constant(t_u32, 16u)), mod.Constant(t_u32, 0x7Fu));
                Sirit::Id max_w = mod.OpISub(t_u32, mod.Constant(t_u32, 32u), off);
                Sirit::Id w = mod.OpUMin(t_u32, raw_w, max_w);
                Sirit::Id r = mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, a), off, w));
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                break;
            }
            default: break;
            }
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;
        }

        case GCN_FMT_SMRD: {
            uint32_t count = 1u;
            bool is_buf = false;
            if (ins.opcode <= 0x04u) { count = 1u << ins.opcode; is_buf = false; }
            else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) { count = 1u << (ins.opcode - 8u); is_buf = true; }
            else break;
            uint32_t src_sbase = ins.smrd_sbase;
            /* MUST resolve SSBO origin BEFORE step_sgpr_origin overwrites dst (e.g. s_load s12, s12, ...). */
            Sirit::Id ssbo = get_or_add_ssbo(src_sbase, !is_buf, false);
            bool smrd_const = ins.smrd_imm || (!ins.smrd_imm && ins.smrd_offset == 255u && ins.has_literal);
            uint32_t const_dw = ins.smrd_imm ? ins.smrd_offset : ins.literal;
            Sirit::Id base_dw = smrd_const
                ? mod.Constant(t_u32, const_dw)
                : mod.OpShiftRightLogical(t_u32, read_src_u32(ins.smrd_offset, false, 0u), mod.Constant(t_u32, 2u));
            for (uint32_t k = 0; k < count && ins.dst + k < 104u; ++k) {
                Sirit::Id idx = (k == 0u) ? base_dw : mod.OpIAdd(t_u32, base_dw, mod.Constant(t_u32, k));
                write_sdst(ins.dst + k, load_ssbo_dw(ssbo, idx));
            }
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;
        }

        case GCN_FMT_VOP1:
            emit_vop1(ins.opcode, ins.dst, ins.src0, ins.has_literal, ins.literal);
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;

        case GCN_FMT_VOP2:
            emit_vop2(ins.opcode, ins.dst, ins.src0, 256u + ins.src1, ins.has_literal, ins.literal);
            step_sgpr_origin(ins, sgpr_origin, abs_pc);
            break;

        case GCN_FMT_VOPC: {
            Sirit::Id cmp = eval_vopc(ins.opcode, ins.src0, 256u + ins.src1, ins.has_literal, ins.literal);
            if (exec_modified) cmp = mod.OpLogicalAnd(t_bool, get_exec(), cmp);
            set_vcc(cmp);
            if ((ins.opcode & 0x10u) != 0u) {
                set_exec(cmp);
                exec_modified = true;
            }
            break;
        }

        case GCN_FMT_VOP3: {
            uint32_t op = ins.opcode;
            if (op < 0x100u) {
                Sirit::Id cmp = eval_vopc(op, ins.src0, ins.src1, false, 0u, ins.vop3_abs, ins.vop3_neg);
                if (exec_modified) cmp = mod.OpLogicalAnd(t_bool, get_exec(), cmp);
                if (ins.dst == 106u) set_vcc(cmp);
                else {
                    write_sdst(ins.dst, mod.OpSelect(t_u32, cmp, c_u1, c_u0));
                    write_sdst_hi(ins.dst, c_u0);
                }
                if ((op & 0x10u) != 0u) {
                    set_exec(cmp);
                    exec_modified = true;
                }
                step_sgpr_origin(ins, sgpr_origin, abs_pc);
            } else if (op < 0x140u) {
                uint32_t vop3_sdst = (ins.raw0 >> 8) & 0x7Fu;
                emit_vop2(op - 0x100u, ins.dst, ins.src0, ins.src1, false, 0u,
                          ins.vop3_abs, ins.vop3_neg, ins.vop3_clamp, ins.vop3_omod,
                          true, ins.src2, vop3_sdst);
                step_sgpr_origin(ins, sgpr_origin, abs_pc);
            } else if (op >= 0x180u) {
                emit_vop1(op - 0x180u, ins.dst, ins.src0, false, 0u,
                          (ins.vop3_abs & 1u) != 0, (ins.vop3_neg & 1u) != 0,
                          ins.vop3_clamp, ins.vop3_omod);
                step_sgpr_origin(ins, sgpr_origin, abs_pc);
            } else {
                auto rf = [&](uint32_t s, uint32_t i) {
                    return read_src_f32(s, false, 0u, ((ins.vop3_abs >> i) & 1u) != 0,
                                        ((ins.vop3_neg >> i) & 1u) != 0);
                };
                auto ru = [&](uint32_t s) { return read_src_u32(s, false, 0u); };
                Sirit::Id res = c_u0;
                bool is_float = false;
                switch (op) {
                case 0x140u: /* v_mad_legacy_f32 */
                    res = mod.OpFAdd(t_f32, emit_mul_legacy_f32(rf(ins.src0, 0), rf(ins.src1, 1)), rf(ins.src2, 2));
                    is_float = true;
                    break;
                case 0x141u:
                case 0x14Bu: res = mod.OpFma(t_f32, rf(ins.src0, 0), rf(ins.src1, 1), rf(ins.src2, 2)); is_float = true; break;
                case 0x142u: { /* v_mad_i32_i24 */
                    Sirit::Id c8 = mod.Constant(t_u32, 8u);
                    Sirit::Id a = mod.OpShiftRightArithmetic(t_u32, mod.OpShiftLeftLogical(t_u32, ru(ins.src0), c8), c8);
                    Sirit::Id b = mod.OpShiftRightArithmetic(t_u32, mod.OpShiftLeftLogical(t_u32, ru(ins.src1), c8), c8);
                    res = mod.OpIAdd(t_u32, mod.OpIMul(t_u32, a, b), ru(ins.src2));
                    break;
                }
                case 0x143u: { /* v_mad_u32_u24 */
                    Sirit::Id mask = mod.Constant(t_u32, 0xFFFFFFu);
                    Sirit::Id a = mod.OpBitwiseAnd(t_u32, ru(ins.src0), mask);
                    Sirit::Id b = mod.OpBitwiseAnd(t_u32, ru(ins.src1), mask);
                    res = mod.OpIAdd(t_u32, mod.OpIMul(t_u32, a, b), ru(ins.src2));
                    break;
                }
                case 0x144u: /* v_cubeid_f32 */
                case 0x145u: /* v_cubesc_f32 */
                case 0x146u: /* v_cubetc_f32 */
                case 0x147u: { /* v_cubema_f32 */
                    Sirit::Id x = rf(ins.src0, 0), y = rf(ins.src1, 1), z = rf(ins.src2, 2);
                    Sirit::Id ax = mod.OpFAbs(t_f32, x), ay = mod.OpFAbs(t_f32, y), az = mod.OpFAbs(t_f32, z);
                    Sirit::Id z_ge_x = mod.OpFOrdGreaterThanEqual(t_bool, az, ax);
                    Sirit::Id z_ge_y = mod.OpFOrdGreaterThanEqual(t_bool, az, ay);
                    Sirit::Id maj_z = mod.OpLogicalAnd(t_bool, z_ge_x, z_ge_y);
                    Sirit::Id maj_y = mod.OpFOrdGreaterThanEqual(t_bool, ay, ax);
                    Sirit::Id z_neg = mod.OpFOrdLessThan(t_bool, z, c_f0);
                    Sirit::Id y_neg = mod.OpFOrdLessThan(t_bool, y, c_f0);
                    Sirit::Id x_neg = mod.OpFOrdLessThan(t_bool, x, c_f0);
                    if (op == 0x144u) {
                        Sirit::Id rx = mod.OpSelect(t_f32, x_neg, c_f1, c_f0);
                        Sirit::Id ry = mod.OpSelect(t_f32, y_neg, mod.Constant(t_f32, 3.0f), mod.Constant(t_f32, 2.0f));
                        Sirit::Id rz = mod.OpSelect(t_f32, z_neg, mod.Constant(t_f32, 5.0f), mod.Constant(t_f32, 4.0f));
                        res = mod.OpSelect(t_f32, maj_z, rz, mod.OpSelect(t_f32, maj_y, ry, rx));
                    } else if (op == 0x145u) {
                        Sirit::Id rx = mod.OpSelect(t_f32, x_neg, z, mod.OpFNegate(t_f32, z));
                        Sirit::Id ry = x;
                        Sirit::Id rz = mod.OpSelect(t_f32, z_neg, mod.OpFNegate(t_f32, x), x);
                        res = mod.OpSelect(t_f32, maj_z, rz, mod.OpSelect(t_f32, maj_y, ry, rx));
                    } else if (op == 0x146u) {
                        Sirit::Id rx = mod.OpFNegate(t_f32, y);
                        Sirit::Id ry = mod.OpSelect(t_f32, y_neg, mod.OpFNegate(t_f32, z), z);
                        Sirit::Id rz = mod.OpFNegate(t_f32, y);
                        res = mod.OpSelect(t_f32, maj_z, rz, mod.OpSelect(t_f32, maj_y, ry, rx));
                    } else {
                        Sirit::Id ma = mod.OpSelect(t_f32, maj_z, az, mod.OpSelect(t_f32, maj_y, ay, ax));
                        res = mod.OpFMul(t_f32, ma, mod.Constant(t_f32, 2.0f));
                    }
                    is_float = true;
                    break;
                }
                case 0x148u: { /* v_bfe_u32: safe offset/width clamp */
                    Sirit::Id off = mod.OpBitwiseAnd(t_u32, ru(ins.src1), mod.Constant(t_u32, 31u));
                    Sirit::Id raw_w = mod.OpBitwiseAnd(t_u32, ru(ins.src2), mod.Constant(t_u32, 31u));
                    Sirit::Id max_w = mod.OpISub(t_u32, mod.Constant(t_u32, 32u), off);
                    Sirit::Id w = mod.OpUMin(t_u32, raw_w, max_w);
                    res = mod.OpBitFieldUExtract(t_u32, ru(ins.src0), off, w);
                    break;
                }
                case 0x149u: { /* v_bfe_i32: safe offset/width clamp */
                    Sirit::Id off = mod.OpBitwiseAnd(t_u32, ru(ins.src1), mod.Constant(t_u32, 31u));
                    Sirit::Id raw_w = mod.OpBitwiseAnd(t_u32, ru(ins.src2), mod.Constant(t_u32, 31u));
                    Sirit::Id max_w = mod.OpISub(t_u32, mod.Constant(t_u32, 32u), off);
                    Sirit::Id w = mod.OpUMin(t_u32, raw_w, max_w);
                    res = mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, ru(ins.src0)), off, w));
                    break;
                }
                case 0x14Au: {
                    Sirit::Id a = ru(ins.src0), b = ru(ins.src1), c = ru(ins.src2);
                    res = mod.OpBitwiseOr(t_u32, mod.OpBitwiseAnd(t_u32, a, b),
                                          mod.OpBitwiseAnd(t_u32, mod.OpNot(t_u32, a), c));
                    break;
                }
                case 0x14Eu: { /* v_alignbit_b32 */
                    Sirit::Id hi = ru(ins.src0), lo = ru(ins.src1);
                    Sirit::Id sh = mod.OpBitwiseAnd(t_u32, ru(ins.src2), mod.Constant(t_u32, 31u));
                    Sirit::Id is0 = mod.OpIEqual(t_bool, sh, c_u0);
                    Sirit::Id part_lo = mod.OpShiftRightLogical(t_u32, lo, sh);
                    Sirit::Id part_hi = mod.OpShiftLeftLogical(t_u32, hi, mod.OpISub(t_u32, mod.Constant(t_u32, 32u), sh));
                    res = mod.OpSelect(t_u32, is0, lo, mod.OpBitwiseOr(t_u32, part_lo, part_hi));
                    break;
                }
                case 0x14Fu: { /* v_alignbyte_b32 */
                    Sirit::Id hi = ru(ins.src0), lo = ru(ins.src1);
                    Sirit::Id sh = mod.OpShiftLeftLogical(t_u32, mod.OpBitwiseAnd(t_u32, ru(ins.src2), mod.Constant(t_u32, 3u)), mod.Constant(t_u32, 3u));
                    Sirit::Id is0 = mod.OpIEqual(t_bool, sh, c_u0);
                    Sirit::Id part_lo = mod.OpShiftRightLogical(t_u32, lo, sh);
                    Sirit::Id part_hi = mod.OpShiftLeftLogical(t_u32, hi, mod.OpISub(t_u32, mod.Constant(t_u32, 32u), sh));
                    res = mod.OpSelect(t_u32, is0, lo, mod.OpBitwiseOr(t_u32, part_lo, part_hi));
                    break;
                }
                case 0x151u: res = mod.OpNMin(t_f32, mod.OpNMin(t_f32, rf(ins.src0, 0), rf(ins.src1, 1)), rf(ins.src2, 2)); is_float = true; break;
                case 0x152u: res = mod.OpSMin(t_u32, mod.OpSMin(t_u32, ru(ins.src0), ru(ins.src1)), ru(ins.src2)); break;
                case 0x153u: res = mod.OpUMin(t_u32, mod.OpUMin(t_u32, ru(ins.src0), ru(ins.src1)), ru(ins.src2)); break;
                case 0x154u: res = mod.OpNMax(t_f32, mod.OpNMax(t_f32, rf(ins.src0, 0), rf(ins.src1, 1)), rf(ins.src2, 2)); is_float = true; break;
                case 0x155u: res = mod.OpSMax(t_u32, mod.OpSMax(t_u32, ru(ins.src0), ru(ins.src1)), ru(ins.src2)); break;
                case 0x156u: res = mod.OpUMax(t_u32, mod.OpUMax(t_u32, ru(ins.src0), ru(ins.src1)), ru(ins.src2)); break;
                case 0x157u: {
                    Sirit::Id a = rf(ins.src0, 0), b = rf(ins.src1, 1), c = rf(ins.src2, 2);
                    res = mod.OpNMax(t_f32, mod.OpNMin(t_f32, mod.OpNMax(t_f32, a, b), c), mod.OpNMin(t_f32, a, b));
                    is_float = true;
                    break;
                }
                case 0x158u: {
                    Sirit::Id a = ru(ins.src0), b = ru(ins.src1), c = ru(ins.src2);
                    res = mod.OpSMax(t_u32, mod.OpSMin(t_u32, mod.OpSMax(t_u32, a, b), c), mod.OpSMin(t_u32, a, b));
                    break;
                }
                case 0x159u: {
                    Sirit::Id a = ru(ins.src0), b = ru(ins.src1), c = ru(ins.src2);
                    res = mod.OpUMax(t_u32, mod.OpUMin(t_u32, mod.OpUMax(t_u32, a, b), c), mod.OpUMin(t_u32, a, b));
                    break;
                }
                case 0x15Du: { /* v_sad_u32: |a - b| + c */
                    Sirit::Id a = ru(ins.src0), b = ru(ins.src1), c = ru(ins.src2);
                    Sirit::Id diff = mod.OpSelect(t_u32, mod.OpUGreaterThanEqual(t_bool, a, b),
                                                  mod.OpISub(t_u32, a, b), mod.OpISub(t_u32, b, a));
                    res = mod.OpIAdd(t_u32, diff, c);
                    break;
                }
                case 0x15Eu: { /* v_cvt_pk_u8_f32: clamp f32 to [0,255], insert into byte (src1 & 3) of src2 */
                    Sirit::Id f = mod.OpFClamp(t_f32, rf(ins.src0, 0), c_f0, mod.Constant(t_f32, 255.0f));
                    Sirit::Id u8 = mod.OpConvertFToU(t_u32, f);
                    Sirit::Id off = mod.OpShiftLeftLogical(t_u32, mod.OpBitwiseAnd(t_u32, ru(ins.src1), mod.Constant(t_u32, 3u)), mod.Constant(t_u32, 3u));
                    res = mod.OpBitFieldInsert(t_u32, ru(ins.src2), u8, off, mod.Constant(t_u32, 8u));
                    break;
                }
                case 0x15Fu: { /* v_div_fixup_f32(q, d, n): exact IEEE f32 n / d */
                    res = mod.OpFDiv(t_f32, rf(ins.src2, 2), rf(ins.src1, 1));
                    is_float = true;
                    break;
                }
                case 0x160u: { /* v_bfm_b32: ((1 << (src0 & 31)) - 1) << (src1 & 31) */
                    Sirit::Id cnt = mod.OpBitwiseAnd(t_u32, ru(ins.src0), mod.Constant(t_u32, 31u));
                    Sirit::Id off = mod.OpBitwiseAnd(t_u32, ru(ins.src1), mod.Constant(t_u32, 31u));
                    Sirit::Id mask = mod.OpISub(t_u32, mod.OpShiftLeftLogical(t_u32, c_u1, cnt), c_u1);
                    res = mod.OpShiftLeftLogical(t_u32, mask, off);
                    break;
                }
                case 0x16Du: { /* v_div_scale_f32 (VOP3b): pass through unscaled src0, sdst=0 */
                    uint32_t sdst = (ins.raw0 >> 8) & 0x7Fu;
                    write_vdst(ins.dst, ru(ins.src0));
                    if (sdst == 106u) set_vcc(c_false);
                    else { write_sdst(sdst, c_u0); write_sdst_hi(sdst, c_u0); }
                    step_sgpr_origin(ins, sgpr_origin, abs_pc);
                    break;
                }
                case 0x16Fu: { /* v_div_fmas_f32: fma(src0, src1, src2) */
                    res = mod.OpFma(t_f32, rf(ins.src0, 0), rf(ins.src1, 1), rf(ins.src2, 2));
                    is_float = true;
                    break;
                }
                case 0x169u:
                case 0x16Bu: res = mod.OpIMul(t_u32, ru(ins.src0), ru(ins.src1)); break;
                case 0x16Au: { /* v_mul_hi_u32 */
                    Sirit::Id t_pair = mod.TypeStruct(t_u32, t_u32);
                    Sirit::Id p = mod.OpUMulExtended(t_pair, ru(ins.src0), ru(ins.src1));
                    res = mod.OpCompositeExtract(t_u32, p, 1u);
                    break;
                }
                case 0x16Cu: { /* v_mul_hi_i32 */
                    Sirit::Id t_pair = mod.TypeStruct(t_u32, t_u32);
                    Sirit::Id p = mod.OpSMulExtended(t_pair, ru(ins.src0), ru(ins.src1));
                    res = mod.OpCompositeExtract(t_u32, p, 1u);
                    break;
                }
                case 0x176u: { /* v_mad_u64_u32 (VOP3b): v[dst:dst+1], sdst = src0 * src1 + src2[63:0] */
                    Sirit::Id t_pair = mod.TypeStruct(t_u32, t_u32);
                    Sirit::Id p = mod.OpUMulExtended(t_pair, ru(ins.src0), ru(ins.src1));
                    Sirit::Id lo = mod.OpCompositeExtract(t_u32, p, 0u);
                    Sirit::Id hi = mod.OpCompositeExtract(t_u32, p, 1u);
                    Sirit::Id s2_lo = ru(ins.src2);
                    Sirit::Id s2_hi = (ins.src2 >= 256u && ins.src2 < 511u)
                        ? get_vgpr(ins.src2 - 256u + 1u)
                        : read_src_hi_u32(ins.src2);
                    Sirit::Id sum_lo = mod.OpIAdd(t_u32, lo, s2_lo);
                    Sirit::Id c0 = mod.OpULessThan(t_bool, sum_lo, lo);
                    Sirit::Id t1 = mod.OpIAdd(t_u32, hi, s2_hi);
                    Sirit::Id c1 = mod.OpULessThan(t_bool, t1, hi);
                    Sirit::Id sum_hi = mod.OpIAdd(t_u32, t1, mod.OpSelect(t_u32, c0, c_u1, c_u0));
                    Sirit::Id c2 = mod.OpULessThan(t_bool, sum_hi, t1);
                    Sirit::Id carry_out = mod.OpLogicalOr(t_bool, c1, c2);
                    write_vdst(ins.dst, sum_lo);
                    write_vdst((ins.dst + 1u) & 0xFFu, sum_hi);
                    uint32_t sdst = (ins.raw0 >> 8) & 0x7Fu;
                    if (sdst == 106u) set_vcc(carry_out);
                    else write_sdst(sdst, mod.OpSelect(t_u32, carry_out, c_u1, c_u0));
                    step_sgpr_origin(ins, sgpr_origin, abs_pc);
                    break;
                }
                default:
                    out->unsupported_ops++;
                    diag_shader_record_unsupported_op(
                        diag_stage(in->stage),
                        (uint32_t)GCN_FMT_VOP3, ins.opcode, out->shader_hash,
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in->code)));
                    res = ru(ins.src0);
                    break;
                }
                if (is_float) res = as_u32(apply_clamp_f32(res, ins.vop3_clamp, ins.vop3_omod));
                if (op != 0x176u && op != 0x16Du) write_vdst(ins.dst, res);
            }
            break;
        }

        case GCN_FMT_VINTRP:
            if (in->stage == GCN_STAGE_PS && ins.attr < 32u) {
                if (ins.opcode == 0u) {
                    interp_p1_attr[ins.dst] = ins.attr;
                    interp_p1_chan[ins.dst] = ins.attr_chan;
                    interp_p1_valid[ins.dst] = true;
                } else {
                    uint32_t loc = ins.attr;
                    bool use_default = false, flat = false;
                    uint32_t def_val = 0u;
                    resolve_ps_attr(ins.attr, &loc, &use_default, &def_val, &flat);
                    if (ins.opcode == 2u) flat = true;
                    if (use_default) {
                        bool is_one = ((def_val == 1u && ins.attr_chan == 3u) ||
                                       (def_val == 2u && ins.attr_chan < 3u) ||
                                       (def_val == 3u));
                        write_vdst(ins.dst, as_u32(is_one ? c_f1 : c_f0));
                    } else {
                        ensure_param_in(loc, flat);
                        Sirit::Id vec = mod.OpLoad(t_v4f, param_in[loc]);
                        Sirit::Id comp = mod.OpCompositeExtract(t_f32, vec, ins.attr_chan);
                        write_vdst(ins.dst, as_u32(comp));
                    }
                }
            }
            break;

        case GCN_FMT_DS: {
            const bool is_gds = ((ins.raw0 >> 17) & 1u) != 0u && (in->stage == GCN_STAGE_CS);
            uint32_t off16 = ins.raw0 & 0xFFFFu;
            uint32_t off0 = ins.raw0 & 0xFFu;
            uint32_t off1 = (ins.raw0 >> 8) & 0xFFu;
            uint32_t data1 = (ins.raw1 >> 16) & 0xFFu;
            auto gds_ptr_dw = [&](Sirit::Id base, uint32_t byte_off) -> Sirit::Id {
                ensure_gds_var();
                Sirit::Id gds_base = mod.OpShiftRightLogical(t_u32, get_m0(), mod.Constant(t_u32, 16u));
                Sirit::Id addr = mod.OpIAdd(t_u32, base, gds_base);
                if (byte_off) addr = mod.OpIAdd(t_u32, addr, mod.Constant(t_u32, byte_off));
                Sirit::Id idx = mod.OpBitwiseAnd(t_u32, mod.OpShiftRightLogical(t_u32, addr, mod.Constant(t_u32, 2u)),
                                                 mod.Constant(t_u32, 16383u));
                return mod.OpAccessChain(t_ptr_ssbo_u32, v_gds, c_u0, idx);
            };
            auto lds_idx_from_addr = [&](Sirit::Id addr) -> Sirit::Id {
                Sirit::Id dw = mod.OpShiftRightLogical(t_u32, addr, mod.Constant(t_u32, 2u));
                if ((lds_dwords & (lds_dwords - 1u)) == 0u) {
                    return mod.OpBitwiseAnd(t_u32, dw, mod.Constant(t_u32, lds_dwords - 1u));
                }
                return mod.OpUMin(t_u32, dw, mod.Constant(t_u32, lds_dwords - 1u));
            };
            auto lds_write_dw = [&](Sirit::Id base, uint32_t byte_off, Sirit::Id val) {
                if (is_gds) {
                    mod.OpStore(gds_ptr_dw(base, byte_off), val);
                    return;
                }
                Sirit::Id addr = byte_off ? mod.OpIAdd(t_u32, base, mod.Constant(t_u32, byte_off)) : base;
                mod.OpStore(mod.OpAccessChain(t_ptr_lds_u32, v_lds, lds_idx_from_addr(addr)), val);
            };
            auto lds_read_dw = [&](Sirit::Id base, uint32_t byte_off) -> Sirit::Id {
                if (is_gds) {
                    return mod.OpLoad(t_u32, gds_ptr_dw(base, byte_off));
                }
                Sirit::Id addr = byte_off ? mod.OpIAdd(t_u32, base, mod.Constant(t_u32, byte_off)) : base;
                return mod.OpLoad(t_u32, mod.OpAccessChain(t_ptr_lds_u32, v_lds, lds_idx_from_addr(addr)));
            };
            auto ensure_ds_storage = [&]() {
                if (is_gds) ensure_gds_var();
                else ensure_lds_var();
            };
            if (ins.opcode == 0x35u) { /* ds_swizzle_b32 (PS & CS) */
                Sirit::Id val = get_vgpr(ins.vaddr);
                Sirit::Id res = val;
                if ((in->stage == GCN_STAGE_PS || in->stage == GCN_STAGE_CS) &&
                    (in->has_subgroup_quad || in->has_subgroup_shuffle) &&
                    v_sg_lane.value != 0u) {
                    Sirit::Id scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Subgroup));
                    uint32_t lane_map[4]{ 0, 1, 2, 3 };
                    bool valid_quad = false;
                    uint32_t and_m = off16 & 0x1Fu;
                    uint32_t or_m = (off16 >> 5) & 0x1Fu;
                    uint32_t xor_m = (off16 >> 10) & 0x1Fu;
                    if ((off16 & 0x8000u) != 0u) {
                        lane_map[0] = off16 & 3u;
                        lane_map[1] = (off16 >> 2) & 3u;
                        lane_map[2] = (off16 >> 4) & 3u;
                        lane_map[3] = (off16 >> 6) & 3u;
                        valid_quad = true;
                    } else if (and_m == 0x1Fu && or_m == 0u && xor_m <= 3u) {
                        for (uint32_t i = 0; i < 4u; ++i) lane_map[i] = i ^ xor_m;
                        valid_quad = true;
                    }
                    if (valid_quad && in->has_subgroup_quad) {
                        ensure_subgroup_quad_cap();
                        if (lane_map[0] == lane_map[1] && lane_map[1] == lane_map[2] && lane_map[2] == lane_map[3]) {
                            res = mod.OpGroupNonUniformQuadBroadcast(t_u32, scope, val, mod.Constant(t_u32, lane_map[0]));
                        } else {
                            Sirit::Id qid = mod.OpBitwiseAnd(t_u32, mod.OpLoad(t_u32, v_sg_lane), mod.Constant(t_u32, 3u));
                            Sirit::Id b[4];
                            for (uint32_t i = 0; i < 4u; ++i) {
                                b[i] = mod.OpGroupNonUniformQuadBroadcast(t_u32, scope, val, mod.Constant(t_u32, lane_map[i]));
                            }
                            Sirit::Id lo = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, qid, c_u0), b[0], b[1]);
                            Sirit::Id hi = mod.OpSelect(t_u32, mod.OpIEqual(t_bool, qid, mod.Constant(t_u32, 2u)), b[2], b[3]);
                            res = mod.OpSelect(t_u32, mod.OpULessThan(t_bool, qid, mod.Constant(t_u32, 2u)), lo, hi);
                        }
                    } else if ((off16 & 0x8000u) == 0u && in->has_subgroup_shuffle) {
                        ensure_subgroup_shuffle_cap();
                        Sirit::Id lane = mod.OpLoad(t_u32, v_sg_lane);
                        Sirit::Id src_lane = mod.OpBitwiseXor(t_u32,
                            mod.OpBitwiseOr(t_u32,
                                mod.OpBitwiseAnd(t_u32, lane, mod.Constant(t_u32, and_m)),
                                mod.Constant(t_u32, or_m)),
                            mod.Constant(t_u32, xor_m));
                        res = mod.OpGroupNonUniformShuffle(t_u32, scope, val, src_lane);
                    }
                }
                write_vdst(ins.dst, res);
            } else if (ins.opcode == 0x0Du) { /* ds_write_b32 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                emit_if_exec([&]() { lds_write_dw(base, off16, val0); });
            } else if (ins.opcode == 0x0Eu) { /* ds_write2_b32 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                Sirit::Id val1 = get_vgpr(data1);
                emit_if_exec([&]() {
                    lds_write_dw(base, off0 * 4u, val0);
                    lds_write_dw(base, off1 * 4u, val1);
                });
            } else if (ins.opcode == 0x0Fu) { /* ds_write2st64_b32 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                Sirit::Id val1 = get_vgpr(data1);
                emit_if_exec([&]() {
                    lds_write_dw(base, off0 * 256u, val0);
                    lds_write_dw(base, off1 * 256u, val1);
                });
            } else if (ins.opcode == 0x36u) { /* ds_read_b32 */
                ensure_ds_storage();
                write_vdst(ins.dst, lds_read_dw(get_vgpr(ins.vaddr), off16));
            } else if (ins.opcode == 0x37u) { /* ds_read2_b32 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                write_vdst(ins.dst, lds_read_dw(base, off0 * 4u));
                write_vdst((ins.dst + 1u) & 0xFFu, lds_read_dw(base, off1 * 4u));
            } else if (ins.opcode == 0x38u) { /* ds_read2st64_b32 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                write_vdst(ins.dst, lds_read_dw(base, off0 * 256u));
                write_vdst((ins.dst + 1u) & 0xFFu, lds_read_dw(base, off1 * 256u));
            } else if (ins.opcode == 0x4Du) { /* ds_write_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                Sirit::Id val1 = get_vgpr((ins.vdata + 1u) & 0xFFu);
                emit_if_exec([&]() {
                    lds_write_dw(base, off16, val0);
                    lds_write_dw(base, off16 + 4u, val1);
                });
            } else if (ins.opcode == 0x4Eu) { /* ds_write2_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                Sirit::Id val1 = get_vgpr((ins.vdata + 1u) & 0xFFu);
                Sirit::Id val2 = get_vgpr(data1);
                Sirit::Id val3 = get_vgpr((data1 + 1u) & 0xFFu);
                emit_if_exec([&]() {
                    lds_write_dw(base, off0 * 8u, val0);
                    lds_write_dw(base, off0 * 8u + 4u, val1);
                    lds_write_dw(base, off1 * 8u, val2);
                    lds_write_dw(base, off1 * 8u + 4u, val3);
                });
            } else if (ins.opcode == 0x4Fu) { /* ds_write2st64_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id val0 = get_vgpr(ins.vdata);
                Sirit::Id val1 = get_vgpr((ins.vdata + 1u) & 0xFFu);
                Sirit::Id val2 = get_vgpr(data1);
                Sirit::Id val3 = get_vgpr((data1 + 1u) & 0xFFu);
                emit_if_exec([&]() {
                    lds_write_dw(base, off0 * 512u, val0);
                    lds_write_dw(base, off0 * 512u + 4u, val1);
                    lds_write_dw(base, off1 * 512u, val2);
                    lds_write_dw(base, off1 * 512u + 4u, val3);
                });
            } else if (ins.opcode == 0x76u) { /* ds_read_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                write_vdst(ins.dst, lds_read_dw(base, off16));
                write_vdst((ins.dst + 1u) & 0xFFu, lds_read_dw(base, off16 + 4u));
            } else if (ins.opcode == 0x77u) { /* ds_read2_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                write_vdst(ins.dst, lds_read_dw(base, off0 * 8u));
                write_vdst((ins.dst + 1u) & 0xFFu, lds_read_dw(base, off0 * 8u + 4u));
                write_vdst((ins.dst + 2u) & 0xFFu, lds_read_dw(base, off1 * 8u));
                write_vdst((ins.dst + 3u) & 0xFFu, lds_read_dw(base, off1 * 8u + 4u));
            } else if (ins.opcode == 0x78u) { /* ds_read2st64_b64 */
                ensure_ds_storage();
                Sirit::Id base = get_vgpr(ins.vaddr);
                write_vdst(ins.dst, lds_read_dw(base, off0 * 512u));
                write_vdst((ins.dst + 1u) & 0xFFu, lds_read_dw(base, off0 * 512u + 4u));
                write_vdst((ins.dst + 2u) & 0xFFu, lds_read_dw(base, off1 * 512u));
                write_vdst((ins.dst + 3u) & 0xFFu, lds_read_dw(base, off1 * 512u + 4u));
            } else if (((ins.opcode <= 0x0Bu) || (ins.opcode >= 0x20u && ins.opcode <= 0x2Bu)) &&
                       (is_gds || is_lds_ds_op(ins.opcode))) {
                ensure_ds_storage();
                uint32_t base_op = ins.opcode & 0x1Fu;
                bool has_rtn = (ins.opcode >= 0x20u);
                Sirit::Id base = get_vgpr(ins.vaddr);
                Sirit::Id ptr{};
                if (is_gds) {
                    ptr = gds_ptr_dw(base, off16);
                } else {
                    Sirit::Id addr = off16 ? mod.OpIAdd(t_u32, base, mod.Constant(t_u32, off16)) : base;
                    ptr = mod.OpAccessChain(t_ptr_lds_u32, v_lds, lds_idx_from_addr(addr));
                }
                Sirit::Id scope = mod.Constant(t_u32, static_cast<uint32_t>(
                    is_gds ? spv::Scope::Device :
                    ((in->stage == GCN_STAGE_CS) ? spv::Scope::Workgroup : spv::Scope::Invocation)));
                Sirit::Id sem = c_u0;
                Sirit::Id val = get_vgpr(ins.vdata);
                Sirit::Id prev_v = val;
                auto emit_lds_atomic = [&]() -> Sirit::Id {
                    switch (base_op) {
                    case 0x00u: return mod.OpAtomicIAdd(t_u32, ptr, scope, sem, val);
                    case 0x01u: return mod.OpAtomicISub(t_u32, ptr, scope, sem, val);
                    case 0x05u: return mod.OpAtomicSMin(t_u32, ptr, scope, sem, val);
                    case 0x06u: return mod.OpAtomicSMax(t_u32, ptr, scope, sem, val);
                    case 0x07u: return mod.OpAtomicUMin(t_u32, ptr, scope, sem, val);
                    case 0x08u: return mod.OpAtomicUMax(t_u32, ptr, scope, sem, val);
                    case 0x09u: return mod.OpAtomicAnd(t_u32, ptr, scope, sem, val);
                    case 0x0Au: return mod.OpAtomicOr(t_u32, ptr, scope, sem, val);
                    case 0x0Bu: return mod.OpAtomicXor(t_u32, ptr, scope, sem, val);
                    default:    return c_u0;
                    }
                };
                if (!exec_modified) {
                    Sirit::Id old_v = emit_lds_atomic();
                    if (has_rtn) write_vdst(ins.dst, old_v);
                } else if (cfg_mode) {
                    emit_if_exec([&]() {
                        Sirit::Id old_v = emit_lds_atomic();
                        if (has_rtn) set_vgpr(ins.dst, old_v);
                    });
                } else {
                    Sirit::Id cond = get_exec();
                    Sirit::Id lbl_pre = mod.OpLabel();
                    Sirit::Id lbl_body = mod.OpLabel();
                    Sirit::Id lbl_after = mod.OpLabel();
                    mod.OpBranch(lbl_pre);
                    mod.AddLabel(lbl_pre);
                    mod.OpSelectionMerge(lbl_after, spv::SelectionControlMask::MaskNone);
                    mod.OpBranchConditional(cond, lbl_body, lbl_after);
                    mod.AddLabel(lbl_body);
                    Sirit::Id old_v = emit_lds_atomic();
                    mod.OpBranch(lbl_after);
                    mod.AddLabel(lbl_after);
                    if (has_rtn) {
                        Sirit::Id merged = mod.OpPhi(t_u32, old_v, lbl_body, prev_v, lbl_pre);
                        set_vgpr(ins.dst, merged);
                    }
                }
            } else {
                out->unsupported_ops++;
                diag_shader_record_unsupported_op(
                    diag_stage(in->stage),
                    (uint32_t)GCN_FMT_DS, ins.opcode, out->shader_hash,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in->code)));
            }
            break;
        }

        case GCN_FMT_MUBUF:
        case GCN_FMT_MTBUF: {
            bool is_store = ((ins.format == GCN_FMT_MUBUF) &&
                             ((ins.opcode >= 0x04u && ins.opcode <= 0x07u) ||
                              (ins.opcode >= 0x18u && ins.opcode <= 0x1Fu) ||
                              (ins.opcode >= 0x30u && ins.opcode <= 0x3Fu))) ||
                            ((ins.format == GCN_FMT_MTBUF) &&
                             (ins.opcode >= 0x04u && ins.opcode <= 0x07u));
            Sirit::Id ssbo = get_or_add_ssbo(ins.srsrc, false, is_store);
            uint32_t vsharp[4]{};
            bool has_vsharp = read_vsharp_from_input(in, sgpr_origin, ins.srsrc, vsharp);
            uint32_t stride_bytes = has_vsharp ? ((vsharp[1] >> 16) & 0x3FFFu) : 16u;

            Sirit::Id idx = c_u0;
            Sirit::Id voff = c_u0;
            bool uses_idx = false;
            if (ins.idxen && ins.offen) {
                idx = get_vgpr(ins.vaddr);
                voff = get_vgpr((ins.vaddr + 1u) & 0xFFu);
                uses_idx = true;
            } else if (ins.idxen) {
                idx = get_vgpr(ins.vaddr);
                uses_idx = true;
            } else if (ins.offen) {
                voff = get_vgpr(ins.vaddr);
            } else if (in->stage == GCN_STAGE_VS && in_fetch_shader) {
                idx = get_vgpr(0);
                uses_idx = true;
            }

            Sirit::Id byte_off = c_u0;
            if (uses_idx && stride_bytes > 0u) {
                byte_off = mod.OpIMul(t_u32, idx, mod.Constant(t_u32, stride_bytes));
            }
            if (ins.offen) {
                byte_off = mod.OpIAdd(t_u32, byte_off, voff);
            }
            if (ins.mem_offset > 0u) {
                byte_off = mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, ins.mem_offset));
            }
            uint32_t soff = (ins.raw1 >> 24) & 0xFFu;
            bool soff_is_dyn = (soff < 104u || soff == 106u || soff == 107u || soff == 124u);
            if (soff_is_dyn) {
                byte_off = mod.OpIAdd(t_u32, byte_off, read_src_u32(soff, false, 0u));
            } else if (soff >= 129u && soff <= 192u) {
                byte_off = mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, soff - 128u));
            } else if (soff >= 193u && soff <= 208u) {
                int32_t neg = -static_cast<int32_t>(soff - 192u);
                byte_off = mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, static_cast<uint32_t>(neg)));
            }

            bool aligned4 = ((stride_bytes & 3u) == 0u) && ((ins.mem_offset & 3u) == 0u) &&
                            !ins.offen && !soff_is_dyn &&
                            !(soff >= 129u && soff <= 192u && ((soff - 128u) & 3u) != 0u) &&
                            !(soff >= 193u && soff <= 208u && ((soff - 192u) & 3u) != 0u);
            auto load_u32_byte = [&](uint32_t extra_bytes) -> Sirit::Id {
                Sirit::Id off = (extra_bytes == 0u)
                                    ? byte_off
                                    : mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, extra_bytes));
                Sirit::Id dw = mod.OpShiftRightLogical(t_u32, off, mod.Constant(t_u32, 2u));
                Sirit::Id w0 = load_ssbo_dw(ssbo, dw);
                if (aligned4 && ((extra_bytes & 3u) == 0u)) return w0;
                Sirit::Id rem = mod.OpBitwiseAnd(t_u32, off, mod.Constant(t_u32, 3u));
                Sirit::Id is_zero = mod.OpIEqual(t_bool, rem, c_u0);
                Sirit::Id sh_lo = mod.OpShiftLeftLogical(t_u32, rem, mod.Constant(t_u32, 3u));
                Sirit::Id sh_hi = mod.OpISub(t_u32, mod.Constant(t_u32, 32u), sh_lo);
                Sirit::Id w1 = load_ssbo_dw(ssbo, mod.OpIAdd(t_u32, dw, c_u1));
                Sirit::Id lo = mod.OpShiftRightLogical(t_u32, w0, sh_lo);
                Sirit::Id hi = mod.OpShiftLeftLogical(t_u32, w1, sh_hi);
                return mod.OpSelect(t_u32, is_zero, w0, mod.OpBitwiseOr(t_u32, lo, hi));
            };

            bool is_formatted = (ins.format == GCN_FMT_MTBUF && ins.opcode <= 3u) ||
                                (ins.format == GCN_FMT_MUBUF && ins.opcode <= 3u);
            if (!is_formatted) {
                if (ins.format == GCN_FMT_MUBUF && (ins.opcode >= 0x1Cu && ins.opcode <= 0x1Fu)) {
                    uint32_t ncomp = (ins.opcode == 0x1Fu) ? 3u : (1u << (ins.opcode - 0x1Cu));
                    if (ncomp > 4u) ncomp = 4u;
                    Sirit::Id vals[4]{};
                    for (uint32_t k = 0; k < ncomp && ins.vdata + k < 256u; ++k) {
                        vals[k] = get_vgpr(ins.vdata + k);
                    }
                    emit_if_exec([&]() {
                        for (uint32_t k = 0; k < ncomp && ins.vdata + k < 256u; ++k) {
                            Sirit::Id off = (k == 0u) ? byte_off : mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, k * 4u));
                            Sirit::Id dw = mod.OpShiftRightLogical(t_u32, off, mod.Constant(t_u32, 2u));
                            mod.OpStore(mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw), vals[k]);
                        }
                    });
                    break;
                }
                if ((ins.format == GCN_FMT_MUBUF || ins.format == GCN_FMT_MTBUF) &&
                    (ins.opcode >= 0x04u && ins.opcode <= 0x07u)) {
                    uint32_t ncomp = (ins.opcode - 0x04u) + 1u;
                    uint32_t dfmt = 14u;
                    uint32_t nfmt = 7u;
                    if (ins.format == GCN_FMT_MTBUF) {
                        dfmt = (ins.raw0 >> 19) & 0xFu;
                        nfmt = (ins.raw0 >> 23) & 0x7u;
                    } else if (has_vsharp) {
                        dfmt = (vsharp[3] >> 15) & 0xFu;
                        nfmt = (vsharp[3] >> 12) & 0x7u;
                    }
                    bool is_int_fmt = (nfmt == 4u || nfmt == 5u);
                    Sirit::Id def0 = is_int_fmt ? c_u0 : as_u32(c_f0);
                    Sirit::Id def1 = is_int_fmt ? c_u1 : as_u32(c_f1);
                    Sirit::Id vals[4] = { def0, def0, def0, def1 };
                    for (uint32_t k = 0; k < ncomp && ins.vdata + k < 256u; ++k) {
                        vals[k] = get_vgpr(ins.vdata + k);
                    }

                    auto pack_bits = [&](Sirit::Id v, uint32_t bit_w) -> Sirit::Id {
                        uint32_t max_u = (1u << bit_w) - 1u;
                        int32_t max_s = (1 << (bit_w - 1u)) - 1;
                        Sirit::Id mask = mod.Constant(t_u32, max_u);
                        switch (nfmt) {
                        case 0u: { /* UNORM */
                            Sirit::Id f = mod.OpFClamp(t_f32, as_f32(v), c_f0, c_f1);
                            Sirit::Id sc = mod.OpFma(t_f32, f, mod.Constant(t_f32, static_cast<float>(max_u)),
                                                     mod.Constant(t_f32, 0.5f));
                            return mod.OpBitwiseAnd(t_u32, mod.OpConvertFToU(t_u32, sc), mask);
                        }
                        case 1u: /* SNORM */
                        case 6u: { /* SNORM_OGL */
                            Sirit::Id f = mod.OpFClamp(t_f32, as_f32(v), mod.Constant(t_f32, -1.0f), c_f1);
                            Sirit::Id sc = mod.OpFMul(t_f32, f, mod.Constant(t_f32, static_cast<float>(max_s)));
                            return mod.OpBitwiseAnd(t_u32, mod.OpBitcast(t_u32, mod.OpConvertFToS(t_i32, sc)), mask);
                        }
                        case 2u: /* USCALED */
                            return mod.OpBitwiseAnd(t_u32, mod.OpConvertFToU(t_u32, as_f32(v)), mask);
                        case 3u: /* SSCALED */
                            return mod.OpBitwiseAnd(t_u32, mod.OpBitcast(t_u32, mod.OpConvertFToS(t_i32, as_f32(v))), mask);
                        case 4u: /* UINT */
                        case 5u: /* SINT */
                            return mod.OpBitwiseAnd(t_u32, v, mask);
                        case 7u: { /* FLOAT (10/11-bit unsigned float: 5-bit exp bias 15, 5/6-bit mant) */
                            if (bit_w == 10u || bit_w == 11u) {
                                uint32_t mbits = (bit_w == 11u) ? 6u : 5u;
                                Sirit::Id f = mod.OpFMax(t_f32, as_f32(v), c_f0);
                                Sirit::Id bits = as_u32(f);
                                Sirit::Id exp_f = mod.OpBitwiseAnd(t_u32,
                                    mod.OpShiftRightLogical(t_u32, bits, mod.Constant(t_u32, 23u)),
                                    mod.Constant(t_u32, 0xFFu));
                                Sirit::Id mant = mod.OpShiftRightLogical(t_u32,
                                    mod.OpBitwiseAnd(t_u32, bits, mod.Constant(t_u32, 0x7FFFFFu)),
                                    mod.Constant(t_u32, 23u - mbits));
                                Sirit::Id under = mod.OpULessThan(t_bool, exp_f, mod.Constant(t_u32, 113u));
                                Sirit::Id over = mod.OpUGreaterThanEqual(t_bool, exp_f, mod.Constant(t_u32, 143u));
                                Sirit::Id exp_h = mod.OpISub(t_u32, exp_f, mod.Constant(t_u32, 112u));
                                Sirit::Id norm = mod.OpBitwiseOr(t_u32,
                                    mod.OpShiftLeftLogical(t_u32, exp_h, mod.Constant(t_u32, mbits)), mant);
                                Sirit::Id res = mod.OpSelect(t_u32, under, c_u0,
                                    mod.OpSelect(t_u32, over, mod.Constant(t_u32, 0x1Fu << mbits), norm));
                                return mod.OpBitwiseAnd(t_u32, res, mask);
                            }
                            Sirit::Id f = mod.OpFClamp(t_f32, as_f32(v), c_f0, c_f1);
                            Sirit::Id sc = mod.OpFma(t_f32, f, mod.Constant(t_f32, static_cast<float>(max_u)),
                                                     mod.Constant(t_f32, 0.5f));
                            return mod.OpBitwiseAnd(t_u32, mod.OpConvertFToU(t_u32, sc), mask);
                        }
                        default:
                            return mod.OpBitwiseAnd(t_u32, v, mask);
                        }
                    };
                    auto pack_16_pair = [&](Sirit::Id a, Sirit::Id b) -> Sirit::Id {
                        switch (nfmt) {
                        case 7u: return mod.OpPackHalf2x16(t_u32, mod.OpCompositeConstruct(t_v2f, as_f32(a), as_f32(b)));
                        case 0u: return mod.OpPackUnorm2x16(t_u32, mod.OpCompositeConstruct(t_v2f, as_f32(a), as_f32(b)));
                        case 1u:
                        case 6u: return mod.OpPackSnorm2x16(t_u32, mod.OpCompositeConstruct(t_v2f, as_f32(a), as_f32(b)));
                        default: {
                            Sirit::Id lo = pack_bits(a, 16u);
                            Sirit::Id hi = pack_bits(b, 16u);
                            return mod.OpBitwiseOr(t_u32, lo, mod.OpShiftLeftLogical(t_u32, hi, mod.Constant(t_u32, 16u)));
                        }
                        }
                    };
                    auto pack_8_quad = [&](Sirit::Id a, Sirit::Id b, Sirit::Id c, Sirit::Id d) -> Sirit::Id {
                        switch (nfmt) {
                        case 0u: return mod.OpPackUnorm4x8(t_u32, mod.OpCompositeConstruct(t_v4f, as_f32(a), as_f32(b), as_f32(c), as_f32(d)));
                        case 1u:
                        case 6u: return mod.OpPackSnorm4x8(t_u32, mod.OpCompositeConstruct(t_v4f, as_f32(a), as_f32(b), as_f32(c), as_f32(d)));
                        default: {
                            Sirit::Id p0 = pack_bits(a, 8u);
                            Sirit::Id p1 = mod.OpShiftLeftLogical(t_u32, pack_bits(b, 8u), mod.Constant(t_u32, 8u));
                            Sirit::Id p2 = mod.OpShiftLeftLogical(t_u32, pack_bits(c, 8u), mod.Constant(t_u32, 16u));
                            Sirit::Id p3 = mod.OpShiftLeftLogical(t_u32, pack_bits(d, 8u), mod.Constant(t_u32, 24u));
                            return mod.OpBitwiseOr(t_u32, mod.OpBitwiseOr(t_u32, p0, p1), mod.OpBitwiseOr(t_u32, p2, p3));
                        }
                        }
                    };
                    auto store_dw = [&](uint32_t extra_bytes, Sirit::Id wval) {
                        Sirit::Id off = (extra_bytes == 0u) ? byte_off : mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, extra_bytes));
                        Sirit::Id dw = mod.OpShiftRightLogical(t_u32, off, mod.Constant(t_u32, 2u));
                        mod.OpStore(mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw), wval);
                    };
                    auto store_rmw = [&](uint32_t field_mask, uint32_t lane_mask_u, Sirit::Id packed_val) {
                        Sirit::Id dw = mod.OpShiftRightLogical(t_u32, byte_off, mod.Constant(t_u32, 2u));
                        Sirit::Id bit_sh = mod.OpShiftLeftLogical(t_u32,
                            mod.OpBitwiseAnd(t_u32, byte_off, mod.Constant(t_u32, lane_mask_u)),
                            mod.Constant(t_u32, 3u));
                        Sirit::Id clr_mask = mod.OpNot(t_u32, mod.OpShiftLeftLogical(t_u32, mod.Constant(t_u32, field_mask), bit_sh));
                        Sirit::Id ins_val = mod.OpShiftLeftLogical(t_u32, packed_val, bit_sh);
                        Sirit::Id ptr = mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw);
                        Sirit::Id dev_scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Device));
                        (void)mod.OpAtomicAnd(t_u32, ptr, dev_scope, c_u0, clr_mask);
                        (void)mod.OpAtomicOr(t_u32, ptr, dev_scope, c_u0, ins_val);
                    };

                    emit_if_exec([&]() {
                        switch (dfmt) {
                        case 1u: /* 8-bit */
                            store_rmw(0xFFu, 3u, pack_bits(vals[0], 8u));
                            break;
                        case 2u: /* 16-bit */
                            store_rmw(0xFFFFu, 2u, mod.OpBitwiseAnd(t_u32, pack_16_pair(vals[0], def0), mod.Constant(t_u32, 0xFFFFu)));
                            break;
                        case 3u: /* 8_8 */
                            store_rmw(0xFFFFu, 2u, mod.OpBitwiseAnd(t_u32, pack_8_quad(vals[0], vals[1], def0, def0), mod.Constant(t_u32, 0xFFFFu)));
                            break;
                        case 4u: /* 32 */
                            store_dw(0u, vals[0]);
                            break;
                        case 5u: /* 16_16 */
                            store_dw(0u, pack_16_pair(vals[0], vals[1]));
                            break;
                        case 6u: { /* 10_11_11 */
                            Sirit::Id p = mod.OpBitwiseOr(t_u32, pack_bits(vals[0], 11u),
                                mod.OpBitwiseOr(t_u32,
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[1], 11u), mod.Constant(t_u32, 11u)),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[2], 10u), mod.Constant(t_u32, 22u))));
                            store_dw(0u, p);
                            break;
                        }
                        case 7u: { /* 11_11_10 */
                            Sirit::Id p = mod.OpBitwiseOr(t_u32, pack_bits(vals[0], 10u),
                                mod.OpBitwiseOr(t_u32,
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[1], 11u), mod.Constant(t_u32, 10u)),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[2], 11u), mod.Constant(t_u32, 21u))));
                            store_dw(0u, p);
                            break;
                        }
                        case 8u: { /* 10_10_10_2 */
                            Sirit::Id p = mod.OpBitwiseOr(t_u32,
                                mod.OpBitwiseOr(t_u32, pack_bits(vals[0], 2u),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[1], 10u), mod.Constant(t_u32, 2u))),
                                mod.OpBitwiseOr(t_u32,
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[2], 10u), mod.Constant(t_u32, 12u)),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[3], 10u), mod.Constant(t_u32, 22u))));
                            store_dw(0u, p);
                            break;
                        }
                        case 9u: { /* 2_10_10_10 */
                            Sirit::Id p = mod.OpBitwiseOr(t_u32,
                                mod.OpBitwiseOr(t_u32, pack_bits(vals[0], 10u),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[1], 10u), mod.Constant(t_u32, 10u))),
                                mod.OpBitwiseOr(t_u32,
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[2], 10u), mod.Constant(t_u32, 20u)),
                                    mod.OpShiftLeftLogical(t_u32, pack_bits(vals[3], 2u), mod.Constant(t_u32, 30u))));
                            store_dw(0u, p);
                            break;
                        }
                        case 10u: /* 8_8_8_8 */
                            store_dw(0u, pack_8_quad(vals[0], vals[1], vals[2], vals[3]));
                            break;
                        case 11u: /* 32_32 */
                            for (uint32_t k = 0; k < std::min(ncomp, 2u); ++k) store_dw(k * 4u, vals[k]);
                            break;
                        case 12u: /* 16_16_16_16 */
                            store_dw(0u, pack_16_pair(vals[0], vals[1]));
                            store_dw(4u, pack_16_pair(vals[2], vals[3]));
                            break;
                        case 13u: /* 32_32_32 */
                            for (uint32_t k = 0; k < std::min(ncomp, 3u); ++k) store_dw(k * 4u, vals[k]);
                            break;
                        case 14u: /* 32_32_32_32 */
                        default:
                            for (uint32_t k = 0; k < std::min(ncomp, 4u); ++k) store_dw(k * 4u, vals[k]);
                            break;
                        }
                    });
                    break;
                }
                if (ins.format == GCN_FMT_MUBUF && (ins.opcode >= 0x30u && ins.opcode <= 0x3Bu)) {
                    Sirit::Id dw = mod.OpShiftRightLogical(t_u32, byte_off, mod.Constant(t_u32, 2u));
                    Sirit::Id ptr = mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw);
                    Sirit::Id dev_scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Device));
                    Sirit::Id sem = mod.Constant(t_u32, 0u);
                    Sirit::Id val = get_vgpr(ins.vdata);
                    Sirit::Id prev_v = val;
                    bool glc = (ins.raw0 & (1u << 14)) != 0u;
                    auto emit_atomic = [&]() -> Sirit::Id {
                        Sirit::Id old_v = c_u0;
                        switch (ins.opcode) {
                        case 0x30u: old_v = mod.OpAtomicExchange(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x31u: old_v = mod.OpAtomicCompareExchange(t_u32, ptr, dev_scope, sem, sem, val, get_vgpr((ins.vdata + 1u) & 0xFFu)); break;
                        case 0x32u: old_v = mod.OpAtomicIAdd(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x33u: old_v = mod.OpAtomicISub(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x35u: old_v = mod.OpAtomicSMin(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x36u: old_v = mod.OpAtomicUMin(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x37u: old_v = mod.OpAtomicSMax(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x38u: old_v = mod.OpAtomicUMax(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x39u: old_v = mod.OpAtomicAnd(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x3Au: old_v = mod.OpAtomicOr(t_u32, ptr, dev_scope, sem, val); break;
                        case 0x3Bu: old_v = mod.OpAtomicXor(t_u32, ptr, dev_scope, sem, val); break;
                        default: break;
                        }
                        return old_v;
                    };
                    if (!exec_modified) {
                        Sirit::Id old_v = emit_atomic();
                        if (glc) write_vdst(ins.vdata, old_v);
                    } else if (cfg_mode) {
                        emit_if_exec([&]() {
                            Sirit::Id old_v = emit_atomic();
                            if (glc) set_vgpr(ins.vdata, old_v);
                        });
                    } else {
                        Sirit::Id cond = get_exec();
                        Sirit::Id lbl_pre = mod.OpLabel();
                        Sirit::Id lbl_body = mod.OpLabel();
                        Sirit::Id lbl_after = mod.OpLabel();
                        mod.OpBranch(lbl_pre);
                        mod.AddLabel(lbl_pre);
                        mod.OpSelectionMerge(lbl_after, spv::SelectionControlMask::MaskNone);
                        mod.OpBranchConditional(cond, lbl_body, lbl_after);
                        mod.AddLabel(lbl_body);
                        Sirit::Id old_v = emit_atomic();
                        mod.OpBranch(lbl_after);
                        mod.AddLabel(lbl_after);
                        if (glc) {
                            Sirit::Id merged = mod.OpPhi(t_u32, old_v, lbl_body, prev_v, lbl_pre);
                            set_vgpr(ins.vdata, merged);
                        }
                    }
                    break;
                }
                if (ins.format == GCN_FMT_MUBUF && (ins.opcode == 0x18u || ins.opcode == 0x1Au)) {
                    /* buffer_store_byte (0x18) / buffer_store_short (0x1A) via atomic RMW on dword */
                    uint32_t field_bits = (ins.opcode == 0x18u) ? 8u : 16u;
                    uint32_t field_mask = (ins.opcode == 0x18u) ? 0xFFu : 0xFFFFu;
                    Sirit::Id val = mod.OpBitwiseAnd(t_u32, get_vgpr(ins.vdata), mod.Constant(t_u32, field_mask));
                    Sirit::Id dw = mod.OpShiftRightLogical(t_u32, byte_off, mod.Constant(t_u32, 2u));
                    Sirit::Id lane_mask = mod.Constant(t_u32, (ins.opcode == 0x18u) ? 3u : 2u);
                    Sirit::Id bit_sh = mod.OpShiftLeftLogical(t_u32, mod.OpBitwiseAnd(t_u32, byte_off, lane_mask), mod.Constant(t_u32, 3u));
                    Sirit::Id clr_mask = mod.OpNot(t_u32, mod.OpShiftLeftLogical(t_u32, mod.Constant(t_u32, field_mask), bit_sh));
                    Sirit::Id ins_val = mod.OpShiftLeftLogical(t_u32, val, bit_sh);
                    Sirit::Id ptr = mod.OpAccessChain(t_ptr_ssbo_u32, ssbo, c_u0, dw);
                    Sirit::Id dev_scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Device));
                    Sirit::Id sem = mod.Constant(t_u32, 0u);
                    (void)field_bits;
                    emit_if_exec([&]() {
                        (void)mod.OpAtomicAnd(t_u32, ptr, dev_scope, sem, clr_mask);
                        (void)mod.OpAtomicOr(t_u32, ptr, dev_scope, sem, ins_val);
                    });
                    break;
                }
                if (ins.format == GCN_FMT_MUBUF && (ins.opcode >= 0x08u && ins.opcode <= 0x0Bu)) {
                    /* buffer_load_ubyte (0x08), sbyte (0x09), ushort (0x0A), sshort (0x0B) */
                    Sirit::Id w0 = load_u32_byte(0u);
                    Sirit::Id width = mod.Constant(t_u32, (ins.opcode <= 0x09u) ? 8u : 16u);
                    Sirit::Id res = (ins.opcode & 1u)
                        ? mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w0), c_u0, width))
                        : mod.OpBitFieldUExtract(t_u32, w0, c_u0, width);
                    write_vdst(ins.vdata, res);
                    break;
                }
                uint32_t ncomp = 1u;
                if (ins.opcode == 0x0Cu) ncomp = 1u;
                else if (ins.opcode == 0x0Du) ncomp = 2u;
                else if (ins.opcode == 0x0Eu) ncomp = 4u;
                else if (ins.opcode == 0x0Fu) ncomp = 3u;
                else if (ins.opcode >= 0x14u && ins.opcode <= 0x17u) ncomp = ins.opcode - 0x13u;
                else break;
                for (uint32_t k = 0; k < ncomp && ins.vdata + k < 256u; ++k) {
                    write_vdst(ins.vdata + k, load_u32_byte(k * 4u));
                }
                break;
            }

            uint32_t ncomp = (ins.opcode & 3u) + 1u;
            uint32_t dfmt = 14u;
            uint32_t nfmt = 7u;
            if (ins.format == GCN_FMT_MTBUF) {
                dfmt = (ins.raw0 >> 19) & 0xFu;
                nfmt = (ins.raw0 >> 23) & 0x7u;
            } else if (has_vsharp) {
                dfmt = (vsharp[3] >> 15) & 0xFu;
                nfmt = (vsharp[3] >> 12) & 0x7u;
            }
            uint32_t dst_sel[4] = { 4u, 5u, 6u, 7u };
            if (has_vsharp && (vsharp[3] & 0xFFFu) != 0u) {
                for (uint32_t c = 0; c < 4u; ++c) {
                    dst_sel[c] = (vsharp[3] >> (c * 3u)) & 7u;
                }
            }

            bool is_int_fmt = (nfmt == 4u || nfmt == 5u);
            Sirit::Id zero_val = is_int_fmt ? c_u0 : as_u32(c_f0);
            Sirit::Id one_val = is_int_fmt ? c_u1 : as_u32(c_f1);
            Sirit::Id raw[4] = { zero_val, zero_val, zero_val, one_val };

            auto unpack_16 = [&](Sirit::Id w, uint32_t lane) -> Sirit::Id {
                uint32_t shift = lane * 16u;
                Sirit::Id c_sh = mod.Constant(t_u32, shift);
                Sirit::Id c_16 = mod.Constant(t_u32, 16u);
                switch (nfmt) {
                case 7u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackHalf2x16(t_v2f, w), lane));
                case 0u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackUnorm2x16(t_v2f, w), lane));
                case 1u:
                case 6u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackSnorm2x16(t_v2f, w), lane));
                case 2u: return as_u32(mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, w, c_sh, c_16)));
                case 3u: return as_u32(mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_16)));
                case 4u: return mod.OpBitFieldUExtract(t_u32, w, c_sh, c_16);
                case 5u: return mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_16));
                default: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackHalf2x16(t_v2f, w), lane));
                }
            };
            auto unpack_8 = [&](Sirit::Id w, uint32_t lane) -> Sirit::Id {
                uint32_t shift = lane * 8u;
                Sirit::Id c_sh = mod.Constant(t_u32, shift);
                Sirit::Id c_8 = mod.Constant(t_u32, 8u);
                switch (nfmt) {
                case 0u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackUnorm4x8(t_v4f, w), lane));
                case 1u:
                case 6u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackSnorm4x8(t_v4f, w), lane));
                case 2u: return as_u32(mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, w, c_sh, c_8)));
                case 3u: return as_u32(mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_8)));
                case 4u: return mod.OpBitFieldUExtract(t_u32, w, c_sh, c_8);
                case 5u: return mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_8));
                default: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackUnorm4x8(t_v4f, w), lane));
                }
            };

            auto unpack_bits = [&](Sirit::Id w, uint32_t bit_off, uint32_t bit_w) -> Sirit::Id {
                Sirit::Id c_off = mod.Constant(t_u32, bit_off);
                Sirit::Id c_w = mod.Constant(t_u32, bit_w);
                uint32_t max_u = (1u << bit_w) - 1u;
                int32_t max_s = (1 << (bit_w - 1u)) - 1;
                Sirit::Id uv = mod.OpBitFieldUExtract(t_u32, w, c_off, c_w);
                Sirit::Id sv = mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_off, c_w);
                switch (nfmt) {
                case 0u: { /* UNORM */
                    float inv = 1.0f / static_cast<float>(max_u);
                    return as_u32(mod.OpFMul(t_f32, mod.OpConvertUToF(t_f32, uv), mod.Constant(t_f32, inv)));
                }
                case 1u: /* SNORM */
                case 6u: { /* SNORM_OGL */
                    float inv = 1.0f / static_cast<float>(max_s);
                    Sirit::Id f = mod.OpFMul(t_f32, mod.OpConvertSToF(t_f32, sv), mod.Constant(t_f32, inv));
                    return as_u32(mod.OpFClamp(t_f32, f, mod.Constant(t_f32, -1.0f), c_f1));
                }
                case 2u: return as_u32(mod.OpConvertUToF(t_f32, uv)); /* USCALED */
                case 3u: return as_u32(mod.OpConvertSToF(t_f32, sv)); /* SSCALED */
                case 4u: return uv; /* UINT */
                case 5u: return mod.OpBitcast(t_u32, sv); /* SINT */
                case 7u: { /* 10/11-bit unsigned float (5-bit exp, bias 15; 5/6-bit mant) */
                    if (bit_w == 10u || bit_w == 11u) {
                        uint32_t mbits = (bit_w == 11u) ? 6u : 5u;
                        Sirit::Id mant = mod.OpBitwiseAnd(t_u32, uv, mod.Constant(t_u32, (1u << mbits) - 1u));
                        Sirit::Id exp = mod.OpShiftRightLogical(t_u32, uv, mod.Constant(t_u32, mbits));
                        Sirit::Id is_zero = mod.OpIEqual(t_bool, uv, c_u0);
                        Sirit::Id f32_bits = mod.OpBitwiseOr(t_u32,
                            mod.OpShiftLeftLogical(t_u32, mod.OpIAdd(t_u32, exp, mod.Constant(t_u32, 112u)), mod.Constant(t_u32, 23u)),
                            mod.OpShiftLeftLogical(t_u32, mant, mod.Constant(t_u32, 23u - mbits)));
                        return mod.OpSelect(t_u32, is_zero, c_u0, f32_bits);
                    }
                    float inv = 1.0f / static_cast<float>(max_u);
                    return as_u32(mod.OpFMul(t_f32, mod.OpConvertUToF(t_f32, uv), mod.Constant(t_f32, inv)));
                }
                default: {
                    float inv = 1.0f / static_cast<float>(max_u);
                    return as_u32(mod.OpFMul(t_f32, mod.OpConvertUToF(t_f32, uv), mod.Constant(t_f32, inv)));
                }
                }
            };

            switch (dfmt) {
            case 1u: raw[0] = unpack_8(load_u32_byte(0u), 0u); break;
            case 2u: raw[0] = unpack_16(load_u32_byte(0u), 0u); break;
            case 3u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_8(w0, 0u); raw[1] = unpack_8(w0, 1u); break; }
            case 4u: raw[0] = load_u32_byte(0u); break;
            case 5u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_16(w0, 0u); raw[1] = unpack_16(w0, 1u); break; }
            case 6u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_bits(w0, 0u, 11u); raw[1] = unpack_bits(w0, 11u, 11u); raw[2] = unpack_bits(w0, 22u, 10u); break; }
            case 7u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_bits(w0, 0u, 10u); raw[1] = unpack_bits(w0, 10u, 11u); raw[2] = unpack_bits(w0, 21u, 11u); break; }
            case 8u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_bits(w0, 0u, 2u); raw[1] = unpack_bits(w0, 2u, 10u); raw[2] = unpack_bits(w0, 12u, 10u); raw[3] = unpack_bits(w0, 22u, 10u); break; }
            case 9u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_bits(w0, 0u, 10u); raw[1] = unpack_bits(w0, 10u, 10u); raw[2] = unpack_bits(w0, 20u, 10u); raw[3] = unpack_bits(w0, 30u, 2u); break; }
            case 10u: { Sirit::Id w0 = load_u32_byte(0u); for (uint32_t c = 0; c < 4u; ++c) raw[c] = unpack_8(w0, c); break; }
            case 11u: raw[0] = load_u32_byte(0u); raw[1] = load_u32_byte(4u); break;
            case 12u: { Sirit::Id w0 = load_u32_byte(0u); Sirit::Id w1 = load_u32_byte(4u); raw[0] = unpack_16(w0, 0u); raw[1] = unpack_16(w0, 1u); raw[2] = unpack_16(w1, 0u); raw[3] = unpack_16(w1, 1u); break; }
            case 13u: raw[0] = load_u32_byte(0u); raw[1] = load_u32_byte(4u); raw[2] = load_u32_byte(8u); break;
            case 14u:
            default:
                for (uint32_t c = 0; c < ncomp && c < 4u; ++c) raw[c] = load_u32_byte(c * 4u);
                break;
            }

            for (uint32_t k = 0; k < ncomp && ins.vdata + k < 256u; ++k) {
                Sirit::Id out_val = zero_val;
                switch (dst_sel[k]) {
                case 0u: out_val = zero_val; break;
                case 1u: out_val = one_val; break;
                case 4u: out_val = raw[0]; break;
                case 5u: out_val = raw[1]; break;
                case 6u: out_val = raw[2]; break;
                case 7u: out_val = raw[3]; break;
                default: out_val = (k < 4u) ? raw[k] : zero_val; break;
                }
                write_vdst(ins.vdata + k, out_val);
            }
            break;
        }

        case GCN_FMT_MIMG: {
            bool unrm = ((ins.raw0 >> 12) & 1u) != 0u;
            bool is_arr = ((ins.raw0 >> 14) & 1u) != 0u;
            uint32_t op = ins.opcode;
            if (op == 0x08u || op == 0x09u) { /* image_store / image_store_mip */
                if (in->stage != GCN_STAGE_CS) break;
                if (!in->has_storage_img_write_no_fmt) break;
                ensure_storage_img_nofmt_cap();
                bool act_arr = is_arr;
                bool act_3d = false;
                uint8_t nt = 0u;
                Sirit::Id simg_var = get_or_add_storage_img(ins.srsrc, is_arr, &act_arr, &nt, &act_3d);
                Sirit::Id img = mod.OpLoad(img_type_for(act_arr, nt, true, act_3d), simg_var);
                Sirit::Id ix = get_vgpr(ins.vaddr);
                Sirit::Id iy = get_vgpr((ins.vaddr + 1u) & 0xFFu);
                Sirit::Id coord = (act_arr || act_3d)
                    ? mod.OpCompositeConstruct(t_v3i, mod.OpBitcast(t_i32, ix),
                                               mod.OpBitcast(t_i32, iy),
                                               mod.OpBitcast(t_i32, get_vgpr((ins.vaddr + 2u) & 0xFFu)))
                    : mod.OpCompositeConstruct(t_v2i, mod.OpBitcast(t_i32, ix),
                                               mod.OpBitcast(t_i32, iy));
                Sirit::Id def_c = (nt == 1u) ? c_u0 : ((nt == 2u) ? c_i0 : c_f0);
                Sirit::Id comp[4] = { def_c, def_c, def_c, (nt == 0u) ? c_f1 : def_c };
                uint32_t src_r = ins.vdata;
                for (uint32_t c = 0; c < 4u; ++c) {
                    if ((ins.dmask & (1u << c)) != 0u && src_r < 256u) {
                        Sirit::Id raw_v = get_vgpr(src_r++);
                        comp[c] = (nt == 1u) ? raw_v : ((nt == 2u) ? mod.OpBitcast(t_i32, raw_v) : as_f32(raw_v));
                    }
                }
                Sirit::Id texel = mod.OpCompositeConstruct(vec4_type_for(nt), comp[0], comp[1], comp[2], comp[3]);
                emit_if_exec([&]() { mod.OpImageWrite(img, coord, texel); });
                break;
            }
            if (op == 0x0Eu) { /* image_get_resinfo */
                ensure_image_query_cap();
                bool act_arr = is_arr;
                bool act_3d = false;
                uint8_t nt = 0u;
                Sirit::Id tex = get_or_add_tex(ins.srsrc, ins.ssamp, is_arr, &act_arr, &nt, nullptr, &act_3d);
                Sirit::Id sampled = mod.OpLoad(sampled_img_type_for(act_arr, nt, act_3d), tex);
                Sirit::Id raw_img = mod.OpImage(img_type_for(act_arr, nt, false, act_3d), sampled);
                Sirit::Id lod_u = get_vgpr(ins.vaddr);
                Sirit::Id sz = mod.OpImageQuerySizeLod((act_arr || act_3d) ? t_v3u : t_v2u, raw_img, lod_u);
                Sirit::Id lvls = mod.OpImageQueryLevels(t_u32, raw_img);
                Sirit::Id vals[4] = {
                    mod.OpCompositeExtract(t_u32, sz, 0u),
                    mod.OpCompositeExtract(t_u32, sz, 1u),
                    (act_arr || act_3d) ? mod.OpCompositeExtract(t_u32, sz, 2u) : c_u1,
                    lvls
                };
                uint32_t out_r = ins.vdata;
                for (uint32_t c = 0; c < 4u; ++c) {
                    if ((ins.dmask & (1u << c)) != 0u && out_r < 256u) {
                        write_vdst(out_r++, vals[c]);
                    }
                }
                break;
            }
            if (op == 0x00u || op == 0x01u) { /* image_load / image_load_mip */
                bool act_arr = is_arr;
                bool act_3d = false;
                uint8_t nt = 0u;
                uint32_t tex_slot = 0u;
                Sirit::Id tex = get_or_add_tex(ins.srsrc, ins.ssamp, is_arr, &act_arr, &nt, &tex_slot, &act_3d);
                bool is_1d = !act_3d && ((in->tex_1d_mask >> tex_slot) & 1ULL) != 0ULL;
                Sirit::Id sampled = mod.OpLoad(sampled_img_type_for(act_arr, nt, act_3d), tex);
                Sirit::Id raw_img = mod.OpImage(img_type_for(act_arr, nt, false, act_3d), sampled);
                uint32_t vr = ins.vaddr;
                Sirit::Id ix = mod.OpBitcast(t_i32, get_vgpr((vr++) & 0xFFu));
                Sirit::Id iy = is_1d ? c_i0 : mod.OpBitcast(t_i32, get_vgpr((vr++) & 0xFFu));
                Sirit::Id coord = (act_arr || act_3d)
                    ? mod.OpCompositeConstruct(t_v3i, ix, iy, mod.OpBitcast(t_i32, get_vgpr((vr++) & 0xFFu)))
                    : mod.OpCompositeConstruct(t_v2i, ix, iy);
                Sirit::Id lod_u = (op == 0x01u) ? get_vgpr(vr & 0xFFu) : c_u0;
                Sirit::Id comp_t = (nt == 1u) ? t_u32 : ((nt == 2u) ? t_i32 : t_f32);
                Sirit::Id sample = mod.OpImageFetch(vec4_type_for(nt), raw_img, coord, spv::ImageOperandsMask::Lod, lod_u);
                uint32_t out_reg = ins.vdata;
                for (uint32_t c = 0; c < 4u; ++c) {
                    if ((ins.dmask & (1u << c)) != 0u && out_reg < 256u) {
                        Sirit::Id ev = mod.OpCompositeExtract(comp_t, sample, c);
                        write_vdst(out_reg++, (nt == 1u) ? ev : ((nt == 2u) ? mod.OpBitcast(t_u32, ev) : as_u32(ev)));
                    }
                }
                break;
            }

            bool is_dref_sample = (op >= 0x20u && op <= 0x3Fu && (op & 0x08u) != 0u);
            bool act_arr = is_arr;
            bool act_3d = false;
            uint8_t nt = 0u;
            uint32_t tex_slot = 0u;
            Sirit::Id tex = get_or_add_tex(ins.srsrc, ins.ssamp, is_arr, &act_arr, &nt, &tex_slot, &act_3d,
                                           is_dref_sample);
            if (is_dref_sample && (nt == 0u) && !act_3d) {
                out->used_dref_textures_mask |= (1ULL << tex_slot);
            }
            bool use_dref = is_dref_sample && (nt == 0u) && !act_3d &&
                            (((in->tex_dref_mask >> tex_slot) & 1ULL) != 0ULL);
            bool is_1d = !act_3d && ((in->tex_1d_mask >> tex_slot) & 1ULL) != 0ULL;
            bool is_cube = !act_3d && ((in->tex_cube_mask >> tex_slot) & 1ULL) != 0ULL;
            Sirit::Id sampled = mod.OpLoad(sampled_img_type_for(act_arr, nt, act_3d, use_dref), tex);
            Sirit::Id res_v4 = vec4_type_for(nt);
            Sirit::Id comp_t = (nt == 1u) ? t_u32 : ((nt == 2u) ? t_i32 : t_f32);
            Sirit::Id raw_img_t = img_type_for(act_arr, nt, false, act_3d);
            uint32_t vr = ins.vaddr;
            Sirit::Id def_c = (nt == 1u) ? c_u0 : ((nt == 2u) ? c_i0 : c_f0);
            Sirit::Id sample = mod.OpCompositeConstruct(res_v4, def_c, def_c, def_c, (nt == 0u) ? c_f1 : def_c);

            auto eval_depth_cmp = [&](Sirit::Id z_ref, Sirit::Id depth_s) -> Sirit::Id {
                uint8_t cmp_op = ((in->tex_cmp_mask >> tex_slot) & 1ULL)
                    ? (in->tex_cmp_func[tex_slot] & 7u) : 3u; /* default LessEqual */
                Sirit::Id cmp_b = c_false;
                switch (cmp_op) {
                case 0u: cmp_b = c_false; break;
                case 1u: cmp_b = mod.OpFOrdLessThan(t_bool, z_ref, depth_s); break;
                case 2u: cmp_b = mod.OpFOrdEqual(t_bool, z_ref, depth_s); break;
                case 3u: cmp_b = mod.OpFOrdLessThanEqual(t_bool, z_ref, depth_s); break;
                case 4u: cmp_b = mod.OpFOrdGreaterThan(t_bool, z_ref, depth_s); break;
                case 5u: cmp_b = mod.OpFOrdNotEqual(t_bool, z_ref, depth_s); break;
                case 6u: cmp_b = mod.OpFOrdGreaterThanEqual(t_bool, z_ref, depth_s); break;
                case 7u: cmp_b = c_true; break;
                }
                return mod.OpSelect(t_f32, cmp_b, c_f1, c_f0);
            };

            auto make_uv_off = [&](Sirit::Id u, Sirit::Id v, Sirit::Id slice, bool apply_off, Sirit::Id off_word) -> Sirit::Id {
                if (is_cube && !unrm) {
                    /* AMD GCN v_cubesc/tc/ma + v_madak 1.5f expects hardware SQ_RSRC_IMG_CUBE to subtract 1.0f. */
                    u = mod.OpFSub(t_f32, u, c_f1);
                    v = mod.OpFSub(t_f32, v, c_f1);
                }
                if (is_cube && is_arr) {
                    /* AMD GCN cube-array MIMG (da=1, ttype=11) encodes z = cube_idx * 8 + face_id;
                     * remap to Vulkan 2D_ARRAY layer = cube_idx * 6 + face_id. */
                    Sirit::Id z_fl = mod.OpFloor(t_f32, mod.OpFMax(t_f32, slice, c_f0));
                    Sirit::Id z_u = mod.OpConvertFToU(t_u32, z_fl);
                    Sirit::Id cube_idx = mod.OpShiftRightLogical(t_u32, z_u, mod.Constant(t_u32, 3u));
                    Sirit::Id face_id = mod.OpBitwiseAnd(t_u32, z_u, mod.Constant(t_u32, 7u));
                    Sirit::Id layer_u = mod.OpIAdd(t_u32, mod.OpIMul(t_u32, cube_idx, mod.Constant(t_u32, 6u)), face_id);
                    slice = mod.OpConvertUToF(t_f32, layer_u);
                }
                if (unrm || apply_off) {
                    ensure_image_query_cap();
                    Sirit::Id raw_img = mod.OpImage(raw_img_t, sampled);
                    Sirit::Id sz = mod.OpImageQuerySizeLod((act_arr || act_3d) ? t_v3u : t_v2u, raw_img, c_u0);
                    Sirit::Id fw = mod.OpFMax(t_f32, mod.OpConvertUToF(t_f32, mod.OpCompositeExtract(t_u32, sz, 0u)), c_f1);
                    Sirit::Id fh = mod.OpFMax(t_f32, mod.OpConvertUToF(t_f32, mod.OpCompositeExtract(t_u32, sz, 1u)), c_f1);
                    Sirit::Id ox = c_f0, oy = c_f0, oz = c_f0;
                    if (apply_off) {
                        Sirit::Id c6 = mod.Constant(t_u32, 6u);
                        ox = mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, off_word), c_u0, c6));
                        oy = mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, off_word), mod.Constant(t_u32, 8u), c6));
                        oz = mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, off_word), mod.Constant(t_u32, 16u), c6));
                    }
                    if (unrm) {
                        u = mod.OpFDiv(t_f32, apply_off ? mod.OpFAdd(t_f32, u, ox) : u, fw);
                        v = mod.OpFDiv(t_f32, apply_off ? mod.OpFAdd(t_f32, v, oy) : v, fh);
                        if (act_3d) {
                            Sirit::Id fd = mod.OpFMax(t_f32, mod.OpConvertUToF(t_f32, mod.OpCompositeExtract(t_u32, sz, 2u)), c_f1);
                            slice = mod.OpFDiv(t_f32, apply_off ? mod.OpFAdd(t_f32, slice, oz) : slice, fd);
                        }
                    } else if (apply_off) {
                        u = mod.OpFAdd(t_f32, u, mod.OpFDiv(t_f32, ox, fw));
                        v = mod.OpFAdd(t_f32, v, mod.OpFDiv(t_f32, oy, fh));
                        if (act_3d) {
                            Sirit::Id fd = mod.OpFMax(t_f32, mod.OpConvertUToF(t_f32, mod.OpCompositeExtract(t_u32, sz, 2u)), c_f1);
                            slice = mod.OpFAdd(t_f32, slice, mod.OpFDiv(t_f32, oz, fd));
                        }
                    }
                }
                if (act_arr || act_3d) return mod.OpCompositeConstruct(t_v3f, u, v, slice);
                return mod.OpCompositeConstruct(t_v2f, u, v);
            };
            auto make_uv = [&](Sirit::Id u, Sirit::Id v, Sirit::Id slice) -> Sirit::Id {
                return make_uv_off(u, v, slice, false, c_u0);
            };

            bool is_gather4 = !act_3d && (op >= 0x40u && op <= 0x5Fu);
            if (is_gather4) { /* image_gather4* */
                bool has_off = (op >= 0x50u);
                bool has_cmp = ((op & 0x08u) != 0u);
                Sirit::Id off_word = has_off ? get_vgpr((vr++) & 0xFFu) : c_u0;
                Sirit::Id z_ref = has_cmp ? as_f32(get_vgpr((vr++) & 0xFFu)) : c_f0;
                uint32_t base_op = op & 0x07u;
                if (base_op == 4u || base_op == 5u) vr++; /* skip bias */
                Sirit::Id u = as_f32(get_vgpr((vr++) & 0xFFu));
                Sirit::Id v = is_1d ? mod.Constant(t_f32, 0.5f) : as_f32(get_vgpr((vr++) & 0xFFu));
                Sirit::Id sl = act_arr ? as_f32(get_vgpr((vr++) & 0xFFu)) : c_f0;
                Sirit::Id uv = make_uv_off(u, v, sl, has_off, off_word);
                uint32_t gather_comp = 0u;
                if (ins.dmask & 1u) gather_comp = 0u;
                else if (ins.dmask & 2u) gather_comp = 1u;
                else if (ins.dmask & 4u) gather_comp = 2u;
                else if (ins.dmask & 8u) gather_comp = 3u;
                sample = mod.OpImageGather(res_v4, sampled, uv, mod.Constant(t_u32, gather_comp));
                if (has_cmp) {
                    out->used_cmp_textures_mask |= (1ULL << tex_slot);
                    if (nt == 0u) {
                        Sirit::Id p0 = eval_depth_cmp(z_ref, mod.OpCompositeExtract(t_f32, sample, 0u));
                        Sirit::Id p1 = eval_depth_cmp(z_ref, mod.OpCompositeExtract(t_f32, sample, 1u));
                        Sirit::Id p2 = eval_depth_cmp(z_ref, mod.OpCompositeExtract(t_f32, sample, 2u));
                        Sirit::Id p3 = eval_depth_cmp(z_ref, mod.OpCompositeExtract(t_f32, sample, 3u));
                        sample = mod.OpCompositeConstruct(t_v4f, p0, p1, p2, p3);
                    }
                }
            } else if (op >= 0x20u && op <= 0x3Fu) { /* image_sample* */
                bool has_off = (op >= 0x30u);
                bool has_cmp = ((op & 0x08u) != 0u);
                uint32_t base_op = op & 0x07u;
                Sirit::Id off_word = has_off ? get_vgpr((vr++) & 0xFFu) : c_u0;
                Sirit::Id z_ref = has_cmp ? as_f32(get_vgpr((vr++) & 0xFFu)) : c_f0;
                Sirit::Id bias = c_f0;
                Sirit::Id dx = c_f0, dy = c_f0;
                bool has_grad = (base_op == 2u || base_op == 3u);
                bool has_bias = (base_op == 5u || base_op == 6u);
                bool has_lod = (base_op == 4u);
                bool is_lz = (base_op == 7u);
                if (has_bias) bias = as_f32(get_vgpr((vr++) & 0xFFu));
                Sirit::Id grad_x{}, grad_y{};
                if (has_grad) {
                    /* GCN image_sample_d gradient count: 1D = 2 (dx.x, dy.x),
                     * 2D / 2D_ARRAY = 4 (dx.x, dx.y, dy.x, dy.y), 3D / CUBE = 6 (dx.xyz, dy.xyz). */
                    if (is_1d) {
                        Sirit::Id dxx = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyx = as_f32(get_vgpr((vr++) & 0xFFu));
                        grad_x = mod.OpCompositeConstruct(t_v2f, dxx, c_f0);
                        grad_y = mod.OpCompositeConstruct(t_v2f, dyx, c_f0);
                    } else if (act_3d || is_cube) {
                        Sirit::Id dxx = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dxy = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dxz = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyx = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyy = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyz = as_f32(get_vgpr((vr++) & 0xFFu));
                        grad_x = act_3d ? mod.OpCompositeConstruct(t_v3f, dxx, dxy, dxz)
                                        : mod.OpCompositeConstruct(t_v2f, dxx, dxy);
                        grad_y = act_3d ? mod.OpCompositeConstruct(t_v3f, dyx, dyy, dyz)
                                        : mod.OpCompositeConstruct(t_v2f, dyx, dyy);
                    } else {
                        Sirit::Id dxx = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dxy = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyx = as_f32(get_vgpr((vr++) & 0xFFu));
                        Sirit::Id dyy = as_f32(get_vgpr((vr++) & 0xFFu));
                        grad_x = mod.OpCompositeConstruct(t_v2f, dxx, dxy);
                        grad_y = mod.OpCompositeConstruct(t_v2f, dyx, dyy);
                    }
                    (void)dx; (void)dy;
                }
                Sirit::Id u = as_f32(get_vgpr((vr++) & 0xFFu));
                Sirit::Id v = is_1d ? mod.Constant(t_f32, 0.5f) : as_f32(get_vgpr((vr++) & 0xFFu));
                Sirit::Id sl = (act_arr || act_3d) ? as_f32(get_vgpr((vr++) & 0xFFu)) : c_f0;
                Sirit::Id lod = has_lod ? as_f32(get_vgpr((vr++) & 0xFFu)) : c_f0;
                Sirit::Id uv = make_uv_off(u, v, sl, has_off, off_word);

                if (use_dref) {
                    /* Hardware shadow PCF via OpImageSampleDref* */
                    out->used_cmp_textures_mask |= (1ULL << tex_slot);
                    out->used_dref_textures_mask |= (1ULL << tex_slot);
                    Sirit::Id pass{};
                    if (has_lod) {
                        pass = mod.OpImageSampleDrefExplicitLod(t_f32, sampled, uv, z_ref, spv::ImageOperandsMask::Lod, lod);
                    } else if (is_lz) {
                        pass = mod.OpImageSampleDrefExplicitLod(t_f32, sampled, uv, z_ref, spv::ImageOperandsMask::Lod, c_f0);
                    } else if (has_grad) {
                        pass = mod.OpImageSampleDrefExplicitLod(t_f32, sampled, uv, z_ref, spv::ImageOperandsMask::Grad, grad_x, grad_y);
                    } else if (has_bias && in->stage == GCN_STAGE_PS) {
                        pass = mod.OpImageSampleDrefImplicitLod(t_f32, sampled, uv, z_ref, spv::ImageOperandsMask::Bias, bias);
                    } else if (in->stage == GCN_STAGE_PS) {
                        pass = mod.OpImageSampleDrefImplicitLod(t_f32, sampled, uv, z_ref);
                    } else {
                        pass = mod.OpImageSampleDrefExplicitLod(t_f32, sampled, uv, z_ref, spv::ImageOperandsMask::Lod, has_bias ? bias : c_f0);
                    }
                    sample = mod.OpCompositeConstruct(t_v4f, pass, pass, pass, c_f1);
                } else {
                    if (nt != 0u) {
                        /* Integer images must always use explicit LOD with nearest sampling. */
                        sample = mod.OpImageSampleExplicitLod(res_v4, sampled, uv, spv::ImageOperandsMask::Lod, has_lod ? lod : c_f0);
                    } else if (has_lod) { /* 0x24 = image_sample_l */
                        sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Lod, lod);
                    } else if (is_lz) { /* 0x27 = image_sample_lz */
                        sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Lod, c_f0);
                    } else if (has_grad) { /* 0x22/0x23 = image_sample_d */
                        sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Grad, grad_x, grad_y);
                    } else if (has_bias && in->stage == GCN_STAGE_PS) { /* 0x25/0x26 = image_sample_b */
                        sample = mod.OpImageSampleImplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Bias, bias);
                    } else if (in->stage == GCN_STAGE_PS) { /* 0x20/0x21 = image_sample */
                        sample = mod.OpImageSampleImplicitLod(t_v4f, sampled, uv);
                    } else {
                        /* VS/CS CANNOT use OpImageSampleImplicitLod (VUID-VkShaderModuleCreateInfo-pCode-08737)! */
                        sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Lod, has_bias ? bias : c_f0);
                    }
                    if (has_cmp) {
                        out->used_cmp_textures_mask |= (1ULL << tex_slot);
                        if (nt == 0u) {
                            Sirit::Id depth_s = mod.OpCompositeExtract(t_f32, sample, 0u);
                            Sirit::Id pass = eval_depth_cmp(z_ref, depth_s);
                            sample = mod.OpCompositeConstruct(t_v4f, pass, pass, pass, c_f1);
                        }
                    }
                }
            } else {
                /* Unknown MIMG: safe explicit lod sample */
                Sirit::Id u = as_f32(get_vgpr(vr & 0xFFu));
                Sirit::Id v = as_f32(get_vgpr((vr + 1u) & 0xFFu));
                Sirit::Id uv = make_uv(u, v, c_f0);
                if (nt == 0u && in->stage == GCN_STAGE_PS) {
                    sample = mod.OpImageSampleImplicitLod(t_v4f, sampled, uv);
                } else {
                    sample = mod.OpImageSampleExplicitLod(res_v4, sampled, uv, spv::ImageOperandsMask::Lod, c_f0);
                }
            }

            uint32_t out_reg = ins.vdata;
            uint32_t write_mask = is_gather4 ? 0xFu : ins.dmask;
            for (uint32_t c = 0; c < 4u; ++c) {
                if ((write_mask & (1u << c)) != 0u && out_reg < 256u) {
                    Sirit::Id ev = mod.OpCompositeExtract(comp_t, sample, c);
                    write_vdst(out_reg++, (nt == 1u) ? ev : ((nt == 2u) ? mod.OpBitcast(t_u32, ev) : as_u32(ev)));
                }
            }
            break;
        }

        case GCN_FMT_EXP: {
            uint32_t s0 = ins.raw1 & 0xFFu;
            uint32_t s1 = (ins.raw1 >> 8) & 0xFFu;
            uint32_t s2 = (ins.raw1 >> 16) & 0xFFu;
            uint32_t s3 = (ins.raw1 >> 24) & 0xFFu;
            if (in->stage == GCN_STAGE_PS && ins.exp_vm && exec_modified) {
                Sirit::Id exec_val = get_exec();
                Sirit::Id lbl_kill = mod.OpLabel();
                Sirit::Id lbl_keep = mod.OpLabel();
                mod.OpSelectionMerge(lbl_keep, spv::SelectionControlMask::MaskNone);
                mod.OpBranchConditional(exec_val, lbl_keep, lbl_kill);
                mod.AddLabel(lbl_kill);
                mod.OpKill();
                mod.AddLabel(lbl_keep);
            }
            Sirit::Id vec;
            if (ins.exp_compr) {
                Sirit::Id lo = (ins.exp_en & 0x3u) ? mod.OpUnpackHalf2x16(t_v2f, get_vgpr(s0))
                                                   : mod.OpCompositeConstruct(t_v2f, c_f0, c_f0);
                Sirit::Id hi = (ins.exp_en & 0xCu) ? mod.OpUnpackHalf2x16(t_v2f, get_vgpr(s1))
                                                   : mod.OpCompositeConstruct(t_v2f, c_f0, c_f1);
                vec = mod.OpCompositeConstruct(t_v4f,
                    mod.OpCompositeExtract(t_f32, lo, 0u),
                    mod.OpCompositeExtract(t_f32, lo, 1u),
                    mod.OpCompositeExtract(t_f32, hi, 0u),
                    mod.OpCompositeExtract(t_f32, hi, 1u));
            } else {
                vec = mod.OpCompositeConstruct(t_v4f,
                    (ins.exp_en & 1u) ? as_f32(get_vgpr(s0)) : c_f0,
                    (ins.exp_en & 2u) ? as_f32(get_vgpr(s1)) : c_f0,
                    (ins.exp_en & 4u) ? as_f32(get_vgpr(s2)) : c_f0,
                    (ins.exp_en & 8u) ? as_f32(get_vgpr(s3)) : c_f1);
            }
            if (in->stage == GCN_STAGE_VS) {
                if (ins.exp_target == 12u) {
                    if (in->gl_clip_space) {
                        Sirit::Id x = mod.OpCompositeExtract(t_f32, vec, 0u);
                        Sirit::Id y = mod.OpCompositeExtract(t_f32, vec, 1u);
                        Sirit::Id z = mod.OpCompositeExtract(t_f32, vec, 2u);
                        Sirit::Id w = mod.OpCompositeExtract(t_f32, vec, 3u);
                        Sirit::Id c_half = mod.Constant(t_f32, 0.5f);
                        Sirit::Id z_new = mod.OpFma(t_f32, z, c_half, mod.OpFMul(t_f32, w, c_half));
                        vec = mod.OpCompositeConstruct(t_v4f, x, y, z_new, w);
                    }
                    mod.OpStore(v_pos, vec);
                } else if (ins.exp_target >= 32u && ins.exp_target < 64u) {
                    uint32_t loc = ins.exp_target - 32u;
                    ensure_param_out(loc);
                    mod.OpStore(param_out[loc], vec);
                }
            } else if (in->stage == GCN_STAGE_PS) {
                if (ins.exp_target < 8u) {
                    if (!in->suppress_color_exports) {
                        uint8_t nt = in->mrt_num_type[ins.exp_target];
                        uint32_t col_fmt = (in->spi_shader_col_format >> (ins.exp_target * 4u)) & 0xFu;
                        ensure_mrt_out(ins.exp_target);
                        if (nt == 1u) {
                            Sirit::Id uvec;
                            if (ins.exp_compr) {
                                Sirit::Id v0 = get_vgpr(s0);
                                Sirit::Id v1 = get_vgpr(s1);
                                Sirit::Id c16 = mod.Constant(t_u32, 16u);
                                uvec = mod.OpCompositeConstruct(t_v4u,
                                    (ins.exp_en & 1u) ? mod.OpBitFieldUExtract(t_u32, v0, c_u0, c16) : c_u0,
                                    (ins.exp_en & 2u) ? mod.OpBitFieldUExtract(t_u32, v0, c16, c16) : c_u0,
                                    (ins.exp_en & 4u) ? mod.OpBitFieldUExtract(t_u32, v1, c_u0, c16) : c_u0,
                                    (ins.exp_en & 8u) ? mod.OpBitFieldUExtract(t_u32, v1, c16, c16) : c_u0);
                            } else if (col_fmt == 3u) { /* SPI_SHADER_32_AR */
                                uvec = mod.OpCompositeConstruct(t_v4u,
                                    (ins.exp_en & 1u) ? get_vgpr(s0) : c_u0,
                                    c_u0,
                                    c_u0,
                                    (ins.exp_en & 2u) ? get_vgpr(s1) : ((ins.exp_en & 8u) ? get_vgpr(s3) : c_u0));
                            } else {
                                uvec = mod.OpCompositeConstruct(t_v4u,
                                    (ins.exp_en & 1u) ? get_vgpr(s0) : c_u0,
                                    (ins.exp_en & 2u) ? get_vgpr(s1) : c_u0,
                                    (ins.exp_en & 4u) ? get_vgpr(s2) : c_u0,
                                    (ins.exp_en & 8u) ? get_vgpr(s3) : c_u0);
                            }
                            mod.OpStore(mrt_out[ins.exp_target], uvec);
                        } else if (nt == 2u) {
                            Sirit::Id ivec;
                            if (ins.exp_compr) {
                                Sirit::Id v0 = get_vgpr(s0);
                                Sirit::Id v1 = get_vgpr(s1);
                                Sirit::Id c16 = mod.Constant(t_u32, 16u);
                                ivec = mod.OpCompositeConstruct(t_v4i,
                                    (ins.exp_en & 1u) ? mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v0, c_u0, c16)) : c_i0,
                                    (ins.exp_en & 2u) ? mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v0, c16, c16)) : c_i0,
                                    (ins.exp_en & 4u) ? mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v1, c_u0, c16)) : c_i0,
                                    (ins.exp_en & 8u) ? mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v1, c16, c16)) : c_i0);
                            } else if (col_fmt == 3u) { /* SPI_SHADER_32_AR */
                                ivec = mod.OpCompositeConstruct(t_v4i,
                                    (ins.exp_en & 1u) ? mod.OpBitcast(t_i32, get_vgpr(s0)) : c_i0,
                                    c_i0,
                                    c_i0,
                                    (ins.exp_en & 2u) ? mod.OpBitcast(t_i32, get_vgpr(s1)) : ((ins.exp_en & 8u) ? mod.OpBitcast(t_i32, get_vgpr(s3)) : c_i0));
                            } else {
                                ivec = mod.OpCompositeConstruct(t_v4i,
                                    (ins.exp_en & 1u) ? mod.OpBitcast(t_i32, get_vgpr(s0)) : c_i0,
                                    (ins.exp_en & 2u) ? mod.OpBitcast(t_i32, get_vgpr(s1)) : c_i0,
                                    (ins.exp_en & 4u) ? mod.OpBitcast(t_i32, get_vgpr(s2)) : c_i0,
                                    (ins.exp_en & 8u) ? mod.OpBitcast(t_i32, get_vgpr(s3)) : c_i0);
                            }
                            mod.OpStore(mrt_out[ins.exp_target], ivec);
                        } else {
                            Sirit::Id ps_vec = vec;
                            if (ins.exp_compr) {
                                if (col_fmt == 5u) { /* SPI_SHADER_UNORM16_ABGR */
                                    Sirit::Id lo = (ins.exp_en & 0x3u) ? mod.OpUnpackUnorm2x16(t_v2f, get_vgpr(s0))
                                                                       : mod.OpCompositeConstruct(t_v2f, c_f0, c_f0);
                                    Sirit::Id hi = (ins.exp_en & 0xCu) ? mod.OpUnpackUnorm2x16(t_v2f, get_vgpr(s1))
                                                                       : mod.OpCompositeConstruct(t_v2f, c_f0, c_f1);
                                    ps_vec = mod.OpCompositeConstruct(t_v4f,
                                        mod.OpCompositeExtract(t_f32, lo, 0u),
                                        mod.OpCompositeExtract(t_f32, lo, 1u),
                                        mod.OpCompositeExtract(t_f32, hi, 0u),
                                        mod.OpCompositeExtract(t_f32, hi, 1u));
                                } else if (col_fmt == 6u) { /* SPI_SHADER_SNORM16_ABGR */
                                    Sirit::Id lo = (ins.exp_en & 0x3u) ? mod.OpUnpackSnorm2x16(t_v2f, get_vgpr(s0))
                                                                       : mod.OpCompositeConstruct(t_v2f, c_f0, c_f0);
                                    Sirit::Id hi = (ins.exp_en & 0xCu) ? mod.OpUnpackSnorm2x16(t_v2f, get_vgpr(s1))
                                                                       : mod.OpCompositeConstruct(t_v2f, c_f0, c_f1);
                                    ps_vec = mod.OpCompositeConstruct(t_v4f,
                                        mod.OpCompositeExtract(t_f32, lo, 0u),
                                        mod.OpCompositeExtract(t_f32, lo, 1u),
                                        mod.OpCompositeExtract(t_f32, hi, 0u),
                                        mod.OpCompositeExtract(t_f32, hi, 1u));
                                } else if (col_fmt == 7u) { /* SPI_SHADER_UINT16_ABGR into float RT */
                                    Sirit::Id v0 = get_vgpr(s0);
                                    Sirit::Id v1 = get_vgpr(s1);
                                    Sirit::Id c16 = mod.Constant(t_u32, 16u);
                                    ps_vec = mod.OpCompositeConstruct(t_v4f,
                                        (ins.exp_en & 1u) ? mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, v0, c_u0, c16)) : c_f0,
                                        (ins.exp_en & 2u) ? mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, v0, c16, c16)) : c_f0,
                                        (ins.exp_en & 4u) ? mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, v1, c_u0, c16)) : c_f0,
                                        (ins.exp_en & 8u) ? mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, v1, c16, c16)) : c_f1);
                                } else if (col_fmt == 8u) { /* SPI_SHADER_SINT16_ABGR into float RT */
                                    Sirit::Id v0 = get_vgpr(s0);
                                    Sirit::Id v1 = get_vgpr(s1);
                                    Sirit::Id c16 = mod.Constant(t_u32, 16u);
                                    ps_vec = mod.OpCompositeConstruct(t_v4f,
                                        (ins.exp_en & 1u) ? mod.OpConvertSToF(t_f32, mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v0, c_u0, c16))) : c_f0,
                                        (ins.exp_en & 2u) ? mod.OpConvertSToF(t_f32, mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v0, c16, c16))) : c_f0,
                                        (ins.exp_en & 4u) ? mod.OpConvertSToF(t_f32, mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v1, c_u0, c16))) : c_f0,
                                        (ins.exp_en & 8u) ? mod.OpConvertSToF(t_f32, mod.OpBitcast(t_i32, mod.OpBitFieldSExtract(t_u32, v1, c16, c16))) : c_f1);
                                }
                            } else if (col_fmt == 3u) { /* SPI_SHADER_32_AR */
                                ps_vec = mod.OpCompositeConstruct(t_v4f,
                                    (ins.exp_en & 1u) ? as_f32(get_vgpr(s0)) : c_f0,
                                    c_f0,
                                    c_f0,
                                    (ins.exp_en & 2u) ? as_f32(get_vgpr(s1)) : ((ins.exp_en & 8u) ? as_f32(get_vgpr(s3)) : c_f1));
                            }
                            mod.OpStore(mrt_out[ins.exp_target], ps_vec);
                        }
                    }
                } else if (ins.exp_target == 8u) { /* MRT_Z */
                    ensure_fragdepth();
                    mod.OpStore(v_fragdepth, as_f32(get_vgpr(s0)));
                }
            }
            break;
        }

        default:
            out->unsupported_ops++;
            diag_shader_record_unsupported_op(
                diag_stage(in->stage),
                (uint32_t)ins.format, ins.opcode, out->shader_hash,
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in->code)));
            break;
        }
    }

    void translate_stream(const uint32_t *code, size_t dwords, bool allow_swappc) {
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            bool stop = false;
            emit_instruction(ins, pos, allow_swappc, &stop);
            if (stop) return;
            pos += ins.dword_len;
        }
    }

    bool has_branches(const uint32_t *code, size_t dwords) const {
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            if (ins.format == GCN_FMT_SOPP && is_sopp_branch(ins.opcode)) return true;
            pos += ins.dword_len;
        }
        return false;
    }

    bool has_cs_barriers(const uint32_t *code, size_t dwords) const {
        if (in->stage != GCN_STAGE_CS) return false;
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            if (ins.format == GCN_FMT_SOPP && ins.opcode == 0x0Au) return true;
            pos += ins.dword_len;
        }
        return false;
    }

    void emit_cfg_block(const uint32_t *code,
                        size_t dwords,
                        const std::vector<uint32_t> &block_pcs,
                        const std::vector<std::array<SgprOrigin, 104>> &block_in,
                        size_t bi,
                        bool conditional) {
        uint32_t bstart = block_pcs[bi];
        uint32_t bend = (bi + 1u < block_pcs.size()) ? block_pcs[bi + 1u] : static_cast<uint32_t>(dwords);
        cfg_fallthrough_pc = (bi + 1u < block_pcs.size()) ? bend : 0xFFFFFFFFu;
        cfg_block_terminated = false;
        sgpr_origin = block_in[bi];

        Sirit::Id lbl_after{};
        if (conditional) {
            Sirit::Id cur_pc = mod.OpLoad(t_u32, pc_var);
            Sirit::Id run_blk = mod.OpIEqual(t_bool, cur_pc, mod.Constant(t_u32, bstart));
            Sirit::Id lbl_body = mod.OpLabel();
            lbl_after = mod.OpLabel();
            mod.OpSelectionMerge(lbl_after, spv::SelectionControlMask::MaskNone);
            mod.OpBranchConditional(run_blk, lbl_body, lbl_after);
            mod.AddLabel(lbl_body);
        }

        size_t p = bstart;
        while (p < bend) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + p, dwords - p, &ins)) break;
            bool stop = false;
            emit_instruction(ins, p, true, &stop);
            if (stop) break;
            p += ins.dword_len;
        }
        if (!cfg_block_terminated) {
            mod.OpStore(pc_var, mod.Constant(t_u32, cfg_fallthrough_pc));
        }
        if (conditional) {
            mod.OpBranch(lbl_after);
            mod.AddLabel(lbl_after);
        }
    }

    Sirit::Id emit_pc_in_range(Sirit::Id cur_pc, uint32_t lo_pc, uint32_t hi_pc) {
        if (lo_pc == hi_pc) {
            return mod.OpIEqual(t_bool, cur_pc, mod.Constant(t_u32, lo_pc));
        }
        Sirit::Id ge = mod.OpUGreaterThanEqual(t_bool, cur_pc, mod.Constant(t_u32, lo_pc));
        Sirit::Id le = mod.OpULessThanEqual(t_bool, cur_pc, mod.Constant(t_u32, hi_pc));
        return mod.OpLogicalAnd(t_bool, ge, le);
    }

    void translate_structured_cfg(const uint32_t *code,
                                  size_t dwords,
                                  const std::vector<uint32_t> &block_pcs,
                                  const std::vector<CfgLoopInterval> &loops) {
        cfg_dwords = static_cast<uint32_t>(dwords);
        std::vector<std::array<SgprOrigin, 104>> block_in;
        compute_cfg_sgpr_origins(code, dwords, block_pcs, block_in);

        const size_t nb = block_pcs.size();
        size_t bi = 0u;
        size_t li = 0u;
        while (bi < nb) {
            if (li >= loops.size() || bi < loops[li].first_bi) {
                /* Case A: Acyclic block outside all loops. */
                if (in->stage == GCN_STAGE_CS && is_barrier_block_at(code, dwords, block_pcs, bi)) {
                    uint32_t bstart = block_pcs[bi];
                    uint32_t fallthrough = (bi + 1u < nb) ? block_pcs[bi + 1u] : 0xFFFFFFFFu;
                    Sirit::Id wg_scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Workgroup));
                    Sirit::Id wg_sem = mod.Constant(
                        t_u32, static_cast<uint32_t>(spv::MemorySemanticsMask::AcquireRelease |
                                                     spv::MemorySemanticsMask::WorkgroupMemory));
                    mod.OpControlBarrier(wg_scope, wg_scope, wg_sem);
                    Sirit::Id cur_pc = mod.OpLoad(t_u32, pc_var);
                    Sirit::Id at_this = mod.OpIEqual(t_bool, cur_pc, mod.Constant(t_u32, bstart));
                    mod.OpStore(pc_var, mod.OpSelect(t_u32, at_this, mod.Constant(t_u32, fallthrough), cur_pc));
                } else {
                    emit_cfg_block(code, dwords, block_pcs, block_in, bi, bi > 0u);
                }
                bi++;
                continue;
            }

            const CfgLoopInterval &iv = loops[li];
            const size_t a = iv.first_bi;
            const size_t b = iv.last_bi;
            const uint32_t lo_pc = block_pcs[a];
            const uint32_t hi_pc = block_pcs[b];

            if (!iv.has_barrier) {
                /* Case B: Compact loop interval without barriers (no OpSwitch). */
                mod.OpStore(iter_var, c_u0);

                Sirit::Id loop_header = mod.OpLabel();
                Sirit::Id loop_cond = mod.OpLabel();
                Sirit::Id loop_body = mod.OpLabel();
                Sirit::Id loop_cont = mod.OpLabel();
                Sirit::Id loop_merge = mod.OpLabel();

                mod.OpBranch(loop_header);
                mod.AddLabel(loop_header);
                mod.OpLoopMerge(loop_merge, loop_cont, spv::LoopControlMask::MaskNone);
                mod.OpBranch(loop_cond);

                mod.AddLabel(loop_cond);
                Sirit::Id cur_pc = mod.OpLoad(t_u32, pc_var);
                Sirit::Id cur_it = mod.OpLoad(t_u32, iter_var);
                Sirit::Id in_range = emit_pc_in_range(cur_pc, lo_pc, hi_pc);
                Sirit::Id it_ok = mod.OpULessThan(t_bool, cur_it, mod.Constant(t_u32, 4096u));
                mod.OpBranchConditional(mod.OpLogicalAnd(t_bool, in_range, it_ok), loop_body, loop_merge);

                mod.AddLabel(loop_body);
                mod.OpStore(iter_var, mod.OpIAdd(t_u32, cur_it, c_u1));
                for (size_t k = a; k <= b; ++k) {
                    emit_cfg_block(code, dwords, block_pcs, block_in, k, a != b);
                }
                mod.OpBranch(loop_cont);

                mod.AddLabel(loop_cont);
                mod.OpBranch(loop_header);

                mod.AddLabel(loop_merge);
            } else {
                /* Case C: Loop interval containing barriers — deadlock-proof stepper over [a..b]. */
                mod.OpStore(iter_var, c_u0);
                mod.OpStore(at_bar_var, c_false);
                cfg_in_barrier_loop = true;

                std::vector<Sirit::Literal> switch_lits;
                std::vector<Sirit::Id> switch_lbls;
                switch_lits.reserve(b - a + 1u);
                switch_lbls.reserve(b - a + 1u);
                for (size_t k = a; k <= b; ++k) {
                    switch_lits.push_back(block_pcs[k]);
                    switch_lbls.push_back(mod.OpLabel());
                }

                Sirit::Id loop_header = mod.OpLabel();
                Sirit::Id loop_cond = mod.OpLabel();
                Sirit::Id loop_body = mod.OpLabel();
                Sirit::Id lbl_do_step = mod.OpLabel();
                Sirit::Id lbl_after_step = mod.OpLabel();
                Sirit::Id sw_default = mod.OpLabel();
                Sirit::Id sw_merge = mod.OpLabel();
                Sirit::Id loop_cont = mod.OpLabel();
                Sirit::Id loop_merge = mod.OpLabel();

                mod.OpBranch(loop_header);

                mod.AddLabel(loop_header);
                mod.OpLoopMerge(loop_merge, loop_cont, spv::LoopControlMask::MaskNone);
                mod.OpBranch(loop_cond);

                mod.AddLabel(loop_cond);
                Sirit::Id cur_pc = mod.OpLoad(t_u32, pc_var);
                Sirit::Id cur_it = mod.OpLoad(t_u32, iter_var);
                Sirit::Id it_ok = mod.OpULessThan(t_bool, cur_it, mod.Constant(t_u32, 4096u));
                mod.OpBranchConditional(it_ok, loop_body, loop_merge);

                mod.AddLabel(loop_body);
                mod.OpStore(iter_var, mod.OpIAdd(t_u32, cur_it, c_u1));

                Sirit::Id in_loop = emit_pc_in_range(cur_pc, lo_pc, hi_pc);
                Sirit::Id not_bar = mod.OpLogicalNot(t_bool, mod.OpLoad(t_bool, at_bar_var));
                Sirit::Id can_step = mod.OpLogicalAnd(t_bool, in_loop, not_bar);
                mod.OpSelectionMerge(lbl_after_step, spv::SelectionControlMask::MaskNone);
                mod.OpBranchConditional(can_step, lbl_do_step, lbl_after_step);

                mod.AddLabel(lbl_do_step);
                mod.OpSelectionMerge(sw_merge, spv::SelectionControlMask::MaskNone);
                mod.OpSwitch(cur_pc, sw_default, switch_lits, switch_lbls);

                for (size_t k = a; k <= b; ++k) {
                    uint32_t bstart = block_pcs[k];
                    uint32_t bend = (k + 1u < nb) ? block_pcs[k + 1u] : static_cast<uint32_t>(dwords);
                    cfg_fallthrough_pc = (k + 1u < nb) ? bend : 0xFFFFFFFFu;
                    cfg_block_terminated = false;
                    sgpr_origin = block_in[k];

                    mod.AddLabel(switch_lbls[k - a]);
                    size_t p = bstart;
                    while (p < bend) {
                        GcnInstruction ins{};
                        if (!gcn_decode_instruction(code + p, dwords - p, &ins)) break;
                        bool stop = false;
                        emit_instruction(ins, p, true, &stop);
                        if (stop) break;
                        p += ins.dword_len;
                    }
                    if (!cfg_block_terminated) {
                        mod.OpStore(pc_var, mod.Constant(t_u32, cfg_fallthrough_pc));
                    }
                    mod.OpBranch(sw_merge);
                }

                mod.AddLabel(sw_default);
                mod.OpBranch(sw_merge);

                mod.AddLabel(sw_merge);
                mod.OpBranch(lbl_after_step);

                mod.AddLabel(lbl_after_step);
                Sirit::Id wg_scope = mod.Constant(t_u32, static_cast<uint32_t>(spv::Scope::Workgroup));
                Sirit::Id wg_sem = mod.Constant(
                    t_u32, static_cast<uint32_t>(spv::MemorySemanticsMask::AcquireRelease |
                                                 spv::MemorySemanticsMask::WorkgroupMemory));
                Sirit::Id no_sem = mod.Constant(t_u32, static_cast<uint32_t>(spv::MemorySemanticsMask::MaskNone));
                Sirit::Id c_u2 = mod.Constant(t_u32, 2u);

                /* Thread (0,0,0) clears v_wg_ctrl before voting. */
                Sirit::Id lid_v = mod.OpLoad(t_v3u, v_lid);
                Sirit::Id is_z0 = mod.OpIEqual(t_bool, mod.OpCompositeExtract(t_u32, lid_v, 0u), c_u0);
                Sirit::Id is_z1 = mod.OpIEqual(t_bool, mod.OpCompositeExtract(t_u32, lid_v, 1u), c_u0);
                Sirit::Id is_z2 = mod.OpIEqual(t_bool, mod.OpCompositeExtract(t_u32, lid_v, 2u), c_u0);
                Sirit::Id is_t0 = mod.OpLogicalAnd(t_bool, mod.OpLogicalAnd(t_bool, is_z0, is_z1), is_z2);
                Sirit::Id clr_body = mod.OpLabel();
                Sirit::Id clr_after = mod.OpLabel();
                mod.OpSelectionMerge(clr_after, spv::SelectionControlMask::MaskNone);
                mod.OpBranchConditional(is_t0, clr_body, clr_after);
                mod.AddLabel(clr_body);
                mod.OpStore(v_wg_ctrl, c_u0);
                mod.OpBranch(clr_after);
                mod.AddLabel(clr_after);

                mod.OpControlBarrier(wg_scope, wg_scope, wg_sem);

                /* Vote: bit 0 = running inside [a..b], bit 1 = waiting at barrier inside [a..b]. */
                Sirit::Id in_loop2 = emit_pc_in_range(mod.OpLoad(t_u32, pc_var), lo_pc, hi_pc);
                Sirit::Id waiting = mod.OpLoad(t_bool, at_bar_var);
                Sirit::Id bit = mod.OpSelect(t_u32, in_loop2, mod.OpSelect(t_u32, waiting, c_u2, c_u1), c_u0);
                Sirit::Id bit_nz = mod.OpINotEqual(t_bool, bit, c_u0);
                Sirit::Id vote_body = mod.OpLabel();
                Sirit::Id vote_after = mod.OpLabel();
                mod.OpSelectionMerge(vote_after, spv::SelectionControlMask::MaskNone);
                mod.OpBranchConditional(bit_nz, vote_body, vote_after);
                mod.AddLabel(vote_body);
                (void)mod.OpAtomicOr(t_u32, v_wg_ctrl, wg_scope, no_sem, bit);
                mod.OpBranch(vote_after);
                mod.AddLabel(vote_after);

                mod.OpControlBarrier(wg_scope, wg_scope, wg_sem);

                Sirit::Id mask = mod.OpLoad(t_u32, v_wg_ctrl);
                Sirit::Id no_running = mod.OpIEqual(t_bool, mod.OpBitwiseAnd(t_u32, mask, c_u1), c_u0);
                Sirit::Id rel_body = mod.OpLabel();
                Sirit::Id rel_after = mod.OpLabel();
                mod.OpSelectionMerge(rel_after, spv::SelectionControlMask::MaskNone);
                mod.OpBranchConditional(no_running, rel_body, rel_after);
                mod.AddLabel(rel_body);
                mod.OpStore(at_bar_var, c_false);
                mod.OpBranch(rel_after);
                mod.AddLabel(rel_after);

                /* Exit uniformly when no thread remains inside [a..b]. */
                Sirit::Id all_done = mod.OpIEqual(t_bool, mask, c_u0);
                mod.OpBranchConditional(all_done, loop_merge, loop_cont);

                mod.AddLabel(loop_cont);
                mod.OpBranch(loop_header);

                mod.AddLabel(loop_merge);
                cfg_in_barrier_loop = false;
            }

            bi = b + 1u;
            li++;
        }
    }
};

} /* namespace */

bool gcn_recompile_graphics_sirit(const GcnGraphicsRecompileInput *input,
                                  GcnGraphicsRecompileOutput *output) {
    if (!output) return false;
    std::memset(output, 0, sizeof(*output));
    if (!input) {
        set_err(output->error, sizeof(output->error), "null graphics recompile input");
        return false;
    }
    if (input->stage != GCN_STAGE_VS && input->stage != GCN_STAGE_PS && input->stage != GCN_STAGE_CS) {
        set_err(output->error, sizeof(output->error), "only VS/PS/CS supported by graphics recompiler");
        return false;
    }

    uint64_t t0 = PROF_TIME_NOW();
    (void)t0;
    output->shader_hash = gcn_hash_graphics_shader(input);

    GcnGfxCtx ctx(input, output);
    ctx.setup_stage_io();

    /* Handle PS4 embedded shaders */
    if (input->embedded_id >= 0) {
        if (input->stage == GCN_STAGE_VS) {
            ctx.ensure_param_out(0u);
            for (uint32_t p = 1u; p < input->max_params_hint && p < 32u; ++p) {
                ctx.ensure_param_out(p);
            }
            const Sirit::Id t_fn = ctx.mod.TypeFunction(ctx.t_void);
            const Sirit::Id fn_main = ctx.mod.OpFunction(ctx.t_void, spv::FunctionControlMask::MaskNone, t_fn);
            ctx.mod.AddLabel();

            /* Fullscreen triangle from VertexIndex (0, 1, 2):
             *   u = (vid == 1) ? 2.0 : 0.0
             *   v = (vid == 2) ? 2.0 : 0.0
             *   pos = vec4(u * 2.0 - 1.0, v * 2.0 - 1.0, 0.0, 1.0) */
            Sirit::Id vid = ctx.mod.OpLoad(ctx.t_u32, ctx.v_vid);
            Sirit::Id is1 = ctx.mod.OpIEqual(ctx.t_bool, vid, ctx.mod.Constant(ctx.t_u32, 1u));
            Sirit::Id is2 = ctx.mod.OpIEqual(ctx.t_bool, vid, ctx.mod.Constant(ctx.t_u32, 2u));
            Sirit::Id c_f2 = ctx.mod.Constant(ctx.t_f32, 2.0f);
            Sirit::Id c_fn1 = ctx.mod.Constant(ctx.t_f32, -1.0f);
            Sirit::Id u = ctx.mod.OpSelect(ctx.t_f32, is1, c_f2, ctx.c_f0);
            Sirit::Id v = ctx.mod.OpSelect(ctx.t_f32, is2, c_f2, ctx.c_f0);
            Sirit::Id px = ctx.mod.OpFma(ctx.t_f32, u, c_f2, c_fn1);
            Sirit::Id py = ctx.mod.OpFma(ctx.t_f32, v, c_f2, c_fn1);
            if (ctx.v_pointsize.value != 0u) {
                ctx.mod.OpStore(ctx.v_pointsize, ctx.c_f1);
            }
            ctx.mod.OpStore(ctx.v_pos, ctx.mod.OpCompositeConstruct(ctx.t_v4f, px, py, ctx.c_f0, ctx.c_f1));
            ctx.mod.OpStore(ctx.param_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4f, u, v, ctx.c_f0, ctx.c_f1));
            for (uint32_t p = 1u; p < input->max_params_hint && p < 32u; ++p) {
                ctx.mod.OpStore(ctx.param_out[p], ctx.mod.OpCompositeConstruct(ctx.t_v4f, ctx.c_f0, ctx.c_f0, ctx.c_f0, ctx.c_f1));
            }
            ctx.mod.OpReturn();
            ctx.mod.OpFunctionEnd();
            ctx.mod.AddEntryPoint(spv::ExecutionModel::Vertex, fn_main, "main", ctx.iface);
            if (!copy_spv_out(ctx.mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
                set_err(output->error, sizeof(output->error), "failed to assemble embedded VS");
                return false;
            }
            return true;
        } else {
            ctx.ensure_param_in(0u);
            if (!input->suppress_color_exports) {
                ctx.ensure_mrt_out(0u);
            }
            const Sirit::Id t_fn = ctx.mod.TypeFunction(ctx.t_void);
            const Sirit::Id fn_main = ctx.mod.OpFunction(ctx.t_void, spv::FunctionControlMask::MaskNone, t_fn);
            ctx.mod.AddLabel();
            if (ctx.mrt_out[0].value != 0u) {
                uint8_t nt = input->mrt_num_type[0];
                if (nt == 1u) {
                    ctx.mod.OpStore(ctx.mrt_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4u, ctx.c_u0, ctx.c_u0, ctx.c_u0, ctx.c_u0));
                } else if (nt == 2u) {
                    ctx.mod.OpStore(ctx.mrt_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4i, ctx.c_i0, ctx.c_i0, ctx.c_i0, ctx.c_i0));
                } else {
                    Sirit::Id uv = ctx.mod.OpLoad(ctx.t_v4f, ctx.param_in[0]);
                    Sirit::Id r = ctx.mod.OpFClamp(ctx.t_f32, ctx.mod.OpCompositeExtract(ctx.t_f32, uv, 0u), ctx.c_f0, ctx.c_f1);
                    Sirit::Id g = ctx.mod.OpFClamp(ctx.t_f32, ctx.mod.OpCompositeExtract(ctx.t_f32, uv, 1u), ctx.c_f0, ctx.c_f1);
                    ctx.mod.OpStore(ctx.mrt_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4f, r, g, ctx.mod.Constant(ctx.t_f32, 0.35f), ctx.c_f1));
                }
            }
            ctx.mod.OpReturn();
            ctx.mod.OpFunctionEnd();
            ctx.mod.AddEntryPoint(spv::ExecutionModel::Fragment, fn_main, "main", ctx.iface);
            ctx.mod.AddExecutionMode(fn_main, spv::ExecutionMode::OriginUpperLeft);
            if (!copy_spv_out(ctx.mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
                set_err(output->error, sizeof(output->error), "failed to assemble embedded PS");
                return false;
            }
            return true;
        }
    }

    if (!input->code || input->dword_count == 0u) {
        set_err(output->error, sizeof(output->error), "missing GCN shader bytecode");
        return false;
    }

    ctx.cfg_mode = ctx.has_branches(input->code, input->dword_count);
    std::vector<uint32_t> cfg_blocks;
    std::vector<CfgLoopInterval> cfg_loops;
    ctx.cfg_barrier_mode = false;
    if (ctx.cfg_mode) {
        const bool has_bar = ctx.has_cs_barriers(input->code, input->dword_count);
        cfg_blocks = collect_cfg_blocks(input->code, input->dword_count, has_bar);
        cfg_loops = find_cfg_loop_intervals(input->code, input->dword_count, cfg_blocks,
                                            input->stage == GCN_STAGE_CS);
        for (const auto &iv : cfg_loops) {
            if (iv.has_barrier) {
                ctx.cfg_barrier_mode = true;
                break;
            }
        }
    }
    auto ps_input_vgpr_count = [](uint32_t ena) -> uint32_t {
        static const uint8_t k_cnt[16] = { 2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
        uint32_t vr = 0u;
        for (uint32_t b = 0u; b < 16u; ++b) {
            if ((ena & (1u << b)) != 0u) vr += k_cnt[b];
        }
        return vr;
    };

    const bool cfg_has_loops = !cfg_loops.empty();
    ctx.predeclare_used_io(input->code, input->dword_count, true);
    if (input->stage == GCN_STAGE_PS && (input->spi_ps_input_ena & (1u << 12)) != 0u) {
        ctx.ensure_frontface();
    }
    ctx.ensure_push_constants();
    if (ctx.cfg_barrier_mode) {
        Sirit::Id t_ptr_wg_u32 = ctx.mod.TypePointer(spv::StorageClass::Workgroup, ctx.t_u32);
        ctx.v_wg_ctrl = ctx.mod.AddGlobalVariable(t_ptr_wg_u32, spv::StorageClass::Workgroup);
    }
    if (ctx.cfg_mode) {
        ctx.used_sgpr.fill(false);
        ctx.used_vgpr.fill(false);
        for (uint32_t i = 0; i < 16u; ++i) ctx.used_sgpr[i] = true;
        uint32_t init_vgprs = 4u;
        if (input->stage == GCN_STAGE_PS && input->spi_ps_input_ena != 0u) {
            init_vgprs = std::max<uint32_t>(init_vgprs, ps_input_vgpr_count(input->spi_ps_input_ena));
        }
        for (uint32_t i = 0; i < init_vgprs && i < 256u; ++i) ctx.used_vgpr[i] = true;
        ctx.mark_used_regs(input->code, input->dword_count, true);
    }

    const Sirit::Id t_fn = ctx.mod.TypeFunction(ctx.t_void);
    const Sirit::Id fn_main = ctx.mod.OpFunction(ctx.t_void, spv::FunctionControlMask::MaskNone, t_fn);
    ctx.mod.AddLabel();

    if (ctx.cfg_mode) {
        /* All Function-storage OpVariable instructions MUST precede non-variable instructions. */
        ctx.pc_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        if (cfg_has_loops) {
            ctx.iter_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        }
        if (ctx.cfg_barrier_mode) {
            ctx.at_bar_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
        }
        ctx.vcc_lo_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        ctx.vcc_hi_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        ctx.scc_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
        ctx.exec_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
        ctx.m0_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        for (uint32_t r = 0; r < 104u; ++r) {
            if (ctx.used_sgpr[r]) {
                ctx.sgpr_vars[r] = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
            }
        }
        for (uint32_t r = 0; r < 256u; ++r) {
            if (ctx.used_vgpr[r]) {
                ctx.vgpr_vars[r] = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
            }
        }
    }
    for (uint32_t wl_key : ctx.writelane_keys) {
        ctx.writelane_vars[wl_key] = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
    }
    if (ctx.cfg_mode) {
        ctx.mod.OpStore(ctx.pc_var, ctx.c_u0);
        if (cfg_has_loops) {
            ctx.mod.OpStore(ctx.iter_var, ctx.c_u0);
        }
        if (ctx.cfg_barrier_mode) {
            ctx.mod.OpStore(ctx.at_bar_var, ctx.c_false);
        }
        ctx.mod.OpStore(ctx.vcc_lo_var, ctx.c_u0);
        ctx.mod.OpStore(ctx.vcc_hi_var, ctx.c_u0);
        ctx.mod.OpStore(ctx.scc_var, ctx.c_false);
        ctx.mod.OpStore(ctx.exec_var, ctx.c_true);
        ctx.mod.OpStore(ctx.m0_var, ctx.c_u0);
        for (uint32_t r = 16u; r < 104u; ++r) {
            if (ctx.used_sgpr[r]) ctx.mod.OpStore(ctx.sgpr_vars[r], ctx.c_u0);
        }
        for (uint32_t r = 0; r < 256u; ++r) {
            if (ctx.used_vgpr[r]) ctx.mod.OpStore(ctx.vgpr_vars[r], ctx.c_u0);
        }
    }
    for (uint32_t wl_key : ctx.writelane_keys) {
        ctx.mod.OpStore(ctx.writelane_vars[wl_key], ctx.c_u0);
    }

    /* Load SGPRs s0..s15 dynamically from push constants (ud[0..15] for VS/CS, ud[16..31] for PS). */
    const uint32_t pc_base = (input->stage == GCN_STAGE_PS) ? 16u : 0u;
    for (uint32_t i = 0; i < 16u; ++i) {
        Sirit::Id pc_ptr = ctx.mod.OpAccessChain(ctx.t_ptr_pc_u32, ctx.v_pc, ctx.c_u0,
                                                 ctx.mod.Constant(ctx.t_u32, pc_base + i));
        ctx.set_sgpr(i, ctx.mod.OpLoad(ctx.t_u32, pc_ptr));
    }

    /* Initialize outputs so CFG branches cannot leave outputs undefined. */
    if (input->stage == GCN_STAGE_VS && ctx.v_pointsize.value != 0u) {
        ctx.mod.OpStore(ctx.v_pointsize, ctx.c_f1);
    }
    if (input->stage == GCN_STAGE_PS && ctx.cfg_mode) {
        Sirit::Id zero4f = ctx.mod.OpCompositeConstruct(ctx.t_v4f, ctx.c_f0, ctx.c_f0, ctx.c_f0, ctx.c_f1);
        Sirit::Id zero4u = ctx.mod.OpCompositeConstruct(ctx.t_v4u, ctx.c_u0, ctx.c_u0, ctx.c_u0, ctx.c_u0);
        Sirit::Id zero4i = ctx.mod.OpCompositeConstruct(ctx.t_v4i, ctx.c_i0, ctx.c_i0, ctx.c_i0, ctx.c_i0);
        for (uint32_t i = 0; i < 8u; ++i) {
            if (ctx.mrt_out[i].value != 0u) {
                uint8_t nt = input->mrt_num_type[i];
                ctx.mod.OpStore(ctx.mrt_out[i], (nt == 1u) ? zero4u : ((nt == 2u) ? zero4i : zero4f));
            }
        }
    }

    /* Initialize stage input SGPRs/VGPRs */
    if (input->stage == GCN_STAGE_VS) {
        ctx.set_vgpr(0, ctx.mod.OpLoad(ctx.t_u32, ctx.v_vid));
        ctx.set_vgpr(3, ctx.mod.OpLoad(ctx.t_u32, ctx.v_iid));
    } else if (input->stage == GCN_STAGE_PS) {
        Sirit::Id fc = ctx.mod.OpLoad(ctx.t_v4f, ctx.v_fragpos);
        uint32_t ena = input->spi_ps_input_ena;
        if (ena == 0u) {
            /* Legacy fallback when SPI_PS_INPUT_ENA is omitted (e.g. minimal unit tests). */
            ctx.set_vgpr(2, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 0u)));
            ctx.set_vgpr(3, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 1u)));
        } else {
            static const uint8_t k_cnt[16] = { 2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
            uint32_t vr = 0u;
            for (uint32_t b = 0u; b < 16u; ++b) {
                if ((ena & (1u << b)) == 0u) continue;
                if (b == 8u && vr < 256u) { /* POS_X */
                    ctx.set_vgpr(vr, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 0u)));
                } else if (b == 9u && vr < 256u) { /* POS_Y */
                    ctx.set_vgpr(vr, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 1u)));
                } else if (b == 10u && vr < 256u) { /* POS_Z */
                    ctx.set_vgpr(vr, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 2u)));
                } else if (b == 11u && vr < 256u) { /* POS_W */
                    ctx.set_vgpr(vr, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 3u)));
                } else if (b == 12u && vr < 256u) { /* FRONT_FACE */
                    Sirit::Id ff = ctx.mod.OpLoad(ctx.t_bool, ctx.v_frontface);
                    ctx.set_vgpr(vr, ctx.mod.OpSelect(ctx.t_u32, ff, ctx.c_u1, ctx.c_u0));
                } else if (b == 14u && vr < 256u) { /* SAMPLE_COVERAGE */
                    ctx.set_vgpr(vr, ctx.c_u1);
                }
                vr += k_cnt[b];
            }
        }
    } else if (input->stage == GCN_STAGE_CS) {
        uint32_t user_sgprs = (input->cs_rsrc2 >> 1) & 0x1Fu;
        bool tgid_x = ((input->cs_rsrc2 >> 7) & 1u) != 0u;
        bool tgid_y = ((input->cs_rsrc2 >> 8) & 1u) != 0u;
        bool tgid_z = ((input->cs_rsrc2 >> 9) & 1u) != 0u;
        if (!tgid_x && !tgid_y && !tgid_z) { tgid_x = tgid_y = tgid_z = true; }
        Sirit::Id wgid = ctx.mod.OpLoad(ctx.t_v3u, ctx.v_wgid);
        uint32_t sr = user_sgprs;
        if (tgid_x && sr < 104u) ctx.set_sgpr(sr++, ctx.mod.OpCompositeExtract(ctx.t_u32, wgid, 0u));
        if (tgid_y && sr < 104u) ctx.set_sgpr(sr++, ctx.mod.OpCompositeExtract(ctx.t_u32, wgid, 1u));
        if (tgid_z && sr < 104u) ctx.set_sgpr(sr++, ctx.mod.OpCompositeExtract(ctx.t_u32, wgid, 2u));

        Sirit::Id lid = ctx.mod.OpLoad(ctx.t_v3u, ctx.v_lid);
        ctx.set_vgpr(0, ctx.mod.OpCompositeExtract(ctx.t_u32, lid, 0u));
        ctx.set_vgpr(1, ctx.mod.OpCompositeExtract(ctx.t_u32, lid, 1u));
        ctx.set_vgpr(2, ctx.mod.OpCompositeExtract(ctx.t_u32, lid, 2u));
    }

    if (ctx.cfg_mode) {
        ctx.translate_structured_cfg(input->code, input->dword_count, cfg_blocks, cfg_loops);
    } else {
        ctx.translate_stream(input->code, input->dword_count, true);
    }

    ctx.mod.OpReturn();
    ctx.mod.OpFunctionEnd();

    if (input->stage == GCN_STAGE_VS) {
        ctx.mod.AddEntryPoint(spv::ExecutionModel::Vertex, fn_main, "main", ctx.iface);
    } else if (input->stage == GCN_STAGE_PS) {
        ctx.mod.AddEntryPoint(spv::ExecutionModel::Fragment, fn_main, "main", ctx.iface);
        ctx.mod.AddExecutionMode(fn_main, spv::ExecutionMode::OriginUpperLeft);
        if (ctx.v_fragdepth.value != 0u) {
            ctx.mod.AddExecutionMode(fn_main, spv::ExecutionMode::DepthReplacing);
        }
    } else if (input->stage == GCN_STAGE_CS) {
        uint32_t lx = input->cs_local_x ? input->cs_local_x : 64u;
        uint32_t ly = input->cs_local_y ? input->cs_local_y : 1u;
        uint32_t lz = input->cs_local_z ? input->cs_local_z : 1u;
        ctx.mod.AddEntryPoint(spv::ExecutionModel::GLCompute, fn_main, "main", ctx.iface);
        ctx.mod.AddExecutionMode(fn_main, spv::ExecutionMode::LocalSize, lx, ly, lz);
    }

    if (!copy_spv_out(ctx.mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
        set_err(output->error, sizeof(output->error), "Sirit assemble failed");
        return false;
    }

    PROF_ADD_SHADER_COMPILE(PROF_TIME_NOW() - t0);
    return true;
}