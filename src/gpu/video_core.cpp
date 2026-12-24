#include "gpu/video_core.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "gpu/gcn_decoder.h"
#include "gpu/gcn_recompiler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

struct CachedPipeline {
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

struct CachedShader {
    VkShaderModule module = VK_NULL_HANDLE;
    uint32_t used_buffers_mask = 0;
    uint32_t buf_sgpr_base[GCN_MAX_SSBO_BINDINGS]{};
    bool buf_is_ptr[GCN_MAX_SSBO_BINDINGS]{};
    bool buf_is_indirect[GCN_MAX_SSBO_BINDINGS]{};
    uint32_t buf_indirect_dw_off[GCN_MAX_SSBO_BINDINGS]{};
    uint32_t used_textures_mask = 0;
    uint32_t tex_sgpr_base[GCN_MAX_TEX_BINDINGS]{};
    uint32_t samp_sgpr_base[GCN_MAX_TEX_BINDINGS]{};
    bool tex_is_indirect[GCN_MAX_TEX_BINDINGS]{};
    uint32_t tex_indirect_dw_off[GCN_MAX_TEX_BINDINGS]{};
    bool samp_is_indirect[GCN_MAX_TEX_BINDINGS]{};
    uint32_t samp_indirect_dw_off[GCN_MAX_TEX_BINDINGS]{};
    uint32_t num_params_out = 0;
    uint32_t num_params_in = 0;
    bool is_fallback = false;
};

struct CachedGsShader {
    VkShaderModule module = VK_NULL_HANDLE;
};

struct GfxPipelineKey {
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
    uint32_t rt_format = 0;
    uint32_t depth_format = 0;
    uint32_t depth_state = 0; /* bit0=test, bit1=write, bits[4:2]=zfunc, bit5=has_color */
    uint32_t prim_type = 0;
    uint32_t cb_blend0 = 0;
    uint32_t use_rect_gs = 0;
    bool operator==(const GfxPipelineKey &o) const {
        return vs_hash == o.vs_hash && ps_hash == o.ps_hash &&
               rt_format == o.rt_format && depth_format == o.depth_format &&
               depth_state == o.depth_state && prim_type == o.prim_type &&
               cb_blend0 == o.cb_blend0 && use_rect_gs == o.use_rect_gs;
    }
};

struct GfxPipelineKeyHash {
    size_t operator()(const GfxPipelineKey &k) const {
        uint64_t h = k.vs_hash ^ (k.ps_hash * 0x9E3779B97F4A7C15ULL);
        h ^= (static_cast<uint64_t>(k.rt_format) << 32) |
             (static_cast<uint64_t>(k.depth_format) << 16) |
             (static_cast<uint64_t>(k.depth_state) << 10) |
             (static_cast<uint64_t>(k.prim_type) << 1) |
             k.use_rect_gs;
        h ^= static_cast<uint64_t>(k.cb_blend0) * 0xBF58476D1CE4E5B9ULL;
        return static_cast<size_t>(h ^ (h >> 30));
    }
};

struct CachedRenderTarget {
    uint64_t base_addr = 0;
    uint64_t cmask_addr = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool cleared_once = false;
};

struct CachedDepthTarget {
    uint64_t base_addr = 0;
    uint64_t htile_addr = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool cleared_once = false;
};

struct CachedGuestBuffer {
    MlbVmaBuffer buf{};
    size_t byte_sz = 0;
    uint64_t data_hash = 0;
    uint64_t last_used_flush = UINT64_MAX;
};

struct FrameRingSlice {
    VkDeviceSize off = 0;
    VkDeviceSize sz = 0;
    uint64_t data_hash = 0;
};

struct CachedTexture {
    uint64_t base_addr = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t swizzle_bits = 0;
    uint64_t data_hash = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct VideoCore {
    VkContext *vk = nullptr;
    MlbVmaAllocator *vma = nullptr;
    Pm4Processor *attached_pm4 = nullptr;
    VcIsMappedFn is_mapped_fn = nullptr;
    void *is_mapped_ctx = nullptr;
    std::mutex mu;

    /* Compute cache */
    std::unordered_map<uint64_t, CachedPipeline> pipelines;
    std::unordered_map<uint64_t, MlbVmaBuffer> buffers;

    /* Shared graphics resources */
    VkDescriptorSetLayout gfx_dsl = VK_NULL_HANDLE;
    VkPipelineLayout gfx_layout = VK_NULL_HANDLE;
    VkSampler default_sampler = VK_NULL_HANDLE;
    MlbVmaBuffer dummy_ssbo{};
    MlbVmaImage dummy_img{};
    VkImageView dummy_view = VK_NULL_HANDLE;
    bool gfx_ready = false;

    /* Graphics caches */
    std::unordered_map<uint64_t, CachedShader> gfx_shaders;
    std::unordered_map<uint32_t, CachedGsShader> rect_gs_shaders;
    std::unordered_map<GfxPipelineKey, VkPipeline, GfxPipelineKeyHash> gfx_pipelines;
    std::unordered_map<uint64_t, CachedRenderTarget> render_targets;
    std::unordered_map<uint64_t, CachedDepthTarget> depth_targets;
    std::unordered_map<uint64_t, CachedTexture> textures;
    uint64_t last_rt_addr = 0;

    /* Per-frame batched command recording, persistent ring upload buffer & guest buffer cache */
    static constexpr uint32_t kFrameMaxDescSets = 2048u;
    static constexpr VkDeviceSize kFrameUploadBytes = 64ULL * 1024ULL * 1024ULL;
    static constexpr size_t kLargeBufCacheThreshold = 4096u;
    static constexpr size_t kMaxGuestBufCacheBytes = 512ULL * 1024ULL * 1024ULL;
    VkCommandBuffer frame_cmd = VK_NULL_HANDLE;
    VkDescriptorPool frame_dpool = VK_NULL_HANDLE;
    VkFence frame_fence = VK_NULL_HANDLE;
    MlbVmaBuffer frame_upload_buf{};
    VkDeviceSize frame_upload_off = 0;
    uint32_t frame_sets_used = 0;
    bool frame_recording = false;

    std::unordered_map<uint64_t, CachedGuestBuffer> guest_bufs;
    size_t guest_buf_cache_bytes = 0;
    std::unordered_map<uint64_t, FrameRingSlice> frame_ring_cache;

    VideoCoreStats stats{};
};

static bool ensure_frame_cmd_locked(VideoCore *vc) {
    if (vc->frame_recording) return true;
    if (vc->frame_cmd == VK_NULL_HANDLE) return false;
    if (vkResetCommandBuffer(vc->frame_cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(vc->frame_cmd, &bi) != VK_SUCCESS) return false;
    vc->frame_recording = true;
    return true;
}

static void flush_frame_locked(VideoCore *vc) {
    if (!vc || !vc->frame_recording) return;
    VkDevice dev = vc->vk->device;
    if (vc->frame_upload_off > 0u) {
        mlb_vma_flush_buffer(vc->vma, &vc->frame_upload_buf, 0u, vc->frame_upload_off);
    }
    if (vkEndCommandBuffer(vc->frame_cmd) == VK_SUCCESS) {
        if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
        (void)vkResetFences(dev, 1, &vc->frame_fence);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &vc->frame_cmd;
        VkResult r = vkQueueSubmit(vc->vk->compute_queue, 1, &si, vc->frame_fence);
        if (r == VK_SUCCESS) {
            (void)vkWaitForFences(dev, 1, &vc->frame_fence, VK_TRUE, UINT64_MAX);
        } else {
            vk_ctx_check_result(r, "vc:vkQueueSubmit(frame_flush)");
        }
        if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);
    }
    if (vc->frame_dpool != VK_NULL_HANDLE) {
        (void)vkResetDescriptorPool(dev, vc->frame_dpool, 0);
    }
    vc->frame_sets_used = 0u;
    vc->frame_upload_off = 0u;
    vc->frame_ring_cache.clear();
    vc->frame_recording = false;
    vc->stats.frame_flushes++;
}

static bool alloc_frame_upload_locked(VideoCore *vc,
                                      size_t byte_sz,
                                      bool allow_flush,
                                      VkDeviceSize *out_off,
                                      uint8_t **out_ptr,
                                      size_t *out_padded) {
    if (!vc || !vc->frame_upload_buf.mapped || byte_sz == 0u) return false;
    size_t alloc_sz = std::max<size_t>(256u, (byte_sz + 255u) & ~size_t(255u));
    if (alloc_sz > vc->frame_upload_buf.size) return false;
    if (vc->frame_upload_off + alloc_sz > vc->frame_upload_buf.size) {
        if (!allow_flush) return false;
        flush_frame_locked(vc);
    }
    *out_off = vc->frame_upload_off;
    *out_ptr = static_cast<uint8_t *>(vc->frame_upload_buf.mapped) + vc->frame_upload_off;
    if (out_padded) *out_padded = alloc_sz;
    vc->frame_upload_off += alloc_sz;
    return true;
}

static bool init_graphics_shared_resources(VideoCore *vc) {
    VkDevice dev = vc->vk->device;
    VkDescriptorSetLayoutBinding bindings[GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS]{};
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    for (uint32_t i = 0; i < GCN_MAX_TEX_BINDINGS; ++i) {
        uint32_t idx = GCN_MAX_SSBO_BINDINGS + i;
        bindings[idx].binding = idx;
        bindings[idx].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[idx].descriptorCount = 1;
        bindings[idx].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS;
    dslci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &vc->gfx_dsl) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = 128u;
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &vc->gfx_dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev, &plci, nullptr, &vc->gfx_layout) != VK_SUCCESS) {
        return false;
    }

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &sci, nullptr, &vc->default_sampler) != VK_SUCCESS) {
        return false;
    }

    if (!mlb_vma_create_buffer(vc->vma, 256u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &vc->dummy_ssbo)) {
        return false;
    }
    uint8_t zeros[256]{};
    (void)mlb_vma_upload_buffer(vc->vma, &vc->dummy_ssbo, zeros, sizeof(zeros));

    if (!mlb_vma_create_image_2d(vc->vma, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 &vc->dummy_img)) {
        return false;
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = vc->dummy_img.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_view) != VK_SUCCESS) {
        return false;
    }

    /* Transition dummy image to SHADER_READ_ONLY_OPTIMAL and clear to opaque gray */
    if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vc->vk->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS) {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = vc->dummy_img.image;
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b1);
        VkClearColorValue cc{ { 0.5f, 0.5f, 0.5f, 1.0f } };
        VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, vc->dummy_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b2);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        (void)vkQueueSubmit(vc->vk->compute_queue, 1, &si, VK_NULL_HANDLE);
        (void)vkQueueWaitIdle(vc->vk->compute_queue);
        vkFreeCommandBuffers(dev, vc->vk->cmd_pool, 1, &cmd);
    }
    if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);

    /* Allocate per-frame batched command buffer, fence, descriptor pool, and 16 MiB ring buffer. */
    VkCommandBufferAllocateInfo fcbai{};
    fcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    fcbai.commandPool = vc->vk->cmd_pool;
    fcbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    fcbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(dev, &fcbai, &vc->frame_cmd) != VK_SUCCESS) {
        return false;
    }

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vkCreateFence(dev, &fci, nullptr, &vc->frame_fence) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorPoolSize fpools[2] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VideoCore::kFrameMaxDescSets * GCN_MAX_SSBO_BINDINGS },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VideoCore::kFrameMaxDescSets * GCN_MAX_TEX_BINDINGS }
    };
    VkDescriptorPoolCreateInfo fdpci{};
    fdpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    fdpci.maxSets = VideoCore::kFrameMaxDescSets;
    fdpci.poolSizeCount = 2;
    fdpci.pPoolSizes = fpools;
    if (vkCreateDescriptorPool(dev, &fdpci, nullptr, &vc->frame_dpool) != VK_SUCCESS) {
        return false;
    }

    if (!mlb_vma_create_buffer(vc->vma, VideoCore::kFrameUploadBytes,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VMA_BUF_HOST_VISIBLE_SEQ_WRITE,
                               &vc->frame_upload_buf)) {
        return false;
    }

    vc->gfx_ready = true;
    return true;
}

VideoCore *vc_create(VkContext *vk) {
    if (!vk || !vk->initialized) return nullptr;
    MlbVmaAllocator *vma = mlb_vma_create(vk);
    if (!vma) return nullptr;
    auto *vc = new VideoCore();
    vc->vk = vk;
    vc->vma = vma;
    if (!init_graphics_shared_resources(vc)) {
        LOG_WARN_MSG(LOG_CAT_VK, "VideoCore shared graphics resources init failed; compute-only");
    }
    return vc;
}

void vc_destroy(VideoCore *vc) {
    if (!vc) return;
    if (vc->attached_pm4) {
        pm4_set_callbacks(vc->attached_pm4, nullptr);
        vc->attached_pm4 = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(vc->mu);
        flush_frame_locked(vc);
    }
    VkDevice dev = vc->vk->device;
    vkDeviceWaitIdle(dev);

    mlb_vma_destroy_buffer(vc->vma, &vc->frame_upload_buf);
    if (vc->frame_dpool) vkDestroyDescriptorPool(dev, vc->frame_dpool, nullptr);
    if (vc->frame_fence) vkDestroyFence(dev, vc->frame_fence, nullptr);
    if (vc->frame_cmd) vkFreeCommandBuffers(dev, vc->vk->cmd_pool, 1, &vc->frame_cmd);

    for (auto &[_, p] : vc->gfx_pipelines) {
        if (p) vkDestroyPipeline(dev, p, nullptr);
    }
    vc->gfx_pipelines.clear();

    for (auto &[_, cs] : vc->gfx_shaders) {
        if (cs.module) vkDestroyShaderModule(dev, cs.module, nullptr);
    }
    vc->gfx_shaders.clear();

    for (auto &[_, gs] : vc->rect_gs_shaders) {
        if (gs.module) vkDestroyShaderModule(dev, gs.module, nullptr);
    }
    vc->rect_gs_shaders.clear();

    for (auto &[_, rt] : vc->render_targets) {
        if (rt.view) vkDestroyImageView(dev, rt.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &rt.image);
    }
    vc->render_targets.clear();

    for (auto &[_, dt] : vc->depth_targets) {
        if (dt.view) vkDestroyImageView(dev, dt.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &dt.image);
    }
    vc->depth_targets.clear();

    for (auto &[_, gb] : vc->guest_bufs) {
        mlb_vma_destroy_buffer(vc->vma, &gb.buf);
    }
    vc->guest_bufs.clear();
    vc->guest_buf_cache_bytes = 0;
    vc->frame_ring_cache.clear();

    for (auto &[_, tex] : vc->textures) {
        if (tex.view) vkDestroyImageView(dev, tex.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &tex.image);
    }
    vc->textures.clear();

    if (vc->dummy_view) vkDestroyImageView(dev, vc->dummy_view, nullptr);
    mlb_vma_destroy_image(vc->vma, &vc->dummy_img);
    mlb_vma_destroy_buffer(vc->vma, &vc->dummy_ssbo);
    if (vc->default_sampler) vkDestroySampler(dev, vc->default_sampler, nullptr);
    if (vc->gfx_layout) vkDestroyPipelineLayout(dev, vc->gfx_layout, nullptr);
    if (vc->gfx_dsl) vkDestroyDescriptorSetLayout(dev, vc->gfx_dsl, nullptr);

    for (auto &[_, cp] : vc->pipelines) {
        if (cp.pipeline) vkDestroyPipeline(dev, cp.pipeline, nullptr);
        if (cp.layout) vkDestroyPipelineLayout(dev, cp.layout, nullptr);
        if (cp.dsl) vkDestroyDescriptorSetLayout(dev, cp.dsl, nullptr);
        if (cp.module) vkDestroyShaderModule(dev, cp.module, nullptr);
    }
    vc->pipelines.clear();

    for (auto &[_, buf] : vc->buffers) {
        mlb_vma_destroy_buffer(vc->vma, &buf);
    }
    vc->buffers.clear();

    mlb_vma_destroy(vc->vma);
    delete vc;
}

void vc_set_mapping_callback(VideoCore *vc, VcIsMappedFn fn, void *ctx) {
    if (!vc) return;
    std::lock_guard<std::mutex> lk(vc->mu);
    vc->is_mapped_fn = fn;
    vc->is_mapped_ctx = ctx;
}

MlbVmaAllocator *vc_get_vma(VideoCore *vc) {
    return vc ? vc->vma : nullptr;
}

/* =========================== FORMAT & DETILING =========================== */

static VkFormat map_cb_format(uint32_t dfmt, uint32_t nfmt, uint32_t swap, uint32_t *out_bpp) {
    if (dfmt == 12u) { /* 16_16_16_16 */
        *out_bpp = 8u;
        return (nfmt == 7u) ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R16G16B16A16_UNORM;
    }
    if (dfmt == 14u) { /* 32_32_32_32 */
        *out_bpp = 16u;
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    if (dfmt == 1u) { /* 8 */
        *out_bpp = 1u;
        return VK_FORMAT_R8_UNORM;
    }
    /* dfmt=10 (8_8_8_8); CB num_format=6 is SRGB */
    *out_bpp = 4u;
    if (nfmt == 6u) {
        return (swap == 1u) ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
    }
    return (swap == 1u) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

static VkFormat map_tsharp_format(uint32_t dfmt, uint32_t nfmt, uint32_t *out_bpp, bool *out_bc) {
    *out_bc = false;
    bool is_srgb = (nfmt == 9u || nfmt == 6u);
    switch (dfmt) {
    case 1u:  *out_bpp = 1u; return VK_FORMAT_R8_UNORM;
    case 10u: *out_bpp = 4u; return is_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    case 12u: *out_bpp = 8u; return (nfmt == 7u) ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R16G16B16A16_UNORM;
    case 14u: *out_bpp = 16u; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 35u: *out_bpp = 8u; *out_bc = true; return is_srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 36u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case 37u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case 38u: *out_bpp = 8u; *out_bc = true; return VK_FORMAT_BC4_UNORM_BLOCK;
    case 39u: *out_bpp = 16u; *out_bc = true; return VK_FORMAT_BC5_UNORM_BLOCK;
    case 40u: *out_bpp = 16u; *out_bc = true; return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 41u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    default:  *out_bpp = 4u; return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

static VkComponentSwizzle map_tsharp_swizzle(uint32_t sel) {
    switch (sel & 7u) {
    case 0u: return VK_COMPONENT_SWIZZLE_ZERO;
    case 1u: return VK_COMPONENT_SWIZZLE_ONE;
    case 4u: return VK_COMPONENT_SWIZZLE_R;
    case 5u: return VK_COMPONENT_SWIZZLE_G;
    case 6u: return VK_COMPONENT_SWIZZLE_B;
    case 7u: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

static uint64_t hash_guest_tex_sample(const uint8_t *src, size_t byte_len) {
    uint64_t h = 14695981039346656037ULL;
    auto mix_range = [&](size_t off, size_t len) {
        if (off >= byte_len) return;
        size_t end = std::min(byte_len, off + len);
        for (size_t i = off; i < end; ++i) {
            h ^= src[i];
            h *= 1099511628211ULL;
        }
    };
    if (byte_len <= 512u) {
        mix_range(0u, byte_len);
    } else {
        for (size_t i = 0; i < 8u; ++i) {
            size_t off = (i * (byte_len - 64u)) / 7u;
            mix_range(off, 64u);
        }
    }
    return h;
}

static uint32_t morton_2d_8x8(uint32_t x, uint32_t y) {
    /* AMD 1D thin micro-tile 8x8 element index */
    uint32_t idx = ((x & 1u) << 0) | ((y & 1u) << 1) |
                   ((x & 2u) << 1) | ((y & 2u) << 2) |
                   ((x & 4u) << 2) | ((y & 4u) << 3);
    return idx;
}

static void detile_1d_thin_pitch(const uint8_t *src, uint8_t *dst,
                                 uint32_t width_elems, uint32_t height_elems,
                                 uint32_t pitch_elems, uint32_t elem_bytes) {
    uint32_t tiles_x = (pitch_elems + 7u) / 8u;
    size_t tile_bytes = 64u * elem_bytes;
    for (uint32_t y = 0; y < height_elems; ++y) {
        uint32_t ty = y >> 3;
        uint32_t ly = y & 7u;
        for (uint32_t x = 0; x < width_elems; ++x) {
            uint32_t tx = x >> 3;
            uint32_t lx = x & 7u;
            size_t src_off = ((size_t)ty * tiles_x + tx) * tile_bytes +
                             (size_t)morton_2d_8x8(lx, ly) * elem_bytes;
            size_t dst_off = ((size_t)y * width_elems + x) * elem_bytes;
            std::memcpy(dst + dst_off, src + src_off, elem_bytes);
        }
    }
}

bool vc_validate_tsharp(const VideoCore *vc,
                        const uint32_t tsharp[8],
                        uint32_t bytes_per_pixel,
                        uint64_t *out_base_addr,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint32_t *out_mips,
                        uint64_t *out_bytes) {
    if (!tsharp || bytes_per_pixel == 0) return false;

    uint64_t base_addr = (static_cast<uint64_t>(tsharp[0]) << 8) |
                         (static_cast<uint64_t>(tsharp[1] & 0xFFu) << 40);
    uint32_t width = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t height = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t mips = ((tsharp[3] >> 12) & 0xFu) + 1u;

    uint64_t est = 0;
    if (base_addr == 0 || !mlb_vma_check_image_limits(width, height, mips, bytes_per_pixel, &est)) {
        if (vc) const_cast<VideoCore *>(vc)->stats.rejected_tsharps++;
        return false;
    }

    if (vc && vc->is_mapped_fn &&
        !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), est)) {
        const_cast<VideoCore *>(vc)->stats.rejected_tsharps++;
        return false;
    }

    if (out_base_addr) *out_base_addr = base_addr;
    if (out_width) *out_width = width;
    if (out_height) *out_height = height;
    if (out_mips) *out_mips = mips;
    if (out_bytes) *out_bytes = est;
    return true;
}

/* =========================== COMPUTE DISPATCH =========================== */

static bool get_or_create_cs_pipeline(VideoCore *vc,
                                      const GcnRecompileInput &input,
                                      uint64_t hash,
                                      CachedPipeline **out_cp) {
    auto it = vc->pipelines.find(hash);
    if (it != vc->pipelines.end()) {
        vc->stats.shader_cache_hits++;
        vc->stats.pipeline_cache_hits++;
        PROF_ADD_PIPELINE_HIT();
        *out_cp = &it->second;
        return true;
    }

    vc->stats.shader_cache_misses++;
    vc->stats.pipeline_cache_misses++;
    PROF_ADD_PIPELINE_MISS();

    GcnRecompileOutput rec{};
    if (!gcn_recompile_cs_sirit(&input, &rec)) {
        LOG_ERROR_MSG(LOG_CAT_GCN, "GCN Sirit recompile failed: %s", rec.error);
        return false;
    }

    VkDevice dev = vc->vk->device;
    CachedPipeline cp{};

    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = rec.spv_word_count * sizeof(uint32_t);
    smci.pCode = rec.spv_words;
    VkResult r = vkCreateShaderModule(dev, &smci, nullptr, &cp.module);
    gcn_recompile_output_destroy(&rec);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreateShaderModule");
        return false;
    }

    VkDescriptorSetLayoutBinding bind{};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 1;
    dslci.pBindings = &bind;
    r = vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &cp.dsl);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreateDescriptorSetLayout");
        vkDestroyShaderModule(dev, cp.module, nullptr);
        return false;
    }

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &cp.dsl;
    r = vkCreatePipelineLayout(dev, &plci, nullptr, &cp.layout);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreatePipelineLayout");
        vkDestroyDescriptorSetLayout(dev, cp.dsl, nullptr);
        vkDestroyShaderModule(dev, cp.module, nullptr);
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = cp.module;
    cpci.stage.pName = "main";
    cpci.layout = cp.layout;

    uint64_t tp0 = PROF_TIME_NOW();
    (void)tp0;
    r = vkCreateComputePipelines(dev, vc->vk->pipeline_cache, 1, &cpci, nullptr, &cp.pipeline);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreateComputePipelines");
        vkDestroyPipelineLayout(dev, cp.layout, nullptr);
        vkDestroyDescriptorSetLayout(dev, cp.dsl, nullptr);
        vkDestroyShaderModule(dev, cp.module, nullptr);
        return false;
    }
    PROF_ADD_PIPELINE_CREATE(PROF_TIME_NOW() - tp0);

    auto [ins_it, _] = vc->pipelines.emplace(hash, cp);
    *out_cp = &ins_it->second;
    return true;
}

bool vc_dispatch_gcn_cs(VideoCore *vc,
                        const uint32_t *gcn_code,
                        size_t gcn_dwords,
                        uint32_t local_size_x,
                        uint32_t group_count_x,
                        uint32_t *guest_buf,
                        size_t elem_count,
                        double *out_gpu_ms) {
    if (!vc || !gcn_code || gcn_dwords == 0 || !guest_buf || elem_count == 0) return false;
    std::lock_guard<std::mutex> lk(vc->mu);
    flush_frame_locked(vc);

    GcnRecompileInput inp{ gcn_code, gcn_dwords, local_size_x, 1u, 1u };
    uint64_t hash = gcn_hash_compute_shader(&inp);

    CachedPipeline *cp = nullptr;
    if (!get_or_create_cs_pipeline(vc, inp, hash, &cp)) return false;

    uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(guest_buf));
    size_t byte_sz = elem_count * sizeof(uint32_t);
    MlbVmaBuffer *vbuf = nullptr;

    auto bit = vc->buffers.find(key);
    if (bit != vc->buffers.end() && bit->second.size >= byte_sz) {
        vc->stats.buffer_cache_hits++;
        PROF_ADD_BUF_HIT();
        vbuf = &bit->second;
    } else {
        if (bit != vc->buffers.end()) {
            mlb_vma_destroy_buffer(vc->vma, &bit->second);
            vc->buffers.erase(bit);
        }
        vc->stats.buffer_cache_misses++;
        PROF_ADD_BUF_MISS();
        MlbVmaBuffer nb{};
        if (!mlb_vma_create_buffer(vc->vma, byte_sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                   VMA_BUF_HOST_VISIBLE_RANDOM, &nb)) {
            return false;
        }
        auto [ins_it, _] = vc->buffers.emplace(key, nb);
        vbuf = &ins_it->second;
    }

    if (!mlb_vma_upload_buffer(vc->vma, vbuf, guest_buf, byte_sz)) return false;

    VkDevice dev = vc->vk->device;
    VkDescriptorPoolSize dps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;

    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkResult r = vkCreateDescriptorPool(dev, &dpci, nullptr, &dpool);
    if (r != VK_SUCCESS) { vk_ctx_check_result(r, "vc:vkCreateDescriptorPool"); return false; }

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &cp->dsl;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    r = vkAllocateDescriptorSets(dev, &dsai, &dset);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkAllocateDescriptorSets");
        vkDestroyDescriptorPool(dev, dpool, nullptr);
        return false;
    }

    VkDescriptorBufferInfo dbi{ vbuf->buffer, 0, byte_sz };
    VkWriteDescriptorSet wds{};
    wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds.dstSet = dset;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(dev, 1, &wds, 0, nullptr);
    PROF_ADD_DESC_UPDATES(1);

    if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vc->vk->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    r = vkAllocateCommandBuffers(dev, &cbai, &cmd);
    if (r != VK_SUCCESS) {
        if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);
        vk_ctx_check_result(r, "vc:vkAllocateCommandBuffers");
        vkDestroyDescriptorPool(dev, dpool, nullptr);
        return false;
    }

    VkCommandBufferBeginInfo cbbi{};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &cbbi);
    if (vc->vk->query_pool) {
        vkCmdResetQueryPool(cmd, vc->vk->query_pool, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vc->vk->query_pool, 0);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp->layout, 0, 1, &dset, 0, nullptr);
    vkCmdDispatch(cmd, group_count_x, 1, 1);
    if (vc->vk->query_pool) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vc->vk->query_pool, 1);
    }
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;

    PROF_BREADCRUMB(2, 0x15u, hash, key, "vc_dispatch_gcn_cs");
    uint64_t tw0 = PROF_TIME_NOW();
    (void)tw0;
    r = vkQueueSubmit(vc->vk->compute_queue, 1, &si, VK_NULL_HANDLE);
    if (r == VK_SUCCESS) r = vkQueueWaitIdle(vc->vk->compute_queue);
    PROF_ADD_SYNC(PROF_TIME_NOW() - tw0);

    bool ok = (r == VK_SUCCESS);
    if (!ok) {
        vk_ctx_check_result(r, "vc:vkQueueSubmit/WaitIdle");
    } else {
        if (vc->vk->query_pool && out_gpu_ms) {
            uint64_t ts[2]{ 0, 0 };
            if (vkGetQueryPoolResults(dev, vc->vk->query_pool, 0, 2, sizeof(ts), ts,
                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                double ns = static_cast<double>(ts[1] - ts[0]) *
                            static_cast<double>(vc->vk->caps.timestamp_period_ns);
                *out_gpu_ms = ns / 1e6;
                prof_record_gpu_frame_ns(static_cast<uint64_t>(ns));
            }
        }
        ok = mlb_vma_readback_buffer(vc->vma, vbuf, guest_buf, byte_sz);
        vc->stats.dispatches++;
        PROF_ADD_DISPATCH(1);
    }

    vkFreeCommandBuffers(dev, vc->vk->cmd_pool, 1, &cmd);
    if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);
    vkDestroyDescriptorPool(dev, dpool, nullptr);
    return ok;
}

/* =========================== GRAPHICS DRAW PATH =========================== */

static CachedRenderTarget *get_or_create_rt(VideoCore *vc,
                                            uint64_t base_addr,
                                            uint32_t w,
                                            uint32_t h,
                                            VkFormat fmt,
                                            uint32_t bpp) {
    auto it = vc->render_targets.find(base_addr);
    if (it != vc->render_targets.end() &&
        it->second.image.width == w &&
        it->second.image.height == h &&
        it->second.image.format == fmt) {
        return &it->second;
    }
    if (it != vc->render_targets.end()) {
        flush_frame_locked(vc);
        if (it->second.view) vkDestroyImageView(vc->vk->device, it->second.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &it->second.image);
        vc->render_targets.erase(it);
    }

    CachedRenderTarget rt{};
    rt.base_addr = base_addr;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!mlb_vma_create_image_2d(vc->vma, w, h, 1, bpp, fmt, usage, &rt.image)) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = rt.image.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &rt.view) != VK_SUCCESS) {
        mlb_vma_destroy_image(vc->vma, &rt.image);
        return nullptr;
    }
    vc->stats.render_targets_created++;
    auto [ins, _] = vc->render_targets.emplace(base_addr, rt);
    return &ins->second;
}

static VkFormat map_db_z_format(uint32_t db_z_info, uint32_t *out_bpp) {
    uint32_t zfmt = db_z_info & 0x3u;
    if (zfmt == 1u) { if (out_bpp) *out_bpp = 2u; return VK_FORMAT_D16_UNORM; }
    if (zfmt == 3u) { if (out_bpp) *out_bpp = 4u; return VK_FORMAT_D32_SFLOAT; }
    if (out_bpp) *out_bpp = 4u;
    return VK_FORMAT_UNDEFINED;
}

static VkCompareOp map_gcn_compare_op(uint32_t zfunc) {
    switch (zfunc & 0x7u) {
    case 0u: return VK_COMPARE_OP_NEVER;
    case 1u: return VK_COMPARE_OP_LESS;
    case 2u: return VK_COMPARE_OP_EQUAL;
    case 3u: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 4u: return VK_COMPARE_OP_GREATER;
    case 5u: return VK_COMPARE_OP_NOT_EQUAL;
    case 6u: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static CachedDepthTarget *get_or_create_dt(VideoCore *vc,
                                           uint64_t base_addr,
                                           uint32_t w,
                                           uint32_t h,
                                           VkFormat fmt,
                                           uint32_t bpp) {
    auto it = vc->depth_targets.find(base_addr);
    if (it != vc->depth_targets.end() &&
        it->second.image.width == w &&
        it->second.image.height == h &&
        it->second.image.format == fmt) {
        return &it->second;
    }
    if (it != vc->depth_targets.end()) {
        flush_frame_locked(vc);
        if (it->second.view) vkDestroyImageView(vc->vk->device, it->second.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &it->second.image);
        vc->depth_targets.erase(it);
    }

    CachedDepthTarget dt{};
    dt.base_addr = base_addr;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!mlb_vma_create_image_2d(vc->vma, w, h, 1, bpp, fmt, usage, &dt.image)) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = dt.image.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &dt.view) != VK_SUCCESS) {
        mlb_vma_destroy_image(vc->vma, &dt.image);
        return nullptr;
    }
    auto [ins, _] = vc->depth_targets.emplace(base_addr, dt);
    return &ins->second;
}

static CachedShader *get_or_compile_gfx_shader(VideoCore *vc,
                                               const GcnGraphicsRecompileInput &inp,
                                               uint64_t *out_hash) {
    uint64_t hash = gcn_hash_graphics_shader(&inp);
    *out_hash = hash;
    auto it = vc->gfx_shaders.find(hash);
    if (it != vc->gfx_shaders.end()) {
        vc->stats.shader_cache_hits++;
        return &it->second;
    }
    vc->stats.shader_cache_misses++;

    GcnGraphicsRecompileOutput rec{};
    bool ok = gcn_recompile_graphics_sirit(&inp, &rec);
    bool fallback = false;
    if (!ok) {
        LOG_DEBUG_MSG(LOG_CAT_GCN, "Graphics shader compile failed (stage=%d): %s; using fallback",
                      (int)inp.stage, rec.error);
        GcnGraphicsRecompileInput fb{};
        fb.stage = inp.stage;
        fb.embedded_id = 0;
        fb.max_params_hint = inp.max_params_hint;
        ok = gcn_recompile_graphics_sirit(&fb, &rec);
        fallback = true;
    }
    if (!ok) return nullptr;

    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = rec.spv_word_count * sizeof(uint32_t);
    smci.pCode = rec.spv_words;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(vc->vk->device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) {
        gcn_graphics_output_destroy(&rec);
        vk_ctx_check_result(r, "vc:vkCreateShaderModule(gfx)");
        return nullptr;
    }

    CachedShader cs{};
    cs.module = mod;
    cs.used_buffers_mask = rec.used_buffers_mask;
    std::memcpy(cs.buf_sgpr_base, rec.buf_sgpr_base, sizeof(cs.buf_sgpr_base));
    std::memcpy(cs.buf_is_ptr, rec.buf_is_ptr, sizeof(cs.buf_is_ptr));
    std::memcpy(cs.buf_is_indirect, rec.buf_is_indirect, sizeof(cs.buf_is_indirect));
    std::memcpy(cs.buf_indirect_dw_off, rec.buf_indirect_dw_off, sizeof(cs.buf_indirect_dw_off));
    cs.used_textures_mask = rec.used_textures_mask;
    std::memcpy(cs.tex_sgpr_base, rec.tex_sgpr_base, sizeof(cs.tex_sgpr_base));
    std::memcpy(cs.samp_sgpr_base, rec.samp_sgpr_base, sizeof(cs.samp_sgpr_base));
    std::memcpy(cs.tex_is_indirect, rec.tex_is_indirect, sizeof(cs.tex_is_indirect));
    std::memcpy(cs.tex_indirect_dw_off, rec.tex_indirect_dw_off, sizeof(cs.tex_indirect_dw_off));
    std::memcpy(cs.samp_is_indirect, rec.samp_is_indirect, sizeof(cs.samp_is_indirect));
    std::memcpy(cs.samp_indirect_dw_off, rec.samp_indirect_dw_off, sizeof(cs.samp_indirect_dw_off));
    cs.num_params_out = rec.num_params_out;
    cs.num_params_in = rec.num_params_in;
    cs.is_fallback = fallback;
    gcn_graphics_output_destroy(&rec);

    if (fallback) vc->stats.shader_compile_fallbacks++;
    else vc->stats.shader_compile_ok++;

    auto [ins, _] = vc->gfx_shaders.emplace(hash, cs);
    return &ins->second;
}

static VkShaderModule get_or_compile_rect_gs(VideoCore *vc, uint32_t num_params) {
    auto it = vc->rect_gs_shaders.find(num_params);
    if (it != vc->rect_gs_shaders.end()) return it->second.module;

    GcnRecompileOutput rec{};
    if (!gcn_emit_rectlist_gs_sirit(num_params, &rec)) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = rec.spv_word_count * sizeof(uint32_t);
    smci.pCode = rec.spv_words;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(vc->vk->device, &smci, nullptr, &mod);
    gcn_recompile_output_destroy(&rec);
    if (r != VK_SUCCESS) return VK_NULL_HANDLE;
    vc->rect_gs_shaders.emplace(num_params, CachedGsShader{ mod });
    return mod;
}

static VkPipeline get_or_create_gfx_pipeline(VideoCore *vc,
                                             const CachedShader *vs,
                                             const CachedShader *ps,
                                             VkShaderModule gs_mod,
                                             const GfxPipelineKey &key) {
    auto it = vc->gfx_pipelines.find(key);
    if (it != vc->gfx_pipelines.end()) {
        vc->stats.pipeline_cache_hits++;
        return it->second;
    }
    vc->stats.pipeline_cache_misses++;

    VkPipelineShaderStageCreateInfo stages[3]{};
    uint32_t stage_cnt = 0;
    stages[stage_cnt].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_cnt].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[stage_cnt].module = vs->module;
    stages[stage_cnt].pName = "main";
    stage_cnt++;

    if (gs_mod != VK_NULL_HANDLE) {
        stages[stage_cnt].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[stage_cnt].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
        stages[stage_cnt].module = gs_mod;
        stages[stage_cnt].pName = "main";
        stage_cnt++;
    }

    stages[stage_cnt].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_cnt].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[stage_cnt].module = ps->module;
    stages[stage_cnt].pName = "main";
    stage_cnt++;

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    if (key.prim_type == 0x01u) ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    else if (key.prim_type == 0x02u) ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    else if (key.prim_type == 0x06u) ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    else ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    bool has_color = (key.depth_state & (1u << 5)) != 0u;
    auto map_gcn_blend_factor = [](uint32_t f) -> VkBlendFactor {
        switch (f & 0x1Fu) {
        case 0u:  return VK_BLEND_FACTOR_ZERO;
        case 1u:  return VK_BLEND_FACTOR_ONE;
        case 2u:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 3u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 4u:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 5u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 6u:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 7u:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 8u:  return VK_BLEND_FACTOR_DST_COLOR;
        case 9u:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 10u: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 13u: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 14u: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 15u: return VK_BLEND_FACTOR_SRC1_COLOR;
        case 16u: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case 17u: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case 18u: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 19u: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 20u: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default:  return VK_BLEND_FACTOR_ONE;
        }
    };
    auto map_gcn_blend_op = [](uint32_t op) -> VkBlendOp {
        switch (op & 0x7u) {
        case 0u: return VK_BLEND_OP_ADD;
        case 1u: return VK_BLEND_OP_SUBTRACT;
        case 2u: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 3u: return VK_BLEND_OP_MIN;
        case 4u: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
        }
    };
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if ((key.cb_blend0 & (1u << 30)) != 0u) {
        uint32_t b = key.cb_blend0;
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = map_gcn_blend_factor(b & 0x1Fu);
        cba.colorBlendOp = map_gcn_blend_op((b >> 5) & 0x7u);
        cba.dstColorBlendFactor = map_gcn_blend_factor((b >> 8) & 0x1Fu);
        if ((b & (1u << 29)) != 0u) { /* SEPARATE_ALPHA_BLEND */
            cba.srcAlphaBlendFactor = map_gcn_blend_factor((b >> 16) & 0x1Fu);
            cba.alphaBlendOp = map_gcn_blend_op((b >> 21) & 0x7u);
            cba.dstAlphaBlendFactor = map_gcn_blend_factor((b >> 24) & 0x1Fu);
        } else {
            cba.srcAlphaBlendFactor = cba.srcColorBlendFactor;
            cba.alphaBlendOp = cba.colorBlendOp;
            cba.dstAlphaBlendFactor = cba.dstColorBlendFactor;
        }
    }

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = has_color ? 1u : 0u;
    cb.pAttachments = has_color ? &cba : nullptr;

    VkPipelineDepthStencilStateCreateInfo dss{};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = (key.depth_state & (1u << 0)) ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = (key.depth_state & (1u << 1)) ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = map_gcn_compare_op((key.depth_state >> 2) & 0x7u);

    const VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn_states;

    VkFormat color_fmt = static_cast<VkFormat>(key.rt_format);
    VkPipelineRenderingCreateInfo prci{};
    prci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    prci.colorAttachmentCount = has_color ? 1u : 0u;
    prci.pColorAttachmentFormats = has_color ? &color_fmt : nullptr;
    prci.depthAttachmentFormat = static_cast<VkFormat>(key.depth_format);

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.pNext = &prci;
    gpci.stageCount = stage_cnt;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = vc->gfx_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(vc->vk->device, vc->vk->pipeline_cache, 1, &gpci, nullptr, &pipe);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreateGraphicsPipelines");
        return VK_NULL_HANDLE;
    }
    vc->stats.graphics_pipelines_created++;
    vc->gfx_pipelines.emplace(key, pipe);
    return pipe;
}

static MlbVmaBuffer *upload_guest_buffer(VideoCore *vc, uint64_t addr, size_t byte_sz, VkBufferUsageFlags usage) {
    if (addr < 0x10000ULL || byte_sz == 0 || byte_sz > (64ULL * 1024ULL * 1024ULL)) return nullptr;
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), byte_sz)) {
        return nullptr;
    }
    size_t alloc_sz = std::max<size_t>(16u, (byte_sz + 15u) & ~size_t(15u));
    uint64_t key = addr ^ (static_cast<uint64_t>(usage) << 48);
    auto it = vc->buffers.find(key);
    MlbVmaBuffer *vb = nullptr;
    if (it != vc->buffers.end() && it->second.size >= alloc_sz) {
        vb = &it->second;
    } else {
        if (it != vc->buffers.end()) {
            mlb_vma_destroy_buffer(vc->vma, &it->second);
            vc->buffers.erase(it);
        }
        MlbVmaBuffer nb{};
        if (!mlb_vma_create_buffer(vc->vma, alloc_sz, usage, VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
            return nullptr;
        }
        auto [ins, _] = vc->buffers.emplace(key, nb);
        vb = &ins->second;
    }
    if (alloc_sz == byte_sz) {
        if (!mlb_vma_upload_buffer(vc->vma, vb, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), byte_sz)) {
            return nullptr;
        }
    } else {
        std::vector<uint8_t> padded(alloc_sz, 0u);
        std::memcpy(padded.data(), reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), byte_sz);
        if (!mlb_vma_upload_buffer(vc->vma, vb, padded.data(), alloc_sz)) {
            return nullptr;
        }
    }
    return vb;
}

static CachedTexture *upload_cpu_texture(VideoCore *vc, const uint32_t tsharp[8]) {
    uint64_t base_addr = (static_cast<uint64_t>(tsharp[0]) << 8) |
                         (static_cast<uint64_t>(tsharp[1] & 0xFFu) << 40);
    if (base_addr < 0x10000ULL) return nullptr;

    uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
    uint32_t nfmt = (tsharp[1] >> 26) & 0xFu;
    uint32_t w = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t h = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t swizzle_bits = tsharp[3] & 0xFFFu;
    uint32_t tiling = (tsharp[3] >> 20) & 0x1Fu;
    uint32_t pitch = ((tsharp[4] >> 13) & 0x3FFFu) + 1u;
    if (pitch < w) pitch = w;

    uint32_t elem_bytes = 4u;
    bool is_bc = false;
    VkFormat fmt = map_tsharp_format(dfmt, nfmt, &elem_bytes, &is_bc);

    uint64_t est = 0;
    if (!mlb_vma_check_image_limits(w, h, 1u, is_bc ? 1u : elem_bytes, &est)) {
        vc->stats.rejected_tsharps++;
        return nullptr;
    }

    uint32_t width_elems = is_bc ? ((w + 3u) / 4u) : w;
    uint32_t height_elems = is_bc ? ((h + 3u) / 4u) : h;
    uint32_t pitch_elems = is_bc ? ((pitch + 3u) / 4u) : pitch;
    if (pitch_elems < width_elems) pitch_elems = width_elems;

    size_t linear_sz = static_cast<size_t>(width_elems) * static_cast<size_t>(height_elems) * elem_bytes;
    size_t src_sz = 0u;
    if (tiling == 0x0Du) {
        uint32_t tx = (pitch_elems + 7u) / 8u;
        uint32_t ty = (height_elems + 7u) / 8u;
        src_sz = static_cast<size_t>(tx) * static_cast<size_t>(ty) * 64u * elem_bytes;
    } else {
        src_sz = static_cast<size_t>(pitch_elems) * static_cast<size_t>(height_elems) * elem_bytes;
    }
    if (linear_sz == 0u || src_sz == 0u || src_sz > MLB17_MAX_TEXTURE_BYTES) {
        vc->stats.rejected_tsharps++;
        return nullptr;
    }
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), src_sz)) {
        vc->stats.rejected_tsharps++;
        return nullptr;
    }

    const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(base_addr));
    uint64_t data_hash = hash_guest_tex_sample(src, src_sz);

    auto it = vc->textures.find(base_addr);
    CachedTexture *reuse_target = nullptr;
    if (it != vc->textures.end() && it->second.width == w && it->second.height == h &&
        it->second.format == fmt && it->second.swizzle_bits == swizzle_bits) {
        if (it->second.data_hash == data_hash) {
            return &it->second;
        }
        reuse_target = &it->second;
    } else if (it != vc->textures.end()) {
        flush_frame_locked(vc);
        if (it->second.view) vkDestroyImageView(vc->vk->device, it->second.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &it->second.image);
        vc->textures.erase(it);
    }

    std::vector<uint8_t> linear(linear_sz);
    if (tiling == 0x0Du) {
        detile_1d_thin_pitch(src, linear.data(), width_elems, height_elems, pitch_elems, elem_bytes);
    } else {
        size_t row_bytes = static_cast<size_t>(width_elems) * elem_bytes;
        size_t src_stride = static_cast<size_t>(pitch_elems) * elem_bytes;
        for (uint32_t y = 0; y < height_elems; ++y) {
            std::memcpy(linear.data() + y * row_bytes, src + y * src_stride, row_bytes);
        }
    }

    CachedTexture *dst_tex = reuse_target;
    if (!dst_tex) {
        CachedTexture tex{};
        tex.base_addr = base_addr;
        tex.width = w;
        tex.height = h;
        tex.format = fmt;
        tex.swizzle_bits = swizzle_bits;
        if (!mlb_vma_create_image_2d(vc->vma, w, h, 1, is_bc ? 1u : elem_bytes, fmt,
                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     &tex.image)) {
            return nullptr;
        }
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = tex.image.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.components = {
            map_tsharp_swizzle(swizzle_bits >> 0),
            map_tsharp_swizzle(swizzle_bits >> 3),
            map_tsharp_swizzle(swizzle_bits >> 6),
            map_tsharp_swizzle(swizzle_bits >> 9)
        };
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &tex.view) != VK_SUCCESS) {
            mlb_vma_destroy_image(vc->vma, &tex.image);
            return nullptr;
        }
        auto [ins, _] = vc->textures.emplace(base_addr, tex);
        dst_tex = &ins->second;
    }

    VkDeviceSize stage_off = 0u;
    uint8_t *stage_ptr = nullptr;
    if (alloc_frame_upload_locked(vc, linear_sz, true, &stage_off, &stage_ptr, nullptr) &&
        ensure_frame_cmd_locked(vc)) {
        std::memcpy(stage_ptr, linear.data(), linear_sz);
        VkCommandBuffer cmd = vc->frame_cmd;
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.srcAccessMask = (dst_tex->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.oldLayout = dst_tex->layout;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = dst_tex->image.image;
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b1);
        VkBufferImageCopy region{};
        region.bufferOffset = stage_off;
        if (is_bc) {
            region.bufferRowLength = width_elems * 4u;
            region.bufferImageHeight = height_elems * 4u;
        }
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { w, h, 1 };
        vkCmdCopyBufferToImage(cmd, vc->frame_upload_buf.buffer, dst_tex->image.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b2);
    } else {
        /* Fallback for oversized textures exceeding the 16 MiB ring buffer */
        flush_frame_locked(vc);
        MlbVmaBuffer staging{};
        if (!mlb_vma_create_buffer(vc->vma, linear_sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                   VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &staging)) {
            return nullptr;
        }
        (void)mlb_vma_upload_buffer(vc->vma, &staging, linear.data(), linear_sz);
        if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = vc->vk->cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(vc->vk->device, &cbai, &cmd) == VK_SUCCESS) {
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bi);
            VkImageMemoryBarrier b1{};
            b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b1.srcAccessMask = (dst_tex->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
            b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b1.oldLayout = dst_tex->layout;
            b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.image = dst_tex->image.image;
            b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b1);
            VkBufferImageCopy region{};
            if (is_bc) {
                region.bufferRowLength = width_elems * 4u;
                region.bufferImageHeight = height_elems * 4u;
            }
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { w, h, 1 };
            vkCmdCopyBufferToImage(cmd, staging.buffer, dst_tex->image.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            VkImageMemoryBarrier b2 = b1;
            b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b2);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            (void)vkQueueSubmit(vc->vk->compute_queue, 1, &si, VK_NULL_HANDLE);
            (void)vkQueueWaitIdle(vc->vk->compute_queue);
            vkFreeCommandBuffers(vc->vk->device, vc->vk->cmd_pool, 1, &cmd);
        }
        if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);
        mlb_vma_destroy_buffer(vc->vma, &staging);
    }

    dst_tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dst_tex->data_hash = data_hash;
    if (!reuse_target) {
        vc->stats.textures_uploaded++;
        if (is_bc) vc->stats.bc_textures_uploaded++;
    }
    return dst_tex;
}

static size_t measure_guest_shader(VideoCore *vc, uint64_t addr, const uint32_t **out_code) {
    if (addr < 0x10000ULL) return 0u;
    uint32_t prefetch_bytes = vc->attached_pm4 ? pm4_lookup_shader_prefetch(vc->attached_pm4, addr) : 0u;
    size_t max_bytes = (prefetch_bytes >= 4u && prefetch_bytes <= 262144u) ? prefetch_bytes : 4096u;
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), max_bytes)) {
        /* Try smaller probe if default 4 KiB crossed a page boundary */
        if (prefetch_bytes == 0u && vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), 256u)) {
            max_bytes = 256u;
        } else {
            return 0u;
        }
    }
    const uint32_t *code = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(addr));
    size_t dw = gcn_measure_shader_dwords(code, max_bytes / 4u);
    if (dw == 0u) return 0u;
    *out_code = code;
    return dw;
}

static void vc_on_dispatch(void *udata, const Pm4DispatchInfo *disp) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || !vc->gfx_ready) return;
    /* Only 1D CMASK/HTILE fast-clear dispatches (0x111dff8500: gx=48 or 384, gy=1, gz=1)
     * trigger targeted RT/DT clears; never wipe unrelated render targets mid-frame. */
    if (!disp || disp->group_y != 1u || disp->group_z != 1u ||
        (disp->group_x != 48u && disp->group_x != 384u)) {
        return;
    }
    uint64_t clr_addr = static_cast<uint64_t>(disp->cs.user_data[0]) |
                        (static_cast<uint64_t>(disp->cs.user_data[1] & 0xFFFFu) << 32);
    std::lock_guard<std::mutex> lk(vc->mu);
    bool matched = false;
    if (clr_addr >= 0x10000ULL) {
        for (auto &[_, rt] : vc->render_targets) {
            if (rt.cmask_addr == clr_addr) {
                rt.cleared_once = false;
                vc->stats.rt_clears++;
                matched = true;
            }
        }
        for (auto &[_, dt] : vc->depth_targets) {
            if (dt.htile_addr == clr_addr) {
                dt.cleared_once = false;
                vc->stats.rt_clears++;
                matched = true;
            }
        }
    }
    if (!matched) {
        if (disp->group_x == 48u) {
            auto it = vc->render_targets.find(0x11169e0000ULL);
            if (it != vc->render_targets.end()) {
                it->second.cleared_once = false;
                vc->stats.rt_clears++;
            }
        } else if (disp->group_x == 384u) {
            auto it = vc->depth_targets.find(0x111b220000ULL);
            if (it != vc->depth_targets.end()) {
                it->second.cleared_once = false;
                vc->stats.rt_clears++;
            }
        }
    }
}

static void vc_execute_cb_resolve(VideoCore *vc, const Pm4DrawInfo *draw, uint32_t rt_w, uint32_t rt_h) {
    uint32_t src_bpp = 4u, dst_bpp = 4u;
    VkFormat src_fmt = map_cb_format(draw->cb[0].data_format, draw->cb[0].num_format, draw->cb[0].comp_swap, &src_bpp);
    VkFormat dst_fmt = map_cb_format(draw->cb[1].data_format, draw->cb[1].num_format, draw->cb[1].comp_swap, &dst_bpp);
    CachedRenderTarget *src_rt = get_or_create_rt(vc, draw->cb[0].base_addr, rt_w, rt_h, src_fmt, src_bpp);
    CachedRenderTarget *dst_rt = get_or_create_rt(vc, draw->cb[1].base_addr, rt_w, rt_h, dst_fmt, dst_bpp);
    if (!src_rt || !dst_rt || !ensure_frame_cmd_locked(vc)) {
        vc->stats.draws_skipped++;
        return;
    }

    VkCommandBuffer cmd = vc->frame_cmd;
    VkImageMemoryBarrier pre[2]{};
    pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre[0].oldLayout = src_rt->layout;
    pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].image = src_rt->image.image;
    pre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

    pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre[1].oldLayout = dst_rt->layout;
    pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].image = dst_rt->image.image;
    pre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, pre);

    VkImageBlit blit{};
    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[1] = { static_cast<int32_t>(rt_w), static_cast<int32_t>(rt_h), 1 };
    blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.dstOffsets[1] = { static_cast<int32_t>(rt_w), static_cast<int32_t>(rt_h), 1 };
    vkCmdBlitImage(cmd, src_rt->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_rt->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &blit, VK_FILTER_NEAREST);

    VkImageMemoryBarrier post[2]{};
    post[0] = pre[0];
    post[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    post[1] = pre[1];
    post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, 2, post);

    src_rt->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    dst_rt->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dst_rt->cleared_once = true;
    vc->stats.cb_resolves++;
    vc->stats.draws_executed++;
}

static void vc_on_draw(void *udata, const Pm4DrawInfo *draw) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || !draw || !vc->gfx_ready || !vc->vk->caps.dynamic_rendering_enabled) {
        if (vc) vc->stats.draws_skipped++;
        return;
    }
    uint32_t cb_mode = (draw->cb_color_control >> 4) & 7u;
    bool has_color = draw->cb[0].enabled && !(draw->cb_color_control != 0u && cb_mode == 0u);
    if (draw->cb_shader_mask != 0u && (draw->cb_target_mask & 0xFu) == 0u) {
        has_color = false;
    }

    uint32_t db_bpp = 4u;
    VkFormat depth_fmt = map_db_z_format(draw->db_z_info, &db_bpp);
    bool z_enable = (draw->db_depth_control & (1u << 1)) != 0u;
    bool z_write = (draw->db_depth_control & (1u << 2)) != 0u;
    uint32_t zfunc = (draw->db_depth_control >> 4) & 0x7u;
    bool has_depth = (depth_fmt != VK_FORMAT_UNDEFINED &&
                      draw->db_z_write_base >= 0x10000ULL &&
                      (z_enable || z_write));

    if (draw->index_count == 0u || (!has_color && !has_depth)) {
        vc->stats.draws_skipped++;
        return;
    }

    std::lock_guard<std::mutex> lk(vc->mu);

    uint32_t bpp = 4u;
    VkFormat rt_fmt = has_color
        ? map_cb_format(draw->cb[0].data_format, draw->cb[0].num_format, draw->cb[0].comp_swap, &bpp)
        : VK_FORMAT_UNDEFINED;
    uint32_t rt_w = has_color ? draw->cb[0].pitch_px : 1024u;
    uint32_t rt_h = has_color ? draw->cb[0].height_est : 1024u;
    if (draw->scissor.br_x > 0 && draw->scissor.br_y > 0) {
        rt_w = static_cast<uint32_t>(draw->scissor.br_x);
        rt_h = static_cast<uint32_t>(draw->scissor.br_y);
    } else if (draw->viewport.valid) {
        rt_w = static_cast<uint32_t>(std::fabs(draw->viewport.xscale) * 2.0f);
        rt_h = static_cast<uint32_t>(std::fabs(draw->viewport.yscale) * 2.0f);
    }
    rt_w = std::clamp(rt_w, 1u, MLB17_MAX_TEXTURE_DIM);
    rt_h = std::clamp(rt_h, 1u, MLB17_MAX_TEXTURE_DIM);

    /* CB_RESOLVE (mode 3): hardware resolve CB_COLOR0 -> CB_COLOR1 */
    if (cb_mode == 3u && draw->cb[0].enabled && draw->cb[1].enabled) {
        vc_execute_cb_resolve(vc, draw, rt_w, rt_h);
        return;
    }

    CachedRenderTarget *rt = has_color ? get_or_create_rt(vc, draw->cb[0].base_addr, rt_w, rt_h, rt_fmt, bpp) : nullptr;
    if (has_color && !rt) {
        vc->stats.draws_skipped++;
        return;
    }
    if (rt && draw->cb[0].cmask_addr >= 0x10000ULL) {
        rt->cmask_addr = draw->cb[0].cmask_addr;
    }
    CachedDepthTarget *dt = has_depth ? get_or_create_dt(vc, draw->db_z_write_base, rt_w, rt_h, depth_fmt, db_bpp) : nullptr;
    if (has_depth && !dt) {
        has_depth = false;
        depth_fmt = VK_FORMAT_UNDEFINED;
    }
    if (dt && draw->db_htile_base >= 0x10000ULL) {
        dt->htile_addr = draw->db_htile_base;
    }
    if (!rt && !dt) {
        vc->stats.draws_skipped++;
        return;
    }

    /* Compile / fetch VS & PS */
    const uint32_t *vs_code = nullptr;
    size_t vs_dw = draw->vs.embedded ? 0u : measure_guest_shader(vc, draw->vs.code_addr, &vs_code);
    GcnGraphicsRecompileInput vs_in{};
    vs_in.stage = GCN_STAGE_VS;
    vs_in.code = vs_code;
    vs_in.dword_count = vs_dw;
    std::memcpy(vs_in.user_data, draw->vs.user_data, sizeof(vs_in.user_data));
    vs_in.is_mapped_fn = vc->is_mapped_fn;
    vs_in.is_mapped_ctx = vc->is_mapped_ctx;
    vs_in.spi_vs_out_config = draw->spi_vs_out_config;
    vs_in.embedded_id = draw->vs.embedded ? static_cast<int32_t>(draw->vs.embedded_id) : (vs_dw ? -1 : 0);

    const uint32_t *ps_code = nullptr;
    size_t ps_dw = draw->ps.embedded ? 0u : measure_guest_shader(vc, draw->ps.code_addr, &ps_code);
    GcnGraphicsRecompileInput ps_in{};
    ps_in.stage = GCN_STAGE_PS;
    ps_in.code = ps_code;
    ps_in.dword_count = ps_dw;
    std::memcpy(ps_in.user_data, draw->ps.user_data, sizeof(ps_in.user_data));
    ps_in.is_mapped_fn = vc->is_mapped_fn;
    ps_in.is_mapped_ctx = vc->is_mapped_ctx;
    ps_in.spi_ps_input_ena = draw->spi_ps_input_ena;
    ps_in.embedded_id = draw->ps.embedded ? static_cast<int32_t>(draw->ps.embedded_id) : (ps_dw ? -1 : 0);

    uint64_t vs_hash = 0, ps_hash = 0;
    CachedShader *vs = get_or_compile_gfx_shader(vc, vs_in, &vs_hash);
    if (!vs) { vc->stats.draws_skipped++; return; }
    ps_in.max_params_hint = vs->num_params_out;
    CachedShader *ps = get_or_compile_gfx_shader(vc, ps_in, &ps_hash);
    if (!ps) { vc->stats.draws_skipped++; return; }

    /* Optional RectList GS (DI_PT_RECTLIST = 0x11) */
    bool want_rect_gs = (draw->prim_type == 0x11u && vc->vk->caps.has_geometry_shader);
    VkShaderModule gs_mod = want_rect_gs ? get_or_compile_rect_gs(vc, vs->num_params_out) : VK_NULL_HANDLE;
    if (gs_mod == VK_NULL_HANDLE) want_rect_gs = false;

    uint32_t depth_state = (has_color ? (1u << 5) : 0u);
    if (has_depth) {
        if (z_enable) depth_state |= (1u << 0);
        if (z_write) depth_state |= (1u << 1);
        depth_state |= ((zfunc & 0x7u) << 2);
    }

    GfxPipelineKey key{};
    key.vs_hash = vs_hash;
    key.ps_hash = ps_hash;
    key.rt_format = has_color ? static_cast<uint32_t>(rt_fmt) : 0u;
    key.depth_format = has_depth ? static_cast<uint32_t>(depth_fmt) : 0u;
    key.depth_state = depth_state;
    key.prim_type = draw->prim_type;
    key.cb_blend0 = (has_color && (draw->cb_blend0 & (1u << 30)) != 0u) ? draw->cb_blend0 : 0u;
    key.use_rect_gs = want_rect_gs ? 1u : 0u;

    VkPipeline pipe = get_or_create_gfx_pipeline(vc, vs, ps, gs_mod, key);
    if (pipe == VK_NULL_HANDLE) { vc->stats.draws_skipped++; return; }

    /* Resolve Texture bindings BEFORE buffer uploads so a texture flush cannot invalidate ring slices. */
    auto read_desc_words = [&](const uint32_t ud[16], uint32_t sg, bool indirect,
                               uint32_t dw_off, uint32_t count, uint32_t *out_w) -> bool {
        if (indirect) {
            if (sg + 1u >= 16u) return false;
            uint64_t tbl = static_cast<uint64_t>(ud[sg]) | (static_cast<uint64_t>(ud[sg + 1u]) << 32);
            uint64_t src_addr = tbl + static_cast<uint64_t>(dw_off) * 4u;
            if (tbl < 0x10000ULL) return false;
            if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(src_addr), count * 4u)) {
                return false;
            }
            std::memcpy(out_w, reinterpret_cast<const void *>(static_cast<uintptr_t>(src_addr)), count * 4u);
            return true;
        }
        if (sg + count > 16u) return false;
        std::memcpy(out_w, &ud[sg], count * 4u);
        return true;
    };

    VkDescriptorImageInfo img_infos[GCN_MAX_TEX_BINDINGS]{};
    std::vector<CachedRenderTarget *> sampled_rts;
    std::vector<CachedDepthTarget *> sampled_dts;
    for (uint32_t i = 0; i < GCN_MAX_TEX_BINDINGS; ++i) {
        img_infos[i] = { vc->default_sampler, vc->dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }
    for (uint32_t slot = 0; slot < GCN_MAX_TEX_BINDINGS; ++slot) {
        if ((ps->used_textures_mask & (1u << slot)) == 0u) continue;
        uint32_t tsharp[8]{};
        if (!read_desc_words(draw->ps.user_data, ps->tex_sgpr_base[slot],
                             ps->tex_is_indirect[slot], ps->tex_indirect_dw_off[slot], 8u, tsharp)) {
            continue;
        }
        if (ps->tex_is_indirect[slot]) vc->stats.indirect_textures_bound++;
        uint64_t tex_addr = (static_cast<uint64_t>(tsharp[0]) << 8) |
                            (static_cast<uint64_t>(tsharp[1] & 0xFFu) << 40);
        auto rtit = vc->render_targets.find(tex_addr);
        if (rtit != vc->render_targets.end() && &rtit->second != rt) {
            img_infos[slot] = { vc->default_sampler, rtit->second.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            sampled_rts.push_back(&rtit->second);
            vc->stats.rt_texture_reuses++;
        } else {
            auto dtit = vc->depth_targets.find(tex_addr);
            if (dtit != vc->depth_targets.end() && &dtit->second != dt) {
                img_infos[slot] = { vc->default_sampler, dtit->second.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
                sampled_dts.push_back(&dtit->second);
                vc->stats.rt_texture_reuses++;
            } else {
                CachedTexture *ct = upload_cpu_texture(vc, tsharp);
                if (ct) {
                    img_infos[slot] = { vc->default_sampler, ct->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                }
            }
        }
    }

    /* Flush proactively if descriptor pool is near capacity or ring is > 75% full. */
    if (vc->frame_sets_used >= (VideoCore::kFrameMaxDescSets - 16u) ||
        vc->frame_upload_off > ((VideoCore::kFrameUploadBytes * 3u) / 4u)) {
        flush_frame_locked(vc);
    }

    /* Collect all pending SSBOs + optional IB for two-phase hazard-free resolution. */
    struct PendingBuf {
        uint64_t addr = 0;
        size_t byte_sz = 0;
        bool is_index = false;
        uint32_t slot = 0;
    };
    PendingBuf pending[GCN_MAX_SSBO_BINDINGS + 1]{};
    uint32_t pending_cnt = 0u;

    auto collect_stage_ssbos = [&](const CachedShader *sh, const uint32_t ud[16], uint32_t base_slot) {
        for (uint32_t slot = base_slot; slot < base_slot + GCN_STAGE_MAX_SSBOS && slot < GCN_MAX_SSBO_BINDINGS; ++slot) {
            if ((sh->used_buffers_mask & (1u << slot)) == 0u) continue;
            uint32_t sg = sh->buf_sgpr_base[slot];
            uint32_t dw[4]{};
            uint64_t addr = 0;
            size_t sz = 0;
            if (sh->buf_is_ptr[slot]) {
                if (!read_desc_words(ud, sg, sh->buf_is_indirect[slot], sh->buf_indirect_dw_off[slot], 2u, dw)) continue;
                addr = static_cast<uint64_t>(dw[0]) | (static_cast<uint64_t>(dw[1]) << 32);
                if (addr >= 0x10000ULL && vc->is_mapped_fn &&
                    vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), 4096u)) {
                    sz = 4096u;
                } else {
                    sz = 256u;
                }
            } else {
                if (!read_desc_words(ud, sg, sh->buf_is_indirect[slot], sh->buf_indirect_dw_off[slot], 4u, dw)) continue;
                addr = static_cast<uint64_t>(dw[0]) | (static_cast<uint64_t>(dw[1] & 0xFFFFu) << 32);
                uint32_t stride = (dw[1] >> 16) & 0x3FFFu;
                uint32_t num_rec = dw[2];
                if (stride > 0u) {
                    sz = (num_rec > 0u) ? (static_cast<size_t>(stride) * num_rec) : static_cast<size_t>(stride);
                } else {
                    sz = static_cast<size_t>(num_rec);
                }
                if (sz < 16u && num_rec > 0u) sz = 16u;
                if (sz > (16ULL * 1024ULL * 1024ULL)) sz = 16ULL * 1024ULL * 1024ULL;
            }
            if (pending_cnt < (GCN_MAX_SSBO_BINDINGS + 1u)) {
                pending[pending_cnt++] = { addr, sz, false, slot };
            }
        }
    };
    collect_stage_ssbos(vs, draw->vs.user_data, GCN_VS_SSBO_BASE);
    collect_stage_ssbos(ps, draw->ps.user_data, GCN_PS_SSBO_BASE);

    bool need_index_buf = (draw->kind == PM4_DRAW_INDEX_2 && draw->index_addr != 0u);
    VkIndexType vk_idx_type = (draw->index_type == 1u) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (need_index_buf && pending_cnt < (GCN_MAX_SSBO_BINDINGS + 1u)) {
        size_t elem_sz = (vk_idx_type == VK_INDEX_TYPE_UINT32) ? 4u : 2u;
        pending[pending_cnt++] = { draw->index_addr, static_cast<size_t>(draw->index_count) * elem_sz, true, 0u };
    }

    VkDescriptorBufferInfo buf_infos[GCN_MAX_SSBO_BINDINGS]{};
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        buf_infos[i] = { vc->dummy_ssbo.buffer, 0, vc->dummy_ssbo.size };
    }
    VkBuffer idx_vk_buf = VK_NULL_HANDLE;
    VkDeviceSize idx_off = 0u, idx_sz = 0u;
    bool idx_ok = !need_index_buf;

    auto assign_resolved = [&](const PendingBuf &pb, VkBuffer b, VkDeviceSize boff, VkDeviceSize bsz) {
        if (pb.is_index) {
            idx_vk_buf = b;
            idx_off = boff;
            idx_sz = bsz;
            idx_ok = true;
        } else {
            buf_infos[pb.slot] = { b, boff, bsz };
        }
    };

    auto upload_cached_buf_data = [&](MlbVmaBuffer *vb, const uint8_t *src, size_t byte_sz, size_t padded_sz) -> bool {
        if (padded_sz == byte_sz) {
            return mlb_vma_upload_buffer(vc->vma, vb, src, byte_sz);
        }
        std::vector<uint8_t> padded(padded_sz, 0u);
        std::memcpy(padded.data(), src, byte_sz);
        return mlb_vma_upload_buffer(vc->vma, vb, padded.data(), padded_sz);
    };

    /* Pass 1: Large buffers (>= 4 KiB) via persistent content-hashed VMA cache. */
    for (uint32_t i = 0; i < pending_cnt; ++i) {
        const PendingBuf &pb = pending[i];
        if (pb.byte_sz < VideoCore::kLargeBufCacheThreshold) continue;
        if (pb.addr < 0x10000ULL || pb.byte_sz == 0u || pb.byte_sz > (64ULL * 1024ULL * 1024ULL)) continue;
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(pb.addr), pb.byte_sz)) {
            continue;
        }
        const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(pb.addr));
        size_t padded_sz = std::max<size_t>(16u, (pb.byte_sz + 15u) & ~size_t(15u));
        uint64_t h = hash_guest_tex_sample(src, pb.byte_sz);

        auto git = vc->guest_bufs.find(pb.addr);
        if (git != vc->guest_bufs.end()) {
            CachedGuestBuffer &gb = git->second;
            if (gb.buf.size >= padded_sz && gb.byte_sz == pb.byte_sz && gb.data_hash == h) {
                gb.last_used_flush = vc->stats.frame_flushes;
                vc->stats.buffer_cache_hits++;
                assign_resolved(pb, gb.buf.buffer, 0u, padded_sz);
                continue;
            }
            if (gb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
                flush_frame_locked(vc);
            }
            if (gb.buf.size < padded_sz) {
                if (vc->guest_buf_cache_bytes >= static_cast<size_t>(gb.buf.size)) {
                    vc->guest_buf_cache_bytes -= static_cast<size_t>(gb.buf.size);
                } else {
                    vc->guest_buf_cache_bytes = 0u;
                }
                mlb_vma_destroy_buffer(vc->vma, &gb.buf);
                MlbVmaBuffer nb{};
                if (!mlb_vma_create_buffer(vc->vma, padded_sz,
                                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                           VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                    vc->guest_bufs.erase(git);
                    continue;
                }
                gb.buf = nb;
                vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
            }
            if (!upload_cached_buf_data(&gb.buf, src, pb.byte_sz, padded_sz)) {
                continue;
            }
            gb.byte_sz = pb.byte_sz;
            gb.data_hash = h;
            gb.last_used_flush = vc->stats.frame_flushes;
            vc->stats.buffer_cache_misses++;
            assign_resolved(pb, gb.buf.buffer, 0u, padded_sz);
        } else {
            if (vc->guest_buf_cache_bytes + padded_sz > VideoCore::kMaxGuestBufCacheBytes) {
                flush_frame_locked(vc);
                for (auto &[_, gb] : vc->guest_bufs) {
                    mlb_vma_destroy_buffer(vc->vma, &gb.buf);
                }
                vc->guest_bufs.clear();
                vc->guest_buf_cache_bytes = 0u;
            }
            MlbVmaBuffer nb{};
            if (!mlb_vma_create_buffer(vc->vma, padded_sz,
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                       VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                continue;
            }
            if (!upload_cached_buf_data(&nb, src, pb.byte_sz, padded_sz)) {
                mlb_vma_destroy_buffer(vc->vma, &nb);
                continue;
            }
            vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
            CachedGuestBuffer entry{ nb, pb.byte_sz, h, vc->stats.frame_flushes };
            auto [ins, _] = vc->guest_bufs.emplace(pb.addr, entry);
            vc->stats.buffer_cache_misses++;
            assign_resolved(pb, ins->second.buf.buffer, 0u, padded_sz);
        }
    }

    /* Pass 2: Small buffers (< 4 KiB) via per-frame ring upload buffer with deduplication. */
    for (uint32_t i = 0; i < pending_cnt; ++i) {
        const PendingBuf &pb = pending[i];
        if (pb.byte_sz >= VideoCore::kLargeBufCacheThreshold) continue;
        if (pb.addr < 0x10000ULL || pb.byte_sz == 0u || pb.byte_sz > (64ULL * 1024ULL * 1024ULL)) continue;
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(pb.addr), pb.byte_sz)) {
            continue;
        }
        const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(pb.addr));
        uint64_t rkey = pb.addr ^ (static_cast<uint64_t>(pb.byte_sz) << 40);
        uint64_t h = hash_guest_tex_sample(src, pb.byte_sz);
        auto rit = vc->frame_ring_cache.find(rkey);
        if (rit != vc->frame_ring_cache.end() && rit->second.data_hash == h) {
            vc->stats.buffer_cache_hits++;
            assign_resolved(pb, vc->frame_upload_buf.buffer, rit->second.off, rit->second.sz);
            continue;
        }
        VkDeviceSize roff = 0u;
        uint8_t *rptr = nullptr;
        size_t padded = 0u;
        if (alloc_frame_upload_locked(vc, pb.byte_sz, false, &roff, &rptr, &padded)) {
            std::memcpy(rptr, src, pb.byte_sz);
            if (padded > pb.byte_sz) {
                size_t pad_tail = std::min<size_t>(padded - pb.byte_sz, 16u);
                std::memset(rptr + pb.byte_sz, 0, pad_tail);
            }
            VkDeviceSize bind_sz = std::max<size_t>(16u, (pb.byte_sz + 15u) & ~size_t(15u));
            vc->frame_ring_cache[rkey] = { roff, bind_sz, h };
            assign_resolved(pb, vc->frame_upload_buf.buffer, roff, bind_sz);
        } else {
            VkBufferUsageFlags usage = pb.is_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            MlbVmaBuffer *vb = upload_guest_buffer(vc, pb.addr, pb.byte_sz, usage);
            if (vb) assign_resolved(pb, vb->buffer, 0u, vb->size);
        }
    }

    if (!idx_ok) {
        vc->stats.draws_skipped++;
        return;
    }

    VkDevice dev = vc->vk->device;
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = vc->frame_dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &vc->gfx_dsl;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &dsai, &dset) != VK_SUCCESS) {
        vc->stats.draws_skipped++;
        return;
    }
    vc->frame_sets_used++;

    VkWriteDescriptorSet writes[GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS]{};
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = dset;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &buf_infos[i];
    }
    for (uint32_t i = 0; i < GCN_MAX_TEX_BINDINGS; ++i) {
        uint32_t wi = GCN_MAX_SSBO_BINDINGS + i;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = wi;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[wi].pImageInfo = &img_infos[i];
    }
    vkUpdateDescriptorSets(dev, GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS, writes, 0, nullptr);

    if (!ensure_frame_cmd_locked(vc)) {
        vc->stats.draws_skipped++;
        return;
    }
    VkCommandBuffer cmd = vc->frame_cmd;

    /* Transition sampled RTs to SHADER_READ_ONLY_OPTIMAL */
    for (CachedRenderTarget *srt : sampled_rts) {
        if (srt->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = srt->layout;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = srt->image.image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        srt->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    /* Transition sampled depth targets to DEPTH_STENCIL_READ_ONLY_OPTIMAL */
    for (CachedDepthTarget *sdt : sampled_dts) {
        if (sdt->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) continue;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = sdt->layout;
        b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = sdt->image.image;
        b.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        sdt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }

    /* Transition target RT to COLOR_ATTACHMENT_OPTIMAL, or emit color-attachment hazard barrier. */
    VkRenderingAttachmentInfo color_att{};
    if (rt) {
        if (rt->layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = (rt->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
            b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.oldLayout = rt->layout;
            b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = rt->image.image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
            rt->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        } else {
            VkImageMemoryBarrier hb{};
            hb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            hb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            hb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            hb.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            hb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            hb.image = rt->image.image;
            hb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &hb);
        }
        color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_att.imageView = rt->view;
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = rt->cleared_once ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color_att.clearValue.color = { { 0.0f, 0.0f, 0.0f, 1.0f } };
        rt->cleared_once = true;
    }

    /* Transition active depth target to DEPTH_STENCIL_ATTACHMENT_OPTIMAL, or emit hazard barrier. */
    VkRenderingAttachmentInfo depth_att{};
    if (dt) {
        if (dt->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = (dt->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
            b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            b.oldLayout = dt->layout;
            b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dt->image.image;
            b.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
            dt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        } else {
            VkImageMemoryBarrier hb{};
            hb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            hb.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            hb.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            hb.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            hb.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            hb.image = dt->image.image;
            hb.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &hb);
        }
        depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth_att.imageView = dt->view;
        depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_att.loadOp = dt->cleared_once ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth_att.clearValue.depthStencil = { 1.0f, 0u };
        dt->cleared_once = true;
    }

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = { { 0, 0 }, { rt_w, rt_h } };
    ri.layerCount = 1;
    ri.colorAttachmentCount = rt ? 1u : 0u;
    ri.pColorAttachments = rt ? &color_att : nullptr;
    ri.pDepthAttachment = dt ? &depth_att : nullptr;
    vkCmdBeginRendering(cmd, &ri);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vc->gfx_layout, 0, 1, &dset, 0, nullptr);

    uint32_t push[32];
    std::memcpy(&push[0], draw->vs.user_data, 64u);
    std::memcpy(&push[16], draw->ps.user_data, 64u);
    vkCmdPushConstants(cmd, vc->gfx_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(push), push);

    VkViewport vp{};
    if (draw->viewport.valid) {
        vp.x = draw->viewport.xoffset - draw->viewport.xscale;
        vp.width = draw->viewport.xscale * 2.0f;
        vp.y = draw->viewport.yoffset - draw->viewport.yscale;
        vp.height = draw->viewport.yscale * 2.0f;
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
    } else {
        vp = { 0.0f, 0.0f, static_cast<float>(rt_w), static_cast<float>(rt_h), 0.0f, 1.0f };
    }
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{ { 0, 0 }, { rt_w, rt_h } };
    if (draw->scissor.br_x > draw->scissor.tl_x && draw->scissor.br_y > draw->scissor.tl_y) {
        sc.offset.x = std::max(0, draw->scissor.tl_x);
        sc.offset.y = std::max(0, draw->scissor.tl_y);
        sc.extent.width = std::min(rt_w - static_cast<uint32_t>(sc.offset.x),
                                   static_cast<uint32_t>(draw->scissor.br_x - draw->scissor.tl_x));
        sc.extent.height = std::min(rt_h - static_cast<uint32_t>(sc.offset.y),
                                    static_cast<uint32_t>(draw->scissor.br_y - draw->scissor.tl_y));
    }
    vkCmdSetScissor(cmd, 0, 1, &sc);

    if (idx_vk_buf != VK_NULL_HANDLE) {
        vkCmdBindIndexBuffer(cmd, idx_vk_buf, idx_off, vk_idx_type);
        vkCmdDrawIndexed(cmd, draw->index_count, draw->instance_count, 0, 0, 0);
    } else {
        vkCmdDraw(cmd, draw->index_count, draw->instance_count, 0, 0);
    }
    vkCmdEndRendering(cmd);

    vc->stats.draws_executed++;
    if (rt) {
        vc->last_rt_addr = draw->cb[0].base_addr;
    }
}

void vc_attach_pm4(VideoCore *vc, Pm4Processor *pm4) {
    if (!vc) return;
    if (vc->attached_pm4 && vc->attached_pm4 != pm4) {
        pm4_set_callbacks(vc->attached_pm4, nullptr);
    }
    vc->attached_pm4 = pm4;
    if (pm4) {
        Pm4Callbacks cbs{ vc_on_draw, vc_on_dispatch, vc };
        pm4_set_callbacks(pm4, &cbs);
    }
}

void vc_flush(VideoCore *vc) {
    if (!vc) return;
    std::lock_guard<std::mutex> lk(vc->mu);
    flush_frame_locked(vc);
}

bool vc_present_guest_buffer(VideoCore *vc,
                             const void *guest_addr,
                             uint32_t width,
                             uint32_t height,
                             uint32_t pitch_pixels) {
    if (!vc || !vc->vk || !vc->vk->initialized) return false;
    uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(guest_addr));
    VkImage src_img = VK_NULL_HANDLE;
    VkImageLayout src_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t src_w = 0, src_h = 0;

    {
        std::lock_guard<std::mutex> lk(vc->mu);
        flush_frame_locked(vc);
        auto it = vc->render_targets.find(addr);
        if (it == vc->render_targets.end() && vc->last_rt_addr != 0u) {
            it = vc->render_targets.find(vc->last_rt_addr);
        }
        if (it != vc->render_targets.end()) {
            src_img = it->second.image.image;
            src_layout = it->second.layout;
            src_w = it->second.image.width;
            src_h = it->second.image.height;
        }
    }

    if (src_img != VK_NULL_HANDLE) {
        bool ok = vk_ctx_present_vk_image(vc->vk, src_img, src_layout, src_w, src_h);
        if (ok) vc->stats.vk_presents_from_rt++;
        return ok;
    }

    vc->stats.vk_presents_fallback++;
    return vk_ctx_present_rgba8(vc->vk, guest_addr, width, height, pitch_pixels);
}

static float half_to_float(uint16_t h) {
    uint32_t sign = (h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t f;
    if (exp == 0u) {
        if (mant == 0u) f = sign << 31;
        else {
            exp = 127u - 14u;
            while ((mant & 0x400u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x3FFu;
            f = (sign << 31) | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        f = (sign << 31) | (0xFFu << 23) | (mant << 13);
    } else {
        f = (sign << 31) | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

bool vc_readback_render_target_rgba8(VideoCore *vc,
                                     uint64_t guest_addr,
                                     uint8_t *out_rgba,
                                     size_t cap_bytes,
                                     uint32_t *out_w,
                                     uint32_t *out_h) {
    if (!vc || !out_rgba) return false;
    std::lock_guard<std::mutex> lk(vc->mu);
    flush_frame_locked(vc);
    uint64_t target = guest_addr ? guest_addr : vc->last_rt_addr;
    auto it = vc->render_targets.find(target);
    if (it == vc->render_targets.end()) return false;
    CachedRenderTarget &rt = it->second;
    uint32_t w = rt.image.width, h = rt.image.height;
    size_t rgba_sz = static_cast<size_t>(w) * h * 4u;
    if (cap_bytes < rgba_sz) return false;

    uint32_t bpp = (rt.image.format == VK_FORMAT_R16G16B16A16_SFLOAT) ? 8u : 4u;
    size_t raw_sz = static_cast<size_t>(w) * h * bpp;
    MlbVmaBuffer readback{};
    if (!mlb_vma_create_buffer(vc->vma, raw_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VMA_BUF_HOST_VISIBLE_RANDOM, &readback)) {
        return false;
    }

    if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
    VkDevice dev = vc->vk->device;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vc->vk->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ok = false;
    if (vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS) {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b1.oldLayout = rt.layout;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = rt.image.image;
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b1);
        VkBufferImageCopy region{};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { w, h, 1 };
        vkCmdCopyImageToBuffer(cmd, rt.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &region);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b2.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b2.newLayout = rt.layout;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b2);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (vkQueueSubmit(vc->vk->compute_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
            vkQueueWaitIdle(vc->vk->compute_queue) == VK_SUCCESS) {
            ok = true;
        }
        vkFreeCommandBuffers(dev, vc->vk->cmd_pool, 1, &cmd);
    }
    if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);

    if (ok) {
        std::vector<uint8_t> raw(raw_sz);
        ok = mlb_vma_readback_buffer(vc->vma, &readback, raw.data(), raw_sz);
        if (ok) {
            if (rt.image.format == VK_FORMAT_B8G8R8A8_UNORM || rt.image.format == VK_FORMAT_B8G8R8A8_SRGB) {
                for (size_t i = 0; i < rgba_sz; i += 4u) {
                    out_rgba[i + 0] = raw[i + 2];
                    out_rgba[i + 1] = raw[i + 1];
                    out_rgba[i + 2] = raw[i + 0];
                    out_rgba[i + 3] = raw[i + 3];
                }
            } else if (rt.image.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                const uint16_t *hp = reinterpret_cast<const uint16_t *>(raw.data());
                for (size_t p = 0; p < static_cast<size_t>(w) * h; ++p) {
                    for (int c = 0; c < 4; ++c) {
                        float v = std::clamp(half_to_float(hp[p * 4 + c]), 0.0f, 1.0f);
                        out_rgba[p * 4 + c] = static_cast<uint8_t>(v * 255.0f + 0.5f);
                    }
                }
            } else {
                std::memcpy(out_rgba, raw.data(), rgba_sz);
            }
            if (out_w) *out_w = w;
            if (out_h) *out_h = h;
        }
    }
    mlb_vma_destroy_buffer(vc->vma, &readback);
    return ok;
}

bool vc_dump_render_target_ppm(VideoCore *vc,
                               uint64_t guest_addr,
                               const char *path,
                               uint64_t *out_nonblack_pixels) {
    if (!vc || !path) return false;
    uint32_t w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(vc->mu);
        uint64_t target = guest_addr ? guest_addr : vc->last_rt_addr;
        auto it = vc->render_targets.find(target);
        if (it == vc->render_targets.end()) return false;
        w = it->second.image.width;
        h = it->second.image.height;
    }
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
    if (!vc_readback_render_target_rgba8(vc, guest_addr, rgba.data(), rgba.size(), &w, &h)) {
        return false;
    }
    FILE *fp = std::fopen(path, "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
    uint64_t nonblack = 0;
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3u);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        uint8_t r = rgba[i * 4 + 0];
        uint8_t g = rgba[i * 4 + 1];
        uint8_t b = rgba[i * 4 + 2];
        rgb[i * 3 + 0] = r;
        rgb[i * 3 + 1] = g;
        rgb[i * 3 + 2] = b;
        if (r != 0 || g != 0 || b != 0) nonblack++;
    }
    std::fwrite(rgb.data(), 1, rgb.size(), fp);
    std::fclose(fp);
    if (out_nonblack_pixels) *out_nonblack_pixels = nonblack;
    return true;
}

uint64_t vc_get_last_render_target_addr(const VideoCore *vc) {
    return vc ? vc->last_rt_addr : 0u;
}

void vc_get_stats(const VideoCore *vc, VideoCoreStats *out) {
    if (!vc || !out) return;
    *out = vc->stats;
}