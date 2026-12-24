#ifndef MLB17_VIDEO_CORE_H
#define MLB17_VIDEO_CORE_H

#include "gpu/vk_context.h"
#include "gpu/vma_allocator.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VideoCore VideoCore;

/* Callback used to verify guest virtual address mappings before texture uploads. */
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
} VideoCoreStats;

VideoCore *vc_create(VkContext *vk);
void vc_destroy(VideoCore *vc);
void vc_set_mapping_callback(VideoCore *vc, VcIsMappedFn fn, void *ctx);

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

void vc_get_stats(const VideoCore *vc, VideoCoreStats *out);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_VIDEO_CORE_H */
