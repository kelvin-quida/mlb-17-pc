#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include "gpu/vma_allocator.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "core/tracy_bridge.h"

#if defined(__clang__) || defined(__GNUC__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include <vma/vk_mem_alloc.h>
#if defined(__clang__) || defined(__GNUC__)
#pragma clang diagnostic pop
#endif

#include <cstdlib>
#include <cstring>

struct MlbVmaAllocator {
    VmaAllocator handle = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
};

MlbVmaAllocator *mlb_vma_create(const VkContext *vk) {
    if (!vk || !vk->initialized) return nullptr;

    VmaAllocatorCreateInfo aci{};
    aci.vulkanApiVersion = VK_API_VERSION_1_3;
    aci.physicalDevice = vk->phys_device;
    aci.device = vk->device;
    aci.instance = vk->instance;

    VmaAllocator handle = VK_NULL_HANDLE;
    VkResult r = vmaCreateAllocator(&aci, &handle);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vmaCreateAllocator");
        return nullptr;
    }

    auto *out = new MlbVmaAllocator();
    out->handle = handle;
    out->device = vk->device;
    LOG_INFO_MSG(LOG_CAT_VK, "VMA allocator initialized (vk=1.3)");
    return out;
}

void mlb_vma_destroy(MlbVmaAllocator *alloc) {
    if (!alloc) return;
    if (alloc->handle != VK_NULL_HANDLE) {
        vmaDestroyAllocator(alloc->handle);
    }
    delete alloc;
}

bool mlb_vma_check_image_limits(uint32_t width,
                                uint32_t height,
                                uint32_t mip_levels,
                                uint32_t bytes_per_pixel,
                                uint64_t *out_estimated_bytes) {
    if (width == 0 || height == 0 || bytes_per_pixel == 0) return false;
    if (width > MLB17_MAX_TEXTURE_DIM || height > MLB17_MAX_TEXTURE_DIM) return false;
    if (mip_levels == 0) mip_levels = 1;

    uint64_t total = 0;
    uint64_t mw = width;
    uint64_t mh = height;
    for (uint32_t m = 0; m < mip_levels; ++m) {
        if (mw > UINT64_MAX / mh) return false;
        uint64_t pixels = mw * mh;
        if (pixels > UINT64_MAX / bytes_per_pixel) return false;
        uint64_t level_bytes = pixels * bytes_per_pixel;
        if (total > UINT64_MAX - level_bytes) return false;
        total += level_bytes;
        if (total > MLB17_MAX_TEXTURE_BYTES) return false;
        if (mw == 1 && mh == 1) break;
        mw = (mw > 1) ? (mw >> 1) : 1;
        mh = (mh > 1) ? (mh >> 1) : 1;
    }
    if (out_estimated_bytes) *out_estimated_bytes = total;
    return true;
}

bool mlb_vma_create_buffer(MlbVmaAllocator *alloc,
                           VkDeviceSize size,
                           VkBufferUsageFlags vk_usage,
                           VmaBufUsageKind kind,
                           MlbVmaBuffer *out_buf) {
    if (!alloc || !out_buf || size == 0) return false;
    std::memset(out_buf, 0, sizeof(*out_buf));

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = vk_usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (kind == VMA_BUF_HOST_VISIBLE_SEQ_WRITE) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else if (kind == VMA_BUF_HOST_VISIBLE_RANDOM) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation vma_alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    VkResult r = vmaCreateBuffer(alloc->handle, &bci, &aci, &buf, &vma_alloc, &info);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vmaCreateBuffer");
        return false;
    }

    out_buf->buffer = buf;
    out_buf->allocation = static_cast<void *>(vma_alloc);
    out_buf->size = size;
    out_buf->mapped = info.pMappedData;
    out_buf->kind = kind;
    PROF_ADD_MEM_ALLOC(static_cast<uint64_t>(size));
    diag_mem_record_vma_alloc(false, static_cast<uint64_t>(size));
    MLB17_TRACY_ALLOC(buf, static_cast<size_t>(size));
    return true;
}

void mlb_vma_destroy_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf) {
    if (!alloc || !buf || buf->buffer == VK_NULL_HANDLE) return;
    MLB17_TRACY_FREE(buf->buffer);
    diag_mem_record_vma_free(false, static_cast<uint64_t>(buf->size));
    vmaDestroyBuffer(alloc->handle, buf->buffer, static_cast<VmaAllocation>(buf->allocation));
    std::memset(buf, 0, sizeof(*buf));
}

bool mlb_vma_upload_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                           const void *src, size_t byte_size) {
    if (!alloc || !buf || !src || byte_size > buf->size) return false;
    uint64_t dt0 = diag_is_enabled() ? plat_time_ns() : 0u;
    auto vma_alloc = static_cast<VmaAllocation>(buf->allocation);
    if (buf->mapped) {
        std::memcpy(buf->mapped, src, byte_size);
        vmaFlushAllocation(alloc->handle, vma_alloc, 0, byte_size);
    } else {
        void *ptr = nullptr;
        if (vmaMapMemory(alloc->handle, vma_alloc, &ptr) != VK_SUCCESS) return false;
        std::memcpy(ptr, src, byte_size);
        vmaFlushAllocation(alloc->handle, vma_alloc, 0, byte_size);
        vmaUnmapMemory(alloc->handle, vma_alloc);
    }
    if (dt0 != 0u) {
        uint64_t now = plat_time_ns();
        diag_io_record_gpu_transfer(DIAG_XFER_BUF_UPLOAD, byte_size, now > dt0 ? (now - dt0) : 0u);
    }
    PROF_ADD_MEM_TRANSFER(byte_size);
    return true;
}

void mlb_vma_flush_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                          VkDeviceSize offset, VkDeviceSize size) {
    if (!alloc || !buf || buf->buffer == VK_NULL_HANDLE || size == 0) return;
    auto vma_alloc = static_cast<VmaAllocation>(buf->allocation);
    vmaFlushAllocation(alloc->handle, vma_alloc, offset, size);
}

bool mlb_vma_readback_buffer_range(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                                   VkDeviceSize offset, void *dst, size_t byte_size) {
    if (!alloc || !buf || !dst || offset > buf->size || byte_size > buf->size - offset) return false;
    if (byte_size == 0u) return true;
    uint64_t t0 = PROF_TIME_NOW();
    uint64_t dt0 = diag_is_enabled() ? plat_time_ns() : 0u;
    (void)t0;
    auto vma_alloc = static_cast<VmaAllocation>(buf->allocation);
    if (buf->mapped) {
        vmaInvalidateAllocation(alloc->handle, vma_alloc, offset, byte_size);
        std::memcpy(dst, static_cast<const uint8_t *>(buf->mapped) + offset, byte_size);
    } else {
        void *ptr = nullptr;
        if (vmaMapMemory(alloc->handle, vma_alloc, &ptr) != VK_SUCCESS) return false;
        vmaInvalidateAllocation(alloc->handle, vma_alloc, offset, byte_size);
        std::memcpy(dst, static_cast<const uint8_t *>(ptr) + offset, byte_size);
        vmaUnmapMemory(alloc->handle, vma_alloc);
    }
    if (dt0 != 0u) {
        uint64_t now = plat_time_ns();
        diag_io_record_gpu_transfer(DIAG_XFER_READBACK, byte_size, now > dt0 ? (now - dt0) : 0u);
    }
    PROF_ADD_READBACK(PROF_TIME_NOW() - t0);
    return true;
}

bool mlb_vma_readback_buffer(MlbVmaAllocator *alloc, MlbVmaBuffer *buf,
                             void *dst, size_t byte_size) {
    return mlb_vma_readback_buffer_range(alloc, buf, 0u, dst, byte_size);
}

bool mlb_vma_create_image_2d_array(MlbVmaAllocator *alloc,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t mip_levels,
                                   uint32_t array_layers,
                                   uint32_t bytes_per_pixel,
                                   VkFormat format,
                                   VkImageUsageFlags usage,
                                   VkImageCreateFlags create_flags,
                                   MlbVmaImage *out_img) {
    if (!alloc || !out_img) return false;
    std::memset(out_img, 0, sizeof(*out_img));

    uint32_t layers = array_layers ? array_layers : 1u;
    uint64_t est = 0;
    if (!mlb_vma_check_image_limits(width, height, mip_levels, bytes_per_pixel, &est)) {
        LOG_WARN_MSG(LOG_CAT_VK,
                     "Rejected implausible image descriptor (%ux%ux%u mips=%u bpp=%u)",
                     width, height, layers, mip_levels, bytes_per_pixel);
        return false;
    }
    if (layers > 1u) {
        if (est > MLB17_MAX_TEXTURE_BYTES / layers) {
            LOG_WARN_MSG(LOG_CAT_VK,
                         "Rejected oversized array image (%ux%ux%u mips=%u bpp=%u)",
                         width, height, layers, mip_levels, bytes_per_pixel);
            return false;
        }
        est *= layers;
    }

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags = create_flags;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.extent = { width, height, 1u };
    ici.mipLevels = mip_levels ? mip_levels : 1u;
    ici.arrayLayers = layers;
    ici.format = format;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ici.usage = usage;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

    VkImage img = VK_NULL_HANDLE;
    VmaAllocation vma_alloc = VK_NULL_HANDLE;
    VkResult r = vmaCreateImage(alloc->handle, &ici, &aci, &img, &vma_alloc, nullptr);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vmaCreateImage");
        return false;
    }

    out_img->image = img;
    out_img->allocation = static_cast<void *>(vma_alloc);
    out_img->width = width;
    out_img->height = height;
    out_img->depth = 1u;
    out_img->mip_levels = ici.mipLevels;
    out_img->array_layers = layers;
    out_img->format = format;
    out_img->estimated_bytes = est;
    PROF_ADD_MEM_ALLOC(est);
    diag_mem_record_vma_alloc(true, est);
    MLB17_TRACY_ALLOC(img, static_cast<size_t>(est));
    return true;
}

bool mlb_vma_create_image_2d(MlbVmaAllocator *alloc,
                             uint32_t width,
                             uint32_t height,
                             uint32_t mip_levels,
                             uint32_t bytes_per_pixel,
                             VkFormat format,
                             VkImageUsageFlags usage,
                             MlbVmaImage *out_img) {
    return mlb_vma_create_image_2d_array(alloc, width, height, mip_levels, 1u,
                                         bytes_per_pixel, format, usage, 0u, out_img);
}

bool mlb_vma_create_image_3d(MlbVmaAllocator *alloc,
                             uint32_t width,
                             uint32_t height,
                             uint32_t depth,
                             uint32_t mip_levels,
                             uint32_t bytes_per_pixel,
                             VkFormat format,
                             VkImageUsageFlags usage,
                             MlbVmaImage *out_img) {
    if (!alloc || !out_img || !width || !height) return false;
    uint32_t d = depth ? (depth > 2048u ? 2048u : depth) : 1u;
    uint64_t est = 0;
    if (!mlb_vma_check_image_limits(width, height, mip_levels, bytes_per_pixel, &est) ||
        est > MLB17_MAX_TEXTURE_BYTES / d) {
        LOG_WARN_MSG(LOG_CAT_VK,
                     "Rejected oversized 3D image (%ux%ux%u mips=%u bpp=%u)",
                     width, height, d, mip_levels, bytes_per_pixel);
        return false;
    }
    est *= d;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_3D;
    ici.extent = { width, height, d };
    ici.mipLevels = mip_levels ? mip_levels : 1u;
    ici.arrayLayers = 1u;
    ici.format = format;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ici.usage = usage;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

    VkImage img = VK_NULL_HANDLE;
    VmaAllocation vma_alloc = VK_NULL_HANDLE;
    VkResult r = vmaCreateImage(alloc->handle, &ici, &aci, &img, &vma_alloc, nullptr);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vmaCreateImage(3D)");
        return false;
    }

    out_img->image = img;
    out_img->allocation = static_cast<void *>(vma_alloc);
    out_img->width = width;
    out_img->height = height;
    out_img->depth = d;
    out_img->mip_levels = ici.mipLevels;
    out_img->array_layers = 1u;
    out_img->format = format;
    out_img->estimated_bytes = est;
    PROF_ADD_MEM_ALLOC(est);
    diag_mem_record_vma_alloc(true, est);
    MLB17_TRACY_ALLOC(img, static_cast<size_t>(est));
    return true;
}

void mlb_vma_destroy_image(MlbVmaAllocator *alloc, MlbVmaImage *img) {
    if (!alloc || !img || img->image == VK_NULL_HANDLE) return;
    MLB17_TRACY_FREE(img->image);
    diag_mem_record_vma_free(true, img->estimated_bytes);
    vmaDestroyImage(alloc->handle, img->image, static_cast<VmaAllocation>(img->allocation));
    std::memset(img, 0, sizeof(*img));
}

bool mlb_vma_get_budget(MlbVmaAllocator *alloc, MlbVmaBudget *out_budget) {
    if (!alloc || !out_budget) return false;
    std::memset(out_budget, 0, sizeof(*out_budget));
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(alloc->handle, budgets);
    for (uint32_t i = 0; i < VK_MAX_MEMORY_HEAPS; ++i) {
        out_budget->usage_bytes += budgets[i].usage;
        out_budget->budget_bytes += budgets[i].budget;
        out_budget->allocation_count += budgets[i].statistics.allocationCount;
    }
    return true;
}
