#include "hle/hle_registry.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/thread.h"

static VmemManager *g_vmem = NULL;
static VfsContext *g_vfs = NULL;

void hle_runtime_attach(VmemManager *vmem, VfsContext *vfs) {
    g_vmem = vmem;
    g_vfs = vfs;
}

static PS4_ABI int32_t abi_open(const char *path, int32_t flags, int32_t mode) {
    return g_vfs ? hle_vfs_open(g_vfs, path, flags, mode) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_close(int32_t fd) {
    return g_vfs ? hle_vfs_close(g_vfs, fd) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int64_t abi_read(int32_t fd, void *buf, uint64_t size) {
    return g_vfs ? hle_vfs_read(g_vfs, fd, buf, size) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int64_t abi_pread(int32_t fd, void *buf, uint64_t size, int64_t offset) {
    return g_vfs ? hle_vfs_pread(g_vfs, fd, buf, size, offset) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int64_t abi_write(int32_t fd, const void *buf, uint64_t size) {
    return g_vfs ? hle_vfs_write(g_vfs, fd, buf, size) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int64_t abi_lseek(int32_t fd, int64_t offset, int32_t whence) {
    return g_vfs ? hle_vfs_lseek(g_vfs, fd, offset, whence) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_mkdir(const char *path, int32_t mode) {
    (void)mode;
    return g_vfs ? hle_vfs_mkdir(g_vfs, path) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_unlink(const char *path) {
    return g_vfs ? hle_vfs_unlink(g_vfs, path) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_rename(const char *oldp, const char *newp) {
    return g_vfs ? hle_vfs_rename(g_vfs, oldp, newp) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_munmap(void *addr, uint64_t len) {
    return g_vmem ? hle_munmap(g_vmem, addr, len) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_mprotect(const void *addr, uint64_t len, uint32_t prot) {
    return g_vmem ? hle_mprotect(g_vmem, addr, len, prot) : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI int32_t abi_map_flexible(void **addr, uint64_t len, uint32_t prot, int32_t flags) {
    (void)flags;
    return g_vmem ? hle_map_flexible_memory(g_vmem, addr, len, prot, "flex") : ORBIS_KERNEL_ERROR_ENOSYS;
}

static PS4_ABI uint64_t abi_get_tsc_freq(void) {
    return plat_tsc_freq();
}

static PS4_ABI uint64_t abi_read_tsc(void) {
    return plat_tsc_read();
}

static PS4_ABI uint64_t abi_get_process_time(void) {
    return plat_time_ns() / 1000ULL;
}

static PS4_ABI void abi_usleep(uint32_t usec) {
    plat_sleep_ns((uint64_t)usec * 1000ULL);
}

static PS4_ABI int32_t abi_sleep(uint32_t sec) {
    plat_sleep_ns((uint64_t)sec * 1000000000ULL);
    return ORBIS_OK;
}

static PS4_ABI void abi_pthread_yield(void) {
    hle_thread_yield();
}

static PS4_ABI int32_t abi_getpagesize(void) {
    return (int32_t)MLB17_PS4_PAGE_SIZE;
}

typedef struct HleDef {
    const char *mod;
    const char *lib;
    const char *name;
    void *fn;
} HleDef;

size_t hle_register_core_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    const HleDef defs[] = {
        { "libkernel", "libkernel",   "sceKernelOpen",               (void *)&abi_open },
        { "libkernel", "libkernel",   "sceKernelClose",              (void *)&abi_close },
        { "libkernel", "libkernel",   "sceKernelRead",               (void *)&abi_read },
        { "libkernel", "libkernel",   "sceKernelPread",              (void *)&abi_pread },
        { "libkernel", "libkernel",   "sceKernelWrite",              (void *)&abi_write },
        { "libkernel", "libkernel",   "sceKernelLseek",              (void *)&abi_lseek },
        { "libkernel", "libkernel",   "sceKernelMkdir",              (void *)&abi_mkdir },
        { "libkernel", "libkernel",   "sceKernelUnlink",             (void *)&abi_unlink },
        { "libkernel", "libkernel",   "sceKernelRename",             (void *)&abi_rename },
        { "libkernel", "libkernel",   "sceKernelMunmap",             (void *)&abi_munmap },
        { "libkernel", "libkernel",   "sceKernelMprotect",           (void *)&abi_mprotect },
        { "libkernel", "libkernel",   "sceKernelMapFlexibleMemory",  (void *)&abi_map_flexible },
        { "libkernel", "libkernel",   "sceKernelGetTscFrequency",    (void *)&abi_get_tsc_freq },
        { "libkernel", "libkernel",   "sceKernelReadTsc",            (void *)&abi_read_tsc },
        { "libkernel", "libkernel",   "sceKernelGetProcessTime",     (void *)&abi_get_process_time },
        { "libkernel", "libkernel",   "sceKernelUsleep",             (void *)&abi_usleep },
        { "libkernel", "libkernel",   "sceKernelSleep",              (void *)&abi_sleep },
        { "libkernel", "libkernel",   "scePthreadYield",             (void *)&abi_pthread_yield },
        { "libkernel", "libkernel",   "getpagesize",                 (void *)&abi_getpagesize },
        { "libkernel", "libScePosix", "sched_yield",                 (void *)&abi_pthread_yield },
        { "libkernel", "libScePosix", "rename",                      (void *)&abi_rename },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register_by_name(reg, defs[i].mod, defs[i].lib,
                                          defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
