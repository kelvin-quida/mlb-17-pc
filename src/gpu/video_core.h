#ifndef MLB17_VIDEO_CORE_H
#define MLB17_VIDEO_CORE_H

#include "gpu/pm4.h"
#include "gpu/vk_context.h"
#include "gpu/vma_allocator.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VideoCore VideoCore;

/* Callback used to verify guest virtual address mappings before texture/buffer/shader reads. */
typedef bool (*VcIsMappedFn)(void *ctx, uintptr_t guest_addr, uint64_t size);

typedef struct VideoCoreStats {
    uint64_t shader_cache_hits;
    uint64_t shader_cache_misses;
    uint64_t pipeline_cache_hits;
    uint64_t pipeline_cache_misses;
    uint64_t buffer_cache_hits;
    uint64_t buffer_cache_misses;
    uint64_t rejected_tsharps;
    uint64_t dispatches;
    /* Phase 4.3 graphics & swapchain metrics */
    uint64_t draws_executed;
    uint64_t draws_skipped;
    uint64_t graphics_pipelines_created;
    uint64_t render_targets_created;
    uint64_t textures_uploaded;
    uint64_t rt_texture_reuses;
    uint64_t shader_compile_ok;
    uint64_t shader_compile_fallbacks;
    uint64_t vk_presents_from_rt;
    uint64_t vk_presents_fallback;
    /* Phase 4.4 resolve / BC texture / indirect descriptor / clear stats */
    uint64_t cb_resolves;
    uint64_t bc_textures_uploaded;
    uint64_t indirect_textures_bound;
    uint64_t rt_clears;
    /* Phase 4.6 per-frame batching stats */
    uint64_t frame_flushes;
    /* Buffer cache sub-slice & LRU eviction stats */
    uint64_t buffer_subslice_hits;
    uint64_t buffer_cache_evictions;
    /* TDR-safe indirect clamps, shadow compare histogram, and device-lost flag */
    uint64_t indirect_clamps;
    uint64_t cmp_func_counts[8];
    uint64_t col_fmt_counts[10];
    uint64_t cb_clear_valid_count;
    uint64_t cb_clear_default_count;
    uint64_t rt_alias_copies;
    uint64_t ssbo_tex_copies;
    uint64_t ssbo_tex_tiled_copies;
    uint64_t unaligned_dirty_copies;
    uint64_t dma_gpu_ops;
    uint64_t tex_3d_binds;
    uint64_t mip_gen_count;
    uint64_t gds_dispatches;
    uint64_t gds_dma_ops;
    uint64_t dummy_tex_binds;
    uint64_t dummy_tex_read_fail;
    uint64_t dummy_tex_addr_low;
    uint64_t dummy_ssbo_binds;
    uint64_t cb_slice_nonzero;
    uint64_t db_slice_nonzero;
    uint64_t cull_none_draws;
    uint64_t cull_front_draws;
    uint64_t cull_back_draws;
    uint32_t device_lost;
} VideoCoreStats;

VideoCore *vc_create(VkContext *vk);
void vc_destroy(VideoCore *vc);
void vc_set_mapping_callback(VideoCore *vc, VcIsMappedFn fn, void *ctx);
void vc_attach_pm4(VideoCore *vc, Pm4Processor *pm4);

MlbVmaAllocator *vc_get_vma(VideoCore *vc);

/* Validates an 8-dword AMD GCN T# texture descriptor using 64-bit size arithmetic,
 * rejecting implausible dimensions, >256 MiB images, and unmapped guest ranges. */
bool vc_validate_tsharp(const VideoCore *vc,
                        const uint32_t tsharp[8],
                        uint32_t bytes_per_pixel,
                        uint64_t *out_base_addr,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint32_t *out_mips,
                        uint64_t *out_bytes);

/* Compiles (or hits cache for) a GCN compute kernel via Sirit, uploads/dispatches via VMA
 * on the host GPU with timestamp queries and breadcrumbs, and reads back `guest_buf`. */
bool vc_dispatch_gcn_cs(VideoCore *vc,
                        const uint32_t *gcn_code,
                        size_t gcn_dwords,
                        uint32_t local_size_x,
                        uint32_t group_count_x,
                        uint32_t *guest_buf,
                        size_t elem_count,
                        double *out_gpu_ms);

/* Submits and waits on any batched graphics/transfer commands recorded so far. */
void vc_flush(VideoCore *vc);

/* Presents a GPU-resident render target matching `guest_addr` to the Vulkan swapchain,
 * or falls back to uploading guest RGBA8 pixels / clear color if no RT exists yet. */
bool vc_present_guest_buffer(VideoCore *vc,
                             const void *guest_addr,
                             uint32_t width,
                             uint32_t height,
                             uint32_t pitch_pixels);

/* Reads back a GPU-resident render target (converting RGBA/BGRA8 or R16G16B16A16F to RGBA8). */
bool vc_readback_render_target_rgba8(VideoCore *vc,
                                     uint64_t guest_addr,
                                     uint8_t *out_rgba,
                                     size_t cap_bytes,
                                     uint32_t *out_w,
                                     uint32_t *out_h);

/* Dumps a GPU-resident render target to binary PPM (P6) and reports non-black pixel count. */
bool vc_dump_render_target_ppm(VideoCore *vc,
                               uint64_t guest_addr,
                               const char *path,
                               uint64_t *out_nonblack_pixels);

/* Returns the guest address of the most recently rendered color target (0 if none). */
uint64_t vc_get_last_render_target_addr(const VideoCore *vc);

void vc_get_stats(const VideoCore *vc, VideoCoreStats *out);
bool vc_get_device_lost_info(const VideoCore *vc, char *out, size_t cap);
bool vc_get_last_clamp_info(const VideoCore *vc, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_VIDEO_CORE_H */