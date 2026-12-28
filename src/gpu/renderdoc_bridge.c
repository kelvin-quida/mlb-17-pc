#include "gpu/renderdoc_bridge.h"
#include "core/log.h"

#include <stddef.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#if defined(MLB17_HAS_RENDERDOC_HEADER) && (MLB17_HAS_RENDERDOC_HEADER == 1)
#  if defined(__clang__) || defined(__GNUC__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Weverything"
#  endif
#  include <renderdoc_app.h>
#  if defined(__clang__) || defined(__GNUC__)
#    pragma clang diagnostic pop
#  endif
#else
/* ABI-compatible minimal RenderDoc 1.1.2+ header fallback */
#  if defined(_WIN32)
#    define RENDERDOC_CC __cdecl
#  else
#    define RENDERDOC_CC
#  endif
typedef int(RENDERDOC_CC *pRENDERDOC_GetAPI)(int version, void **outAPIPointers);
typedef void(RENDERDOC_CC *pRENDERDOC_TriggerCapture)(void);
typedef void(RENDERDOC_CC *pRENDERDOC_TriggerMultiFrameCapture)(uint32_t numFrames);
typedef void(RENDERDOC_CC *pRENDERDOC_SetCaptureFilePathTemplate)(const char *pathtemplate);
typedef uint32_t(RENDERDOC_CC *pRENDERDOC_GetNumCaptures)(void);
typedef void(RENDERDOC_CC *pRENDERDOC_StartFrameCapture)(void *device, void *wndHandle);
typedef uint32_t(RENDERDOC_CC *pRENDERDOC_EndFrameCapture)(void *device, void *wndHandle);
typedef void(RENDERDOC_CC *pRENDERDOC_SetCaptureTitle)(const char *title);

#define eRENDERDOC_API_Version_1_1_2 10102
#define eRENDERDOC_API_Version_1_4_0 10400
#define eRENDERDOC_API_Version_1_6_0 10600

typedef struct RENDERDOC_API_1_6_0 {
    void *GetAPIVersion;
    void *SetCaptureOptionU32;
    void *SetCaptureOptionF32;
    void *GetCaptureOptionU32;
    void *GetCaptureOptionF32;
    void *SetFocusToggleKeys;
    void *SetCaptureKeys;
    void *GetOverlayBits;
    void *MaskOverlayBits;
    void *RemoveHooks;
    void *UnloadCrashHandler;
    pRENDERDOC_SetCaptureFilePathTemplate SetCaptureFilePathTemplate;
    void *GetCaptureFilePathTemplate;
    pRENDERDOC_GetNumCaptures GetNumCaptures;
    void *GetCapture;
    pRENDERDOC_TriggerCapture TriggerCapture;
    void *IsTargetControlConnected;
    void *LaunchReplayUI;
    void *SetActiveWindow;
    pRENDERDOC_StartFrameCapture StartFrameCapture;
    void *IsFrameCapturing;
    pRENDERDOC_EndFrameCapture EndFrameCapture;
    pRENDERDOC_TriggerMultiFrameCapture TriggerMultiFrameCapture;
    void *SetCaptureFileComments;
    void *DiscardFrameCapture;
    void *ShowReplayUI;
    pRENDERDOC_SetCaptureTitle SetCaptureTitle;
} RENDERDOC_API_1_6_0;
#endif

static RENDERDOC_API_1_6_0 *g_rdoc = NULL;
static int g_rdoc_api_ver = 0;
static bool g_rdoc_checked = false;

static void *vk_instance_dispatch_ptr(VkInstance instance) {
    if (instance == VK_NULL_HANDLE) return NULL;
    return *(void **)instance;
}

bool rdoc_init(void) {
    if (g_rdoc_checked) return (g_rdoc != NULL);
    g_rdoc_checked = true;

    pRENDERDOC_GetAPI get_api = NULL;
#ifdef _WIN32
    HMODULE mod = GetModuleHandleA("renderdoc.dll");
    if (mod) {
        get_api = (pRENDERDOC_GetAPI)(void *)GetProcAddress(mod, "RENDERDOC_GetAPI");
    }
#else
    void *mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
    if (mod) {
        get_api = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
    }
#endif
    if (!get_api) {
        return false;
    }

    static const int k_versions[] = {
        eRENDERDOC_API_Version_1_6_0,
        eRENDERDOC_API_Version_1_4_0,
        eRENDERDOC_API_Version_1_1_2
    };
    for (size_t i = 0; i < sizeof(k_versions) / sizeof(k_versions[0]); ++i) {
        void *api_ptr = NULL;
        if (get_api(k_versions[i], &api_ptr) == 1 && api_ptr != NULL) {
            g_rdoc = (RENDERDOC_API_1_6_0 *)api_ptr;
            g_rdoc_api_ver = k_versions[i];
            LOG_INFO_MSG(LOG_CAT_VK, "RenderDoc API attached (version=%d)", g_rdoc_api_ver);
            return true;
        }
    }
    return false;
}

bool rdoc_is_available(void) {
    return g_rdoc != NULL;
}

void rdoc_set_capture_template(const char *path_template) {
    if (!g_rdoc || !g_rdoc->SetCaptureFilePathTemplate || !path_template || !*path_template) return;
    g_rdoc->SetCaptureFilePathTemplate(path_template);
}

void rdoc_trigger_capture(void) {
    if (!g_rdoc || !g_rdoc->TriggerCapture) return;
    g_rdoc->TriggerCapture();
}

void rdoc_trigger_multi_frame_capture(uint32_t num_frames) {
    if (!g_rdoc || num_frames == 0u) return;
    if (g_rdoc->TriggerMultiFrameCapture) {
        g_rdoc->TriggerMultiFrameCapture(num_frames);
    } else if (g_rdoc->TriggerCapture) {
        g_rdoc->TriggerCapture();
    }
}

void rdoc_start_frame_capture(VkInstance instance, void *wnd_handle) {
    if (!g_rdoc || !g_rdoc->StartFrameCapture) return;
    g_rdoc->StartFrameCapture(vk_instance_dispatch_ptr(instance), wnd_handle);
}

bool rdoc_end_frame_capture(VkInstance instance, void *wnd_handle) {
    if (!g_rdoc || !g_rdoc->EndFrameCapture) return false;
    return g_rdoc->EndFrameCapture(vk_instance_dispatch_ptr(instance), wnd_handle) != 0u;
}

void rdoc_set_capture_title(const char *title) {
    if (!g_rdoc || !title || !*title) return;
    if (g_rdoc_api_ver >= eRENDERDOC_API_Version_1_6_0 && g_rdoc->SetCaptureTitle) {
        g_rdoc->SetCaptureTitle(title);
    }
}

uint32_t rdoc_get_num_captures(void) {
    if (!g_rdoc || !g_rdoc->GetNumCaptures) return 0u;
    return g_rdoc->GetNumCaptures();
}
