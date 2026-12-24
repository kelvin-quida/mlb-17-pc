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

    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12
    };
    vkGetPhysicalDeviceFeatures2(chosen, &f2);
    ctx->caps.has_buffer_device_address = (f12.bufferDeviceAddress == VK_TRUE);

    /* Find compute queue family */
    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, NULL);
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &qf_count, qfs);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            family = i;
            break;
        }
    }
    free(qfs);
    if (family == UINT32_MAX) {
        LOG_ERROR_MSG(LOG_CAT_VK, "No compute queue family found");
        vk_ctx_destroy(ctx);
        return false;
    }
    ctx->compute_family = family;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &prio
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci
    };
    r = vkCreateDevice(chosen, &dci, NULL, &ctx->device);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vkCreateDevice");
        vk_ctx_destroy(ctx);
        return false;
    }
    vkGetDeviceQueue(ctx->device, family, 0, &ctx->compute_queue);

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
        if (ctx->pipeline_cache) vkDestroyPipelineCache(ctx->device, ctx->pipeline_cache, NULL);
        if (ctx->query_pool) vkDestroyQueryPool(ctx->device, ctx->query_pool, NULL);
        if (ctx->cmd_pool) vkDestroyCommandPool(ctx->device, ctx->cmd_pool, NULL);
        vkDestroyDevice(ctx->device, NULL);
    }
    if (ctx->instance) vkDestroyInstance(ctx->instance, NULL);
    if (ctx->sdl_window) SDL_DestroyWindow((SDL_Window *)ctx->sdl_window);
    if (ctx->sdl_initialized) SDL_Quit();
    memset(ctx, 0, sizeof(*ctx));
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
