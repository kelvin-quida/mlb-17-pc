#ifndef MLB17_VMA_ALLOCATOR_H
#define MLB17_VMA_ALLOCATOR_H

#include "gpu/vk_context.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safety guards derived from show23-0.2.0 / show22-pc patches 0021-0023 */
#define MLB17_MAX_TEXTURE_DIM   16384u
#define MLB17_MAX_TEXTURE_BYTES (256ULL * 1024ULL * 1024ULL)

typedef enum VmaBufUsageKind {
    VMA_BUF_DEVICE_LOCAL           = 0,
    VMA_BUF_HOST_VISIBLE_SEQ_WRITE = 1,
    VMA_BUF_HOST_VISIBLE_RANDOM    = 2
} VmaBufUsageKind;

typedef struct MlbVmaAllocator MlbVmaAllocator;

typedef struct MlbVmaBuffer {
    VkBuffer buffer;
    void *allocation; /* VmaAllocation opaque handle */
    VkDeviceSize size;
    void *mapped;
    VmaBufUsageKind kind;
} MlbVmaBuffer;

typedef struct MlbVmaImage {
    VkImage image;
    void *allocation; /* VmaAllocation opaque handle */
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mip_levels;
    uint32_t array_layers;
    VkFormat format;
    uint64_t estimated_bytes;
} MlbVmaImage;

typedef struct MlbVmaBudget {
    uint64_t usage_bytes;
    uint64_t budget_bytes;
    uint32_t allocation_count;
} MlbVmaBudget;

MlbVmaAllocator *mlb_vma_create(const VkContext *vk);
void mlb_vma_destroy(MlbVmaAllocator *alloc);

bool mlb_vma_create_buffer(MlbVmaAllocator *alloc,
                           VkDeviceSize size,
                           VkBufferUsageFlags vk_usage,
                           VmaBufUsageKind kind,
                           MlbVmaBuffer *out_buf);
void mlb_vma_destroy_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf);

bool mlb_vma_upload_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                           const void *src, size_t byte_size);
void mlb_vma_flush_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                          VkDeviceSize offset, VkDeviceSize size);
bool mlb_vma_readback_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                             void *dst, size_t byte_size);
bool mlb_vma_readback_buffer_range(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                                   VkDeviceSize offset, void *dst, size_t byte_size);

/* Creates a 2D VkImage with strict 64-bit byte-size overflow & dimension guards. */
bool mlb_vma_create_image_2d(MlbVmaAllocator *alloc,
                             uint32_t width,
                             uint32_t height,
                             uint32_t mip_levels,
                             uint32_t bytes_per_pixel,
                             VkFormat format,
                             VkImageUsageFlags usage,
                             MlbVmaImage *out_img);
bool mlb_vma_create_image_2d_array(MlbVmaAllocator *alloc,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t mip_levels,
                                   uint32_t array_layers,
                                   uint32_t bytes_per_pixel,
                                   VkFormat format,
                                   VkImageUsageFlags usage,
                                   VkImageCreateFlags create_flags,
                                   MlbVmaImage *out_img);
bool mlb_vma_create_image_3d(MlbVmaAllocator *alloc,
                             uint32_t width,
                             uint32_t height,
                             uint32_t depth,
                             uint32_t mip_levels,
                             uint32_t bytes_per_pixel,
                             VkFormat format,
                             VkImageUsageFlags usage,
                             MlbVmaImage *out_img);
void mlb_vma_destroy_image(MlbVmaAllocator *alloc, MlbVmaImage *img);

bool mlb_vma_get_budget(MlbVmaAllocator *alloc, MlbVmaBudget *out_budget);

/* Pure 64-bit texture size guard (reused by T# validation). */
bool mlb_vma_check_image_limits(uint32_t width,
                                uint32_t height,
                                uint32_t mip_levels,
                                uint32_t bytes_per_pixel,
                                uint64_t *out_estimated_bytes);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_VMA_ALLOCATOR_H */
