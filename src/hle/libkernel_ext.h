#ifndef MLB17_HLE_LIBKERNEL_EXT_H
#define MLB17_HLE_LIBKERNEL_EXT_H

#include "hle/vfs.h"
#include "hle/vmem.h"
#include "loader/module_manager.h"
#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisKernelModuleSegmentInfo {
    uint64_t address;
    uint32_t size;
    int32_t prot;
} OrbisKernelModuleSegmentInfo;

typedef struct OrbisKernelModuleInfo {
    uint64_t size;
    char name[256];
    OrbisKernelModuleSegmentInfo segment_info[4];
    uint32_t segment_count;
    uint8_t fingerprint[20];
} OrbisKernelModuleInfo;

typedef struct OrbisKernelModuleInfoForUnwind {
    uint64_t st_size;
    char name[256];
    uint64_t eh_frame_hdr_addr;
    uint64_t eh_frame_addr;
    uint64_t eh_frame_size;
    uint64_t seg0_addr;
    uint64_t seg0_size;
} OrbisKernelModuleInfoForUnwind;

typedef struct OrbisKernelUuid {
    uint32_t time_low;
    uint16_t time_mid;
    uint16_t time_hi_and_version;
    uint8_t clock_seq_hi_and_reserved;
    uint8_t clock_seq_low;
    uint8_t node[6];
} OrbisKernelUuid;

typedef struct OrbisKernelTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} OrbisKernelTimespec;

typedef struct OrbisKernelStat {
    uint32_t st_dev;                  /* +0x00 */
    uint32_t st_ino;                  /* +0x04 */
    uint16_t st_mode;                 /* +0x08: S_IFDIR(0x4000)|0755 or S_IFREG(0x8000)|0644 */
    uint16_t st_nlink;                /* +0x0A */
    uint32_t st_uid;                  /* +0x0C */
    uint32_t st_gid;                  /* +0x10 */
    uint32_t st_rdev;                 /* +0x14 */
    OrbisKernelTimespec st_atim;      /* +0x18 */
    OrbisKernelTimespec st_mtim;      /* +0x28 */
    OrbisKernelTimespec st_ctim;      /* +0x38 */
    int64_t st_size;                  /* +0x48 (72) */
    int64_t st_blocks;                /* +0x50 (80) */
    uint32_t st_blksize;              /* +0x58 (88) */
    uint32_t st_flags;                /* +0x5C (92) */
    uint32_t st_gen;                  /* +0x60 (96) */
    int32_t st_lspare;                /* +0x64 (100) */
    OrbisKernelTimespec st_birthtim;  /* +0x68 (104) */
} OrbisKernelStat;                    /* Total = 0x78 (120 bytes) */

typedef struct OrbisKernelVirtualQueryInfo {
    uint64_t start;          /* +0x00 */
    uint64_t end;            /* +0x08 */
    int64_t  offset;         /* +0x10 */
    int32_t  protection;     /* +0x18 */
    int32_t  memory_type;    /* +0x1C */
    uint32_t flags;          /* +0x20: bit0=isFlex, bit1=isDirect, bit2=isStack, bit3=isPool, bit4=isCommitted */
    char     name[32];       /* +0x24 */
    uint32_t reserved;       /* +0x44 */
} OrbisKernelVirtualQueryInfo; /* 0x48 (72 bytes) */

void hle_kernel_attach(ModuleManager *modmgr, VmemManager *vmem, VfsContext *vfs);
void hle_kernel_set_procparam(void *procparam);

/* Registers all 147 libkernel + 19 libScePosix symbols imported by MLB 17. */
size_t hle_register_kernel_ext_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_LIBKERNEL_EXT_H */
