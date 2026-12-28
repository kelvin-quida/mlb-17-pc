#ifndef MLB17_BBGPU_ABI_H
#define MLB17_BBGPU_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MLB17_BBGPU_ABI_VERSION 1u

/* Must match ChronoRixun/show24-pc gpu/bbgpu.h layout exactly. */
typedef struct BbGpuConfig {
    const char *title;
    const char *serial;
    const char *user_dir;
    uint32_t sdk_version;
    uint32_t psf_attributes;
    int32_t width;
    int32_t height;
} BbGpuConfig;

typedef struct BbGpuPadState {
    uint32_t buttons;
    uint8_t lx;
    uint8_t ly;
    uint8_t rx;
    uint8_t ry;
    uint8_t l2;
    uint8_t r2;
    uint8_t pad_connected;
    uint8_t reserved;
} BbGpuPadState;

typedef void (*BbGpuRangeHookFn)(uintptr_t address, uint64_t size);

typedef struct BbGpuHostCallbacks {
    uint32_t struct_size;
    uint32_t abi_version;
    void *udata;

    int (*memory_is_mapped)(void *udata, uintptr_t address, uint64_t size);
    uint64_t (*memory_clamp)(void *udata, uintptr_t address, uint64_t size);
    int (*memory_region)(void *udata, uintptr_t address,
                         uintptr_t *out_start, uintptr_t *out_end, int *out_mapped);
    int (*memory_write_backing)(void *udata, uintptr_t address,
                                const void *data, uint64_t size);
    void (*memory_gpu_protect)(void *udata, uintptr_t address, uint64_t size,
                               int allow_read, int allow_write);
    void (*memory_set_gpu_hooks)(void *udata, BbGpuRangeHookFn on_map,
                                 BbGpuRangeHookFn on_unmap,
                                 BbGpuRangeHookFn on_invalidate);

    uint64_t (*process_time_us)(void *udata);
    uint64_t (*process_time_counter)(void *udata);
    uint64_t (*tsc_frequency)(void *udata);
    int32_t *(*get_errno)(void *udata);

    int (*file_translate)(void *udata, const char *guest_path,
                          char *host_out, uint64_t host_cap);
    void (*thread_attach_host)(void *udata, const char *name);
    void (*restart)(void *udata);
    int (*savedata_wait_idle)(void *udata, uint32_t timeout_ms);
    void (*on_window_close)(void *udata);
} BbGpuHostCallbacks;

typedef void (*BbGpuSetHostCallbacksFn)(const BbGpuHostCallbacks *cbs);
typedef void (*BbGpuRegisterKernelFn)(void);
typedef int (*BbGpuInitFn)(const BbGpuConfig *config);
typedef uintptr_t (*BbGpuResolveFn)(const char *scoped_nid);
typedef unsigned (*BbGpuSymbolCountFn)(void);
typedef int (*BbGpuGetSymbolFn)(unsigned index,
                                const char **out_nid,
                                const char **out_lib,
                                const char **out_mod,
                                uintptr_t *out_addr);
typedef int (*BbGpuHandleFaultFn)(void *ucontext, void *address);
typedef int (*BbGpuOverlayCapturesInputFn)(void);
typedef void (*BbGpuPollPadStateFn)(BbGpuPadState *out);
typedef void (*BbGpuFlushPipelineCacheFn)(void);
typedef void (*BbGpuPromptsControllerFn)(int device);
typedef void (*BbGpuTrophyNotifyFn)(int grade, const char *game, const char *name,
                                      const void *png, uint64_t png_size);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_BBGPU_ABI_H */
