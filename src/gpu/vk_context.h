#ifndef MLB17_VK_CONTEXT_H
#define MLB17_VK_CONTEXT_H

#include "core/platform.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VkCaps {
    char device_name[256];
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t api_version;
    uint32_t subgroup_size;
    float timestamp_period_ns;
    uint64_t vram_bytes;
    bool has_dynamic_rendering;
    bool has_extended_dynamic_state;
    bool has_external_memory_host;
    bool has_buffer_device_address;
    bool has_push_descriptor;
    bool has_amd_buffer_marker;
    bool has_nv_checkpoints;
    bool has_geometry_shader;
    bool dynamic_rendering_enabled;
} VkCaps;

typedef struct VkContext {
    VkInstance instance;
    VkPhysicalDevice phys_device;
    VkDevice device;
    VkQueue compute_queue;
    uint32_t compute_family;
    VkCommandPool cmd_pool;
    VkQueryPool query_pool;
    VkPipelineCache pipeline_cache;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swapchain_format;
    VkExtent2D swapchain_extent;
    VkImage *swapchain_images;
    uint32_t swapchain_image_count;
    VkSemaphore img_avail_sem;
    VkSemaphore render_done_sem;
    VkFence present_fence;
    VkBuffer staging_buf;
    VkDeviceMemory staging_mem;
    VkDeviceSize staging_size;
    void *staging_mapped;
    VkCaps caps;
    void *sdl_window;
    void *sdl_gamepad;
    volatile uint32_t window_w;
    volatile uint32_t window_h;
    volatile int resize_pending;
    bool sdl_initialized;
    bool quit_requested;
    bool headless;
    bool initialized;
    PlatMutex queue_lock;
    bool queue_lock_init;
} VkContext;

typedef struct VkPadState {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;
    uint8_t l2, r2;
} VkPadState;

bool vk_ctx_init(VkContext *ctx, bool headless, const char *window_title, int width, int height);
void vk_ctx_destroy(VkContext *ctx);
void vk_ctx_check_result(VkResult res, const char *op);
bool vk_ctx_poll_events(VkContext *ctx);
bool vk_ctx_wait_events(VkContext *ctx, int timeout_ms);
void vk_ctx_poll_pad_state(VkContext *ctx, VkPadState *out);
bool vk_ctx_present_rgba8(VkContext *ctx,
                          const void *pixels,
                          uint32_t width,
                          uint32_t height,
                          uint32_t pitch_pixels);
bool vk_ctx_present_vk_image(VkContext *ctx,
                             VkImage src_img,
                             VkImageLayout src_layout,
                             uint32_t src_w,
                             uint32_t src_h);

/* Executes a SPIR-V compute shader over a uint32 storage buffer (set=0, binding=0).
 * Measures GPU execution time via timestamp queries and tracks pipeline cache hit/miss. */
bool vk_ctx_run_compute_u32_buffer(VkContext *ctx,
                                   const uint32_t *spv_words,
                                   size_t spv_word_count,
                                   uint32_t *data,
                                   size_t elem_count,
                                   uint32_t workgroup_count_x,
                                   double *out_gpu_ms);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_VK_CONTEXT_H */
