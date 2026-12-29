#ifndef MLB17_BBGPU_BRIDGE_H
#define MLB17_BBGPU_BRIDGE_H

#include "gpu/bbgpu_abi.h"
#include "loader/nid.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RuntimeContext RuntimeContext;

typedef enum RuntimeRendererBackend {
    RUNTIME_RENDERER_BBGPU  = 0,
    RUNTIME_RENDERER_NATIVE = 1
} RuntimeRendererBackend;

typedef void (*BbGpuFlushProfileFn)(const char *out_dir);

typedef struct BbGpuBridgeProfileStats {
    _Atomic uint64_t mem_is_mapped_calls;
    _Atomic uint64_t mem_is_mapped_ns;
    _Atomic uint64_t mem_clamp_calls;
    _Atomic uint64_t mem_clamp_ns;
    _Atomic uint64_t mem_region_calls;
    _Atomic uint64_t mem_region_ns;
    _Atomic uint64_t mem_write_backing_calls;
    _Atomic uint64_t mem_write_backing_bytes;
    _Atomic uint64_t mem_write_backing_ns;
    _Atomic uint64_t mem_gpu_protect_calls;
    _Atomic uint64_t mem_gpu_protect_pages;
    _Atomic uint64_t mem_gpu_protect_revoke_calls;
    _Atomic uint64_t mem_gpu_protect_revoke_pages;
    _Atomic uint64_t mem_gpu_protect_ns;
    _Atomic uint64_t process_time_us_calls;
    _Atomic uint64_t process_time_counter_calls;
    _Atomic uint64_t fault_calls;
    _Atomic uint64_t fault_handled;
    _Atomic uint64_t fault_ns;
} BbGpuBridgeProfileStats;

typedef struct BbGpuBridge {
    void *dll_handle;
    char dll_path[512];
    RuntimeContext *rt;

    BbGpuSetHostCallbacksFn set_host_callbacks;
    BbGpuRegisterKernelFn register_kernel;
    BbGpuInitFn init_fn;
    BbGpuResolveFn resolve_fn;
    BbGpuSymbolCountFn symbol_count_fn;
    BbGpuGetSymbolFn get_symbol_fn;
    BbGpuHandleFaultFn handle_fault_fn;
    BbGpuOverlayCapturesInputFn overlay_captures_input_fn;
    BbGpuPollPadStateFn poll_pad_state_fn;
    BbGpuFlushPipelineCacheFn flush_pipeline_cache_fn;
    BbGpuFlushProfileFn flush_profile_fn;

    BbGpuBridgeProfileStats prof;

    BbGpuRangeHookFn gpu_on_map;
    BbGpuRangeHookFn gpu_on_unmap;
    BbGpuRangeHookFn gpu_on_invalidate;

    bool loaded;
    bool initialized;
    bool window_closed;
    size_t symbols_registered;
    size_t symbols_overridden;
} BbGpuBridge;

/* Attempts to locate and load bbgpu.dll (and its companion MSYS2 runtime DLLs).
 * Returns false and populates err_buf on failure. */
bool bbgpu_bridge_load(BbGpuBridge *br,
                       const char *explicit_dll_path,
                       char *err_buf,
                       size_t err_cap);

/* Registers host callbacks, initializes bbgpu kernel services (event queues),
 * creates the SDL3/Vulkan window, and attaches VMem GPU hooks. */
bool bbgpu_bridge_init(BbGpuBridge *br,
                       RuntimeContext *rt,
                       const char *title,
                       const char *serial,
                       const char *user_dir,
                       uint32_t sdk_ver,
                       int32_t width,
                       int32_t height);

/* Enumerates bbgpu exported symbols and overrides libSceGnmDriver, libSceVideoOut,
 * and libkernel Equeue entries in reg. */
size_t bbgpu_bridge_register_symbols(BbGpuBridge *br, NidRegistry *reg);

/* Notifies bbgpu that a guest executable/PRX segment range is mapped and readable. */
void bbgpu_bridge_notify_module_mapped(BbGpuBridge *br, uintptr_t base, uint64_t size);

/* Forwards a Windows EXCEPTION_POINTERS access violation to bbgpu's page tracker. */
bool bbgpu_bridge_handle_fault(BbGpuBridge *br, void *ep, void *fault_addr);

/* Polls gamepad + keyboard state directly from bbgpu's SDL3 instance. */
bool bbgpu_bridge_poll_pad(BbGpuBridge *br, BbGpuPadState *out);

/* Returns true while bbgpu's in-game ImGui overlay is open and capturing input. */
bool bbgpu_bridge_overlay_captures_input(BbGpuBridge *br);

/* Returns true once bbgpu's window thread signalled window close. */
bool bbgpu_bridge_window_closed(const BbGpuBridge *br);

/* Flushes bbgpu internal profiling JSON and bridge/VMem stats into out_dir. */
void bbgpu_bridge_flush_profile(BbGpuBridge *br, const char *out_dir);

/* Flushes bbgpu's Vulkan pipeline cache and detaches hooks. */
void bbgpu_bridge_shutdown(BbGpuBridge *br);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_BBGPU_BRIDGE_H */
