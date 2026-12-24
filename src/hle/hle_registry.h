#ifndef MLB17_HLE_REGISTRY_H
#define MLB17_HLE_REGISTRY_H

#include "hle/vfs.h"
#include "hle/vmem.h"
#include "loader/nid.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Attaches runtime subsystems used by PS4_ABI HLE entry wrappers. */
void hle_runtime_attach(VmemManager *vmem, VfsContext *vfs);

/* Registers implemented libkernel / libScePosix HLE symbols into `reg`.
 * Strictly registers ONLY real implementations — never blind success stubs. */
size_t hle_register_core_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_REGISTRY_H */
