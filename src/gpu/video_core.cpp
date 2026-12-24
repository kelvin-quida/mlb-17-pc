#include "gpu/video_core.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "gpu/gcn_recompiler.h"

#include <cstring>
#include <unordered_map>

struct CachedPipeline {
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

struct VideoCore {
    VkContext *vk = nullptr;
    MlbVmaAllocator *vma = nullptr;
    VcIsMappedFn is_mapped_fn = nullptr;
    void *is_mapped_ctx = nullptr;
    std::unordered_map<uint64_t, CachedPipeline> pipelines;
    std::unordered_map<uint64_t, MlbVmaBuffer> buffers;
    VideoCoreStats stats{};
};

VideoCore *vc_create(VkContext *vk) {
    if (!vk || !vk->initialized) return nullptr;
    MlbVmaAllocator *vma = mlb_vma_create(vk);
    if (!vma) return nullptr;
    auto *vc = new VideoCore();
    vc->vk = vk;
    vc->vma = vma;
    return vc;
}

void vc_destroy(VideoCore *vc) {
    if (!vc) return;
    VkDevice dev = vc->vk->device;
    vkDeviceWaitIdle(dev);

    for (auto &[hash, cp] : vc->pipelines) {
        (void)hash;
        if (cp.pipeline) vkDestroyPipeline(dev, cp.pipeline, nullptr);
        if (cp.layout) vkDestroyPipelineLayout(dev, cp.layout, nullptr);
        if (cp.dsl) vkDestroyDescriptorSetLayout(dev, cp.dsl, nullptr);
        if (cp.module) vkDestroyShaderModule(dev, cp.module, nullptr);
    }
    vc->pipelines.clear();

    for (auto &[addr, buf] : vc->buffers) {
        (void)addr;
        mlb_vma_destroy_buffer(vc->vma, &buf);
    }
    vc->buffers.clear();

    mlb_vma_destroy(vc->vma);
    delete vc;
}

void vc_set_mapping_callback(VideoCore *vc, VcIsMappedFn fn, void *ctx) {
    if (!vc) return;
    vc->is_mapped_fn = fn;
    vc->is_mapped_ctx = ctx;
}

MlbVmaAllocator *vc_get_vma(VideoCore *vc) {
    return vc ? vc->vma : nullptr;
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

    /* AMD GCN Sea Islands T# layout:
     *   word0: base_addr[39:8] (32 bits -> 40-bit 256B-aligned base address)
     *   word1: base_addr[40:40]? (masked to low bits)
     *   word2: [13:0] width-1, [27:14] height-1
     *   word3: [15:12] last_level (mip_levels - 1) */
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

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vc->vk->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    r = vkAllocateCommandBuffers(dev, &cbai, &cmd);
    if (r != VK_SUCCESS) {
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
    vkDestroyDescriptorPool(dev, dpool, nullptr);
    return ok;
}

void vc_get_stats(const VideoCore *vc, VideoCoreStats *out) {
    if (!vc || !out) return;
    *out = vc->stats;
}
