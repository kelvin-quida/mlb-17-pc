#include "gpu/gcn_recompiler.h"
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
#include <vector>

static inline uint64_t fnv1a_u32(uint64_t h, uint32_t w) {
    for (int b = 0; b < 4; ++b) {
        h ^= (w >> (b * 8)) & 0xFFu;
        h *= 1099511628211ULL;
    }
    return h;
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
    bool from_indirect = false;
    uint32_t table_sgpr = 0;
    uint32_t dw_off = 0;
};

static bool read_vsharp_from_input(const GcnGraphicsRecompileInput *in,
                                   const std::array<SgprOrigin, 104> &origins,
                                   uint32_t srsrc,
                                   uint32_t out_vsharp[4]) {
    if (!in) return false;
    if (srsrc < 104u && origins[srsrc].from_indirect) {
        uint32_t tbl_sgpr = origins[srsrc].table_sgpr;
        if (tbl_sgpr + 1u >= 16u || !in->is_mapped_fn) return false;
        uint64_t tbl = static_cast<uint64_t>(in->user_data[tbl_sgpr]) |
                       (static_cast<uint64_t>(in->user_data[tbl_sgpr + 1u]) << 32);
        if (tbl < 0x10000ULL) return false;
        uint64_t addr = tbl + static_cast<uint64_t>(origins[srsrc].dw_off) * 4u;
        if (!in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(addr), 16u)) return false;
        std::memcpy(out_vsharp, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), 16u);
        return true;
    }
    if (srsrc + 3u < 16u) {
        std::memcpy(out_vsharp, &in->user_data[srsrc], 16u);
        return true;
    }
    return false;
}

} /* namespace */

uint64_t gcn_hash_graphics_shader(const GcnGraphicsRecompileInput *input) {
    if (!input) return 0;
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_u32(h, static_cast<uint32_t>(input->stage));
    h = fnv1a_u32(h, static_cast<uint32_t>(input->embedded_id));
    h = fnv1a_u32(h, input->max_params_hint);
    if (input->embedded_id < 0 && input->code) {
        std::array<SgprOrigin, 104> hash_origins{};
        auto track_meta = [&](const GcnInstruction &ins) {
            if (ins.format == GCN_FMT_SOP1) {
                if (ins.opcode == 0x03u && ins.dst < 104u) {
                    hash_origins[ins.dst] = {};
                } else if (ins.opcode == 0x04u && ins.dst < 104u) {
                    hash_origins[ins.dst] = {};
                    if (ins.dst + 1u < 104u) hash_origins[ins.dst + 1u] = {};
                }
            } else if (ins.format == GCN_FMT_SMRD) {
                uint32_t count = 1u;
                bool is_buf = false;
                if (ins.opcode <= 0x04u) { count = 1u << ins.opcode; is_buf = false; }
                else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) { count = 1u << (ins.opcode - 8u); is_buf = true; }
                else return;
                uint32_t sbase = ins.smrd_sbase;
                for (uint32_t k = 0; k < count && ins.dst + k < 104u; ++k) {
                    if (!is_buf && ins.smrd_imm && sbase < 104u) {
                        hash_origins[ins.dst + k] = { true, sbase, ins.smrd_offset + k };
                    } else {
                        hash_origins[ins.dst + k] = {};
                    }
                }
            } else if (ins.format == GCN_FMT_MUBUF || ins.format == GCN_FMT_MTBUF) {
                uint32_t vsharp[4]{};
                if (read_vsharp_from_input(input, hash_origins, ins.srsrc, vsharp)) {
                    uint32_t stride_bytes = (vsharp[1] >> 16) & 0x3FFFu;
                    h = fnv1a_u32(h, stride_bytes);
                    h = fnv1a_u32(h, vsharp[3]);
                }
            }
        };

        size_t pos = 0;
        while (pos < input->dword_count) {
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
                            track_meta(fins);
                            fp += fins.dword_len;
                            if (fins.format == GCN_FMT_SOP1 && fins.opcode == 0x20u) break;
                            if (fins.format == GCN_FMT_SOPP && fins.is_endpgm) break;
                        }
                    }
                }
            } else {
                track_meta(ins);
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
    if (num_params > 16u) num_params = 16u;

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
    Sirit::Id t_v4u{};
    Sirit::Id t_img2d{};
    Sirit::Id t_sampled_img2d{};

    Sirit::Id c_u0{}, c_u1{}, c_f0{}, c_f1{};
    Sirit::Id c_true{}, c_false{};

    Sirit::Id t_ptr_ssbo_u32{};
    Sirit::Id t_ptr_ssbo_blk{};
    Sirit::Id t_ptr_pc_u32{};
    Sirit::Id t_ptr_in_v4f{};
    Sirit::Id t_ptr_out_v4f{};
    Sirit::Id t_ptr_in_u32{};

    Sirit::Id v_pos{};     /* BuiltIn::Position (VS Output) */
    Sirit::Id v_vid{};     /* BuiltIn::VertexIndex (VS Input) */
    Sirit::Id v_iid{};     /* BuiltIn::InstanceIndex (VS Input) */
    Sirit::Id v_fragpos{}; /* BuiltIn::FragCoord (PS Input) */
    Sirit::Id v_pc{};      /* PushConstant struct { uint32_t ud[32]; } */
    Sirit::Id ssbo_vars[GCN_MAX_SSBO_BINDINGS]{};
    Sirit::Id tex_vars[GCN_MAX_TEX_BINDINGS]{};
    Sirit::Id param_in[16]{};
    Sirit::Id param_out[16]{};
    Sirit::Id mrt_out[8]{};
    std::vector<Sirit::Id> iface;

    struct TexPairKey {
        bool tex_ind = false;
        uint32_t tex_sgpr = 0;
        uint32_t tex_off = 0;
        bool samp_ind = false;
        uint32_t samp_sgpr = 0;
        uint32_t samp_off = 0;
        bool operator==(const TexPairKey &o) const {
            return tex_ind == o.tex_ind && tex_sgpr == o.tex_sgpr && tex_off == o.tex_off &&
                   samp_ind == o.samp_ind && samp_sgpr == o.samp_sgpr && samp_off == o.samp_off;
        }
    };

    std::array<Sirit::Id, 104> sgprs{};
    std::array<SgprOrigin, 104> sgpr_origin{};
    std::array<Sirit::Id, 256> vgprs{};
    Sirit::Id vcc{};
    Sirit::Id scc{};
    Sirit::Id exec{};

    /* Structured CFG state (activated only when shader contains SOPP branches) */
    bool cfg_mode = false;
    bool exec_modified = false;
    std::array<bool, 104> used_sgpr{};
    std::array<bool, 256> used_vgpr{};
    Sirit::Id t_ptr_fn_u32{};
    Sirit::Id t_ptr_fn_bool{};
    Sirit::Id pc_var{};
    Sirit::Id iter_var{};
    Sirit::Id vcc_var{};
    Sirit::Id scc_var{};
    Sirit::Id exec_var{};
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
    Sirit::Id get_vcc() { return cfg_mode ? mod.OpLoad(t_bool, vcc_var) : vcc; }
    void set_vcc(Sirit::Id b) { if (cfg_mode) mod.OpStore(vcc_var, b); else vcc = b; }
    Sirit::Id get_scc() { return cfg_mode ? mod.OpLoad(t_bool, scc_var) : scc; }
    void set_scc(Sirit::Id b) { if (cfg_mode) mod.OpStore(scc_var, b); else scc = b; }
    Sirit::Id get_exec() { return cfg_mode ? mod.OpLoad(t_bool, exec_var) : exec; }
    void set_exec(Sirit::Id b) { if (cfg_mode) mod.OpStore(exec_var, b); else exec = b; }

    uint32_t ssbo_stage_count = 0;
    uint32_t tex_count = 0;
    struct SsboKey {
        bool indirect = false;
        uint32_t sgpr = 0;
        uint32_t dw_off = 0;
        bool operator==(const SsboKey &o) const {
            return indirect == o.indirect && sgpr == o.sgpr && dw_off == o.dw_off;
        }
    };
    SsboKey ssbo_keys[GCN_MAX_SSBO_BINDINGS]{};
    TexPairKey tex_for_pair[GCN_MAX_TEX_BINDINGS]{};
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
        t_v4u  = mod.TypeVector(t_u32, 4);
        t_img2d = mod.TypeImage(t_f32, spv::Dim::Dim2D, 0, false, false, 1, spv::ImageFormat::Unknown);
        t_sampled_img2d = mod.TypeSampledImage(t_img2d);

        c_u0 = mod.Constant(t_u32, 0u);
        c_u1 = mod.Constant(t_u32, 1u);
        c_f0 = mod.Constant(t_f32, 0.0f);
        c_f1 = mod.Constant(t_f32, 1.0f);
        c_true = mod.ConstantTrue(t_bool);
        c_false = mod.ConstantFalse(t_bool);

        t_ptr_ssbo_u32 = mod.TypePointer(spv::StorageClass::StorageBuffer, t_u32);
        t_ptr_in_v4f   = mod.TypePointer(spv::StorageClass::Input, t_v4f);
        t_ptr_out_v4f  = mod.TypePointer(spv::StorageClass::Output, t_v4f);
        t_ptr_in_u32   = mod.TypePointer(spv::StorageClass::Input, t_u32);
        t_ptr_fn_u32   = mod.TypePointer(spv::StorageClass::Function, t_u32);
        t_ptr_fn_bool  = mod.TypePointer(spv::StorageClass::Function, t_bool);

        sgprs.fill(c_u0);
        vgprs.fill(c_u0);
        vcc = c_false;
        scc = c_false;
        exec = c_true;
    }

    Sirit::Id as_f32(Sirit::Id u) { return mod.OpBitcast(t_f32, u); }
    Sirit::Id as_u32(Sirit::Id f) { return mod.OpBitcast(t_u32, f); }

    void ensure_push_constants() {
        if (v_pc.value != 0u) return;
        Sirit::Id c_32 = mod.Constant(t_u32, 32u);
        Sirit::Id t_arr = mod.TypeArray(t_u32, c_32);
        Sirit::Id t_blk = mod.TypeStruct(t_arr);
        mod.Decorate(t_arr, spv::Decoration::ArrayStride, 4u);
        mod.Decorate(t_blk, spv::Decoration::Block);
        mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
        Sirit::Id t_ptr_blk = mod.TypePointer(spv::StorageClass::PushConstant, t_blk);
        t_ptr_pc_u32 = mod.TypePointer(spv::StorageClass::PushConstant, t_u32);
        v_pc = mod.AddGlobalVariable(t_ptr_blk, spv::StorageClass::PushConstant);
    }

    Sirit::Id get_or_add_ssbo(uint32_t sbase_sgpr, bool is_ptr) {
        const uint32_t base = (in->stage == GCN_STAGE_PS) ? GCN_PS_SSBO_BASE : GCN_VS_SSBO_BASE;
        SsboKey key{};
        if (sbase_sgpr < 104u && sgpr_origin[sbase_sgpr].from_indirect) {
            key.indirect = true;
            key.sgpr = sgpr_origin[sbase_sgpr].table_sgpr;
            key.dw_off = sgpr_origin[sbase_sgpr].dw_off;
        } else {
            key.indirect = false;
            key.sgpr = sbase_sgpr;
            key.dw_off = 0u;
        }
        for (uint32_t i = 0; i < ssbo_stage_count; ++i) {
            if (ssbo_keys[base + i] == key) {
                return ssbo_vars[base + i];
            }
        }
        if (ssbo_stage_count >= GCN_STAGE_MAX_SSBOS) {
            return ssbo_vars[base];
        }
        uint32_t binding = base + (ssbo_stage_count++);
        ssbo_keys[binding] = key;
        out->used_buffers_mask |= (1u << binding);
        out->buf_sgpr_base[binding] = key.sgpr;
        out->buf_is_ptr[binding] = is_ptr;
        out->buf_is_indirect[binding] = key.indirect;
        out->buf_indirect_dw_off[binding] = key.dw_off;

        if (t_ptr_ssbo_blk.value == 0u) {
            Sirit::Id t_rta = mod.TypeRuntimeArray(t_u32);
            Sirit::Id t_blk = mod.TypeStruct(t_rta);
            mod.Decorate(t_rta, spv::Decoration::ArrayStride, 4u);
            mod.Decorate(t_blk, spv::Decoration::Block);
            mod.MemberDecorate(t_blk, 0u, spv::Decoration::Offset, 0u);
            mod.MemberDecorate(t_blk, 0u, spv::Decoration::NonWritable);
            t_ptr_ssbo_blk = mod.TypePointer(spv::StorageClass::StorageBuffer, t_blk);
        }
        Sirit::Id var = mod.AddGlobalVariable(t_ptr_ssbo_blk, spv::StorageClass::StorageBuffer);
        mod.Decorate(var, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(var, spv::Decoration::Binding, binding);
        ssbo_vars[binding] = var;
        return var;
    }

    Sirit::Id get_or_add_tex(uint32_t tex_sgpr, uint32_t samp_sgpr) {
        TexPairKey key{};
        if (tex_sgpr < 104u && sgpr_origin[tex_sgpr].from_indirect) {
            key.tex_ind = true;
            key.tex_sgpr = sgpr_origin[tex_sgpr].table_sgpr;
            key.tex_off = sgpr_origin[tex_sgpr].dw_off;
        } else {
            key.tex_ind = false;
            key.tex_sgpr = tex_sgpr;
            key.tex_off = 0u;
        }
        if (samp_sgpr < 104u && sgpr_origin[samp_sgpr].from_indirect) {
            key.samp_ind = true;
            key.samp_sgpr = sgpr_origin[samp_sgpr].table_sgpr;
            key.samp_off = sgpr_origin[samp_sgpr].dw_off;
        } else {
            key.samp_ind = false;
            key.samp_sgpr = samp_sgpr;
            key.samp_off = 0u;
        }

        for (uint32_t s = 0; s < tex_count; ++s) {
            if (tex_for_pair[s] == key) {
                return tex_vars[s];
            }
        }
        if (tex_count >= GCN_MAX_TEX_BINDINGS) {
            return tex_vars[0];
        }
        uint32_t slot = tex_count++;
        tex_for_pair[slot] = key;
        out->used_textures_mask |= (1u << slot);
        out->tex_sgpr_base[slot] = key.tex_sgpr;
        out->samp_sgpr_base[slot] = key.samp_sgpr;
        out->tex_is_indirect[slot] = key.tex_ind;
        out->tex_indirect_dw_off[slot] = key.tex_off;
        out->samp_is_indirect[slot] = key.samp_ind;
        out->samp_indirect_dw_off[slot] = key.samp_off;

        Sirit::Id t_ptr = mod.TypePointer(spv::StorageClass::UniformConstant, t_sampled_img2d);
        Sirit::Id var = mod.AddGlobalVariable(t_ptr, spv::StorageClass::UniformConstant);
        mod.Decorate(var, spv::Decoration::DescriptorSet, 0u);
        mod.Decorate(var, spv::Decoration::Binding, GCN_MAX_SSBO_BINDINGS + slot);
        tex_vars[slot] = var;
        return var;
    }

    void ensure_param_in(uint32_t loc) {
        if (loc >= 16u) return;
        if (param_in[loc].value == 0u) {
            Sirit::Id var = mod.AddGlobalVariable(t_ptr_in_v4f, spv::StorageClass::Input);
            mod.Decorate(var, spv::Decoration::Location, loc);
            param_in[loc] = var;
            iface.push_back(var);
        }
        if (loc + 1u > out->num_params_in) out->num_params_in = loc + 1u;
    }

    void ensure_param_out(uint32_t loc) {
        if (loc >= 16u) return;
        if (param_out[loc].value == 0u) {
            Sirit::Id var = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
            mod.Decorate(var, spv::Decoration::Location, loc);
            param_out[loc] = var;
            iface.push_back(var);
        }
        if (loc + 1u > out->num_params_out) out->num_params_out = loc + 1u;
    }

    void ensure_mrt_out(uint32_t idx) {
        if (idx >= 8u) return;
        if (mrt_out[idx].value == 0u) {
            Sirit::Id var = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
            mod.Decorate(var, spv::Decoration::Location, idx);
            mrt_out[idx] = var;
            iface.push_back(var);
        }
    }

    void setup_stage_io() {
        if (in->stage == GCN_STAGE_VS) {
            v_pos = mod.AddGlobalVariable(t_ptr_out_v4f, spv::StorageClass::Output);
            mod.Decorate(v_pos, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
            iface.push_back(v_pos);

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
        }
    }

    void predeclare_used_io(const uint32_t *code, size_t dwords, bool allow_fetch_scan) {
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            if (ins.format == GCN_FMT_SOP1 && ins.opcode == 0x20u && !allow_fetch_scan) break;

            if (in->stage == GCN_STAGE_VS && ins.format == GCN_FMT_EXP && ins.exp_target >= 32u) {
                ensure_param_out(ins.exp_target - 32u);
            } else if (in->stage == GCN_STAGE_PS) {
                if (ins.format == GCN_FMT_VINTRP && ins.attr < 16u) {
                    ensure_param_in(ins.attr);
                } else if (ins.format == GCN_FMT_EXP && ins.exp_target < 8u) {
                    ensure_mrt_out(ins.exp_target);
                }
            } else if (in->stage == GCN_STAGE_VS && ins.format == GCN_FMT_SOP1 &&
                       ins.opcode == 0x21u && allow_fetch_scan && in->is_mapped_fn) {
                /* Check if fetch shader pointer is valid */
                if (ins.src0 + 1u < 16u) {
                    uint64_t faddr = static_cast<uint64_t>(in->user_data[ins.src0]) |
                                     (static_cast<uint64_t>(in->user_data[ins.src0 + 1u]) << 32);
                    if (faddr >= 0x10000ULL && in->is_mapped_fn(in->is_mapped_ctx, static_cast<uintptr_t>(faddr), 64u)) {
                        const uint32_t *fcode = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(faddr));
                        size_t fdw = gcn_measure_shader_dwords(fcode, 256u);
                        if (fdw > 0u) predeclare_used_io(fcode, fdw, false);
                    }
                }
            }
            pos += ins.dword_len;
        }
        /* Honor hint for VS/PS interface matching (e.g. RectList GS or linked stages) */
        for (uint32_t p = 0; p < in->max_params_hint && p < 16u; ++p) {
            if (in->stage == GCN_STAGE_VS) ensure_param_out(p);
            else if (in->stage == GCN_STAGE_PS) ensure_param_in(p);
        }
        if (in->stage == GCN_STAGE_PS && mrt_out[0].value == 0u) {
            ensure_mrt_out(0u);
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
        if (src == 106u) return mod.OpSelect(t_u32, get_vcc(), c_u1, c_u0);
        if (src == 124u) return c_u0; /* m0 */
        if (src == 126u) return mod.OpSelect(t_u32, get_exec(), c_u1, c_u0);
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
        else if (dst == 106u) set_vcc(mod.OpINotEqual(t_bool, val, c_u0));
        else if (dst == 126u) {
            set_exec(mod.OpINotEqual(t_bool, val, c_u0));
            exec_modified = true;
        }
    }

    void write_vdst(uint32_t dst, Sirit::Id val) {
        if (dst >= 256u) return;
        if (exec_modified) {
            val = mod.OpSelect(t_u32, get_exec(), val, get_vgpr(dst));
        }
        set_vgpr(dst, val);
    }

    Sirit::Id apply_clamp_f32(Sirit::Id v, bool clamp, uint32_t omod = 0u) {
        if (omod == 1u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 2.0f));
        else if (omod == 2u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 4.0f));
        else if (omod == 3u) v = mod.OpFMul(t_f32, v, mod.Constant(t_f32, 0.5f));
        if (clamp) v = mod.OpFClamp(t_f32, v, c_f0, c_f1);
        return v;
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
        case 0x01u: res = read_src_u32(src0, has_lit, lit); if (abs0 || neg0) { res = read_src_f32(src0, has_lit, lit, abs0, neg0); is_float = true; } break; /* v_mov_b32 */
        case 0x02u: res = mod.OpBitcast(t_u32, read_src_u32(src0, has_lit, lit)); break; /* v_readfirstlane_b32 */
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
        case 0x2Au: res = mod.OpFDiv(t_f32, c_f1, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break; /* v_rcp_f32 */
        case 0x2Eu: res = mod.OpInverseSqrt(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break; /* v_rsq_f32 */
        case 0x33u: res = mod.OpSqrt(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0)); is_float = true; break; /* v_sqrt_f32 */
        case 0x35u: res = mod.OpSin(t_f32, mod.OpFMul(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 6.2831853f))); is_float = true; break;
        case 0x36u: res = mod.OpCos(t_f32, mod.OpFMul(t_f32, read_src_f32(src0, has_lit, lit, abs0, neg0), mod.Constant(t_f32, 6.2831853f))); is_float = true; break;
        case 0x37u: res = mod.OpNot(t_u32, read_src_u32(src0, has_lit, lit)); break;
        case 0x38u: res = mod.OpBitReverse(t_u32, read_src_u32(src0, has_lit, lit)); break;
        default:
            out->unsupported_ops++;
            res = read_src_u32(src0, has_lit, lit);
            break;
        }
        if (is_float) res = as_u32(apply_clamp_f32(res, clamp, omod));
        write_vdst(dst, res);
    }

    void emit_vop2(uint32_t op, uint32_t dst, uint32_t src0, uint32_t src1,
                   bool has_lit, uint32_t lit,
                   uint32_t abs_m = 0u, uint32_t neg_m = 0u, bool clamp = false, uint32_t omod = 0u) {
        auto rf0 = [&]() { return read_src_f32(src0, has_lit, lit, (abs_m & 1u) != 0, (neg_m & 1u) != 0); };
        auto rf1 = [&]() { return read_src_f32(src1, false, 0u, (abs_m & 2u) != 0, (neg_m & 2u) != 0); };
        auto ru0 = [&]() { return read_src_u32(src0, has_lit, lit); };
        auto ru1 = [&]() { return read_src_u32(src1, false, 0u); };

        Sirit::Id res = c_u0;
        bool is_float = false;
        switch (op) {
        case 0x00u: res = mod.OpSelect(t_u32, get_vcc(), ru1(), ru0()); break; /* v_cndmask_b32: src1 if vcc else src0 */
        case 0x03u: res = mod.OpFAdd(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x04u: res = mod.OpFSub(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x05u: res = mod.OpFSub(t_f32, rf1(), rf0()); is_float = true; break;
        case 0x07u:
        case 0x08u: res = mod.OpFMul(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x09u:
        case 0x0Bu: res = mod.OpIMul(t_u32, ru0(), ru1()); break;
        case 0x0Fu: res = mod.OpFMin(t_f32, rf0(), rf1()); is_float = true; break;
        case 0x10u: res = mod.OpFMax(t_f32, rf0(), rf1()); is_float = true; break;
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
        case 0x1Fu: res = mod.OpFma(t_f32, rf0(), rf1(), as_f32(get_vgpr(dst < 256u ? dst : 0u))); is_float = true; break; /* v_mac_f32 */
        case 0x20u: res = mod.OpFma(t_f32, rf0(), as_f32(mod.Constant(t_u32, lit)), rf1()); is_float = true; break; /* v_madmk_f32 */
        case 0x21u: res = mod.OpFma(t_f32, rf0(), rf1(), as_f32(mod.Constant(t_u32, lit))); is_float = true; break; /* v_madak_f32 */
        case 0x25u: res = mod.OpIAdd(t_u32, ru0(), ru1()); break;
        case 0x26u: res = mod.OpISub(t_u32, ru0(), ru1()); break;
        case 0x27u: res = mod.OpISub(t_u32, ru1(), ru0()); break;
        case 0x2Fu: { /* v_cvt_pkrtz_f16_f32 */
            Sirit::Id v2 = mod.OpCompositeConstruct(t_v2f, rf0(), rf1());
            res = mod.OpPackHalf2x16(t_u32, v2);
            break;
        }
        default:
            out->unsupported_ops++;
            res = ru0();
            break;
        }
        if (is_float) res = as_u32(apply_clamp_f32(res, clamp, omod));
        write_vdst(dst, res);
    }

    Sirit::Id eval_vopc(uint32_t op, uint32_t src0, uint32_t src1, bool has_lit, uint32_t lit,
                        uint32_t abs_m = 0u, uint32_t neg_m = 0u) {
        uint32_t kind = op & 0xF8u;
        uint32_t cc = op & 0x7u;
        if (kind == 0x00u || kind == 0x20u || kind == 0x40u || kind == 0x60u) {
            Sirit::Id a = read_src_f32(src0, has_lit, lit, (abs_m & 1u) != 0, (neg_m & 1u) != 0);
            Sirit::Id b = read_src_f32(src1, false, 0u, (abs_m & 2u) != 0, (neg_m & 2u) != 0);
            switch (cc) {
            case 0u: return c_false;
            case 1u: return mod.OpFOrdLessThan(t_bool, a, b);
            case 2u: return mod.OpFOrdEqual(t_bool, a, b);
            case 3u: return mod.OpFOrdLessThanEqual(t_bool, a, b);
            case 4u: return mod.OpFOrdGreaterThan(t_bool, a, b);
            case 5u: return mod.OpFOrdNotEqual(t_bool, a, b);
            case 6u: return mod.OpFOrdGreaterThanEqual(t_bool, a, b);
            case 7u: return c_true;
            }
        }
        Sirit::Id a = read_src_u32(src0, has_lit, lit);
        Sirit::Id b = read_src_u32(src1, false, 0u);
        bool is_unsigned = (kind == 0xC0u || kind == 0xE0u);
        switch (cc) {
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
        return op == 2u || (op >= 4u && op <= 9u);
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
            case GCN_FMT_SOP1:
                if (ins.dst < 104u) { ms(ins.dst); if (ins.opcode == 0x04u) ms(ins.dst + 1u); }
                else if (ins.dst == 126u) exec_modified = true;
                if (ins.opcode >= 0x24u && ins.opcode <= 0x2Bu) exec_modified = true;
                msrc(ins.src0);
                if (ins.opcode == 0x04u && ins.src0 < 103u) ms(ins.src0 + 1u);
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
            case GCN_FMT_SOPK:
                ms(ins.dst);
                break;
            case GCN_FMT_SOP2:
                ms(ins.dst);
                if (ins.dst == 126u) exec_modified = true;
                msrc(ins.src0);
                msrc(ins.src1);
                break;
            case GCN_FMT_SOPC:
                msrc(ins.src0);
                msrc(ins.src1);
                break;
            case GCN_FMT_SMRD: {
                uint32_t cnt = 1u;
                if (ins.opcode <= 0x04u) cnt = 1u << ins.opcode;
                else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) cnt = 1u << (ins.opcode - 8u);
                for (uint32_t k = 0; k < cnt; ++k) ms(ins.dst + k);
                if (!ins.smrd_imm) msrc(ins.smrd_offset);
                ms(ins.smrd_sbase);
                break;
            }
            case GCN_FMT_VOP1:
                mv(ins.dst); msrc(ins.src0); break;
            case GCN_FMT_VOP2:
                mv(ins.dst); msrc(ins.src0); mv(ins.src1); break;
            case GCN_FMT_VOPC:
                msrc(ins.src0); mv(ins.src1); break;
            case GCN_FMT_VOP3:
                if (ins.opcode < 0x100u) ms(ins.dst);
                else mv(ins.dst);
                msrc(ins.src0); msrc(ins.src1); msrc(ins.src2);
                break;
            case GCN_FMT_VINTRP:
                mv(ins.dst); break;
            case GCN_FMT_MUBUF:
            case GCN_FMT_MTBUF:
                for (uint32_t k = 0; k < 4u; ++k) mv(ins.vdata + k);
                mv(ins.vaddr); mv((ins.vaddr + 1u) & 0xFFu);
                break;
            case GCN_FMT_MIMG:
                for (uint32_t k = 0; k < 4u; ++k) mv(ins.vdata + k);
                for (uint32_t k = 0; k < 4u; ++k) mv((ins.vaddr + k) & 0xFFu);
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
                if (ins.dst < 104u) sgpr_origin[ins.dst] = {};
            } else if (ins.opcode == 0x04u) { /* s_mov_b64 */
                write_sdst(ins.dst, read_src_u32(ins.src0, ins.has_literal, ins.literal));
                if (ins.dst < 104u) sgpr_origin[ins.dst] = {};
                if (ins.dst + 1u < 104u && ins.src0 < 103u) {
                    set_sgpr(ins.dst + 1u, get_sgpr(ins.src0 + 1u));
                    sgpr_origin[ins.dst + 1u] = {};
                }
            } else if (ins.opcode == 0x07u) { /* s_not_b32 */
                Sirit::Id r = mod.OpNot(t_u32, read_src_u32(ins.src0, ins.has_literal, ins.literal));
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                if (ins.dst < 104u) sgpr_origin[ins.dst] = {};
            } else if (ins.opcode == 0x1Cu) { /* s_wqm_b64 */
                Sirit::Id r = read_src_u32(ins.src0, ins.has_literal, ins.literal);
                write_sdst(ins.dst, r);
                set_scc(mod.OpINotEqual(t_bool, r, c_u0));
                if (ins.dst < 104u) sgpr_origin[ins.dst] = {};
            } else if (ins.opcode >= 0x24u && ins.opcode <= 0x2Bu) { /* s_*_saveexec_b64 */
                Sirit::Id old_e = get_exec();
                Sirit::Id src_b = mod.OpINotEqual(t_bool, read_src_u32(ins.src0, ins.has_literal, ins.literal), c_u0);
                write_sdst(ins.dst, mod.OpSelect(t_u32, old_e, c_u1, c_u0));
                if (ins.dst < 104u) sgpr_origin[ins.dst] = {};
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
            break;

        case GCN_FMT_SOPK: {
            int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
            Sirit::Id c_simm = mod.Constant(t_u32, static_cast<uint32_t>(simm));
            Sirit::Id cur = read_src_u32(ins.dst, false, 0u);
            if (ins.opcode == 0x00u) write_sdst(ins.dst, c_simm); /* s_movk_i32 */
            else if (ins.opcode == 0x02u) set_scc(mod.OpIEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x03u) set_scc(mod.OpINotEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x04u) set_scc(mod.OpSGreaterThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x05u) set_scc(mod.OpSGreaterThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x06u) set_scc(mod.OpSLessThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x07u) set_scc(mod.OpSLessThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x08u) set_scc(mod.OpIEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x09u) set_scc(mod.OpINotEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x0Au) set_scc(mod.OpUGreaterThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x0Bu) set_scc(mod.OpUGreaterThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x0Cu) set_scc(mod.OpULessThan(t_bool, cur, c_simm));
            else if (ins.opcode == 0x0Du) set_scc(mod.OpULessThanEqual(t_bool, cur, c_simm));
            else if (ins.opcode == 0x0Fu) write_sdst(ins.dst, mod.OpIAdd(t_u32, cur, c_simm));
            else if (ins.opcode == 0x10u) write_sdst(ins.dst, mod.OpIMul(t_u32, cur, c_simm));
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
                set_scc(cond);
            };
            switch (ins.opcode) {
            case 0x00u: { Sirit::Id r = mod.OpIAdd(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x01u: { Sirit::Id r = mod.OpISub(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x02u: { Sirit::Id r = mod.OpIAdd(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x03u: { Sirit::Id r = mod.OpISub(t_u32, a, b); write_sdst(ins.dst, r); set_scc(mod.OpINotEqual(t_bool, r, c_u0)); break; }
            case 0x0Au: write_sdst(ins.dst, mod.OpSelect(t_u32, get_scc(), a, b)); break;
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
            case 0x24u: write_sdst(ins.dst, mod.OpIMul(t_u32, a, b)); break;
            default: break;
            }
            break;
        }

        case GCN_FMT_SMRD: {
            uint32_t count = 1u;
            bool is_buf = false;
            if (ins.opcode <= 0x04u) { count = 1u << ins.opcode; is_buf = false; }
            else if (ins.opcode >= 0x08u && ins.opcode <= 0x0Cu) { count = 1u << (ins.opcode - 8u); is_buf = true; }
            else break;
            uint32_t src_sbase = ins.smrd_sbase;
            Sirit::Id ssbo = get_or_add_ssbo(src_sbase, !is_buf);
            Sirit::Id base_dw = ins.smrd_imm ? mod.Constant(t_u32, ins.smrd_offset)
                                             : read_src_u32(ins.smrd_offset, false, 0u);
            for (uint32_t k = 0; k < count && ins.dst + k < 104u; ++k) {
                Sirit::Id idx = (k == 0u) ? base_dw : mod.OpIAdd(t_u32, base_dw, mod.Constant(t_u32, k));
                write_sdst(ins.dst + k, load_ssbo_dw(ssbo, idx));
                if (!is_buf && ins.smrd_imm && src_sbase < 104u) {
                    sgpr_origin[ins.dst + k] = { true, src_sbase, ins.smrd_offset + k };
                } else {
                    sgpr_origin[ins.dst + k] = {};
                }
            }
            break;
        }

        case GCN_FMT_VOP1:
            emit_vop1(ins.opcode, ins.dst, ins.src0, ins.has_literal, ins.literal);
            break;

        case GCN_FMT_VOP2:
            emit_vop2(ins.opcode, ins.dst, ins.src0, 256u + ins.src1, ins.has_literal, ins.literal);
            break;

        case GCN_FMT_VOPC:
            set_vcc(eval_vopc(ins.opcode, ins.src0, 256u + ins.src1, ins.has_literal, ins.literal));
            break;

        case GCN_FMT_VOP3: {
            uint32_t op = ins.opcode;
            if (op < 0x100u) {
                Sirit::Id cmp = eval_vopc(op, ins.src0, ins.src1, false, 0u, ins.vop3_abs, ins.vop3_neg);
                if (ins.dst == 106u) set_vcc(cmp);
                else write_sdst(ins.dst, mod.OpSelect(t_u32, cmp, c_u1, c_u0));
            } else if (op < 0x140u) {
                emit_vop2(op - 0x100u, ins.dst, ins.src0, ins.src1, false, 0u,
                          ins.vop3_abs, ins.vop3_neg, ins.vop3_clamp, ins.vop3_omod);
            } else if (op >= 0x180u) {
                emit_vop1(op - 0x180u, ins.dst, ins.src0, false, 0u,
                          (ins.vop3_abs & 1u) != 0, (ins.vop3_neg & 1u) != 0,
                          ins.vop3_clamp, ins.vop3_omod);
            } else {
                auto rf = [&](uint32_t s, uint32_t i) {
                    return read_src_f32(s, false, 0u, ((ins.vop3_abs >> i) & 1u) != 0,
                                        ((ins.vop3_neg >> i) & 1u) != 0);
                };
                auto ru = [&](uint32_t s) { return read_src_u32(s, false, 0u); };
                Sirit::Id res = c_u0;
                bool is_float = false;
                switch (op) {
                case 0x140u:
                case 0x141u:
                case 0x14Bu: res = mod.OpFma(t_f32, rf(ins.src0, 0), rf(ins.src1, 1), rf(ins.src2, 2)); is_float = true; break;
                case 0x148u: res = mod.OpBitFieldUExtract(t_u32, ru(ins.src0), ru(ins.src1), ru(ins.src2)); break;
                case 0x149u: res = mod.OpBitFieldSExtract(t_u32, ru(ins.src0), ru(ins.src1), ru(ins.src2)); break;
                case 0x14Au: {
                    Sirit::Id a = ru(ins.src0), b = ru(ins.src1), c = ru(ins.src2);
                    res = mod.OpBitwiseOr(t_u32, mod.OpBitwiseAnd(t_u32, a, b),
                                          mod.OpBitwiseAnd(t_u32, mod.OpNot(t_u32, a), c));
                    break;
                }
                case 0x151u: res = mod.OpFMin(t_f32, mod.OpFMin(t_f32, rf(ins.src0, 0), rf(ins.src1, 1)), rf(ins.src2, 2)); is_float = true; break;
                case 0x154u: res = mod.OpFMax(t_f32, mod.OpFMax(t_f32, rf(ins.src0, 0), rf(ins.src1, 1)), rf(ins.src2, 2)); is_float = true; break;
                case 0x157u: {
                    Sirit::Id a = rf(ins.src0, 0), b = rf(ins.src1, 1), c = rf(ins.src2, 2);
                    res = mod.OpFMax(t_f32, mod.OpFMin(t_f32, mod.OpFMax(t_f32, a, b), c), mod.OpFMin(t_f32, a, b));
                    is_float = true;
                    break;
                }
                case 0x169u:
                case 0x16Bu: res = mod.OpIMul(t_u32, ru(ins.src0), ru(ins.src1)); break;
                default:
                    out->unsupported_ops++;
                    res = ru(ins.src0);
                    break;
                }
                if (is_float) res = as_u32(apply_clamp_f32(res, ins.vop3_clamp, ins.vop3_omod));
                write_vdst(ins.dst, res);
            }
            break;
        }

        case GCN_FMT_VINTRP:
            if (in->stage == GCN_STAGE_PS && ins.attr < 16u) {
                if (ins.opcode == 0u) {
                    interp_p1_attr[ins.dst] = ins.attr;
                    interp_p1_chan[ins.dst] = ins.attr_chan;
                    interp_p1_valid[ins.dst] = true;
                } else {
                    ensure_param_in(ins.attr);
                    Sirit::Id vec = mod.OpLoad(t_v4f, param_in[ins.attr]);
                    Sirit::Id comp = mod.OpCompositeExtract(t_f32, vec, ins.attr_chan);
                    write_vdst(ins.dst, as_u32(comp));
                }
            }
            break;

        case GCN_FMT_MUBUF:
        case GCN_FMT_MTBUF: {
            Sirit::Id ssbo = get_or_add_ssbo(ins.srsrc, false);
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
            if (soff >= 129u && soff <= 192u) {
                byte_off = mod.OpIAdd(t_u32, byte_off, mod.Constant(t_u32, soff - 128u));
            }

            bool aligned4 = ((stride_bytes & 3u) == 0u) && ((ins.mem_offset & 3u) == 0u) &&
                            !ins.offen && !(soff >= 129u && soff <= 192u && ((soff - 128u) & 3u) != 0u);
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
                case 1u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackSnorm2x16(t_v2f, w), lane));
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
                case 1u: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackSnorm4x8(t_v4f, w), lane));
                case 2u: return as_u32(mod.OpConvertUToF(t_f32, mod.OpBitFieldUExtract(t_u32, w, c_sh, c_8)));
                case 3u: return as_u32(mod.OpConvertSToF(t_f32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_8)));
                case 4u: return mod.OpBitFieldUExtract(t_u32, w, c_sh, c_8);
                case 5u: return mod.OpBitcast(t_u32, mod.OpBitFieldSExtract(t_i32, mod.OpBitcast(t_i32, w), c_sh, c_8));
                default: return as_u32(mod.OpCompositeExtract(t_f32, mod.OpUnpackUnorm4x8(t_v4f, w), lane));
                }
            };

            switch (dfmt) {
            case 1u: raw[0] = unpack_8(load_u32_byte(0u), 0u); break;
            case 2u: raw[0] = unpack_16(load_u32_byte(0u), 0u); break;
            case 3u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_8(w0, 0u); raw[1] = unpack_8(w0, 1u); break; }
            case 4u: raw[0] = load_u32_byte(0u); break;
            case 5u: { Sirit::Id w0 = load_u32_byte(0u); raw[0] = unpack_16(w0, 0u); raw[1] = unpack_16(w0, 1u); break; }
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
            Sirit::Id tex = get_or_add_tex(ins.srsrc, ins.ssamp);
            Sirit::Id sampled = mod.OpLoad(t_sampled_img2d, tex);
            Sirit::Id u = as_f32(get_vgpr(ins.vaddr));
            Sirit::Id v = as_f32(get_vgpr((ins.vaddr + 1u) & 0xFFu));
            Sirit::Id uv = mod.OpCompositeConstruct(t_v2f, u, v);
            Sirit::Id sample;
            if (ins.opcode == 0x25u) { /* image_sample_l */
                Sirit::Id lod = as_f32(get_vgpr((ins.vaddr + 2u) & 0xFFu));
                sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Lod, lod);
            } else if (ins.opcode == 0x27u) { /* image_sample_lz */
                sample = mod.OpImageSampleExplicitLod(t_v4f, sampled, uv, spv::ImageOperandsMask::Lod, c_f0);
            } else { /* image_sample (0x20) & variants */
                sample = mod.OpImageSampleImplicitLod(t_v4f, sampled, uv);
            }
            uint32_t out_reg = ins.vdata;
            for (uint32_t c = 0; c < 4u; ++c) {
                if ((ins.dmask & (1u << c)) != 0u && out_reg < 256u) {
                    write_vdst(out_reg++, as_u32(mod.OpCompositeExtract(t_f32, sample, c)));
                }
            }
            break;
        }

        case GCN_FMT_EXP: {
            uint32_t s0 = ins.raw1 & 0xFFu;
            uint32_t s1 = (ins.raw1 >> 8) & 0xFFu;
            uint32_t s2 = (ins.raw1 >> 16) & 0xFFu;
            uint32_t s3 = (ins.raw1 >> 24) & 0xFFu;
            Sirit::Id vec;
            if (ins.exp_compr) {
                Sirit::Id lo = mod.OpUnpackHalf2x16(t_v2f, get_vgpr(s0));
                Sirit::Id hi = mod.OpUnpackHalf2x16(t_v2f, get_vgpr(s1));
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
                    mod.OpStore(v_pos, vec);
                } else if (ins.exp_target >= 32u && ins.exp_target < 48u) {
                    uint32_t loc = ins.exp_target - 32u;
                    ensure_param_out(loc);
                    mod.OpStore(param_out[loc], vec);
                }
            } else if (in->stage == GCN_STAGE_PS && ins.exp_target < 8u) {
                ensure_mrt_out(ins.exp_target);
                mod.OpStore(mrt_out[ins.exp_target], vec);
            }
            break;
        }

        default:
            out->unsupported_ops++;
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

    void translate_cfg(const uint32_t *code, size_t dwords) {
        cfg_dwords = static_cast<uint32_t>(dwords);
        std::vector<uint32_t> block_pcs;
        block_pcs.push_back(0u);
        size_t pos = 0;
        while (pos < dwords) {
            GcnInstruction ins{};
            if (!gcn_decode_instruction(code + pos, dwords - pos, &ins)) break;
            size_t next_pos = pos + ins.dword_len;
            if (ins.format == GCN_FMT_SOPP && (is_sopp_branch(ins.opcode) || ins.is_endpgm)) {
                if (is_sopp_branch(ins.opcode)) {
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

        std::vector<Sirit::Literal> switch_lits;
        std::vector<Sirit::Id> switch_lbls;
        switch_lits.reserve(block_pcs.size());
        switch_lbls.reserve(block_pcs.size());
        for (uint32_t bpc : block_pcs) {
            switch_lits.push_back(bpc);
            switch_lbls.push_back(mod.OpLabel());
        }

        Sirit::Id loop_header = mod.OpLabel();
        Sirit::Id loop_cond = mod.OpLabel();
        Sirit::Id loop_body = mod.OpLabel();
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
        Sirit::Id pc_ok = mod.OpINotEqual(t_bool, cur_pc, mod.Constant(t_u32, 0xFFFFFFFFu));
        Sirit::Id it_ok = mod.OpULessThan(t_bool, cur_it, mod.Constant(t_u32, 256u));
        mod.OpBranchConditional(mod.OpLogicalAnd(t_bool, pc_ok, it_ok), loop_body, loop_merge);

        mod.AddLabel(loop_body);
        mod.OpStore(iter_var, mod.OpIAdd(t_u32, cur_it, c_u1));
        mod.OpSelectionMerge(sw_merge, spv::SelectionControlMask::MaskNone);
        mod.OpSwitch(cur_pc, sw_default, switch_lits, switch_lbls);

        for (size_t bi = 0; bi < block_pcs.size(); ++bi) {
            uint32_t bstart = block_pcs[bi];
            uint32_t bend = (bi + 1u < block_pcs.size()) ? block_pcs[bi + 1u] : static_cast<uint32_t>(dwords);
            cfg_fallthrough_pc = (bi + 1u < block_pcs.size()) ? bend : 0xFFFFFFFFu;
            cfg_block_terminated = false;

            mod.AddLabel(switch_lbls[bi]);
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
        mod.OpStore(pc_var, mod.Constant(t_u32, 0xFFFFFFFFu));
        mod.OpBranch(sw_merge);

        mod.AddLabel(sw_merge);
        mod.OpBranch(loop_cont);

        mod.AddLabel(loop_cont);
        mod.OpBranch(loop_header);

        mod.AddLabel(loop_merge);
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
    if (input->stage != GCN_STAGE_VS && input->stage != GCN_STAGE_PS) {
        set_err(output->error, sizeof(output->error), "only VS/PS supported by graphics recompiler");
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
            for (uint32_t p = 1u; p < input->max_params_hint && p < 16u; ++p) {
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
            ctx.mod.OpStore(ctx.v_pos, ctx.mod.OpCompositeConstruct(ctx.t_v4f, px, py, ctx.c_f0, ctx.c_f1));
            ctx.mod.OpStore(ctx.param_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4f, u, v, ctx.c_f0, ctx.c_f1));
            for (uint32_t p = 1u; p < input->max_params_hint && p < 16u; ++p) {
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
            ctx.ensure_mrt_out(0u);
            const Sirit::Id t_fn = ctx.mod.TypeFunction(ctx.t_void);
            const Sirit::Id fn_main = ctx.mod.OpFunction(ctx.t_void, spv::FunctionControlMask::MaskNone, t_fn);
            ctx.mod.AddLabel();
            Sirit::Id uv = ctx.mod.OpLoad(ctx.t_v4f, ctx.param_in[0]);
            Sirit::Id r = ctx.mod.OpFClamp(ctx.t_f32, ctx.mod.OpCompositeExtract(ctx.t_f32, uv, 0u), ctx.c_f0, ctx.c_f1);
            Sirit::Id g = ctx.mod.OpFClamp(ctx.t_f32, ctx.mod.OpCompositeExtract(ctx.t_f32, uv, 1u), ctx.c_f0, ctx.c_f1);
            ctx.mod.OpStore(ctx.mrt_out[0], ctx.mod.OpCompositeConstruct(ctx.t_v4f, r, g, ctx.mod.Constant(ctx.t_f32, 0.35f), ctx.c_f1));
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

    ctx.predeclare_used_io(input->code, input->dword_count, true);
    ctx.ensure_push_constants();
    ctx.cfg_mode = ctx.has_branches(input->code, input->dword_count);
    if (ctx.cfg_mode) {
        ctx.used_sgpr.fill(false);
        ctx.used_vgpr.fill(false);
        for (uint32_t i = 0; i < 16u; ++i) ctx.used_sgpr[i] = true;
        for (uint32_t i = 0; i < 4u; ++i) ctx.used_vgpr[i] = true;
        ctx.mark_used_regs(input->code, input->dword_count, true);
    }

    const Sirit::Id t_fn = ctx.mod.TypeFunction(ctx.t_void);
    const Sirit::Id fn_main = ctx.mod.OpFunction(ctx.t_void, spv::FunctionControlMask::MaskNone, t_fn);
    ctx.mod.AddLabel();

    if (ctx.cfg_mode) {
        /* All Function-storage OpVariable instructions MUST precede non-variable instructions. */
        ctx.pc_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        ctx.iter_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_u32, spv::StorageClass::Function);
        ctx.vcc_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
        ctx.scc_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
        ctx.exec_var = ctx.mod.AddLocalVariable(ctx.t_ptr_fn_bool, spv::StorageClass::Function);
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
        ctx.mod.OpStore(ctx.pc_var, ctx.c_u0);
        ctx.mod.OpStore(ctx.iter_var, ctx.c_u0);
        ctx.mod.OpStore(ctx.vcc_var, ctx.c_false);
        ctx.mod.OpStore(ctx.scc_var, ctx.c_false);
        ctx.mod.OpStore(ctx.exec_var, ctx.c_true);
        for (uint32_t r = 16u; r < 104u; ++r) {
            if (ctx.used_sgpr[r]) ctx.mod.OpStore(ctx.sgpr_vars[r], ctx.c_u0);
        }
        for (uint32_t r = 0; r < 256u; ++r) {
            if (ctx.used_vgpr[r]) ctx.mod.OpStore(ctx.vgpr_vars[r], ctx.c_u0);
        }
    }

    /* Load SGPRs s0..s15 dynamically from push constants (ud[0..15] for VS, ud[16..31] for PS). */
    const uint32_t pc_base = (input->stage == GCN_STAGE_PS) ? 16u : 0u;
    for (uint32_t i = 0; i < 16u; ++i) {
        Sirit::Id pc_ptr = ctx.mod.OpAccessChain(ctx.t_ptr_pc_u32, ctx.v_pc, ctx.c_u0,
                                                 ctx.mod.Constant(ctx.t_u32, pc_base + i));
        ctx.set_sgpr(i, ctx.mod.OpLoad(ctx.t_u32, pc_ptr));
    }

    /* Initialize stage input VGPRs */
    if (input->stage == GCN_STAGE_VS) {
        ctx.set_vgpr(0, ctx.mod.OpLoad(ctx.t_u32, ctx.v_vid));
        ctx.set_vgpr(3, ctx.mod.OpLoad(ctx.t_u32, ctx.v_iid));
    } else {
        Sirit::Id fc = ctx.mod.OpLoad(ctx.t_v4f, ctx.v_fragpos);
        ctx.set_vgpr(2, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 0u)));
        ctx.set_vgpr(3, ctx.as_u32(ctx.mod.OpCompositeExtract(ctx.t_f32, fc, 1u)));
    }

    if (ctx.cfg_mode) {
        ctx.translate_cfg(input->code, input->dword_count);
    } else {
        ctx.translate_stream(input->code, input->dword_count, true);
    }

    ctx.mod.OpReturn();
    ctx.mod.OpFunctionEnd();

    if (input->stage == GCN_STAGE_VS) {
        ctx.mod.AddEntryPoint(spv::ExecutionModel::Vertex, fn_main, "main", ctx.iface);
    } else {
        ctx.mod.AddEntryPoint(spv::ExecutionModel::Fragment, fn_main, "main", ctx.iface);
        ctx.mod.AddExecutionMode(fn_main, spv::ExecutionMode::OriginUpperLeft);
    }

    if (!copy_spv_out(ctx.mod.Assemble(), &output->spv_words, &output->spv_word_count)) {
        set_err(output->error, sizeof(output->error), "Sirit assemble failed");
        return false;
    }

    PROF_ADD_SHADER_COMPILE(PROF_TIME_NOW() - t0);
    return true;
}