#include "gpu/bbgpu_bridge.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "hle/vfs.h"
#include "hle/vmem.h"
#include "runtime/runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

static BbGpuBridge *g_active_bridge = NULL;

static bool range_in_module(const RuntimeContext *rt, uintptr_t addr, uint64_t size,
                            uintptr_t *out_start, uintptr_t *out_end) {
    if (!rt || size == 0) return false;
    uint64_t end = (uint64_t)addr + size;
    if (end < (uint64_t)addr) return false;
    for (size_t i = 0; i < rt->modmgr.module_count; ++i) {
        const LoadedModule *m = &rt->modmgr.modules[i];
        if (!m->active || m->base_addr == 0 || m->mapped_size == 0) continue;
        uint64_t mstart = m->base_addr;
        uint64_t mend = m->base_addr + m->mapped_size;
        if ((uint64_t)addr >= mstart && end <= mend) {
            if (out_start) *out_start = (uintptr_t)mstart;
            if (out_end) *out_end = (uintptr_t)mend;
            return true;
        }
    }
    return false;
}

static bool find_module_region(const RuntimeContext *rt, uintptr_t addr,
                               uintptr_t *out_start, uintptr_t *out_end) {
    if (!rt) return false;
    uint64_t q = (uint64_t)addr;
    for (size_t i = 0; i < rt->modmgr.module_count; ++i) {
        const LoadedModule *m = &rt->modmgr.modules[i];
        if (!m->active || m->base_addr == 0 || m->mapped_size == 0) continue;
        uint64_t mstart = m->base_addr;
        uint64_t mend = m->base_addr + m->mapped_size;
        if (q >= mstart && q < mend) {
            if (out_start) *out_start = (uintptr_t)mstart;
            if (out_end) *out_end = (uintptr_t)mend;
            return true;
        }
    }
    return false;
}

static void vmem_map_trampoline(uintptr_t addr, uint64_t size, void *udata) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (br && br->gpu_on_map) br->gpu_on_map(addr, size);
}

static void vmem_unmap_trampoline(uintptr_t addr, uint64_t size, void *udata) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (br && br->gpu_on_unmap) br->gpu_on_unmap(addr, size);
}

static void vmem_invalidate_trampoline(uintptr_t addr, uint64_t size, void *udata) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (br && br->gpu_on_invalidate) br->gpu_on_invalidate(addr, size);
}

static int cb_mem_is_mapped(void *udata, uintptr_t addr, uint64_t size) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt || size == 0) return 0;
    if (hle_vmem_is_mapped(&br->rt->vmem, addr, size)) return 1;
    if (range_in_module(br->rt, addr, size, NULL, NULL)) return 1;
    return 0;
}

static uint64_t cb_mem_clamp(void *udata, uintptr_t addr, uint64_t size) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt || size == 0) return 0u;
    uint64_t n = hle_vmem_clamp(&br->rt->vmem, addr, size);
    if (n > 0u) return n;
    uintptr_t ms = 0, me = 0;
    if (find_module_region(br->rt, addr, &ms, &me) && addr < me) {
        uint64_t avail = (uint64_t)(me - addr);
        return (avail < size) ? avail : size;
    }
    return 0u;
}

static int cb_mem_region(void *udata, uintptr_t addr,
                         uintptr_t *out_start, uintptr_t *out_end, int *out_mapped) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt || !out_start || !out_end || !out_mapped) return 0;

    uintptr_t ms = 0, me = 0;
    if (find_module_region(br->rt, addr, &ms, &me)) {
        *out_start = ms;
        *out_end = me;
        *out_mapped = 1;
        return 1;
    }

    uintptr_t vs = 0, ve = 0;
    bool vmapped = false;
    if (hle_vmem_region(&br->rt->vmem, addr, &vs, &ve, &vmapped)) {
        *out_start = vs;
        *out_end = ve;
        *out_mapped = vmapped ? 1 : 0;
        return 1;
    }
    return 0;
}

static int cb_mem_write_backing(void *udata, uintptr_t addr, const void *data, uint64_t size) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt) return 0;
    if (hle_vmem_write_backing(&br->rt->vmem, addr, data, size)) return 1;
    return 0;
}

static void cb_mem_gpu_protect(void *udata, uintptr_t addr, uint64_t size,
                               int allow_read, int allow_write) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt || size == 0) return;
    hle_vmem_gpu_protect(&br->rt->vmem, addr, size, allow_read != 0, allow_write != 0);
}

static void cb_mem_set_gpu_hooks(void *udata, BbGpuRangeHookFn on_map,
                                 BbGpuRangeHookFn on_unmap,
                                 BbGpuRangeHookFn on_invalidate) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt) return;
    br->gpu_on_map = on_map;
    br->gpu_on_unmap = on_unmap;
    br->gpu_on_invalidate = on_invalidate;

    hle_vmem_set_gpu_hooks(&br->rt->vmem,
                           on_map ? vmem_map_trampoline : NULL,
                           on_unmap ? vmem_unmap_trampoline : NULL,
                           on_invalidate ? vmem_invalidate_trampoline : NULL,
                           br);
}

static uint64_t cb_process_time_us(void *udata) {
    (void)udata;
#ifdef _WIN32
    static LARGE_INTEGER freq = { { 0, 0 } };
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
#else
    return plat_time_ns() / 1000ULL;
#endif
}

static uint64_t cb_process_time_counter(void *udata) {
    (void)udata;
#ifdef _WIN32
    static LARGE_INTEGER freq = { { 0, 0 } };
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (freq.QuadPart == 0) return 0u;
    return (uint64_t)((double)now.QuadPart * (1000000000.0 / (double)freq.QuadPart));
#else
    return plat_time_ns();
#endif
}

static uint64_t cb_tsc_frequency(void *udata) {
    (void)udata;
    return 1000000000ULL;
}

static int32_t *cb_get_errno(void *udata) {
    (void)udata;
    static _Thread_local int32_t tl_ps4_errno = 0;
    tl_ps4_errno = (int32_t)errno;
    return &tl_ps4_errno;
}

static int cb_file_translate(void *udata, const char *guest_path,
                             char *host_out, uint64_t host_cap) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (!br || !br->rt || !guest_path || !host_out || host_cap == 0) return 0;
    bool ro = false;
    int32_t rc = hle_vfs_translate(&br->rt->vfs, guest_path, host_out, (size_t)host_cap, &ro);
    return (rc == ORBIS_OK) ? 1 : 0;
}

static void cb_thread_attach_host(void *udata, const char *name) {
    (void)udata;
    if (name && name[0]) plat_thread_set_name(name);
}

static void cb_restart(void *udata) {
    (void)udata;
    if (g_active_bridge && g_active_bridge->flush_pipeline_cache_fn) {
        g_active_bridge->flush_pipeline_cache_fn();
    }
#ifdef _WIN32
    char exe[MAX_PATH];
    exe[0] = '\0';
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char *raw_cmd = GetCommandLineA();
    if (n > 0 && n < MAX_PATH && raw_cmd && raw_cmd[0]) {
        size_t len = strlen(raw_cmd) + 1u;
        char *cmd_buf = (char *)malloc(len);
        if (cmd_buf) {
            memcpy(cmd_buf, raw_cmd, len);
            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof(si));
            memset(&pi, 0, sizeof(pi));
            si.cb = (DWORD)sizeof(si);
            BOOL ok = CreateProcessA(exe, cmd_buf, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
            free(cmd_buf);
            if (ok) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                LOG_INFO_MSG(LOG_CAT_VK, "Restarting process: %s", exe);
                _Exit(0);
            }
            LOG_WARN_MSG(LOG_CAT_VK, "CreateProcessA restart failed (winerr=%lu)",
                         (unsigned long)GetLastError());
        }
    }
#endif
    LOG_WARN_MSG(LOG_CAT_VK, "bbgpu requested restart (fallback exit)");
    _Exit(0);
}

static int cb_savedata_wait_idle(void *udata, uint32_t timeout_ms) {
    (void)udata;
    (void)timeout_ms;
    return 1;
}

static void cb_on_window_close(void *udata) {
    BbGpuBridge *br = (BbGpuBridge *)udata;
    if (br) br->window_closed = true;
}

#ifdef _WIN32
static bool file_exists(const char *path) {
    if (!path || !path[0]) return false;
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

static bool try_load_dll(BbGpuBridge *br, const char *path, char *err_buf, size_t err_cap) {
    if (!file_exists(path)) return false;
    char full[MAX_PATH];
    DWORD n = GetFullPathNameA(path, MAX_PATH, full, NULL);
    const char *use_path = (n > 0 && n < MAX_PATH) ? full : path;

    HMODULE h = LoadLibraryExA(use_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "LoadLibraryExA('%s') failed (winerr=%lu)",
                     use_path, (unsigned long)GetLastError());
        }
        return false;
    }

    br->dll_handle = h;
    strncpy(br->dll_path, use_path, sizeof(br->dll_path) - 1);
    br->dll_path[sizeof(br->dll_path) - 1] = '\0';
    return true;
}

static void *sym_lookup(void *dll, const char *name) {
    return (void *)GetProcAddress((HMODULE)dll, name);
}
#endif

bool bbgpu_bridge_load(BbGpuBridge *br,
                       const char *explicit_dll_path,
                       char *err_buf,
                       size_t err_cap) {
    if (!br) return false;
    memset(br, 0, sizeof(*br));
    if (err_buf && err_cap > 0) err_buf[0] = '\0';

#ifdef _WIN32
    char exe_dir[MAX_PATH];
    exe_dir[0] = '\0';
    DWORD elen = GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
    if (elen > 0 && elen < MAX_PATH) {
        char *slash = strrchr(exe_dir, '\\');
        if (!slash) slash = strrchr(exe_dir, '/');
        if (slash) *slash = '\0';
    }

    bool ok = false;
    if (explicit_dll_path && explicit_dll_path[0]) {
        ok = try_load_dll(br, explicit_dll_path, err_buf, err_cap);
        if (!ok && err_buf && err_buf[0] == '\0') {
            snprintf(err_buf, err_cap, "Explicit bbgpu DLL not found: %s", explicit_dll_path);
        }
    } else {
        const char *env_dll = getenv("MLB17_BBGPU_DLL");
        if (env_dll && env_dll[0]) {
            ok = try_load_dll(br, env_dll, err_buf, err_cap);
        }
        if (!ok && exe_dir[0]) {
            char cand[MAX_PATH + 64];
            snprintf(cand, sizeof(cand), "%s\\bbgpu\\bbgpu.dll", exe_dir);
            ok = try_load_dll(br, cand, err_buf, err_cap);
            if (!ok) {
                snprintf(cand, sizeof(cand), "%s\\bbgpu.dll", exe_dir);
                ok = try_load_dll(br, cand, err_buf, err_cap);
            }
        }
        if (!ok) {
            ok = try_load_dll(br, "build\\bbgpu\\runtime\\bbgpu.dll", err_buf, err_cap);
        }
        if (!ok && err_buf && err_buf[0] == '\0') {
            snprintf(err_buf, err_cap,
                     "bbgpu.dll not found (searched <exe>\\bbgpu\\bbgpu.dll, <exe>\\bbgpu.dll, build\\bbgpu\\runtime\\bbgpu.dll)");
        }
    }
    if (!ok) return false;

    #define LOAD_SYM(field, type, name)                                                     \
        do {                                                                                \
            br->field = (type)sym_lookup(br->dll_handle, name);                             \
            if (!br->field) {                                                               \
                if (err_buf && err_cap > 0) {                                               \
                    snprintf(err_buf, err_cap, "bbgpu.dll missing export: %s", name);       \
                }                                                                           \
                FreeLibrary((HMODULE)br->dll_handle);                                       \
                memset(br, 0, sizeof(*br));                                                 \
                return false;                                                               \
            }                                                                               \
        } while (0)

    LOAD_SYM(set_host_callbacks, BbGpuSetHostCallbacksFn, "bbgpu_set_host_callbacks");
    LOAD_SYM(register_kernel, BbGpuRegisterKernelFn, "bbgpu_register_kernel");
    LOAD_SYM(init_fn, BbGpuInitFn, "bbgpu_init");
    LOAD_SYM(resolve_fn, BbGpuResolveFn, "bbgpu_resolve");
    LOAD_SYM(symbol_count_fn, BbGpuSymbolCountFn, "bbgpu_symbol_count");
    LOAD_SYM(get_symbol_fn, BbGpuGetSymbolFn, "bbgpu_get_symbol");
    LOAD_SYM(handle_fault_fn, BbGpuHandleFaultFn, "bbgpu_handle_fault");
    LOAD_SYM(overlay_captures_input_fn, BbGpuOverlayCapturesInputFn, "bbgpu_overlay_captures_input");
    LOAD_SYM(poll_pad_state_fn, BbGpuPollPadStateFn, "bbgpu_poll_pad_state");
    LOAD_SYM(flush_pipeline_cache_fn, BbGpuFlushPipelineCacheFn, "bbgpu_flush_pipeline_cache");
    #undef LOAD_SYM

    br->loaded = true;
    return true;
#else
    (void)explicit_dll_path;
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "bbgpu DLL loader is currently Windows-only");
    }
    return false;
#endif
}

bool bbgpu_bridge_init(BbGpuBridge *br,
                       RuntimeContext *rt,
                       const char *title,
                       const char *serial,
                       const char *user_dir,
                       uint32_t sdk_ver,
                       int32_t width,
                       int32_t height) {
    if (!br || !br->loaded || !rt) return false;
    br->rt = rt;
    g_active_bridge = br;

    BbGpuHostCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.struct_size = (uint32_t)sizeof(cbs);
    cbs.abi_version = MLB17_BBGPU_ABI_VERSION;
    cbs.udata = br;
    cbs.memory_is_mapped = cb_mem_is_mapped;
    cbs.memory_clamp = cb_mem_clamp;
    cbs.memory_region = cb_mem_region;
    cbs.memory_write_backing = cb_mem_write_backing;
    cbs.memory_gpu_protect = cb_mem_gpu_protect;
    cbs.memory_set_gpu_hooks = cb_mem_set_gpu_hooks;
    cbs.process_time_us = cb_process_time_us;
    cbs.process_time_counter = cb_process_time_counter;
    cbs.tsc_frequency = cb_tsc_frequency;
    cbs.get_errno = cb_get_errno;
    cbs.file_translate = cb_file_translate;
    cbs.thread_attach_host = cb_thread_attach_host;
    cbs.restart = cb_restart;
    cbs.savedata_wait_idle = cb_savedata_wait_idle;
    cbs.on_window_close = cb_on_window_close;

#ifdef _WIN32
    if (user_dir && user_dir[0] != '\0' && getenv("BB_GPU_USER_DIR") == NULL) {
        char gpu_dir[640];
        snprintf(gpu_dir, sizeof(gpu_dir), "%s\\bbgpu", user_dir);
        CreateDirectoryA(gpu_dir, NULL);
        (void)_putenv_s("BB_GPU_USER_DIR", gpu_dir);
    }
#endif

    br->set_host_callbacks(&cbs);
    br->register_kernel();

    BbGpuConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.title = title ? title : "MLB The Show 17 (bbgpu)";
    cfg.serial = serial ? serial : "CUSA06387";
    cfg.user_dir = user_dir ? user_dir : "mlb17_userdata";
    cfg.sdk_version = sdk_ver;
    cfg.psf_attributes = 0u;
    cfg.width = (width > 0) ? width : 1280;
    cfg.height = (height > 0) ? height : 720;

    if (br->init_fn(&cfg) != 0) {
        LOG_ERROR_MSG(LOG_CAT_VK, "bbgpu_init failed");
        return false;
    }

    br->initialized = true;
    LOG_INFO_MSG(LOG_CAT_VK, "bbgpu initialized from %s (symbols=%u)",
                 br->dll_path, br->symbol_count_fn());
    return true;
}

static bool should_override_library(const char *lib) {
    if (!lib || !lib[0]) return false;
    return strcmp(lib, "libSceGnmDriver") == 0 ||
           strcmp(lib, "libSceVideoOut") == 0 ||
           strcmp(lib, "libkernel") == 0;
}

size_t bbgpu_bridge_register_symbols(BbGpuBridge *br, NidRegistry *reg) {
    if (!br || !br->initialized || !reg) return 0u;
    unsigned total = br->symbol_count_fn();
    size_t registered = 0u;
    size_t overridden = 0u;

    for (unsigned i = 0; i < total; ++i) {
        const char *nid = NULL;
        const char *lib = NULL;
        const char *mod = NULL;
        uintptr_t addr = 0;
        if (!br->get_symbol_fn(i, &nid, &lib, &mod, &addr)) continue;
        if (!nid || !lib || !mod || addr == 0) continue;
        if (!should_override_library(lib)) continue;

        const char *existing_name = NULL;
        bool existed = (nid_registry_resolve(reg, mod, lib, nid, &existing_name) != NULL);
        if (existed) overridden++;

        char label[96];
        snprintf(label, sizeof(label), "bbgpu:%s", existing_name ? existing_name : nid);
        if (nid_registry_register_override(reg, mod, lib, nid, label, (void *)addr, NID_SYM_HLE)) {
            registered++;
        }
    }

    br->symbols_registered = registered;
    br->symbols_overridden = overridden;
    LOG_INFO_MSG(LOG_CAT_LOADER,
                 "bbgpu registered %zu symbols (%zu overridden native entries, %u total in DLL)",
                 registered, overridden, total);
    return registered;
}

void bbgpu_bridge_notify_module_mapped(BbGpuBridge *br, uintptr_t base, uint64_t size) {
    /* Intentionally a no-op: guest executable/PRX segments must NOT be registered with
     * bbgpu's GPU page tracker (matching show24-pc/src/runtime_memory.c). Static reads
     * still succeed via cb_mem_is_mapped / cb_mem_region / cb_mem_clamp. */
    (void)br;
    (void)base;
    (void)size;
}

bool bbgpu_bridge_handle_fault(BbGpuBridge *br, void *ep, void *fault_addr) {
    if (!br || !br->initialized || !br->handle_fault_fn) return false;
    return br->handle_fault_fn(ep, fault_addr) != 0;
}

bool bbgpu_bridge_poll_pad(BbGpuBridge *br, BbGpuPadState *out) {
    if (!br || !br->initialized || !br->poll_pad_state_fn || !out) return false;
    br->poll_pad_state_fn(out);
    return true;
}

bool bbgpu_bridge_overlay_captures_input(BbGpuBridge *br) {
    if (!br || !br->initialized || !br->overlay_captures_input_fn) return false;
    return br->overlay_captures_input_fn() != 0;
}

bool bbgpu_bridge_window_closed(const BbGpuBridge *br) {
    return br ? br->window_closed : false;
}

void bbgpu_bridge_shutdown(BbGpuBridge *br) {
    if (!br) return;
    if (br->initialized) {
        if (br->flush_pipeline_cache_fn) {
            br->flush_pipeline_cache_fn();
        }
        if (br->rt) {
            hle_vmem_set_gpu_hooks(&br->rt->vmem, NULL, NULL, NULL, NULL);
        }
        br->initialized = false;
    }
    if (g_active_bridge == br) {
        g_active_bridge = NULL;
    }
    /* Intentionally keep the DLL mapped until process exit if window thread is detached. */
}
