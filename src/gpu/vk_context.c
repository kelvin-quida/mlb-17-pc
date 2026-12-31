#include "gpu/vk_context.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "core/tracy_bridge.h"
#include "gpu/renderdoc_bridge.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <stdlib.h>
#include <string.h>

static bool has_layer(const VkLayerProperties *layers, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(layers[i].layerName, name) == 0) return true;
    }
    return false;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_messenger_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT *data,
    void *udata) {
    (void)types; (void)udata;
    const char *vuid = (data && data->pMessageIdName) ? data->pMessageIdName : "UNKNOWN";
    const char *msg = (data && data->pMessage) ? data->pMessage : "";
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        LOG_ERROR_MSG(LOG_CAT_VK, "[VVL-ERR][%s] %s", vuid, msg);
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        LOG_WARN_MSG(LOG_CAT_VK, "[VVL-WARN][%s] %s", vuid, msg);
    }
    diag_gpu_record_vk_validation((uint32_t)severity, vuid, msg);
    return VK_FALSE;
}

static const char *present_mode_str(VkPresentModeKHR m) {
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMMEDIATE";
    case VK_PRESENT_MODE_MAILBOX_KHR:      return "MAILBOX";
    case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
    default:                               return "OTHER";
    }
}

void vk_ctx_cmd_begin_label(const VkContext *ctx, VkCommandBuffer cmd, const char *name,
                            float r, float g, float b, float a) {
    if (!ctx || !ctx->pfn_begin_label || !cmd || !name) return;
    VkDebugUtilsLabelEXT lbl = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pLabelName = name,
        .color = { r, g, b, a }
    };
    ctx->pfn_begin_label(cmd, &lbl);
}

void vk_ctx_cmd_end_label(const VkContext *ctx, VkCommandBuffer cmd) {
    if (!ctx || !ctx->pfn_end_label || !cmd) return;
    ctx->pfn_end_label(cmd);
}

void vk_ctx_set_object_name(const VkContext *ctx, VkObjectType type, uint64_t handle,
                            const char *name) {
    if (!ctx || !ctx->pfn_set_obj_name || !ctx->device || handle == 0u || !name) return;
    VkDebugUtilsObjectNameInfoEXT info = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
        .objectType = type,
        .objectHandle = handle,
        .pObjectName = name
    };
    (void)ctx->pfn_set_obj_name(ctx->device, &info);
}

void vk_ctx_check_result(VkResult res, const char *op) {
    if (res == VK_SUCCESS) return;
    if (res == VK_ERROR_DEVICE_LOST) {
        LOG_FATAL_MSG(LOG_CAT_VK, "VK_ERROR_DEVICE_LOST during %s", op ? op : "unknown");
        prof_gpu_breadcrumb_dump(stderr, "VK_ERROR_DEVICE_LOST");
    } else {
        LOG_ERROR_MSG(LOG_CAT_VK, "Vulkan call %s failed: VkResult=%d", op ? op : "unknown", (int)res);
    }
}

static bool has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static uint32_t find_mem_type(VkPhysicalDevice phys, uint32_t type_bits, VkMemoryPropertyFlags req) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & req) == req)) {
            return i;
        }
    }
    return UINT32_MAX;
}

static bool create_swapchain_locked(VkContext *ctx, int fallback_w, int fallback_h) {
    if (!ctx || !ctx->device || !ctx->phys_device || !ctx->surface) return false;

    VkSurfaceCapabilitiesKHR scaps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx->phys_device, ctx->surface, &scaps);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        return false;
    }

    VkExtent2D extent = scaps.currentExtent;
    if (extent.width == UINT32_MAX) {
        uint32_t w = ctx->window_w > 0 ? ctx->window_w
                                       : (uint32_t)(fallback_w > 0 ? fallback_w : 1280);
        uint32_t h = ctx->window_h > 0 ? ctx->window_h
                                       : (uint32_t)(fallback_h > 0 ? fallback_h : 720);
        extent.width = w;
        extent.height = h;
        if (extent.width < scaps.minImageExtent.width) extent.width = scaps.minImageExtent.width;
        if (extent.width > scaps.maxImageExtent.width) extent.width = scaps.maxImageExtent.width;
        if (extent.height < scaps.minImageExtent.height) extent.height = scaps.minImageExtent.height;
        if (extent.height > scaps.maxImageExtent.height) extent.height = scaps.maxImageExtent.height;
    }
    if (extent.width == 0 || extent.height == 0) {
        return false;
    }

    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(ctx->phys_device, ctx->surface, &fmt_count, NULL);
    VkSurfaceFormatKHR *fmts = fmt_count
        ? (VkSurfaceFormatKHR *)calloc(fmt_count, sizeof(VkSurfaceFormatKHR))
        : NULL;
    if (fmts) vkGetPhysicalDeviceSurfaceFormatsKHR(ctx->phys_device, ctx->surface, &fmt_count, fmts);

    VkSurfaceFormatKHR chosen_fmt = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    if (fmts && fmt_count > 0) {
        chosen_fmt = fmts[0];
        bool found_srgb = false;
        for (uint32_t i = 0; i < fmt_count; ++i) {
            if (fmts[i].format == VK_FORMAT_B8G8R8A8_SRGB ||
                fmts[i].format == VK_FORMAT_R8G8B8A8_SRGB) {
                VkFormatProperties fp;
                vkGetPhysicalDeviceFormatProperties(ctx->phys_device, fmts[i].format, &fp);
                if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0u) {
                    chosen_fmt = fmts[i];
                    found_srgb = true;
                    break;
                }
            }
        }
        if (!found_srgb) {
            for (uint32_t i = 0; i < fmt_count; ++i) {
                if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
                    fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
                    chosen_fmt = fmts[i];
                    break;
                }
            }
        }
    }
    free(fmts);

    uint32_t img_count = scaps.minImageCount + 1u;
    if (scaps.maxImageCount > 0 && img_count > scaps.maxImageCount) {
        img_count = scaps.maxImageCount;
    }

    VkPresentModeKHR chosen_present = VK_PRESENT_MODE_FIFO_KHR;
    if (ctx->unlock_fps) {
        uint32_t pm_count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(ctx->phys_device, ctx->surface, &pm_count, NULL);
        VkPresentModeKHR *pms = pm_count
            ? (VkPresentModeKHR *)calloc(pm_count, sizeof(VkPresentModeKHR))
            : NULL;
        if (pms) {
            vkGetPhysicalDeviceSurfacePresentModesKHR(ctx->phys_device, ctx->surface, &pm_count, pms);
            static const VkPresentModeKHR k_prefs[] = {
                VK_PRESENT_MODE_IMMEDIATE_KHR,
                VK_PRESENT_MODE_MAILBOX_KHR,
                VK_PRESENT_MODE_FIFO_RELAXED_KHR,
                VK_PRESENT_MODE_FIFO_KHR
            };
            bool picked = false;
            for (size_t p = 0; p < sizeof(k_prefs) / sizeof(k_prefs[0]) && !picked; ++p) {
                for (uint32_t i = 0; i < pm_count; ++i) {
                    if (pms[i] == k_prefs[p]) {
                        chosen_present = k_prefs[p];
                        picked = true;
                        break;
                    }
                }
            }
            free(pms);
        }
    }

    VkSwapchainKHR old_swapchain = ctx->swapchain;
    VkSwapchainCreateInfoKHR swci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = ctx->surface,
        .minImageCount = img_count,
        .imageFormat = chosen_fmt.format,
        .imageColorSpace = chosen_fmt.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = scaps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = chosen_present,
        .clipped = VK_TRUE,
        .oldSwapchain = old_swapchain
    };
    LOG_INFO_MSG(LOG_CAT_VK, "Swapchain present mode: %s (unlock_fps=%d)",
                 present_mode_str(chosen_present), ctx->unlock_fps ? 1 : 0);
    VkSwapchainKHR new_swapchain = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(ctx->device, &swci, NULL, &new_swapchain);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateSwapchainKHR");
        return false;
    }

    uint32_t new_count = 0;
    vkGetSwapchainImagesKHR(ctx->device, new_swapchain, &new_count, NULL);
    VkImage *new_images = new_count ? (VkImage *)calloc(new_count, sizeof(VkImage)) : NULL;
    VkSemaphore *new_sems = new_count ? (VkSemaphore *)calloc(new_count, sizeof(VkSemaphore)) : NULL;
    if (new_count > 0 && (!new_images || !new_sems)) {
        free(new_images);
        free(new_sems);
        vkDestroySwapchainKHR(ctx->device, new_swapchain, NULL);
        return false;
    }
    if (new_images) {
        vkGetSwapchainImagesKHR(ctx->device, new_swapchain, &new_count, new_images);
    }
    VkSemaphoreCreateInfo sem_ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0; i < new_count; ++i) {
        VkResult sr = vkCreateSemaphore(ctx->device, &sem_ci, NULL, &new_sems[i]);
        if (sr != VK_SUCCESS) {
            for (uint32_t j = 0; j < i; ++j) {
                vkDestroySemaphore(ctx->device, new_sems[j], NULL);
            }
            free(new_sems);
            free(new_images);
            vkDestroySwapchainKHR(ctx->device, new_swapchain, NULL);
            vk_ctx_check_result(sr, "vkCreateSemaphore(render_done_sems)");
            return false;
        }
    }

    if (ctx->render_done_sems) {
        for (uint32_t i = 0; i < ctx->swapchain_image_count; ++i) {
            if (ctx->render_done_sems[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(ctx->device, ctx->render_done_sems[i], NULL);
            }
        }
        free(ctx->render_done_sems);
    }
    if (old_swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(ctx->device, old_swapchain, NULL);
    }
    free(ctx->swapchain_images);

    ctx->swapchain = new_swapchain;
    ctx->swapchain_format = chosen_fmt.format;
    ctx->swapchain_extent = extent;
    ctx->active_present_mode = swci.presentMode;
    ctx->swapchain_image_count = new_count;
    ctx->swapchain_images = new_images;
    ctx->render_done_sems = new_sems;
    diag_timing_set_present_mode(present_mode_str(swci.presentMode));
    if (old_swapchain != VK_NULL_HANDLE) {
        diag_gpu_record_vk_present(false, true);
    }
    return true;
}

static bool recreate_swapchain_locked(VkContext *ctx) {
    if (!ctx || !ctx->device || !ctx->surface) return false;
    (void)vkDeviceWaitIdle(ctx->device);
    ctx->resize_pending = 0;
    if (!create_swapchain_locked(ctx, (int)ctx->window_w, (int)ctx->window_h)) {
        ctx->resize_pending = 1;
        return false;
    }
    return true;
}

bool vk_ctx_init(VkContext *ctx, bool headless, const char *window_title, int width, int height) {
    return vk_ctx_init_ex(ctx, headless, window_title, width, height, NULL);
}

bool vk_ctx_init_ex(VkContext *ctx, bool headless, const char *window_title, int width, int height,
                    const VkContextOptions *opts) {
    if (!ctx) return false;
    memset(ctx, 0, sizeof(*ctx));
    ctx->headless = headless;
    ctx->unlock_fps = (opts && opts->unlock_fps);
    const char *env_unlock = getenv("MLB17_UNLOCK_FPS");
    if (env_unlock && strcmp(env_unlock, "1") == 0) ctx->unlock_fps = true;
    ctx->title_lock_init = plat_mutex_init(&ctx->title_lock);

    bool want_val = opts ? opts->enable_validation : false;
    bool want_gpu_val = opts ? opts->enable_gpu_assisted : false;
    bool want_dbg_utils = opts ? opts->enable_debug_utils : false;
    const char *env_val = getenv("MLB17_VK_VALIDATION");
    if (env_val && strcmp(env_val, "1") == 0) want_val = true;
    if (rdoc_is_available()) want_dbg_utils = true;
    if (want_val) want_dbg_utils = true;

    if (!headless) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
            LOG_ERROR_MSG(LOG_CAT_VK, "SDL_Init failed: %s", SDL_GetError());
            return false;
        }
        ctx->sdl_initialized = true;
        ctx->sdl_window = SDL_CreateWindow(window_title ? window_title : "MLB17",
                                           width > 0 ? width : 1280,
                                           height > 0 ? height : 720,
                                           SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!ctx->sdl_window) {
            LOG_ERROR_MSG(LOG_CAT_VK, "SDL_CreateWindow failed: %s", SDL_GetError());
            vk_ctx_destroy(ctx);
            return false;
        }
#if SDL_VERSION_ATLEAST(3, 4, 0)
        const char *env_icon = getenv("MLB17_WINDOW_ICON");
        if (env_icon && env_icon[0] != '\0') {
            SDL_Surface *icon = SDL_LoadPNG(env_icon);
            if (icon) {
                (void)SDL_SetWindowIcon((SDL_Window *)ctx->sdl_window, icon);
                SDL_DestroySurface(icon);
            }
        }
#endif
        int gp_count = 0;
        SDL_JoystickID *gp_ids = SDL_GetGamepads(&gp_count);
        if (gp_ids && gp_count > 0) {
            ctx->sdl_gamepad = SDL_OpenGamepad(gp_ids[0]);
            if (ctx->sdl_gamepad) {
                LOG_INFO_MSG(LOG_CAT_VK, "Opened SDL3 gamepad: %s",
                             SDL_GetGamepadName((SDL_Gamepad *)ctx->sdl_gamepad));
            }
        }
        if (gp_ids) SDL_free(gp_ids);
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "mlb17_compat",
        .applicationVersion = VK_MAKE_VERSION(0, 1, 0),
        .pEngineName = "mlb17_compat",
        .engineVersion = VK_MAKE_VERSION(0, 1, 0),
        .apiVersion = VK_API_VERSION_1_3
    };

    const char *inst_exts[16];
    uint32_t inst_ext_count = 0;
    if (!headless) {
        Uint32 sdl_count = 0;
        const char *const *sdl_exts = SDL_Vulkan_GetInstanceExtensions(&sdl_count);
        for (Uint32 i = 0; i < sdl_count && inst_ext_count < 16; ++i) {
            inst_exts[inst_ext_count++] = sdl_exts[i];
        }
    }

    uint32_t avail_ext_count = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &avail_ext_count, NULL);
    VkExtensionProperties *avail_exts = avail_ext_count
        ? (VkExtensionProperties *)calloc(avail_ext_count, sizeof(VkExtensionProperties))
        : NULL;
    if (avail_exts) vkEnumerateInstanceExtensionProperties(NULL, &avail_ext_count, avail_exts);
    bool has_dbg_utils_ext = avail_exts && has_ext(avail_exts, avail_ext_count, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    free(avail_exts);

    if (want_dbg_utils && has_dbg_utils_ext && inst_ext_count < 16) {
        inst_exts[inst_ext_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        ctx->caps.has_debug_utils = true;
    }

    const char *inst_layers[4];
    uint32_t inst_layer_count = 0;
    if (want_val) {
        uint32_t avail_layer_count = 0;
        vkEnumerateInstanceLayerProperties(&avail_layer_count, NULL);
        VkLayerProperties *avail_layers = avail_layer_count
            ? (VkLayerProperties *)calloc(avail_layer_count, sizeof(VkLayerProperties))
            : NULL;
        if (avail_layers) vkEnumerateInstanceLayerProperties(&avail_layer_count, avail_layers);
        if (avail_layers && has_layer(avail_layers, avail_layer_count, "VK_LAYER_KHRONOS_validation")) {
            inst_layers[inst_layer_count++] = "VK_LAYER_KHRONOS_validation";
            ctx->caps.validation_enabled = true;
            LOG_INFO_MSG(LOG_CAT_VK, "Enabling VK_LAYER_KHRONOS_validation (gpu_assisted=%d)",
                         want_gpu_val ? 1 : 0);
        } else {
            LOG_WARN_MSG(LOG_CAT_VK, "VK_LAYER_KHRONOS_validation requested but not available");
        }
        free(avail_layers);
    }

    VkValidationFeatureEnableEXT val_enables[2];
    uint32_t val_enable_count = 0;
    if (ctx->caps.validation_enabled && want_gpu_val) {
        val_enables[val_enable_count++] = VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT;
        val_enables[val_enable_count++] = VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT;
    }
    VkValidationFeaturesEXT val_features = {
        .sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        .enabledValidationFeatureCount = val_enable_count,
        .pEnabledValidationFeatures = val_enables
    };
    VkDebugUtilsMessengerCreateInfoEXT dbg_ci = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .pNext = (val_enable_count > 0) ? (void *)&val_features : NULL,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = vk_debug_messenger_cb
    };

    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = ctx->caps.has_debug_utils ? (void *)&dbg_ci : NULL,
        .pApplicationInfo = &app,
        .enabledLayerCount = inst_layer_count,
        .ppEnabledLayerNames = inst_layers,
        .enabledExtensionCount = inst_ext_count,
        .ppEnabledExtensionNames = inst_exts
    };

    VkResult r = vkCreateInstance(&ici, NULL, &ctx->instance);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateInstance");
        vk_ctx_destroy(ctx);
        return false;
    }

    if (ctx->caps.has_debug_utils) {
        PFN_vkCreateDebugUtilsMessengerEXT pfn_create =
            (PFN_vkCreateDebugUtilsMessengerEXT)(void *)vkGetInstanceProcAddr(
                ctx->instance, "vkCreateDebugUtilsMessengerEXT");
        if (pfn_create) {
            (void)pfn_create(ctx->instance, &dbg_ci, NULL, &ctx->debug_messenger);
        }
        ctx->pfn_begin_label = (PFN_vkCmdBeginDebugUtilsLabelEXT)(void *)vkGetInstanceProcAddr(
            ctx->instance, "vkCmdBeginDebugUtilsLabelEXT");
        ctx->pfn_end_label = (PFN_vkCmdEndDebugUtilsLabelEXT)(void *)vkGetInstanceProcAddr(
            ctx->instance, "vkCmdEndDebugUtilsLabelEXT");
        ctx->pfn_set_obj_name = (PFN_vkSetDebugUtilsObjectNameEXT)(void *)vkGetInstanceProcAddr(
            ctx->instance, "vkSetDebugUtilsObjectNameEXT");
    }

    if (!headless) {
        if (!SDL_Vulkan_CreateSurface((SDL_Window *)ctx->sdl_window, ctx->instance,
                                      NULL, &ctx->surface)) {
            LOG_ERROR_MSG(LOG_CAT_VK, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            vk_ctx_destroy(ctx);
            return false;
        }
    }

    uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(ctx->instance, &dev_count, NULL);
    if (dev_count == 0) {
        LOG_ERROR_MSG(LOG_CAT_VK, "No Vulkan physical devices found");
        vk_ctx_destroy(ctx);
        return false;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(VkPhysicalDevice));
    vkEnumeratePhysicalDevices(ctx->instance, &dev_count, devs);

    /* Prefer discrete GPU */
    VkPhysicalDevice chosen = devs[0];
    for (uint32_t i = 0; i < dev_count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            chosen = devs[i];
            break;
        }
    }
    free(devs);
    ctx->phys_device = chosen;

    /* Query capabilities */
    VkPhysicalDeviceSubgroupProperties sg = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &sg
    };
    vkGetPhysicalDeviceProperties2(chosen, &p2);

    strncpy(ctx->caps.device_name, p2.properties.deviceName, sizeof(ctx->caps.device_name) - 1);
    ctx->caps.vendor_id = p2.properties.vendorID;
    ctx->caps.device_id = p2.properties.deviceID;
    ctx->caps.api_version = p2.properties.apiVersion;
    ctx->caps.subgroup_size = sg.subgroupSize;
    ctx->caps.has_subgroup_quad = ((sg.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) != 0u);
    ctx->caps.has_subgroup_shuffle = ((sg.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) != 0u);
    ctx->caps.max_sampler_anisotropy = p2.properties.limits.maxSamplerAnisotropy;
    ctx->caps.max_compute_shared_mem = p2.properties.limits.maxComputeSharedMemorySize
        ? p2.properties.limits.maxComputeSharedMemorySize : 32768u;
    ctx->caps.max_compute_wg_invocations = p2.properties.limits.maxComputeWorkGroupInvocations
        ? p2.properties.limits.maxComputeWorkGroupInvocations : 1024u;
    ctx->caps.max_image_array_layers = p2.properties.limits.maxImageArrayLayers
        ? p2.properties.limits.maxImageArrayLayers : 256u;
    for (uint32_t i = 0; i < 3u; ++i) {
        static const uint32_t kDefWgSize[3] = { 1024u, 1024u, 64u };
        ctx->caps.max_compute_wg_size[i] = p2.properties.limits.maxComputeWorkGroupSize[i]
            ? p2.properties.limits.maxComputeWorkGroupSize[i] : kDefWgSize[i];
        ctx->caps.max_compute_wg_count[i] = p2.properties.limits.maxComputeWorkGroupCount[i]
            ? p2.properties.limits.maxComputeWorkGroupCount[i] : 65535u;
    }
    ctx->caps.timestamp_period_ns = p2.properties.limits.timestampPeriod;
    ctx->caps.min_ssbo_offset_align = (uint64_t)p2.properties.limits.minStorageBufferOffsetAlignment;
    if (ctx->caps.min_ssbo_offset_align == 0u) ctx->caps.min_ssbo_offset_align = 256u;

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(chosen, &mp);
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            ctx->caps.vram_bytes += mp.memoryHeaps[i].size;
        }
    }

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(chosen, NULL, &ext_count, NULL);
    VkExtensionProperties *exts = ext_count
        ? (VkExtensionProperties *)calloc(ext_count, sizeof(VkExtensionProperties))
        : NULL;
    if (exts) vkEnumerateDeviceExtensionProperties(chosen, NULL, &ext_count, exts);

    ctx->caps.has_external_memory_host = has_ext(exts, ext_count, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    ctx->caps.has_push_descriptor = has_ext(exts, ext_count, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ctx->caps.has_amd_buffer_marker = has_ext(exts, ext_count, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    ctx->caps.has_nv_checkpoints = has_ext(exts, ext_count, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
#ifdef VK_EXT_ROBUSTNESS_2_EXTENSION_NAME
    ctx->caps.has_robustness2 = has_ext(exts, ext_count, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
#endif
    ctx->caps.has_extended_dynamic_state = (p2.properties.apiVersion >= VK_API_VERSION_1_3) ||
                                           has_ext(exts, ext_count, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    ctx->caps.has_dynamic_rendering = (p2.properties.apiVersion >= VK_API_VERSION_1_3) ||
                                      has_ext(exts, ext_count, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    free(exts);

    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES
    };
#ifdef VK_EXT_ROBUSTNESS_2_EXTENSION_NAME
    VkPhysicalDeviceRobustness2FeaturesEXT f_rob2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT
    };
    if (ctx->caps.has_robustness2) {
        f13.pNext = &f_rob2;
    }
#endif
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12
    };
    vkGetPhysicalDeviceFeatures2(chosen, &f2);
    ctx->caps.has_buffer_device_address = (f12.bufferDeviceAddress == VK_TRUE);
    ctx->caps.has_geometry_shader = (f2.features.geometryShader == VK_TRUE);
    ctx->caps.has_independent_blend = (f2.features.independentBlend == VK_TRUE);
    ctx->caps.has_dual_src_blend = (f2.features.dualSrcBlend == VK_TRUE);
    ctx->caps.has_sampler_anisotropy = (f2.features.samplerAnisotropy == VK_TRUE);
    ctx->caps.has_depth_bias_clamp = (f2.features.depthBiasClamp == VK_TRUE);
    ctx->caps.has_logic_op = (f2.features.logicOp == VK_TRUE);
    ctx->caps.has_fill_mode_non_solid = (f2.features.fillModeNonSolid == VK_TRUE);
    ctx->caps.has_shader_clip_distance = (f2.features.shaderClipDistance == VK_TRUE);
    ctx->caps.has_bc_compression = (f2.features.textureCompressionBC == VK_TRUE);
    ctx->caps.has_depth_clamp = (f2.features.depthClamp == VK_TRUE);
    ctx->caps.has_large_points = (f2.features.largePoints == VK_TRUE);
    ctx->caps.has_storage_img_write_no_fmt = (f2.features.shaderStorageImageWriteWithoutFormat == VK_TRUE);
    ctx->caps.has_fragment_stores_atomics = (f2.features.fragmentStoresAndAtomics == VK_TRUE);
    ctx->caps.has_vertex_stores_atomics = (f2.features.vertexPipelineStoresAndAtomics == VK_TRUE);
    ctx->caps.has_image_gather_ext = (f2.features.shaderImageGatherExtended == VK_TRUE);
    ctx->caps.has_robust_buffer_access = (f2.features.robustBufferAccess == VK_TRUE);
    ctx->caps.has_robust_image_access = (f13.robustImageAccess == VK_TRUE);
#ifdef VK_EXT_ROBUSTNESS_2_EXTENSION_NAME
    if (ctx->caps.has_robustness2) {
        ctx->caps.has_robust_buffer_access2 = (f_rob2.robustBufferAccess2 == VK_TRUE);
        ctx->caps.has_robust_image_access2 = (f_rob2.robustImageAccess2 == VK_TRUE);
    }
#endif
    ctx->caps.dynamic_rendering_enabled = (f13.dynamicRendering == VK_TRUE);

    /* Find queue family (prefer graphics+compute[+present] even in headless mode) */
    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, NULL);
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, qfs);
    uint32_t family = UINT32_MAX;
    uint32_t ts_bits = 0;
    for (uint32_t i = 0; i < qf_count; ++i) {
        VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        if ((qfs[i].queueFlags & need) != need) continue;
        if (!headless && ctx->surface != VK_NULL_HANDLE) {
            VkBool32 present_ok = VK_FALSE;
            (void)vkGetPhysicalDeviceSurfaceSupportKHR(chosen, i, ctx->surface, &present_ok);
            if (!present_ok) continue;
        }
        family = i;
        ts_bits = qfs[i].timestampValidBits;
        break;
    }
    if (family == UINT32_MAX && headless) {
        for (uint32_t i = 0; i < qf_count; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                family = i;
                ts_bits = qfs[i].timestampValidBits;
                break;
            }
        }
    }
    free(qfs);
    if (family == UINT32_MAX) {
        LOG_ERROR_MSG(LOG_CAT_VK, "No suitable queue family found");
        vk_ctx_destroy(ctx);
        return false;
    }
    ctx->compute_family = family;
    ctx->caps.queue_timestamp_valid_bits = ts_bits;

    const char *dev_exts[8];
    uint32_t dev_ext_count = 0;
    if (!headless) {
        dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    }

    VkPhysicalDeviceVulkan13Features en_f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .robustImageAccess = ctx->caps.has_robust_image_access ? VK_TRUE : VK_FALSE,
        .dynamicRendering = ctx->caps.dynamic_rendering_enabled ? VK_TRUE : VK_FALSE
    };
#ifdef VK_EXT_ROBUSTNESS_2_EXTENSION_NAME
    VkPhysicalDeviceRobustness2FeaturesEXT en_rob2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .robustBufferAccess2 = ctx->caps.has_robust_buffer_access2 ? VK_TRUE : VK_FALSE,
        .robustImageAccess2 = ctx->caps.has_robust_image_access2 ? VK_TRUE : VK_FALSE,
        .nullDescriptor = VK_FALSE
    };
    if (ctx->caps.has_robustness2 &&
        (ctx->caps.has_robust_buffer_access2 || ctx->caps.has_robust_image_access2)) {
        dev_exts[dev_ext_count++] = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        en_f13.pNext = &en_rob2;
    }
#endif
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (ctx->caps.has_amd_buffer_marker) {
        dev_exts[dev_ext_count++] = VK_AMD_BUFFER_MARKER_EXTENSION_NAME;
    }
#endif
    VkPhysicalDeviceFeatures en_feats = {
        .robustBufferAccess = ctx->caps.has_robust_buffer_access ? VK_TRUE : VK_FALSE,
        .geometryShader = ctx->caps.has_geometry_shader ? VK_TRUE : VK_FALSE,
        .independentBlend = ctx->caps.has_independent_blend ? VK_TRUE : VK_FALSE,
        .dualSrcBlend = ctx->caps.has_dual_src_blend ? VK_TRUE : VK_FALSE,
        .samplerAnisotropy = ctx->caps.has_sampler_anisotropy ? VK_TRUE : VK_FALSE,
        .depthBiasClamp = ctx->caps.has_depth_bias_clamp ? VK_TRUE : VK_FALSE,
        .logicOp = ctx->caps.has_logic_op ? VK_TRUE : VK_FALSE,
        .fillModeNonSolid = ctx->caps.has_fill_mode_non_solid ? VK_TRUE : VK_FALSE,
        .shaderClipDistance = ctx->caps.has_shader_clip_distance ? VK_TRUE : VK_FALSE,
        .textureCompressionBC = ctx->caps.has_bc_compression ? VK_TRUE : VK_FALSE,
        .depthClamp = ctx->caps.has_depth_clamp ? VK_TRUE : VK_FALSE,
        .largePoints = ctx->caps.has_large_points ? VK_TRUE : VK_FALSE,
        .shaderStorageImageWriteWithoutFormat = ctx->caps.has_storage_img_write_no_fmt ? VK_TRUE : VK_FALSE,
        .fragmentStoresAndAtomics = ctx->caps.has_fragment_stores_atomics ? VK_TRUE : VK_FALSE,
        .vertexPipelineStoresAndAtomics = ctx->caps.has_vertex_stores_atomics ? VK_TRUE : VK_FALSE,
        .shaderImageGatherExtended = ctx->caps.has_image_gather_ext ? VK_TRUE : VK_FALSE
    };

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &prio
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &en_f13,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = dev_ext_count,
        .ppEnabledExtensionNames = dev_exts,
        .pEnabledFeatures = &en_feats
    };
    r = vkCreateDevice(chosen, &dci, NULL, &ctx->device);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateDevice");
        vk_ctx_destroy(ctx);
        return false;
    }
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (ctx->caps.has_amd_buffer_marker) {
        ctx->pfn_write_buffer_marker =
            (PFN_vkCmdWriteBufferMarkerAMD)(void *)vkGetDeviceProcAddr(
                ctx->device, "vkCmdWriteBufferMarkerAMD");
    }
#endif
    LOG_INFO_MSG(LOG_CAT_VK,
                 "Robustness: buf=%d img=%d rob2(buf=%d img=%d) amd_marker=%d",
                 ctx->caps.has_robust_buffer_access ? 1 : 0,
                 ctx->caps.has_robust_image_access ? 1 : 0,
                 ctx->caps.has_robust_buffer_access2 ? 1 : 0,
                 ctx->caps.has_robust_image_access2 ? 1 : 0,
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
                 ctx->pfn_write_buffer_marker ? 1 : 0
#else
                 0
#endif
    );
    ctx->queue_lock_init = plat_mutex_init(&ctx->queue_lock);
    vkGetDeviceQueue(ctx->device, family, 0, &ctx->compute_queue);

    if (!headless && ctx->surface != VK_NULL_HANDLE) {
        ctx->window_w = (uint32_t)(width > 0 ? width : 1280);
        ctx->window_h = (uint32_t)(height > 0 ? height : 720);
        ctx->resize_pending = 0;
        if (!create_swapchain_locked(ctx, width, height)) {
            vk_ctx_destroy(ctx);
            return false;
        }

        VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT
        };
        (void)vkCreateSemaphore(ctx->device, &sci, NULL, &ctx->img_avail_sem);
        (void)vkCreateFence(ctx->device, &fci, NULL, &ctx->present_fence);
    }

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = family
    };
    r = vkCreateCommandPool(ctx->device, &cpci, NULL, &ctx->cmd_pool);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateCommandPool");
        vk_ctx_destroy(ctx);
        return false;
    }

    if (ctx->caps.queue_timestamp_valid_bits > 0u) {
        VkQueryPoolCreateInfo qpci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = 256
        };
        (void)vkCreateQueryPool(ctx->device, &qpci, NULL, &ctx->query_pool);
    }

    VkPipelineCacheCreateInfo pcci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
    };
    (void)vkCreatePipelineCache(ctx->device, &pcci, NULL, &ctx->pipeline_cache);

    LOG_INFO_MSG(LOG_CAT_VK,
                 "GPU: %s (vendor=0x%04x dev=0x%04x vk=%u.%u.%u sg=%u vram=%llu MiB dyn=%d ext_host=%d bda=%d amd_bm=%d)",
                 ctx->caps.device_name, ctx->caps.vendor_id, ctx->caps.device_id,
                 VK_API_VERSION_MAJOR(ctx->caps.api_version),
                 VK_API_VERSION_MINOR(ctx->caps.api_version),
                 VK_API_VERSION_PATCH(ctx->caps.api_version),
                 ctx->caps.subgroup_size,
                 (unsigned long long)(ctx->caps.vram_bytes / (1024ULL * 1024ULL)),
                 ctx->caps.has_dynamic_rendering ? 1 : 0,
                 ctx->caps.has_external_memory_host ? 1 : 0,
                 ctx->caps.has_buffer_device_address ? 1 : 0,
                 ctx->caps.has_amd_buffer_marker ? 1 : 0);

    ctx->initialized = true;
    return true;
}

bool vk_ctx_load_pipeline_cache(VkContext *ctx, const char *path) {
    if (!ctx || !ctx->device || !path || path[0] == '\0') return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 256L * 1024L * 1024L) { fclose(fp); return false; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return false; }
    void *data = malloc((size_t)sz);
    if (!data) { fclose(fp); return false; }
    size_t got = fread(data, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) { free(data); return false; }

    VkPipelineCacheCreateInfo pcci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = got,
        .pInitialData = data
    };
    VkPipelineCache loaded = VK_NULL_HANDLE;
    VkResult r = vkCreatePipelineCache(ctx->device, &pcci, NULL, &loaded);
    free(data);
    if (r != VK_SUCCESS || loaded == VK_NULL_HANDLE) {
        LOG_WARN_MSG(LOG_CAT_VK, "Failed to load pipeline cache from %s (rc=%d)", path, (int)r);
        return false;
    }
    if (ctx->pipeline_cache != VK_NULL_HANDLE) {
        vkDestroyPipelineCache(ctx->device, ctx->pipeline_cache, NULL);
    }
    ctx->pipeline_cache = loaded;
    LOG_INFO_MSG(LOG_CAT_VK, "Loaded VkPipelineCache (%zu bytes) from %s", got, path);
    return true;
}

bool vk_ctx_save_pipeline_cache(VkContext *ctx, const char *path) {
    if (!ctx || !ctx->device || ctx->pipeline_cache == VK_NULL_HANDLE || !path || path[0] == '\0') {
        return false;
    }
    size_t sz = 0;
    VkResult r = vkGetPipelineCacheData(ctx->device, ctx->pipeline_cache, &sz, NULL);
    if (r != VK_SUCCESS || sz == 0) return false;
    void *data = malloc(sz);
    if (!data) return false;
    r = vkGetPipelineCacheData(ctx->device, ctx->pipeline_cache, &sz, data);
    if (r != VK_SUCCESS || sz == 0) { free(data); return false; }

    char tmp_path[1024];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    const char *write_path = (n > 0 && (size_t)n < sizeof(tmp_path)) ? tmp_path : path;
    FILE *fp = fopen(write_path, "wb");
    if (!fp) { free(data); return false; }
    size_t put = fwrite(data, 1, sz, fp);
    int c_rc = fclose(fp);
    free(data);
    if (put != sz || c_rc != 0) {
        if (write_path != path) remove(write_path);
        return false;
    }
    if (write_path != path) {
        remove(path);
        if (rename(write_path, path) != 0) {
            remove(write_path);
            return false;
        }
    }
    LOG_INFO_MSG(LOG_CAT_VK, "Saved VkPipelineCache (%zu bytes) to %s", sz, path);
    return true;
}

void vk_ctx_destroy(VkContext *ctx) {
    if (!ctx) return;
    if (ctx->device) {
        vkDeviceWaitIdle(ctx->device);
        if (ctx->staging_buf) {
            if (ctx->staging_mapped) vkUnmapMemory(ctx->device, ctx->staging_mem);
            vkDestroyBuffer(ctx->device, ctx->staging_buf, NULL);
        }
        if (ctx->staging_mem) vkFreeMemory(ctx->device, ctx->staging_mem, NULL);
        if (ctx->present_fence) vkDestroyFence(ctx->device, ctx->present_fence, NULL);
        if (ctx->render_done_sems) {
            for (uint32_t i = 0; i < ctx->swapchain_image_count; ++i) {
                if (ctx->render_done_sems[i] != VK_NULL_HANDLE) {
                    vkDestroySemaphore(ctx->device, ctx->render_done_sems[i], NULL);
                }
            }
            free(ctx->render_done_sems);
        }
        if (ctx->img_avail_sem) vkDestroySemaphore(ctx->device, ctx->img_avail_sem, NULL);
        free(ctx->swapchain_images);
        if (ctx->swapchain) vkDestroySwapchainKHR(ctx->device, ctx->swapchain, NULL);
        if (ctx->pipeline_cache) vkDestroyPipelineCache(ctx->device, ctx->pipeline_cache, NULL);
        if (ctx->query_pool) vkDestroyQueryPool(ctx->device, ctx->query_pool, NULL);
        if (ctx->cmd_pool) vkDestroyCommandPool(ctx->device, ctx->cmd_pool, NULL);
        vkDestroyDevice(ctx->device, NULL);
    }
    if (ctx->queue_lock_init) plat_mutex_destroy(&ctx->queue_lock);
    if (ctx->title_lock_init) plat_mutex_destroy(&ctx->title_lock);
    if (ctx->surface && ctx->instance) {
        vkDestroySurfaceKHR(ctx->instance, ctx->surface, NULL);
    }
    if (ctx->debug_messenger && ctx->instance) {
        PFN_vkDestroyDebugUtilsMessengerEXT pfn_destroy =
            (PFN_vkDestroyDebugUtilsMessengerEXT)(void *)vkGetInstanceProcAddr(
                ctx->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (pfn_destroy) {
            pfn_destroy(ctx->instance, ctx->debug_messenger, NULL);
        }
    }
    if (ctx->instance) vkDestroyInstance(ctx->instance, NULL);
    if (ctx->sdl_gamepad) {
        SDL_CloseGamepad((SDL_Gamepad *)ctx->sdl_gamepad);
        ctx->sdl_gamepad = NULL;
    }
    if (ctx->sdl_window) SDL_DestroyWindow((SDL_Window *)ctx->sdl_window);
    if (ctx->sdl_initialized) SDL_Quit();
    memset(ctx, 0, sizeof(*ctx));
}

static void handle_sdl_event(VkContext *ctx, const SDL_Event *ev) {
    if (ev->type == SDL_EVENT_QUIT) {
        ctx->quit_requested = true;
    } else if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.key == SDLK_ESCAPE) {
        ctx->quit_requested = true;
    } else if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.key == SDLK_F12) {
        ctx->rdoc_capture_requested = 1;
        LOG_INFO_MSG(LOG_CAT_VK, "RenderDoc capture requested via F12");
    } else if (ev->type == SDL_EVENT_WINDOW_RESIZED ||
               ev->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
               ev->type == SDL_EVENT_WINDOW_MAXIMIZED ||
               ev->type == SDL_EVENT_WINDOW_RESTORED) {
        if (ctx->sdl_window) {
            int pw = 0, ph = 0;
            SDL_GetWindowSizeInPixels((SDL_Window *)ctx->sdl_window, &pw, &ph);
            if (pw > 0 && ph > 0) {
                ctx->window_w = (uint32_t)pw;
                ctx->window_h = (uint32_t)ph;
            }
        }
        ctx->resize_pending = 1;
    } else if (ev->type == SDL_EVENT_GAMEPAD_ADDED && !ctx->sdl_gamepad) {
        ctx->sdl_gamepad = SDL_OpenGamepad(ev->gdevice.which);
        if (ctx->sdl_gamepad) {
            LOG_INFO_MSG(LOG_CAT_VK, "Gamepad connected: %s",
                         SDL_GetGamepadName((SDL_Gamepad *)ctx->sdl_gamepad));
        }
    } else if (ev->type == SDL_EVENT_GAMEPAD_REMOVED && ctx->sdl_gamepad) {
        SDL_Gamepad *cur = (SDL_Gamepad *)ctx->sdl_gamepad;
        if (SDL_GetGamepadID(cur) == ev->gdevice.which) {
            SDL_CloseGamepad(cur);
            ctx->sdl_gamepad = NULL;
        }
    }
}

static void apply_pending_title(VkContext *ctx) {
    if (!ctx || !ctx->sdl_initialized || ctx->headless || !ctx->sdl_window || !ctx->title_dirty) {
        return;
    }
    char buf[160];
    if (ctx->title_lock_init) plat_mutex_lock(&ctx->title_lock);
    strncpy(buf, ctx->pending_title, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    ctx->title_dirty = 0;
    if (ctx->title_lock_init) plat_mutex_unlock(&ctx->title_lock);
    if (buf[0] != '\0') {
        SDL_SetWindowTitle((SDL_Window *)ctx->sdl_window, buf);
    }
}

void vk_ctx_set_window_title(VkContext *ctx, const char *title) {
    if (!ctx || ctx->headless || !ctx->sdl_window || !title) return;
    if (ctx->title_lock_init) plat_mutex_lock(&ctx->title_lock);
    strncpy(ctx->pending_title, title, sizeof(ctx->pending_title) - 1);
    ctx->pending_title[sizeof(ctx->pending_title) - 1] = '\0';
    ctx->title_dirty = 1;
    if (ctx->title_lock_init) plat_mutex_unlock(&ctx->title_lock);
}

bool vk_ctx_poll_events(VkContext *ctx) {
    if (!ctx || !ctx->sdl_initialized) return true;
    apply_pending_title(ctx);
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        handle_sdl_event(ctx, &ev);
    }
    return !ctx->quit_requested;
}

bool vk_ctx_wait_events(VkContext *ctx, int timeout_ms) {
    if (!ctx || !ctx->sdl_initialized) return true;
    apply_pending_title(ctx);
    SDL_Event ev;
    if (SDL_WaitEventTimeout(&ev, timeout_ms)) {
        handle_sdl_event(ctx, &ev);
        while (SDL_PollEvent(&ev)) {
            handle_sdl_event(ctx, &ev);
        }
    }
    return !ctx->quit_requested;
}

static uint8_t map_sdl_axis_u8(Sint16 v) {
    if (v > -4096 && v < 4096) return 128u;
    int scaled = ((int)v + 32768) >> 8;
    if (scaled < 0) scaled = 0;
    if (scaled > 255) scaled = 255;
    return (uint8_t)scaled;
}

static uint8_t map_sdl_trigger_u8(Sint16 v) {
    if (v <= 0) return 0u;
    int scaled = (int)v >> 7;
    if (scaled > 255) scaled = 255;
    return (uint8_t)scaled;
}

void vk_ctx_poll_pad_state(VkContext *ctx, VkPadState *out) {
    if (!out) return;
    out->buttons = 0u;
    out->lx = 128u; out->ly = 128u;
    out->rx = 128u; out->ry = 128u;
    out->l2 = 0u; out->r2 = 0u;
    if (!ctx || !ctx->sdl_initialized) return;

    int numkeys = 0;
    const bool *keys = SDL_GetKeyboardState(&numkeys);
    if (keys && numkeys > 0) {
        #define KEY_DOWN(sc) ((sc) < numkeys && keys[(sc)])
        if (KEY_DOWN(SDL_SCANCODE_RETURN) || KEY_DOWN(SDL_SCANCODE_SPACE) || KEY_DOWN(SDL_SCANCODE_Z)) {
            out->buttons |= 0x00004000u; /* Cross */
        }
        if (KEY_DOWN(SDL_SCANCODE_BACKSPACE) || KEY_DOWN(SDL_SCANCODE_X)) {
            out->buttons |= 0x00002000u; /* Circle */
        }
        if (KEY_DOWN(SDL_SCANCODE_C)) out->buttons |= 0x00008000u; /* Square */
        if (KEY_DOWN(SDL_SCANCODE_V)) out->buttons |= 0x00001000u; /* Triangle */
        if (KEY_DOWN(SDL_SCANCODE_TAB) || KEY_DOWN(SDL_SCANCODE_P)) {
            out->buttons |= 0x00000008u; /* Options */
        }
        if (KEY_DOWN(SDL_SCANCODE_T)) out->buttons |= 0x00100000u; /* Touchpad */
        if (KEY_DOWN(SDL_SCANCODE_UP))    out->buttons |= 0x00000010u; /* D-Up */
        if (KEY_DOWN(SDL_SCANCODE_RIGHT)) out->buttons |= 0x00000020u; /* D-Right */
        if (KEY_DOWN(SDL_SCANCODE_DOWN))  out->buttons |= 0x00000040u; /* D-Down */
        if (KEY_DOWN(SDL_SCANCODE_LEFT))  out->buttons |= 0x00000080u; /* D-Left */
        if (KEY_DOWN(SDL_SCANCODE_Q))     out->buttons |= 0x00000400u; /* L1 */
        if (KEY_DOWN(SDL_SCANCODE_E))     out->buttons |= 0x00000800u; /* R1 */
        if (KEY_DOWN(SDL_SCANCODE_1)) { out->buttons |= 0x00000100u; out->l2 = 255u; } /* L2 */
        if (KEY_DOWN(SDL_SCANCODE_3)) { out->buttons |= 0x00000200u; out->r2 = 255u; } /* R2 */
        if (KEY_DOWN(SDL_SCANCODE_W)) out->ly = 0u;
        if (KEY_DOWN(SDL_SCANCODE_S)) out->ly = 255u;
        if (KEY_DOWN(SDL_SCANCODE_A)) out->lx = 0u;
        if (KEY_DOWN(SDL_SCANCODE_D)) out->lx = 255u;
        #undef KEY_DOWN
    }

    if (ctx->sdl_gamepad) {
        SDL_Gamepad *gp = (SDL_Gamepad *)ctx->sdl_gamepad;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH))          out->buttons |= 0x00004000u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST))           out->buttons |= 0x00002000u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_WEST))           out->buttons |= 0x00008000u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_NORTH))          out->buttons |= 0x00001000u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START))          out->buttons |= 0x00000008u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP))        out->buttons |= 0x00000010u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     out->buttons |= 0x00000020u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      out->buttons |= 0x00000040u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      out->buttons |= 0x00000080u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  out->buttons |= 0x00000400u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) out->buttons |= 0x00000800u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK))     out->buttons |= 0x00000002u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    out->buttons |= 0x00000004u;
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_TOUCHPAD) || SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK)) out->buttons |= 0x00100000u;

        uint8_t glx = map_sdl_axis_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX));
        uint8_t gly = map_sdl_axis_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));
        uint8_t grx = map_sdl_axis_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX));
        uint8_t gry = map_sdl_axis_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY));
        if (glx != 128u) out->lx = glx;
        if (gly != 128u) out->ly = gly;
        if (grx != 128u) out->rx = grx;
        if (gry != 128u) out->ry = gry;

        uint8_t gl2 = map_sdl_trigger_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        uint8_t gr2 = map_sdl_trigger_u8(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        if (gl2 > out->l2) out->l2 = gl2;
        if (gr2 > out->r2) out->r2 = gr2;
        if (gl2 > 32u) out->buttons |= 0x00000100u;
        if (gr2 > 32u) out->buttons |= 0x00000200u;
    }
}

static bool ensure_staging_buffer(VkContext *ctx, VkDeviceSize needed) {
    if (ctx->staging_buf != VK_NULL_HANDLE && ctx->staging_size >= needed) return true;
    if (ctx->staging_buf) {
        if (ctx->staging_mapped) {
            vkUnmapMemory(ctx->device, ctx->staging_mem);
            ctx->staging_mapped = NULL;
        }
        vkDestroyBuffer(ctx->device, ctx->staging_buf, NULL);
        vkFreeMemory(ctx->device, ctx->staging_mem, NULL);
        ctx->staging_buf = VK_NULL_HANDLE;
        ctx->staging_mem = VK_NULL_HANDLE;
        ctx->staging_size = 0;
    }

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = needed,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    if (vkCreateBuffer(ctx->device, &bci, NULL, &ctx->staging_buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(ctx->device, ctx->staging_buf, &req);
    uint32_t mtype = find_mem_type(ctx->phys_device, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mtype == UINT32_MAX) return false;
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = mtype
    };
    if (vkAllocateMemory(ctx->device, &mai, NULL, &ctx->staging_mem) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(ctx->device, ctx->staging_buf, ctx->staging_mem, 0) != VK_SUCCESS) return false;
    if (vkMapMemory(ctx->device, ctx->staging_mem, 0, needed, 0, &ctx->staging_mapped) != VK_SUCCESS) {
        return false;
    }
    ctx->staging_size = needed;
    return true;
}

bool vk_ctx_present_rgba8(VkContext *ctx,
                          const void *pixels,
                          uint32_t width,
                          uint32_t height,
                          uint32_t pitch_pixels) {
    if (!ctx || !ctx->initialized || ctx->headless || ctx->device_lost || ctx->surface == VK_NULL_HANDLE) {
        return false;
    }
    if (ctx->queue_lock_init) plat_mutex_lock(&ctx->queue_lock);
    if (ctx->device_lost) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    VkDevice dev = ctx->device;
    if (ctx->resize_pending != 0 || ctx->swapchain == VK_NULL_HANDLE) {
        if (!recreate_swapchain_locked(ctx)) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
    }

    uint32_t img_idx = 0;
    VkResult r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                       ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (r == VK_ERROR_DEVICE_LOST) {
        ctx->device_lost = true;
        vk_ctx_check_result(r, "vkAcquireNextImageKHR");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!recreate_swapchain_locked(ctx)) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
        r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                  ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
        if (r == VK_ERROR_DEVICE_LOST) {
            ctx->device_lost = true;
            vk_ctx_check_result(r, "vkAcquireNextImageKHR");
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return false;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
    } else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vk_ctx_check_result(r, "vkAcquireNextImageKHR");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    bool need_recreate = (r == VK_SUBOPTIMAL_KHR);

    VkImage dst_img = ctx->swapchain_images[img_idx];
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = ctx->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &cbai, &cmd) != VK_SUCCESS) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    (void)vkBeginCommandBuffer(cmd, &bi);

    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = dst_img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);

    uint32_t copy_w = (width < ctx->swapchain_extent.width) ? width : ctx->swapchain_extent.width;
    uint32_t copy_h = (height < ctx->swapchain_extent.height) ? height : ctx->swapchain_extent.height;
    bool did_copy = false;
    if (pixels && copy_w > 0 && copy_h > 0 && pitch_pixels >= copy_w) {
        VkDeviceSize needed = (VkDeviceSize)copy_w * (VkDeviceSize)copy_h * 4u;
        if (ensure_staging_buffer(ctx, needed)) {
            const uint8_t *src = (const uint8_t *)pixels;
            uint8_t *dst = (uint8_t *)ctx->staging_mapped;
            size_t row_bytes = (size_t)copy_w * 4u;
            size_t src_pitch = (size_t)pitch_pixels * 4u;
            for (uint32_t y = 0; y < copy_h; ++y) {
                memcpy(dst + y * row_bytes, src + y * src_pitch, row_bytes);
            }
            VkBufferImageCopy region = {
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .imageOffset = { 0, 0, 0 },
                .imageExtent = { copy_w, copy_h, 1 }
            };
            vkCmdCopyBufferToImage(cmd, ctx->staging_buf, dst_img,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            did_copy = true;
        }
    }

    if (!did_copy) {
        VkClearColorValue clear_navy = { { 0.04f, 0.08f, 0.16f, 1.0f } };
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &clear_navy, 1, &range);
    }

    VkImageMemoryBarrier to_present = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = dst_img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &to_present);
    (void)vkEndCommandBuffer(cmd);

    VkSemaphore done_sem = (ctx->render_done_sems && img_idx < ctx->swapchain_image_count)
        ? ctx->render_done_sems[img_idx] : VK_NULL_HANDLE;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->img_avail_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &done_sem
    };
    (void)vkResetFences(dev, 1, &ctx->present_fence);
    r = vkQueueSubmit(ctx->compute_queue, 1, &si, ctx->present_fence);
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_DEVICE_LOST) ctx->device_lost = true;
        vk_ctx_check_result(r, "vkQueueSubmit(present)");
        vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    uint64_t tp_start = diag_is_enabled() ? plat_time_ns() : 0u;
    uint64_t tr_tok = MLB17_TRACY_ZONE_BEGIN("vk_present_rgba8", 0x33AA33u);
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &done_sem,
        .swapchainCount = 1,
        .pSwapchains = &ctx->swapchain,
        .pImageIndices = &img_idx
    };
    r = vkQueuePresentKHR(ctx->compute_queue, &pi);
    uint64_t tf0 = diag_is_enabled() ? plat_time_ns() : 0u;
    VkResult wr = vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    if (r == VK_ERROR_DEVICE_LOST || wr == VK_ERROR_DEVICE_LOST) {
        ctx->device_lost = true;
    }
    if (diag_is_enabled()) {
        uint64_t now = plat_time_ns();
        uint64_t fw = now > tf0 ? (now - tf0) : 0u;
        diag_gpu_record_vk_submit(fw, false);
        diag_gpu_record_barrier(DIAG_BARRIER_PRESENT);
        diag_gpu_record_vk_present(false, false);
        diag_frame_add_stage_ns(DIAG_STAGE_VK_PRESENT, now > tp_start ? (now - tp_start) : 0u);
    }
    MLB17_TRACY_ZONE_END(tr_tok);
    vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
    if (ctx->device_lost) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        vk_ctx_check_result(VK_ERROR_DEVICE_LOST, "vkQueuePresentKHR");
        return false;
    }
    bool hard_err = (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR ||
        need_recreate || ctx->resize_pending != 0) {
        (void)recreate_swapchain_locked(ctx);
    }
    if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
    if (hard_err) {
        vk_ctx_check_result(r, "vkQueuePresentKHR");
        return false;
    }
    return true;
}

bool vk_ctx_present_vk_image(VkContext *ctx,
                             VkImage src_img,
                             VkImageLayout src_layout,
                             uint32_t src_w,
                             uint32_t src_h) {
    if (!ctx || !ctx->initialized || ctx->headless || ctx->device_lost || ctx->surface == VK_NULL_HANDLE ||
        src_img == VK_NULL_HANDLE || src_w == 0u || src_h == 0u) {
        return false;
    }
    if (ctx->queue_lock_init) plat_mutex_lock(&ctx->queue_lock);
    if (ctx->device_lost) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    VkDevice dev = ctx->device;
    if (ctx->resize_pending != 0 || ctx->swapchain == VK_NULL_HANDLE) {
        if (!recreate_swapchain_locked(ctx)) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
    }

    uint32_t img_idx = 0;
    VkResult r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                       ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (r == VK_ERROR_DEVICE_LOST) {
        ctx->device_lost = true;
        vk_ctx_check_result(r, "vkAcquireNextImageKHR(vk_image)");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!recreate_swapchain_locked(ctx)) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
        r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                  ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
        if (r == VK_ERROR_DEVICE_LOST) {
            ctx->device_lost = true;
            vk_ctx_check_result(r, "vkAcquireNextImageKHR(vk_image)");
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return false;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
            return true;
        }
    } else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vk_ctx_check_result(r, "vkAcquireNextImageKHR(vk_image)");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }
    bool need_recreate = (r == VK_SUBOPTIMAL_KHR);

    VkImage dst_img = ctx->swapchain_images[img_idx];
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = ctx->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &cbai, &cmd) != VK_SUCCESS) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    (void)vkBeginCommandBuffer(cmd, &bi);

    VkImageMemoryBarrier bars[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = src_layout,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src_img,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_img,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        }
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, bars);

    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)src_w, (int32_t)src_h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)ctx->swapchain_extent.width, (int32_t)ctx->swapchain_extent.height, 1 } }
    };
    vkCmdBlitImage(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    VkImageMemoryBarrier restore[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = src_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src_img,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_img,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        }
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 2, restore);
    (void)vkEndCommandBuffer(cmd);

    VkSemaphore done_sem = (ctx->render_done_sems && img_idx < ctx->swapchain_image_count)
        ? ctx->render_done_sems[img_idx] : VK_NULL_HANDLE;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->img_avail_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &done_sem
    };
    (void)vkResetFences(dev, 1, &ctx->present_fence);
    r = vkQueueSubmit(ctx->compute_queue, 1, &si, ctx->present_fence);
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_DEVICE_LOST) ctx->device_lost = true;
        vk_ctx_check_result(r, "vkQueueSubmit(present_vk_image)");
        vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    uint64_t tp_start = diag_is_enabled() ? plat_time_ns() : 0u;
    uint64_t tr_tok = MLB17_TRACY_ZONE_BEGIN("vk_present_vk_image", 0x33AA88u);
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &done_sem,
        .swapchainCount = 1,
        .pSwapchains = &ctx->swapchain,
        .pImageIndices = &img_idx
    };
    r = vkQueuePresentKHR(ctx->compute_queue, &pi);
    uint64_t tf0 = diag_is_enabled() ? plat_time_ns() : 0u;
    VkResult wr = vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    if (r == VK_ERROR_DEVICE_LOST || wr == VK_ERROR_DEVICE_LOST) {
        ctx->device_lost = true;
    }
    if (diag_is_enabled()) {
        uint64_t now = plat_time_ns();
        uint64_t fw = now > tf0 ? (now - tf0) : 0u;
        diag_gpu_record_vk_submit(fw, false);
        diag_gpu_record_barrier(DIAG_BARRIER_PRESENT);
        diag_gpu_record_vk_present(true, false);
        diag_frame_add_stage_ns(DIAG_STAGE_VK_PRESENT, now > tp_start ? (now - tp_start) : 0u);
    }
    MLB17_TRACY_ZONE_END(tr_tok);
    vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
    if (ctx->device_lost) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        vk_ctx_check_result(VK_ERROR_DEVICE_LOST, "vkQueuePresentKHR(vk_image)");
        return false;
    }
    bool hard_err = (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR ||
        need_recreate || ctx->resize_pending != 0) {
        (void)recreate_swapchain_locked(ctx);
    }
    if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
    if (hard_err) {
        vk_ctx_check_result(r, "vkQueuePresentKHR(vk_image)");
        return false;
    }
    return true;
}

bool vk_ctx_run_compute_u32_buffer(VkContext *ctx,
                                   const uint32_t *spv_words,
                                   size_t spv_word_count,
                                   uint32_t *data,
                                   size_t elem_count,
                                   uint32_t workgroup_count_x,
                                   double *out_gpu_ms) {
    if (!ctx || !ctx->initialized || !spv_words || spv_word_count == 0 || !data || elem_count == 0) {
        return false;
    }

    VkDevice dev = ctx->device;
    VkDeviceSize byte_size = (VkDeviceSize)(elem_count * sizeof(uint32_t));

    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ok = false;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = byte_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    VkResult r = vkCreateBuffer(dev, &bci, NULL, &buf);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreateBuffer"); goto cleanup; }

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    uint32_t mt = find_mem_type(ctx->phys_device, mr.memoryTypeBits,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) { LOG_ERROR_MSG(LOG_CAT_VK, "No host-visible coherent memory"); goto cleanup; }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt
    };
    r = vkAllocateMemory(dev, &mai, NULL, &mem);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkAllocateMemory"); goto cleanup; }
    PROF_ADD_MEM_ALLOC(mr.size);

    r = vkBindBufferMemory(dev, buf, mem, 0);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkBindBufferMemory"); goto cleanup; }

    void *mapped = NULL;
    r = vkMapMemory(dev, mem, 0, byte_size, 0, &mapped);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkMapMemory"); goto cleanup; }
    memcpy(mapped, data, (size_t)byte_size);
    vkUnmapMemory(dev, mem);
    PROF_ADD_MEM_TRANSFER(byte_size);

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_word_count * sizeof(uint32_t),
        .pCode = spv_words
    };
    uint64_t ts0 = PROF_TIME_NOW();
    (void)ts0;
    r = vkCreateShaderModule(dev, &smci, NULL, &mod);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreateShaderModule"); goto cleanup; }
    PROF_ADD_SHADER_COMPILE(PROF_TIME_NOW() - ts0);

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &bind
    };
    r = vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreateDescriptorSetLayout"); goto cleanup; }

    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl
    };
    r = vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreatePipelineLayout"); goto cleanup; }

    size_t cache_before = 0;
    if (ctx->pipeline_cache) {
        (void)vkGetPipelineCacheData(dev, ctx->pipeline_cache, &cache_before, NULL);
    }

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = mod,
            .pName = "main"
        },
        .layout = pl
    };
    uint64_t tp0 = PROF_TIME_NOW();
    (void)tp0;
    r = vkCreateComputePipelines(dev, ctx->pipeline_cache, 1, &cpci, NULL, &pipe);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreateComputePipelines"); goto cleanup; }
    PROF_ADD_PIPELINE_CREATE(PROF_TIME_NOW() - tp0);

    size_t cache_after = 0;
    if (ctx->pipeline_cache) {
        (void)vkGetPipelineCacheData(dev, ctx->pipeline_cache, &cache_after, NULL);
        if (cache_after > cache_before) PROF_ADD_PIPELINE_MISS();
        else PROF_ADD_PIPELINE_HIT();
    }

    VkDescriptorPoolSize dps = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &dps
    };
    r = vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkCreateDescriptorPool"); goto cleanup; }

    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl
    };
    r = vkAllocateDescriptorSets(dev, &dsai, &dset);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkAllocateDescriptorSets"); goto cleanup; }

    VkDescriptorBufferInfo dbi = { .buffer = buf, .offset = 0, .range = byte_size };
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = dset,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &dbi
    };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    PROF_ADD_DESC_UPDATES(1);

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = ctx->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    r = vkAllocateCommandBuffers(dev, &cbai, &cmd);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkAllocateCommandBuffers"); goto cleanup; }

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vkBeginCommandBuffer(cmd, &cbbi);
    if (ctx->query_pool) {
        vkCmdResetQueryPool(cmd, ctx->query_pool, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx->query_pool, 0);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &dset, 0, NULL);
    vkCmdDispatch(cmd, workgroup_count_x, 1, 1);
    if (ctx->query_pool) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx->query_pool, 1);
    }
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd
    };
    PROF_BREADCRUMB(1, 0x15u, 0x17C06387ULL, 0, "vkQueueSubmit_cs");
    uint64_t tw0 = PROF_TIME_NOW();
    (void)tw0;
    r = vkQueueSubmit(ctx->compute_queue, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkQueueSubmit"); goto cleanup; }
    r = vkQueueWaitIdle(ctx->compute_queue);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkQueueWaitIdle"); goto cleanup; }
    PROF_ADD_SYNC(PROF_TIME_NOW() - tw0);

    if (ctx->query_pool && out_gpu_ms) {
        uint64_t ts[2] = {0, 0};
        if (vkGetQueryPoolResults(dev, ctx->query_pool, 0, 2, sizeof(ts), ts,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double ns = (double)(ts[1] - ts[0]) * (double)ctx->caps.timestamp_period_ns;
            *out_gpu_ms = ns / 1e6;
            prof_record_gpu_frame_ns((uint64_t)ns);
        }
    }

    uint64_t tr0 = PROF_TIME_NOW();
    (void)tr0;
    r = vkMapMemory(dev, mem, 0, byte_size, 0, &mapped);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vkMapMemory_readback"); goto cleanup; }
    memcpy(data, mapped, (size_t)byte_size);
    vkUnmapMemory(dev, mem);
    PROF_ADD_READBACK(PROF_TIME_NOW() - tr0);
    ok = true;

cleanup:
    if (cmd) vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
    if (dpool) vkDestroyDescriptorPool(dev, dpool, NULL);
    if (pipe) vkDestroyPipeline(dev, pipe, NULL);
    if (pl) vkDestroyPipelineLayout(dev, pl, NULL);
    if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    if (mod) vkDestroyShaderModule(dev, mod, NULL);
    if (buf) vkDestroyBuffer(dev, buf, NULL);
    if (mem) vkFreeMemory(dev, mem, NULL);
    return ok;
}
