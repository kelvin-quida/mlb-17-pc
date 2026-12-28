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

typedef struct VkContextOptions {
    bool enable_validation;
    bool enable_gpu_assisted;
    bool enable_debug_utils;
    bool unlock_fps;
} VkContextOptions;

typedef struct VkCaps {
    char device_name[256];
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t api_version;
    uint32_t subgroup_size;
    uint32_t max_compute_shared_mem;
    uint32_t max_compute_wg_invocations;
    uint32_t max_compute_wg_size[3];
    uint32_t max_compute_wg_count[3];
    uint32_t max_image_array_layers;
    float timestamp_period_ns;
    float max_sampler_anisotropy;
    uint32_t queue_timestamp_valid_bits;
    uint64_t vram_bytes;
    uint64_t min_ssbo_offset_align;
    bool has_dynamic_rendering;
    bool has_extended_dynamic_state;
    bool has_external_memory_host;
    bool has_buffer_device_address;
    bool has_push_descriptor;
    bool has_amd_buffer_marker;
    bool has_nv_checkpoints;
    bool has_geometry_shader;
    bool has_independent_blend;
    bool has_dual_src_blend;
    bool has_sampler_anisotropy;
    bool has_depth_bias_clamp;
    bool has_logic_op;
    bool has_fill_mode_non_solid;
    bool has_shader_clip_distance;
    bool has_bc_compression;
    bool has_depth_clamp;
    bool has_large_points;
    bool has_storage_img_write_no_fmt;
    bool has_fragment_stores_atomics;
    bool has_vertex_stores_atomics;
    bool has_image_gather_ext;
    bool has_subgroup_quad;
    bool has_subgroup_shuffle;
    bool has_robust_buffer_access;
    bool has_robust_image_access;
    bool has_robustness2;
    bool has_robust_buffer_access2;
    bool has_robust_image_access2;
    bool has_debug_utils;
    bool validation_enabled;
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
    VkPresentModeKHR active_present_mode;
    VkImage *swapchain_images;
    VkSemaphore *render_done_sems;
    uint32_t swapchain_image_count;
    VkSemaphore img_avail_sem;
    VkFence present_fence;
    VkBuffer staging_buf;
    VkDeviceMemory staging_mem;
    VkDeviceSize staging_size;
    void *staging_mapped;
    VkDebugUtilsMessengerEXT debug_messenger;
    PFN_vkCmdBeginDebugUtilsLabelEXT pfn_begin_label;
    PFN_vkCmdEndDebugUtilsLabelEXT pfn_end_label;
    PFN_vkSetDebugUtilsObjectNameEXT pfn_set_obj_name;
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    PFN_vkCmdWriteBufferMarkerAMD pfn_write_buffer_marker;
#endif
    VkCaps caps;
    void *sdl_window;
    void *sdl_gamepad;
    volatile uint32_t window_w;
    volatile uint32_t window_h;
    volatile int resize_pending;
    volatile int rdoc_capture_requested;
    bool sdl_initialized;
    bool quit_requested;
    bool headless;
    bool unlock_fps;
    bool device_lost;
    bool initialized;
    char pending_title[160];
    volatile int title_dirty;
    PlatMutex title_lock;
    bool title_lock_init;
    PlatMutex queue_lock;
    bool queue_lock_init;
} VkContext;

typedef struct VkPadState {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;
    uint8_t l2, r2;
} VkPadState;

bool vk_ctx_init(VkContext *ctx, bool headless, const char *window_title, int width, int height);
bool vk_ctx_init_ex(VkContext *ctx, bool headless, const char *window_title, int width, int height,
                    const VkContextOptions *opts);
void vk_ctx_destroy(VkContext *ctx);
bool vk_ctx_load_pipeline_cache(VkContext *ctx, const char *path);
bool vk_ctx_save_pipeline_cache(VkContext *ctx, const char *path);
void vk_ctx_cmd_begin_label(const VkContext *ctx, VkCommandBuffer cmd, const char *name,
                            float r, float g, float b, float a);
void vk_ctx_cmd_end_label(const VkContext *ctx, VkCommandBuffer cmd);
void vk_ctx_set_object_name(const VkContext *ctx, VkObjectType type, uint64_t handle,
                            const char *name);
void vk_ctx_check_result(VkResult res, const char *op);
bool vk_ctx_poll_events(VkContext *ctx);
bool vk_ctx_wait_events(VkContext *ctx, int timeout_ms);
void vk_ctx_set_window_title(VkContext *ctx, const char *title);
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
