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

void hle_kernel_attach(ModuleManager *modmgr, VmemManager *vmem, VfsContext *vfs);
void hle_kernel_set_procparam(void *procparam);

/* Registers all 147 libkernel + 19 libScePosix symbols imported by MLB 17. */
size_t hle_register_kernel_ext_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_LIBKERNEL_EXT_H */
