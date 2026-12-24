#ifndef MLB17_CPU_PATCH_H
#define MLB17_CPU_PATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CpuFeatures {
    char vendor[16];
    bool sse4_1;
    bool sse4_2;
    bool sse4a;
    bool avx;
    bool avx2;
    bool bmi1;
    bool bmi2;
    bool f16c;
    bool movbe;
    bool popcnt;
    bool lzcnt;
} CpuFeatures;

typedef struct CpuScanReport {
    uint64_t decoded_instructions;
    uint64_t invalid_bytes;
    uint64_t extrq_imm;
    uint64_t extrq_reg;
    uint64_t insertq_imm;
    uint64_t insertq_reg;
    uint64_t bextr;
    uint64_t movbe;
} CpuScanReport;

typedef enum CpuPatchKind {
    CPU_PATCH_EXTRQ_IMM   = 1,
    CPU_PATCH_EXTRQ_REG   = 2,
    CPU_PATCH_INSERTQ_IMM = 3,
    CPU_PATCH_INSERTQ_REG = 4
} CpuPatchKind;

typedef struct CpuPatchSite {
    uint64_t offset;
    uint8_t length;
    CpuPatchKind kind;
    uint8_t dst_xmm;
    uint8_t src_xmm;
    uint8_t imm_len;
    uint8_t imm_idx;
} CpuPatchSite;

typedef struct CpuPatchStats {
    size_t sites_patched;
    CpuPatchSite *sites;
    size_t sites_count;
} CpuPatchStats;

typedef struct CpuFsPatchStats {
    size_t tcb_sites_patched;
    size_t canary_sites_patched;
    size_t other_fs_sites;
} CpuFsPatchStats;

typedef struct CpuFsAccessInfo {
    bool valid;
    uint8_t length;
    uint8_t dst_gpr;     /* 0=RAX,1=RCX,2=RDX,3=RBX,4=RSP,5=RBP,6=RSI,7=RDI,8..15=R8..R15 */
    uint8_t access_bits; /* 32 or 64 */
    int64_t disp;
} CpuFsAccessInfo;

void cpu_detect_features(CpuFeatures *out);

/* Decodes x86-64 code with Zydis and counts SSE4a/BMI1/MOVBE instructions. */
bool cpu_scan_x64_code(const uint8_t *code, size_t size, CpuScanReport *out);

/* Rewrites 9-byte `mov r64, qword ptr fs:[0x0]` and `fs:[0x28]` in place to
 * Windows TEB TLS slots at `gs:[gs_tcb_off]` and `gs:[gs_canary_off]`. */
bool cpu_patch_fs_to_gs_buffer(uint8_t *code, size_t size,
                               uint32_t gs_tcb_off, uint32_t gs_canary_off,
                               CpuFsPatchStats *out);

/* Decodes a single `mov r64/r32, fs:[disp]` instruction for VEH fallback emulation. */
bool cpu_decode_fs_access(const uint8_t *code, size_t max_len, CpuFsAccessInfo *out);

/* Formats a single x86-64 instruction at `runtime_addr` in Intel syntax. */
bool cpu_format_instruction(const uint8_t *code, size_t max_len,
                            uint64_t runtime_addr,
                            char *out_buf, size_t out_cap,
                            uint8_t *out_len);

/* Bit-exact AMD APM Vol. 4 SSE4a reference evaluators on 128-bit XMM lanes (uint64_t[2]). */
void cpu_eval_extrq_imm(uint64_t dst[2], uint8_t length, uint8_t index);
void cpu_eval_extrq_reg(uint64_t dst[2], const uint64_t src[2]);
void cpu_eval_insertq_imm(uint64_t dst[2], const uint64_t src[2], uint8_t length, uint8_t index);
void cpu_eval_insertq_reg(uint64_t dst[2], const uint64_t src[2]);

/* Scans `code` with Zydis; when `!host_has_sse4a || force_patch`, replaces each SSE4a
 * instruction with INT3 (0xCC) + NOPs and records its metadata in `out->sites`. */
bool cpu_patch_sse4a_buffer(uint8_t *code, size_t size, bool force_patch, CpuPatchStats *out);
void cpu_patch_stats_destroy(CpuPatchStats *stats);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_CPU_PATCH_H */
