#include "gpu/vk_context.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <stdlib.h>
#include <string.h>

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

bool vk_ctx_init(VkContext *ctx, bool headless, const char *window_title, int width, int height) {
    if (!ctx) return false;
    memset(ctx, 0, sizeof(*ctx));
    ctx->headless = headless;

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

    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = inst_ext_count,
        .ppEnabledExtensionNames = inst_exts
    };

    VkResult r = vkCreateInstance(&ici, NULL, &ctx->instance);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateInstance");
        vk_ctx_destroy(ctx);
        return false;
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
    ctx->caps.timestamp_period_ns = p2.properties.limits.timestampPeriod;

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
    ctx->caps.has_extended_dynamic_state = (p2.properties.apiVersion >= VK_API_VERSION_1_3) ||
                                           has_ext(exts, ext_count, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    ctx->caps.has_dynamic_rendering = (p2.properties.apiVersion >= VK_API_VERSION_1_3) ||
                                      has_ext(exts, ext_count, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    free(exts);

    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES
    };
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
    ctx->caps.dynamic_rendering_enabled = (f13.dynamicRendering == VK_TRUE);

    /* Find queue family (prefer graphics+compute[+present] even in headless mode) */
    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, NULL);
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, qfs);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        if ((qfs[i].queueFlags & need) != need) continue;
        if (!headless && ctx->surface != VK_NULL_HANDLE) {
            VkBool32 present_ok = VK_FALSE;
            (void)vkGetPhysicalDeviceSurfaceSupportKHR(chosen, i, ctx->surface, &present_ok);
            if (!present_ok) continue;
        }
        family = i;
        break;
    }
    if (family == UINT32_MAX && headless) {
        for (uint32_t i = 0; i < qf_count; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                family = i;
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

    const char *dev_exts[2];
    uint32_t dev_ext_count = 0;
    if (!headless) {
        dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    }

    VkPhysicalDeviceVulkan13Features en_f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .dynamicRendering = ctx->caps.dynamic_rendering_enabled ? VK_TRUE : VK_FALSE
    };
    VkPhysicalDeviceFeatures en_feats = {
        .geometryShader = ctx->caps.has_geometry_shader ? VK_TRUE : VK_FALSE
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
    ctx->queue_lock_init = plat_mutex_init(&ctx->queue_lock);
    vkGetDeviceQueue(ctx->device, family, 0, &ctx->compute_queue);

    if (!headless && ctx->surface != VK_NULL_HANDLE) {
        VkSurfaceCapabilitiesKHR scaps;
        r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(chosen, ctx->surface, &scaps);
        if (r != VK_SUCCESS) {
            vk_ctx_check_result(r, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            vk_ctx_destroy(ctx);
            return false;
        }

        uint32_t fmt_count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(chosen, ctx->surface, &fmt_count, NULL);
        VkSurfaceFormatKHR *fmts = fmt_count
            ? (VkSurfaceFormatKHR *)calloc(fmt_count, sizeof(VkSurfaceFormatKHR))
            : NULL;
        if (fmts) vkGetPhysicalDeviceSurfaceFormatsKHR(chosen, ctx->surface, &fmt_count, fmts);

        VkSurfaceFormatKHR chosen_fmt = { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        if (fmts && fmt_count > 0) {
            chosen_fmt = fmts[0];
            for (uint32_t i = 0; i < fmt_count; ++i) {
                if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
                    fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
                    chosen_fmt = fmts[i];
                    break;
                }
            }
        }
        free(fmts);

        VkExtent2D extent = scaps.currentExtent;
        if (extent.width == UINT32_MAX) {
            extent.width = (uint32_t)(width > 0 ? width : 1280);
            extent.height = (uint32_t)(height > 0 ? height : 720);
            if (extent.width < scaps.minImageExtent.width) extent.width = scaps.minImageExtent.width;
            if (extent.width > scaps.maxImageExtent.width) extent.width = scaps.maxImageExtent.width;
            if (extent.height < scaps.minImageExtent.height) extent.height = scaps.minImageExtent.height;
            if (extent.height > scaps.maxImageExtent.height) extent.height = scaps.maxImageExtent.height;
        }
        uint32_t img_count = scaps.minImageCount + 1u;
        if (scaps.maxImageCount > 0 && img_count > scaps.maxImageCount) {
            img_count = scaps.maxImageCount;
        }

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
            .presentMode = VK_PRESENT_MODE_FIFO_KHR,
            .clipped = VK_TRUE
        };
        r = vkCreateSwapchainKHR(ctx->device, &swci, NULL, &ctx->swapchain);
        if (r != VK_SUCCESS) {
            vk_ctx_check_result(r, "vkCreateSwapchainKHR");
            vk_ctx_destroy(ctx);
            return false;
        }
        ctx->swapchain_format = chosen_fmt.format;
        ctx->swapchain_extent = extent;

        vkGetSwapchainImagesKHR(ctx->device, ctx->swapchain, &ctx->swapchain_image_count, NULL);
        ctx->swapchain_images = (VkImage *)calloc(ctx->swapchain_image_count, sizeof(VkImage));
        if (ctx->swapchain_images) {
            vkGetSwapchainImagesKHR(ctx->device, ctx->swapchain,
                                    &ctx->swapchain_image_count, ctx->swapchain_images);
        }

        VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT
        };
        (void)vkCreateSemaphore(ctx->device, &sci, NULL, &ctx->img_avail_sem);
        (void)vkCreateSemaphore(ctx->device, &sci, NULL, &ctx->render_done_sem);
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

    VkQueryPoolCreateInfo qpci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2
    };
    (void)vkCreateQueryPool(ctx->device, &qpci, NULL, &ctx->query_pool);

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
        if (ctx->render_done_sem) vkDestroySemaphore(ctx->device, ctx->render_done_sem, NULL);
        if (ctx->img_avail_sem) vkDestroySemaphore(ctx->device, ctx->img_avail_sem, NULL);
        free(ctx->swapchain_images);
        if (ctx->swapchain) vkDestroySwapchainKHR(ctx->device, ctx->swapchain, NULL);
        if (ctx->pipeline_cache) vkDestroyPipelineCache(ctx->device, ctx->pipeline_cache, NULL);
        if (ctx->query_pool) vkDestroyQueryPool(ctx->device, ctx->query_pool, NULL);
        if (ctx->cmd_pool) vkDestroyCommandPool(ctx->device, ctx->cmd_pool, NULL);
        vkDestroyDevice(ctx->device, NULL);
    }
    if (ctx->queue_lock_init) plat_mutex_destroy(&ctx->queue_lock);
    if (ctx->surface && ctx->instance) {
        vkDestroySurfaceKHR(ctx->instance, ctx->surface, NULL);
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

bool vk_ctx_poll_events(VkContext *ctx) {
    if (!ctx || !ctx->sdl_initialized) return true;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_QUIT) {
            ctx->quit_requested = true;
        } else if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE) {
            ctx->quit_requested = true;
        } else if (ev.type == SDL_EVENT_GAMEPAD_ADDED && !ctx->sdl_gamepad) {
            ctx->sdl_gamepad = SDL_OpenGamepad(ev.gdevice.which);
            if (ctx->sdl_gamepad) {
                LOG_INFO_MSG(LOG_CAT_VK, "Gamepad connected: %s",
                             SDL_GetGamepadName((SDL_Gamepad *)ctx->sdl_gamepad));
            }
        } else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED && ctx->sdl_gamepad) {
            SDL_Gamepad *cur = (SDL_Gamepad *)ctx->sdl_gamepad;
            if (SDL_GetGamepadID(cur) == ev.gdevice.which) {
                SDL_CloseGamepad(cur);
                ctx->sdl_gamepad = NULL;
            }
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
        if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_TOUCHPAD))       out->buttons |= 0x00100000u;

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
    if (!ctx || !ctx->initialized || ctx->headless || ctx->swapchain == VK_NULL_HANDLE) {
        return false;
    }
    if (ctx->queue_lock_init) plat_mutex_lock(&ctx->queue_lock);
    VkDevice dev = ctx->device;
    (void)vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    (void)vkResetFences(dev, 1, &ctx->present_fence);

    uint32_t img_idx = 0;
    VkResult r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                       ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return true;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vk_ctx_check_result(r, "vkAcquireNextImageKHR");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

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

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->img_avail_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &ctx->render_done_sem
    };
    r = vkQueueSubmit(ctx->compute_queue, 1, &si, ctx->present_fence);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkQueueSubmit(present)");
        vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->render_done_sem,
        .swapchainCount = 1,
        .pSwapchains = &ctx->swapchain,
        .pImageIndices = &img_idx
    };
    r = vkQueuePresentKHR(ctx->compute_queue, &pi);
    (void)vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
    if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR) {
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
    if (!ctx || !ctx->initialized || ctx->headless || ctx->swapchain == VK_NULL_HANDLE ||
        src_img == VK_NULL_HANDLE || src_w == 0u || src_h == 0u) {
        return false;
    }
    if (ctx->queue_lock_init) plat_mutex_lock(&ctx->queue_lock);
    VkDevice dev = ctx->device;
    (void)vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    (void)vkResetFences(dev, 1, &ctx->present_fence);

    uint32_t img_idx = 0;
    VkResult r = vkAcquireNextImageKHR(dev, ctx->swapchain, UINT64_MAX,
                                       ctx->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return true;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vk_ctx_check_result(r, "vkAcquireNextImageKHR(vk_image)");
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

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

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->img_avail_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &ctx->render_done_sem
    };
    r = vkQueueSubmit(ctx->compute_queue, 1, &si, ctx->present_fence);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkQueueSubmit(present_vk_image)");
        vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
        if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
        return false;
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &ctx->render_done_sem,
        .swapchainCount = 1,
        .pSwapchains = &ctx->swapchain,
        .pImageIndices = &img_idx
    };
    r = vkQueuePresentKHR(ctx->compute_queue, &pi);
    (void)vkWaitForFences(dev, 1, &ctx->present_fence, VK_TRUE, UINT64_MAX);
    vkFreeCommandBuffers(dev, ctx->cmd_pool, 1, &cmd);
    if (ctx->queue_lock_init) plat_mutex_unlock(&ctx->queue_lock);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR) {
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
