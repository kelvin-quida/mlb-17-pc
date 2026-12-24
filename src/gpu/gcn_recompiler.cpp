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

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

uint64_t gcn_hash_compute_shader(const GcnRecompileInput *input) {
    if (!input || !input->code) return 0;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < input->dword_count; ++i) {
        uint32_t w = input->code[i];
        for (int b = 0; b < 4; ++b) {
            h ^= (w >> (b * 8)) & 0xFFu;
            h *= 1099511628211ULL;
        }
    }
    const uint32_t shape[3] = {
        input->local_size_x ? input->local_size_x : 64u,
        input->local_size_y ? input->local_size_y : 1u,
        input->local_size_z ? input->local_size_z : 1u
    };
    for (uint32_t s : shape) {
        h ^= s;
        h *= 1099511628211ULL;
    }
    return h;
}

static void set_err(GcnRecompileOutput *out, const char *msg) {
    std::snprintf(out->error, sizeof(out->error), "%s", msg);
}

static Sirit::Id resolve_src_u32(Sirit::Module &mod,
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
        set_err(output, "invalid input buffer");
        return false;
    }

    uint64_t t0 = PROF_TIME_NOW();
    (void)t0;

    uint32_t lx = input->local_size_x ? input->local_size_x : 64u;
    uint32_t ly = input->local_size_y ? input->local_size_y : 1u;
    uint32_t lz = input->local_size_z ? input->local_size_z : 1u;
    output->shader_hash = gcn_hash_compute_shader(input);

    Sirit::Module mod(0x00010300u); /* SPIR-V 1.3 (Vulkan 1.3 compatible) */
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
            set_err(output, "failed to decode GCN instruction");
            return false;
        }
        output->instruction_count++;

        if (ins.format == GCN_FMT_SOPP) {
            if (ins.is_endpgm) {
                saw_endpgm = true;
                break;
            }
            /* s_nop (0x00), s_waitcnt (0x0C): valid no-ops in structured SPIR-V */
        } else if (ins.format == GCN_FMT_SOPK && ins.opcode == 0u && ins.dst < 16u) {
            /* s_movk_i32 */
            int32_t simm = static_cast<int16_t>(ins.src0 & 0xFFFFu);
            sgprs[ins.dst] = mod.Constant(t_u32, static_cast<uint32_t>(simm));
        } else if (ins.format == GCN_FMT_SOP2 && ins.dst < 16u) {
            Sirit::Id a = resolve_src_u32(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            Sirit::Id b = resolve_src_u32(mod, t_u32, sgprs, vgprs, ins.src1, ins.has_literal, ins.literal);
            switch (ins.opcode) {
            case 0x00u: sgprs[ins.dst] = mod.OpIAdd(t_u32, a, b); break;       /* s_add_u32 */
            case 0x01u: sgprs[ins.dst] = mod.OpISub(t_u32, a, b); break;       /* s_sub_u32 */
            case 0x0Eu: sgprs[ins.dst] = mod.OpBitwiseAnd(t_u32, a, b); break; /* s_and_b32 */
            case 0x10u: sgprs[ins.dst] = mod.OpBitwiseOr(t_u32, a, b); break;  /* s_or_b32 */
            case 0x12u: sgprs[ins.dst] = mod.OpBitwiseXor(t_u32, a, b); break; /* s_xor_b32 */
            default:
                set_err(output, "unsupported SOP2 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_VOP1 && ins.dst < 16u) {
            if (ins.opcode == 0x01u) { /* v_mov_b32 */
                vgprs[ins.dst] = resolve_src_u32(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            } else {
                set_err(output, "unsupported VOP1 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_VOP2 && ins.dst < 16u) {
            Sirit::Id a = resolve_src_u32(mod, t_u32, sgprs, vgprs, ins.src0, ins.has_literal, ins.literal);
            uint32_t vsrc1 = 256u + (ins.src1 & 0xFu);
            Sirit::Id b = resolve_src_u32(mod, t_u32, sgprs, vgprs, vsrc1, false, 0u);
            switch (ins.opcode) {
            case 0x09u: vgprs[ins.dst] = mod.OpIMul(t_u32, a, b); break;              /* v_mul_i32_i24 */
            case 0x16u: vgprs[ins.dst] = mod.OpShiftRightLogical(t_u32, b, a); break; /* v_lshrrev_b32 */
            case 0x1Au: vgprs[ins.dst] = mod.OpShiftLeftLogical(t_u32, b, a); break;  /* v_lshlrev_b32 */
            case 0x1Bu: vgprs[ins.dst] = mod.OpBitwiseAnd(t_u32, a, b); break;        /* v_and_b32 */
            case 0x1Cu: vgprs[ins.dst] = mod.OpBitwiseOr(t_u32, a, b); break;         /* v_or_b32 */
            case 0x1Du: vgprs[ins.dst] = mod.OpBitwiseXor(t_u32, a, b); break;        /* v_xor_b32 */
            case 0x25u: vgprs[ins.dst] = mod.OpIAdd(t_u32, a, b); break;              /* v_add_i32 */
            case 0x26u: vgprs[ins.dst] = mod.OpISub(t_u32, a, b); break;              /* v_sub_i32 */
            default:
                set_err(output, "unsupported VOP2 opcode");
                return false;
            }
        } else if (ins.format == GCN_FMT_MUBUF) {
            /* GFX7 MUBUF word1: [7:0] vaddr, [15:8] vdata, [20:16] srsrc */
            uint32_t vaddr_reg = ins.raw1 & 0xFFu;
            uint32_t vdata_reg = (ins.raw1 >> 8) & 0xFFu;
            if (vaddr_reg >= 16u || vdata_reg >= 16u) {
                set_err(output, "MUBUF VGPR out of testbed range");
                return false;
            }
            const Sirit::Id ptr = mod.OpAccessChain(t_ptr_elem, v_buf, c_0, vgprs[vaddr_reg]);
            if (ins.opcode == 0x14u) { /* buffer_load_dword */
                vgprs[vdata_reg] = mod.OpLoad(t_u32, ptr);
            } else if (ins.opcode == 0x1Cu) { /* buffer_store_dword */
                mod.OpStore(ptr, vgprs[vdata_reg]);
            } else {
                set_err(output, "unsupported MUBUF opcode");
                return false;
            }
        } else {
            set_err(output, "unsupported GCN instruction format");
            return false;
        }

        pos += ins.dword_len;
    }

    if (!saw_endpgm) {
        set_err(output, "missing s_endpgm terminator");
        return false;
    }

    mod.OpReturn();
    mod.OpFunctionEnd();

    mod.AddEntryPoint(spv::ExecutionModel::GLCompute, fn_main, "main", v_gid, v_buf);
    mod.AddExecutionMode(fn_main, spv::ExecutionMode::LocalSize, lx, ly, lz);

    std::vector<uint32_t> spv = mod.Assemble();
    if (spv.empty()) {
        set_err(output, "Sirit assemble produced empty SPIR-V");
        return false;
    }

    auto *heap = static_cast<uint32_t *>(std::malloc(spv.size() * sizeof(uint32_t)));
    if (!heap) {
        set_err(output, "out of memory allocating SPIR-V output");
        return false;
    }
    std::memcpy(heap, spv.data(), spv.size() * sizeof(uint32_t));
    output->spv_words = heap;
    output->spv_word_count = spv.size();

    PROF_ADD_SHADER_COMPILE(PROF_TIME_NOW() - t0);
    return true;
}

void gcn_recompile_output_destroy(GcnRecompileOutput *output) {
    if (!output) return;
    std::free(output->spv_words);
    std::memset(output, 0, sizeof(*output));
}
