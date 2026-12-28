#include "gpu/video_core.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profiler.h"
#include "core/tracy_bridge.h"
#include "gpu/gcn_decoder.h"
#include "gpu/gcn_recompiler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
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
    bool buf_is_writable[GCN_MAX_SSBO_BINDINGS]{};
    bool buf_is_indirect[GCN_MAX_SSBO_BINDINGS]{};
    uint32_t buf_indirect_dw_off[GCN_MAX_SSBO_BINDINGS]{};
    GcnDescOrigin buf_origin[GCN_MAX_SSBO_BINDINGS]{};
    uint64_t used_textures_mask = 0;
    uint64_t used_cmp_textures_mask = 0;
    uint64_t used_dref_textures_mask = 0;
    uint32_t tex_sgpr_base[GCN_MAX_TEX_BINDINGS]{};
    uint32_t samp_sgpr_base[GCN_MAX_TEX_BINDINGS]{};
    bool tex_is_indirect[GCN_MAX_TEX_BINDINGS]{};
    uint32_t tex_indirect_dw_off[GCN_MAX_TEX_BINDINGS]{};
    bool samp_is_indirect[GCN_MAX_TEX_BINDINGS]{};
    uint32_t samp_indirect_dw_off[GCN_MAX_TEX_BINDINGS]{};
    bool tex_is_array[GCN_MAX_TEX_BINDINGS]{};
    bool tex_is_3d[GCN_MAX_TEX_BINDINGS]{};
    GcnDescOrigin tex_origin[GCN_MAX_TEX_BINDINGS]{};
    GcnDescOrigin samp_origin[GCN_MAX_TEX_BINDINGS]{};
    uint32_t used_storage_imgs_mask = 0;
    uint32_t simg_sgpr_base[GCN_MAX_STORAGE_IMGS]{};
    bool simg_is_array[GCN_MAX_STORAGE_IMGS]{};
    bool simg_is_3d[GCN_MAX_STORAGE_IMGS]{};
    GcnDescOrigin simg_origin[GCN_MAX_STORAGE_IMGS]{};
    uint32_t num_params_out = 0;
    uint32_t num_params_in = 0;
    uint32_t exported_mrt_mask = 0;
    bool uses_gds = false;
    bool is_fallback = false;
};

struct CachedGsShader {
    VkShaderModule module = VK_NULL_HANDLE;
};

struct GfxPipelineKey {
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
    uint32_t color_att_count = 0;
    uint32_t rt_formats[8]{};
    uint32_t cb_blends[8]{};
    uint32_t cb_target_mask = 0xFFFFFFFFu;
    uint32_t depth_format = 0;
    uint32_t depth_state = 0; /* bit0=test, bit1=write, bits[4:2]=zfunc */
    uint32_t has_stencil = 0;
    uint32_t stencil_state = 0; /* bit0=en, bit1=bf, [4:2]=func, [7:5]=func_bf */
    uint32_t stencil_ops = 0;   /* DB_STENCIL_CONTROL [23:0] */
    uint32_t rast_flags = 0;    /* bit0=depthClamp, bit1=depthBias, bit2=alphaToCoverage */
    uint32_t prim_type = 0;
    uint32_t prim_restart = 0;
    uint32_t use_rect_gs = 0;
    uint32_t cull_state = 0;
    bool operator==(const GfxPipelineKey &o) const {
        return vs_hash == o.vs_hash && ps_hash == o.ps_hash &&
               color_att_count == o.color_att_count &&
               std::memcmp(rt_formats, o.rt_formats, sizeof(rt_formats)) == 0 &&
               std::memcmp(cb_blends, o.cb_blends, sizeof(cb_blends)) == 0 &&
               cb_target_mask == o.cb_target_mask &&
               depth_format == o.depth_format &&
               depth_state == o.depth_state &&
               has_stencil == o.has_stencil &&
               stencil_state == o.stencil_state &&
               stencil_ops == o.stencil_ops &&
               rast_flags == o.rast_flags &&
               prim_type == o.prim_type &&
               prim_restart == o.prim_restart &&
               use_rect_gs == o.use_rect_gs && cull_state == o.cull_state;
    }
};

struct GfxPipelineKeyHash {
    size_t operator()(const GfxPipelineKey &k) const {
        uint64_t h = k.vs_hash ^ (k.ps_hash * 0x9E3779B97F4A7C15ULL);
        h ^= static_cast<uint64_t>(k.color_att_count) * 0xD6E8FEB86659FD93ULL;
        h ^= (static_cast<uint64_t>(k.depth_format) << 16) |
             (static_cast<uint64_t>(k.depth_state) << 10) |
             (static_cast<uint64_t>(k.cull_state) << 7) |
             (static_cast<uint64_t>(k.prim_type) << 1) |
             (static_cast<uint64_t>(k.prim_restart) << 24) |
             k.use_rect_gs;
        h ^= (static_cast<uint64_t>(k.has_stencil) << 31) ^
             (static_cast<uint64_t>(k.stencil_state) * 0x517CC1B727220A95ULL) ^
             (static_cast<uint64_t>(k.stencil_ops) * 0x2545F4914F6CDD1DULL) ^
             (static_cast<uint64_t>(k.rast_flags) << 28);
        h ^= static_cast<uint64_t>(k.cb_target_mask) * 0x94D049BB133111EBULL;
        for (uint32_t i = 0; i < 8u; ++i) {
            h ^= static_cast<uint64_t>(k.rt_formats[i]) * (0xA24BAED4963EE407ULL + i);
            h ^= static_cast<uint64_t>(k.cb_blends[i]) * (0xBF58476D1CE4E5B9ULL + i * 3u);
        }
        return static_cast<size_t>(h ^ (h >> 30));
    }
};

struct CachedRenderTarget {
    uint64_t base_addr = 0;
    uint64_t cmask_addr = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageView view_array = VK_NULL_HANDLE;
    std::vector<VkImageView> slice_views;
    std::vector<uint8_t> cleared_slices;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool cleared_once = false;
    bool supports_storage = false;
    bool is_3d = false;
    uint32_t depth = 1u;
    uint32_t array_layers = 1u;
    uint64_t write_gen = 0;
};

struct CachedDepthTarget {
    uint64_t base_addr = 0;
    uint64_t htile_addr = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;      /* DEPTH aspect only (for shader sampling) */
    VkImageView view_array = VK_NULL_HANDLE;
    VkImageView att_view = VK_NULL_HANDLE;  /* DEPTH | STENCIL (when has_stencil) for rendering */
    std::vector<VkImageView> slice_views;
    std::vector<VkImageView> att_slice_views;
    std::vector<uint8_t> cleared_slices;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool cleared_once = false;
    bool has_stencil = false;
    uint32_t array_layers = 1u;
};

static inline VkImageAspectFlags dt_aspect(const CachedDepthTarget *dt) {
    return (dt && dt->has_stencil)
        ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
        : VK_IMAGE_ASPECT_DEPTH_BIT;
}

struct CachedGuestBuffer {
    MlbVmaBuffer buf{};
    size_t byte_sz = 0;
    uint64_t data_hash = 0;
    uint64_t cpu_hash_at_write = 0;
    uint64_t last_used_flush = UINT64_MAX;
    uint64_t last_validated_flush = UINT64_MAX;
    uint64_t last_used_seq = 0;
    uint64_t write_gen = 0;
    bool gpu_dirty = false;
    std::unordered_map<uint64_t, uint64_t> sub_hashes;
};

struct FrameRingSlice {
    VkDeviceSize off = 0;
    VkDeviceSize sz = 0;
    uint64_t data_hash = 0;
};

struct TexCacheKey {
    uint64_t base_addr = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t array_layers = 1u;
    uint32_t base_array = 0u;
    uint32_t format = 0;
    uint32_t swizzle_bits = 0;
    uint32_t mip_levels = 1u;
    bool is_3d = false;
    bool operator==(const TexCacheKey &o) const {
        return base_addr == o.base_addr && width == o.width && height == o.height &&
               array_layers == o.array_layers && base_array == o.base_array &&
               format == o.format && swizzle_bits == o.swizzle_bits &&
               mip_levels == o.mip_levels && is_3d == o.is_3d;
    }
};

struct TexCacheKeyHash {
    size_t operator()(const TexCacheKey &k) const {
        uint64_t h = k.base_addr ^ (k.base_addr >> 30);
        h ^= static_cast<uint64_t>(k.width) * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<uint64_t>(k.height) * 0xBF58476D1CE4E5B9ULL;
        h ^= static_cast<uint64_t>(k.array_layers) * 0x94D049BB133111EBULL;
        h ^= static_cast<uint64_t>(k.base_array) * 0x517CC1B727220A95ULL;
        h ^= (static_cast<uint64_t>(k.format) << 16) | k.swizzle_bits;
        h ^= (static_cast<uint64_t>(k.mip_levels) << 24) | (k.is_3d ? 0x80000000ULL : 0ULL);
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

struct CachedTexture {
    uint64_t base_addr = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1u;
    uint32_t array_layers = 1u;
    uint32_t mip_levels = 1u;
    bool is_3d = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t swizzle_bits = 0;
    uint64_t data_hash = 0;
    uint64_t last_validated_flush = UINT64_MAX;
    size_t src_byte_sz = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageView view_array = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct CachedAliasedTexture {
    uint64_t base_addr = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1u;
    uint32_t array_layers = 1u;
    uint32_t mip_levels = 1u;
    bool is_3d = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint64_t src_gen = 0;
    MlbVmaImage image{};
    VkImageView view = VK_NULL_HANDLE;
    VkImageView view_array = VK_NULL_HANDLE;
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
    VkDescriptorSetLayout cs_dsl = VK_NULL_HANDLE;
    VkPipelineLayout cs_layout = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, CachedShader> cs_shaders;
    std::unordered_map<uint64_t, VkPipeline> cs_pipelines;

    /* Shared graphics resources */
    VkDescriptorSetLayout gfx_dsl = VK_NULL_HANDLE;
    VkPipelineLayout gfx_layout = VK_NULL_HANDLE;
    VkSampler default_sampler = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, VkSampler> samplers;
    std::unordered_map<VkFormat, bool> fmt_linear_cache;
    MlbVmaBuffer dummy_ssbo{};
    MlbVmaBuffer gds_buf{};
    MlbVmaImage dummy_img{};
    VkImageView dummy_view = VK_NULL_HANDLE;
    VkImageView dummy_view_array = VK_NULL_HANDLE;
    MlbVmaImage dummy_img_3d{};
    VkImageView dummy_view_3d = VK_NULL_HANDLE;
    MlbVmaImage dummy_storage_img{};
    VkImageView dummy_storage_view = VK_NULL_HANDLE;
    VkImageView dummy_storage_view_array = VK_NULL_HANDLE;
    MlbVmaImage dummy_storage_img_3d{};
    VkImageView dummy_storage_view_3d = VK_NULL_HANDLE;
    bool gfx_ready = false;

    /* Graphics caches */
    std::unordered_map<uint64_t, CachedShader> gfx_shaders;
    struct CachedGuestShaderMeta {
        uint64_t code_addr = 0;
        size_t dword_count = 0;
        uint32_t first_dw = 0;
        uint32_t mid_dw = 0;
        uint32_t last_dw = 0;
        GcnShaderStaticMeta meta{};
    };
    std::unordered_map<uint64_t, CachedGuestShaderMeta> guest_shader_meta;
    std::unordered_map<uint32_t, CachedGsShader> rect_gs_shaders;
    std::unordered_map<GfxPipelineKey, VkPipeline, GfxPipelineKeyHash> gfx_pipelines;
    std::unordered_map<uint64_t, CachedRenderTarget> render_targets;
    std::unordered_map<uint64_t, CachedDepthTarget> depth_targets;
    std::unordered_map<TexCacheKey, CachedTexture, TexCacheKeyHash> textures;
    std::unordered_map<TexCacheKey, CachedAliasedTexture, TexCacheKeyHash> aliased_textures;
    MlbVmaBuffer alias_staging_buf{};
    uint64_t alias_staging_last_flush = UINT64_MAX;
    std::unordered_set<uint64_t> rejected_tsharp_hashes;
    std::unordered_set<uint64_t> desc_origin_fail_hashes;
    uint64_t last_rt_addr = 0;

    /* Per-frame batched command recording, persistent ring upload buffer & guest buffer cache */
    static constexpr uint32_t kFrameMaxDescSets = 8192u;
    static constexpr VkDeviceSize kFrameUploadBytes = 64ULL * 1024ULL * 1024ULL;
    static constexpr VkDeviceSize kUnalignedScratchBytes = 16ULL * 1024ULL * 1024ULL;
    static constexpr VkDeviceSize kIndirectScratchBytes = 64ULL * 1024ULL;
    static constexpr size_t kLargeBufCacheThreshold = 65536u;
    static constexpr size_t kMaxGuestBufCacheBytes = 1536ULL * 1024ULL * 1024ULL;
    VkCommandBuffer frame_cmd = VK_NULL_HANDLE;
    VkDescriptorPool frame_dpool = VK_NULL_HANDLE;
    VkFence frame_fence = VK_NULL_HANDLE;
    MlbVmaBuffer frame_upload_buf{};
    VkDeviceSize frame_upload_off = 0;
    MlbVmaBuffer unaligned_scratch_buf{};
    VkDeviceSize unaligned_scratch_off = 0;
    MlbVmaBuffer indirect_scratch_buf{};
    VkDeviceSize indirect_scratch_off = 32u;
    VkDescriptorSetLayout ind_clamp_dsl = VK_NULL_HANDLE;
    VkPipelineLayout ind_clamp_layout = VK_NULL_HANDLE;
    VkPipeline ind_clamp_pipe = VK_NULL_HANDLE;
    uint64_t gpu_write_seq = 0;
    uint32_t frame_sets_used = 0;
    uint32_t frame_dispatches = 0;
    uint32_t frame_draws = 0;
    uint64_t last_vs_hash = 0;
    uint64_t last_ps_hash = 0;
    uint64_t last_cs_hash = 0;
    uint32_t last_draw_w = 0;
    uint32_t last_draw_h = 0;
    struct FrameCmdRecord {
        bool is_cs = false;
        bool is_indirect = false;
        uint64_t vs_hash = 0;
        uint64_t ps_hash = 0;
        uint64_t cs_hash = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t gx = 0;
        uint32_t gy = 0;
        uint32_t gz = 0;
    };
    MlbVmaBuffer marker_buf{};
    std::vector<FrameCmdRecord> frame_cmds;
    bool frame_recording = false;
    bool device_lost = false;
    char device_lost_msg[512]{};
    char last_clamp_msg[384]{};
    uint32_t indirect_clamp_logs = 0;

    std::map<uint64_t, CachedGuestBuffer> guest_bufs;
    std::map<uint64_t, uint64_t> large_slabs; /* base_addr -> end_addr for entries >= 64 KiB */
    size_t guest_buf_cache_bytes = 0;
    uint64_t draw_seq = 0;
    std::unordered_map<uint64_t, FrameRingSlice> frame_ring_cache;
    bool frame_ts_active = false;
    bool active_rp = false;
    uint32_t active_rp_color_cnt = 0u;
    CachedRenderTarget *active_rp_rts[8]{};
    uint32_t active_rp_rt_slices[8]{};
    CachedDepthTarget *active_rp_dt = nullptr;
    uint32_t active_rp_dt_slice = 0u;
    uint32_t active_rp_w = 0u;
    uint32_t active_rp_h = 0u;
    VkPipeline active_rp_pipe = VK_NULL_HANDLE;

    VideoCoreStats stats{};
};

static void destroy_rt_views(VkDevice dev, CachedRenderTarget &rt) {
    for (VkImageView sv : rt.slice_views) {
        if (sv) vkDestroyImageView(dev, sv, nullptr);
    }
    rt.slice_views.clear();
    if (rt.view_array) { vkDestroyImageView(dev, rt.view_array, nullptr); rt.view_array = VK_NULL_HANDLE; }
    if (rt.view) { vkDestroyImageView(dev, rt.view, nullptr); rt.view = VK_NULL_HANDLE; }
}

static void destroy_dt_views(VkDevice dev, CachedDepthTarget &dt) {
    for (VkImageView sv : dt.att_slice_views) {
        if (sv) vkDestroyImageView(dev, sv, nullptr);
    }
    dt.att_slice_views.clear();
    for (VkImageView sv : dt.slice_views) {
        if (sv) vkDestroyImageView(dev, sv, nullptr);
    }
    dt.slice_views.clear();
    if (dt.att_view && dt.att_view != dt.view) { vkDestroyImageView(dev, dt.att_view, nullptr); }
    dt.att_view = VK_NULL_HANDLE;
    if (dt.view_array) { vkDestroyImageView(dev, dt.view_array, nullptr); dt.view_array = VK_NULL_HANDLE; }
    if (dt.view) { vkDestroyImageView(dev, dt.view, nullptr); dt.view = VK_NULL_HANDLE; }
}

static void end_active_render_pass_locked(VideoCore *vc) {
    if (!vc || !vc->active_rp) return;
    if (vc->frame_recording && !vc->device_lost && vc->frame_cmd != VK_NULL_HANDLE) {
        vkCmdEndRendering(vc->frame_cmd);
    }
    vc->active_rp = false;
    vc->active_rp_color_cnt = 0u;
    for (uint32_t i = 0; i < 8u; ++i) {
        vc->active_rp_rts[i] = nullptr;
        vc->active_rp_rt_slices[i] = 0u;
    }
    vc->active_rp_dt = nullptr;
    vc->active_rp_dt_slice = 0u;
    vc->active_rp_w = 0u;
    vc->active_rp_h = 0u;
    vc->active_rp_pipe = VK_NULL_HANDLE;
}

static bool ensure_frame_cmd_locked(VideoCore *vc) {
    if (vc->device_lost) return false;
    if (vc->frame_recording) return true;
    if (vc->frame_cmd == VK_NULL_HANDLE) return false;
    if (vkResetCommandBuffer(vc->frame_cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(vc->frame_cmd, &bi) != VK_SUCCESS) return false;
    vc->frame_ts_active = false;
    if (diag_is_enabled() && vc->vk->query_pool != VK_NULL_HANDLE &&
        vc->vk->caps.queue_timestamp_valid_bits > 0u) {
        vkCmdResetQueryPool(vc->frame_cmd, vc->vk->query_pool, 0, 2);
        vkCmdWriteTimestamp(vc->frame_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            vc->vk->query_pool, 0);
        vc->frame_ts_active = true;
    }
    vc->frame_recording = true;
    return true;
}

static uint32_t record_cmd_marker_begin(VideoCore *vc, VkCommandBuffer cmd,
                                        const VideoCore::FrameCmdRecord &rec) {
    vc->frame_cmds.push_back(rec);
    uint32_t idx = static_cast<uint32_t>(vc->frame_cmds.size());
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (vc->vk->pfn_write_buffer_marker && vc->marker_buf.buffer != VK_NULL_HANDLE) {
        vc->vk->pfn_write_buffer_marker(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                        vc->marker_buf.buffer, 0u, idx);
    }
#else
    (void)cmd;
#endif
    return idx;
}

static void record_cmd_marker_end(VideoCore *vc, VkCommandBuffer cmd, uint32_t idx) {
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (vc->vk->pfn_write_buffer_marker && vc->marker_buf.buffer != VK_NULL_HANDLE) {
        vc->vk->pfn_write_buffer_marker(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                        vc->marker_buf.buffer, 4u, idx);
    }
#else
    (void)vc; (void)cmd; (void)idx;
#endif
}

static void format_marker_suffix(VideoCore *vc, char *out, size_t out_sz) {
    if (!out || out_sz == 0u) return;
    out[0] = '\0';
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (vc->marker_buf.buffer == VK_NULL_HANDLE) return;
    uint32_t m[2] = { 0u, 0u };
    if (!mlb_vma_readback_buffer(vc->vma, &vc->marker_buf, m, sizeof(m))) return;
    if (m[1] < vc->frame_cmds.size()) {
        const auto &c = vc->frame_cmds[m[1]];
        std::snprintf(out, out_sz,
                      " marker(started=%u done=%u/%zu stuck=%s#%u ind=%u vs=0x%llx ps=0x%llx cs=0x%llx rt=%ux%u grp=%ux%ux%u)",
                      m[0], m[1], vc->frame_cmds.size(),
                      c.is_cs ? "CS" : "DRAW", m[1] + 1u, c.is_indirect ? 1u : 0u,
                      (unsigned long long)c.vs_hash,
                      (unsigned long long)c.ps_hash,
                      (unsigned long long)c.cs_hash,
                      c.w, c.h, c.gx, c.gy, c.gz);
    } else {
        std::snprintf(out, out_sz, " marker(started=%u done=%u/%zu)",
                      m[0], m[1], vc->frame_cmds.size());
    }
#else
    (void)vc;
#endif
}

static void flush_frame_locked(VideoCore *vc) {
    if (!vc || !vc->frame_recording) return;
    if (vc->device_lost) {
        vc->active_rp = false;
        vc->active_rp_color_cnt = 0u;
        for (uint32_t i = 0; i < 8u; ++i) vc->active_rp_rts[i] = nullptr;
        vc->active_rp_dt = nullptr;
        vc->active_rp_w = 0u;
        vc->active_rp_h = 0u;
        vc->active_rp_pipe = VK_NULL_HANDLE;
        vc->frame_ts_active = false;
        vc->frame_recording = false;
        vc->frame_sets_used = 0u;
        vc->frame_upload_off = 0u;
        vc->unaligned_scratch_off = 0u;
        vc->indirect_scratch_off = 32u;
        vc->frame_dispatches = 0u;
        vc->frame_draws = 0u;
        vc->frame_cmds.clear();
        vc->frame_ring_cache.clear();
        return;
    }
    end_active_render_pass_locked(vc);
    VkDevice dev = vc->vk->device;
    if (vc->frame_upload_off > 0u) {
        mlb_vma_flush_buffer(vc->vma, &vc->frame_upload_buf, 0u, vc->frame_upload_off);
        diag_mem_record_cache_event(DIAG_CACHE_RING_PEAK, static_cast<uint64_t>(vc->frame_upload_off));
    }
    if (vc->frame_ts_active && vc->vk->query_pool != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp(vc->frame_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            vc->vk->query_pool, 1);
    }
    uint64_t tr_tok = MLB17_TRACY_ZONE_BEGIN("vc_flush_frame", 0xDD6633u);
    if (vkEndCommandBuffer(vc->frame_cmd) == VK_SUCCESS) {
        if (vc->vk->queue_lock_init) plat_mutex_lock(&vc->vk->queue_lock);
        (void)vkResetFences(dev, 1, &vc->frame_fence);
        if (vc->marker_buf.mapped) {
            uint32_t z[2] = { 0u, 0u };
            std::memcpy(vc->marker_buf.mapped, z, sizeof(z));
            mlb_vma_flush_buffer(vc->vma, &vc->marker_buf, 0u, sizeof(z));
        }
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &vc->frame_cmd;
        uint64_t tw0 = diag_is_enabled() ? plat_time_ns() : 0u;
        if (tw0 != 0u) diag_sync_acquire_begin(reinterpret_cast<uint64_t>(vc->frame_fence),
                                               DIAG_SYNC_GPU_FENCE, "frame_fence");
        VkResult r = vkQueueSubmit(vc->vk->compute_queue, 1, &si, vc->frame_fence);
        if (r == VK_SUCCESS) {
            VkResult wr = vkWaitForFences(dev, 1, &vc->frame_fence, VK_TRUE, UINT64_MAX);
            uint64_t wait_ns = (tw0 != 0u) ? (plat_time_ns() - tw0) : 0u;
            if (wr == VK_ERROR_DEVICE_LOST) {
                char msuf[320]{};
                format_marker_suffix(vc, msuf, sizeof(msuf));
                vc->device_lost = true;
                vc->vk->device_lost = true;
                vc->stats.device_lost = 1u;
                std::snprintf(vc->device_lost_msg, sizeof(vc->device_lost_msg),
                              "VK_ERROR_DEVICE_LOST on frame_fence wait - halting further GPU submissions "
                              "(draws=%u dispatches=%u last_vs=0x%llx last_ps=0x%llx last_cs=0x%llx rt=%ux%u)%s",
                              vc->frame_draws, vc->frame_dispatches,
                              (unsigned long long)vc->last_vs_hash,
                              (unsigned long long)vc->last_ps_hash,
                              (unsigned long long)vc->last_cs_hash,
                              vc->last_draw_w, vc->last_draw_h, msuf);
                LOG_ERROR_MSG(LOG_CAT_VK, "%s", vc->device_lost_msg);
                if (tw0 != 0u) diag_sync_acquire_end(reinterpret_cast<uint64_t>(vc->frame_fence),
                                                     DIAG_SYNC_GPU_FENCE, false, false, wait_ns);
                vk_ctx_check_result(wr, "vc:vkWaitForFences(frame_flush)");
                diag_record_anomaly(DIAG_ANOMALY_VK_VALIDATION, "gpu", "%s", vc->device_lost_msg);
            } else {
                if (wait_ns > 500000000ULL) {
                    char msuf[320]{};
                    format_marker_suffix(vc, msuf, sizeof(msuf));
                    diag_record_anomaly(DIAG_ANOMALY_STUTTER, "gpu",
                                        "Slow frame_fence wait: %.1f ms rc=%d "
                                        "(draws=%u dispatches=%u last_vs=0x%llx last_ps=0x%llx last_cs=0x%llx rt=%ux%u)%s",
                                        static_cast<double>(wait_ns) / 1e6, static_cast<int>(wr),
                                        vc->frame_draws, vc->frame_dispatches,
                                        (unsigned long long)vc->last_vs_hash,
                                        (unsigned long long)vc->last_ps_hash,
                                        (unsigned long long)vc->last_cs_hash,
                                        vc->last_draw_w, vc->last_draw_h, msuf);
                }
                if (tw0 != 0u) {
                    diag_sync_acquire_end(reinterpret_cast<uint64_t>(vc->frame_fence),
                                          DIAG_SYNC_GPU_FENCE, wait_ns > 10000ULL, false, wait_ns);
                    diag_gpu_record_vk_submit(wait_ns, false);
                }
                if (vc->frame_ts_active && vc->vk->query_pool != VK_NULL_HANDLE) {
                    uint64_t ts[2]{ 0, 0 };
                    if (vkGetQueryPoolResults(dev, vc->vk->query_pool, 0, 2, sizeof(ts), ts,
                                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                        ts[1] >= ts[0]) {
                        double gpu_ns_f = static_cast<double>(ts[1] - ts[0]) *
                                          static_cast<double>(vc->vk->caps.timestamp_period_ns);
                        uint64_t gpu_ns = static_cast<uint64_t>(gpu_ns_f);
                        diag_frame_record_gpu_ns(gpu_ns);
                        prof_record_gpu_frame_ns(gpu_ns);
                    }
                }
                if (vc->indirect_scratch_off > 32u && vc->indirect_scratch_buf.buffer != VK_NULL_HANDLE) {
                    uint32_t gpu_clamps = 0u;
                    if (mlb_vma_readback_buffer_range(vc->vma, &vc->indirect_scratch_buf, 0u,
                                                      &gpu_clamps, sizeof(gpu_clamps))) {
                        vc->stats.indirect_clamps += gpu_clamps;
                    }
                    if (vc->indirect_scratch_buf.mapped) {
                        std::memset(vc->indirect_scratch_buf.mapped, 0, 4u);
                        mlb_vma_flush_buffer(vc->vma, &vc->indirect_scratch_buf, 0u, 4u);
                    }
                }
            }
        } else {
            if (r == VK_ERROR_DEVICE_LOST) {
                vc->device_lost = true;
                vc->vk->device_lost = true;
                vc->stats.device_lost = 1u;
                std::snprintf(vc->device_lost_msg, sizeof(vc->device_lost_msg),
                              "VK_ERROR_DEVICE_LOST on vkQueueSubmit - halting further GPU submissions "
                              "(draws=%u dispatches=%u last_vs=0x%llx last_ps=0x%llx last_cs=0x%llx rt=%ux%u)",
                              vc->frame_draws, vc->frame_dispatches,
                              (unsigned long long)vc->last_vs_hash,
                              (unsigned long long)vc->last_ps_hash,
                              (unsigned long long)vc->last_cs_hash,
                              vc->last_draw_w, vc->last_draw_h);
                LOG_ERROR_MSG(LOG_CAT_VK, "%s", vc->device_lost_msg);
                diag_record_anomaly(DIAG_ANOMALY_VK_VALIDATION, "gpu", "%s", vc->device_lost_msg);
            }
            if (tw0 != 0u) diag_sync_acquire_end(reinterpret_cast<uint64_t>(vc->frame_fence),
                                                 DIAG_SYNC_GPU_FENCE, false, false, 0u);
            vk_ctx_check_result(r, "vc:vkQueueSubmit(frame_flush)");
        }
        if (vc->vk->queue_lock_init) plat_mutex_unlock(&vc->vk->queue_lock);
    }
    MLB17_TRACY_ZONE_END(tr_tok);
    if (!vc->device_lost && vc->frame_dpool != VK_NULL_HANDLE) {
        (void)vkResetDescriptorPool(dev, vc->frame_dpool, 0);
        diag_mem_record_cache_event(DIAG_CACHE_DESC_RESET, 1u);
    }
    vc->frame_sets_used = 0u;
    vc->frame_upload_off = 0u;
    vc->unaligned_scratch_off = 0u;
    vc->indirect_scratch_off = 32u;
    vc->frame_dispatches = 0u;
    vc->frame_draws = 0u;
    vc->frame_cmds.clear();
    vc->frame_ring_cache.clear();
    vc->frame_ts_active = false;
    vc->frame_recording = false;
    vc->stats.frame_flushes++;
    diag_mem_record_cache_event(DIAG_CACHE_RING_FLUSH, 1u);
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

    /* Shared Compute DSL & Pipeline Layout: 32 SSBOs (0..31), 32 textures (32..63), 4 storage images (64..67), 1 GDS SSBO (68) */
    VkDescriptorSetLayoutBinding cs_bindings[GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + GCN_MAX_STORAGE_IMGS + 1u]{};
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        cs_bindings[i].binding = i;
        cs_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        cs_bindings[i].descriptorCount = 1;
        cs_bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    for (uint32_t i = 0; i < GCN_STAGE_MAX_TEX; ++i) {
        uint32_t idx = GCN_MAX_SSBO_BINDINGS + i;
        cs_bindings[idx].binding = idx;
        cs_bindings[idx].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        cs_bindings[idx].descriptorCount = 1;
        cs_bindings[idx].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    for (uint32_t i = 0; i < GCN_MAX_STORAGE_IMGS; ++i) {
        uint32_t idx = GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + i;
        cs_bindings[idx].binding = idx;
        cs_bindings[idx].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        cs_bindings[idx].descriptorCount = 1;
        cs_bindings[idx].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    {
        uint32_t idx = GCN_CS_GDS_BINDING;
        cs_bindings[idx].binding = idx;
        cs_bindings[idx].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        cs_bindings[idx].descriptorCount = 1;
        cs_bindings[idx].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo cs_dslci{};
    cs_dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    cs_dslci.bindingCount = GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + GCN_MAX_STORAGE_IMGS + 1u;
    cs_dslci.pBindings = cs_bindings;
    if (vkCreateDescriptorSetLayout(dev, &cs_dslci, nullptr, &vc->cs_dsl) != VK_SUCCESS) {
        return false;
    }
    VkPushConstantRange cs_pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u };
    VkPipelineLayoutCreateInfo cs_plci{};
    cs_plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    cs_plci.setLayoutCount = 1;
    cs_plci.pSetLayouts = &vc->cs_dsl;
    cs_plci.pushConstantRangeCount = 1;
    cs_plci.pPushConstantRanges = &cs_pcr;
    if (vkCreatePipelineLayout(dev, &cs_plci, nullptr, &vc->cs_layout) != VK_SUCCESS) {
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
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(dev, &sci, nullptr, &vc->default_sampler) != VK_SUCCESS) {
        return false;
    }

    if (!mlb_vma_create_buffer(vc->vma, 65536u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &vc->dummy_ssbo)) {
        return false;
    }
    std::vector<uint8_t> zeros(65536u, 0u);
    (void)mlb_vma_upload_buffer(vc->vma, &vc->dummy_ssbo, zeros.data(), zeros.size());

    if (!mlb_vma_create_buffer(vc->vma, 65536u,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &vc->gds_buf)) {
        return false;
    }
    (void)mlb_vma_upload_buffer(vc->vma, &vc->gds_buf, zeros.data(), zeros.size());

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
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_view_array) != VK_SUCCESS) {
        return false;
    }

    if (!mlb_vma_create_image_2d(vc->vma, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 &vc->dummy_storage_img)) {
        return false;
    }
    ivci.image = vc->dummy_storage_img.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_storage_view) != VK_SUCCESS) {
        return false;
    }
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_storage_view_array) != VK_SUCCESS) {
        return false;
    }
    if (!mlb_vma_create_image_3d(vc->vma, 1, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 &vc->dummy_img_3d)) {
        return false;
    }
    ivci.image = vc->dummy_img_3d.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_3D;
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_view_3d) != VK_SUCCESS) {
        return false;
    }
    if (!mlb_vma_create_image_3d(vc->vma, 1, 1, 1, 1, 4, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 &vc->dummy_storage_img_3d)) {
        return false;
    }
    ivci.image = vc->dummy_storage_img_3d.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_3D;
    if (vkCreateImageView(dev, &ivci, nullptr, &vc->dummy_storage_view_3d) != VK_SUCCESS) {
        return false;
    }

    /* Transition dummy images to SHADER_READ_ONLY_OPTIMAL and dummy storage images to GENERAL */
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
        VkImageMemoryBarrier b1_3d = b1;
        b1_3d.image = vc->dummy_img_3d.image;
        VkImageMemoryBarrier pre[2] = { b1, b1_3d };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, pre);
        VkClearColorValue cc{ { 0.0f, 0.0f, 0.0f, 0.0f } };
        VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, vc->dummy_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
        vkCmdClearColorImage(cmd, vc->dummy_img_3d.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageMemoryBarrier b2_3d = b2;
        b2_3d.image = vc->dummy_img_3d.image;
        VkImageMemoryBarrier post_ro[2] = { b2, b2_3d };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, post_ro);
        VkImageMemoryBarrier bs = b1;
        bs.image = vc->dummy_storage_img.image;
        bs.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        bs.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkImageMemoryBarrier bs_3d = bs;
        bs_3d.image = vc->dummy_storage_img_3d.image;
        VkImageMemoryBarrier post_st[2] = { bs, bs_3d };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, post_st);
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

    VkDescriptorPoolSize fpools[3] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VideoCore::kFrameMaxDescSets * (GCN_MAX_SSBO_BINDINGS + 1u) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VideoCore::kFrameMaxDescSets * GCN_MAX_TEX_BINDINGS },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VideoCore::kFrameMaxDescSets * GCN_MAX_STORAGE_IMGS }
    };
    VkDescriptorPoolCreateInfo fdpci{};
    fdpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    fdpci.maxSets = VideoCore::kFrameMaxDescSets;
    fdpci.poolSizeCount = 3;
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

    if (!mlb_vma_create_buffer(vc->vma, VideoCore::kUnalignedScratchBytes,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VMA_BUF_DEVICE_LOCAL,
                               &vc->unaligned_scratch_buf)) {
        return false;
    }

    if (mlb_vma_create_buffer(vc->vma, VideoCore::kIndirectScratchBytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                  VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VMA_BUF_HOST_VISIBLE_RANDOM,
                              &vc->indirect_scratch_buf)) {
        if (vc->indirect_scratch_buf.mapped) {
            std::memset(vc->indirect_scratch_buf.mapped, 0, 32u);
            mlb_vma_flush_buffer(vc->vma, &vc->indirect_scratch_buf, 0u, 32u);
        }
        vc->indirect_scratch_off = 32u;
        VkDescriptorSetLayoutBinding ic_b[2]{};
        ic_b[0] = { 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        ic_b[1] = { 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo ic_dlci{};
        ic_dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ic_dlci.bindingCount = 2u;
        ic_dlci.pBindings = ic_b;
        if (vkCreateDescriptorSetLayout(dev, &ic_dlci, nullptr, &vc->ind_clamp_dsl) == VK_SUCCESS) {
            VkPushConstantRange ic_pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, 36u };
            VkPipelineLayoutCreateInfo ic_plci{};
            ic_plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            ic_plci.setLayoutCount = 1u;
            ic_plci.pSetLayouts = &vc->ind_clamp_dsl;
            ic_plci.pushConstantRangeCount = 1u;
            ic_plci.pPushConstantRanges = &ic_pcr;
            if (vkCreatePipelineLayout(dev, &ic_plci, nullptr, &vc->ind_clamp_layout) == VK_SUCCESS) {
                GcnRecompileOutput ic_spv{};
                if (gcn_emit_indirect_clamp_cs_sirit(&ic_spv)) {
                    VkShaderModuleCreateInfo ic_smci{};
                    ic_smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                    ic_smci.codeSize = ic_spv.spv_word_count * sizeof(uint32_t);
                    ic_smci.pCode = ic_spv.spv_words;
                    VkShaderModule ic_mod = VK_NULL_HANDLE;
                    if (vkCreateShaderModule(dev, &ic_smci, nullptr, &ic_mod) == VK_SUCCESS) {
                        VkComputePipelineCreateInfo ic_cpci{};
                        ic_cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                        ic_cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                        ic_cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                        ic_cpci.stage.module = ic_mod;
                        ic_cpci.stage.pName = "main";
                        ic_cpci.layout = vc->ind_clamp_layout;
                        if (vkCreateComputePipelines(dev, vc->vk->pipeline_cache, 1u, &ic_cpci,
                                                     nullptr, &vc->ind_clamp_pipe) != VK_SUCCESS) {
                            vc->ind_clamp_pipe = VK_NULL_HANDLE;
                        }
                        vkDestroyShaderModule(dev, ic_mod, nullptr);
                    }
                    gcn_recompile_output_destroy(&ic_spv);
                }
            }
        }
        if (vc->ind_clamp_pipe == VK_NULL_HANDLE) {
            LOG_WARN_MSG(LOG_CAT_VK, "Indirect clamp compute pipeline init failed; indirect safety pre-pass disabled");
        }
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
    vc->frame_cmds.reserve(256u);
#ifdef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
    if (vk->pfn_write_buffer_marker) {
        if (mlb_vma_create_buffer(vma, 64u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VMA_BUF_HOST_VISIBLE_RANDOM, &vc->marker_buf)) {
            uint8_t z[64]{};
            (void)mlb_vma_upload_buffer(vma, &vc->marker_buf, z, sizeof(z));
        }
    }
#endif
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

    if (vc->ind_clamp_pipe) vkDestroyPipeline(dev, vc->ind_clamp_pipe, nullptr);
    if (vc->ind_clamp_layout) vkDestroyPipelineLayout(dev, vc->ind_clamp_layout, nullptr);
    if (vc->ind_clamp_dsl) vkDestroyDescriptorSetLayout(dev, vc->ind_clamp_dsl, nullptr);
    mlb_vma_destroy_buffer(vc->vma, &vc->indirect_scratch_buf);
    mlb_vma_destroy_buffer(vc->vma, &vc->marker_buf);
    mlb_vma_destroy_buffer(vc->vma, &vc->frame_upload_buf);
    mlb_vma_destroy_buffer(vc->vma, &vc->unaligned_scratch_buf);
    mlb_vma_destroy_buffer(vc->vma, &vc->alias_staging_buf);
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

    for (auto &[_, p] : vc->cs_pipelines) {
        if (p) vkDestroyPipeline(dev, p, nullptr);
    }
    vc->cs_pipelines.clear();

    for (auto &[_, cs] : vc->cs_shaders) {
        if (cs.module) vkDestroyShaderModule(dev, cs.module, nullptr);
    }
    vc->cs_shaders.clear();

    for (auto &[_, rt] : vc->render_targets) {
        destroy_rt_views(dev, rt);
        mlb_vma_destroy_image(vc->vma, &rt.image);
    }
    vc->render_targets.clear();

    for (auto &[_, dt] : vc->depth_targets) {
        destroy_dt_views(dev, dt);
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
        if (tex.view_array) vkDestroyImageView(dev, tex.view_array, nullptr);
        if (tex.view) vkDestroyImageView(dev, tex.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &tex.image);
    }
    vc->textures.clear();

    for (auto &[_, at] : vc->aliased_textures) {
        if (at.view_array) vkDestroyImageView(dev, at.view_array, nullptr);
        if (at.view) vkDestroyImageView(dev, at.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &at.image);
    }
    vc->aliased_textures.clear();

    for (auto &[_, s] : vc->samplers) {
        if (s) vkDestroySampler(dev, s, nullptr);
    }
    vc->samplers.clear();

    if (vc->dummy_storage_view_3d) vkDestroyImageView(dev, vc->dummy_storage_view_3d, nullptr);
    mlb_vma_destroy_image(vc->vma, &vc->dummy_storage_img_3d);
    if (vc->dummy_storage_view_array) vkDestroyImageView(dev, vc->dummy_storage_view_array, nullptr);
    if (vc->dummy_storage_view) vkDestroyImageView(dev, vc->dummy_storage_view, nullptr);
    mlb_vma_destroy_image(vc->vma, &vc->dummy_storage_img);
    if (vc->dummy_view_3d) vkDestroyImageView(dev, vc->dummy_view_3d, nullptr);
    mlb_vma_destroy_image(vc->vma, &vc->dummy_img_3d);
    if (vc->dummy_view_array) vkDestroyImageView(dev, vc->dummy_view_array, nullptr);
    if (vc->dummy_view) vkDestroyImageView(dev, vc->dummy_view, nullptr);
    mlb_vma_destroy_image(vc->vma, &vc->dummy_img);
    mlb_vma_destroy_buffer(vc->vma, &vc->gds_buf);
    mlb_vma_destroy_buffer(vc->vma, &vc->dummy_ssbo);
    if (vc->default_sampler) vkDestroySampler(dev, vc->default_sampler, nullptr);
    if (vc->cs_layout) vkDestroyPipelineLayout(dev, vc->cs_layout, nullptr);
    if (vc->cs_dsl) vkDestroyDescriptorSetLayout(dev, vc->cs_dsl, nullptr);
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

static float u11f_to_float(uint32_t u) {
    uint32_t exp = (u >> 6) & 0x1Fu;
    uint32_t mant = u & 0x3Fu;
    uint32_t f = 0u;
    if (exp == 0u) {
        if (mant != 0u) {
            exp = 127u - 14u;
            while ((mant & 0x40u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x3Fu;
            f = (exp << 23) | (mant << 17);
        }
    } else if (exp == 31u) {
        f = (0xFFu << 23) | (mant << 17);
    } else {
        f = ((exp + 112u) << 23) | (mant << 17);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

static float u10f_to_float(uint32_t u) {
    uint32_t exp = (u >> 5) & 0x1Fu;
    uint32_t mant = u & 0x1Fu;
    uint32_t f = 0u;
    if (exp == 0u) {
        if (mant != 0u) {
            exp = 127u - 14u;
            while ((mant & 0x20u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x1Fu;
            f = (exp << 23) | (mant << 18);
        }
    } else if (exp == 31u) {
        f = (0xFFu << 23) | (mant << 18);
    } else {
        f = ((exp + 112u) << 23) | (mant << 18);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

static float srgb_to_linear(float s) {
    s = std::clamp(s, 0.0f, 1.0f);
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

static int32_t sext_n(uint32_t v, uint32_t bits) {
    uint32_t shift = 32u - bits;
    return static_cast<int32_t>(v << shift) >> shift;
}

static float snorm_n(uint32_t v, uint32_t bits) {
    float max_s = static_cast<float>((1 << (bits - 1u)) - 1);
    return std::clamp(static_cast<float>(sext_n(v, bits)) / max_s, -1.0f, 1.0f);
}

template <typename T>
static void apply_cb_swap_4(uint32_t swap, const T raw[4], T out[4]) {
    switch (swap & 3u) {
    case 1u:  out[0] = raw[2]; out[1] = raw[1]; out[2] = raw[0]; out[3] = raw[3]; break; /* ALT */
    case 2u:  out[0] = raw[3]; out[1] = raw[2]; out[2] = raw[1]; out[3] = raw[0]; break; /* STD_REV */
    case 3u:  out[0] = raw[1]; out[1] = raw[2]; out[2] = raw[3]; out[3] = raw[0]; break; /* ALT_REV */
    default:  out[0] = raw[0]; out[1] = raw[1]; out[2] = raw[2]; out[3] = raw[3]; break; /* STD */
    }
}

static bool vk_format_supports_sampled(const VideoCore *vc, VkFormat fmt) {
    if (!vc || !vc->vk || vc->vk->phys_device == VK_NULL_HANDLE || fmt == VK_FORMAT_UNDEFINED) {
        return false;
    }
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vc->vk->phys_device, fmt, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0u;
}

static VkFormat map_cb_format(uint32_t dfmt, uint32_t nfmt, uint32_t swap, uint32_t *out_bpp) {
    switch (dfmt) {
    case 1u:  *out_bpp = 1u; return (nfmt == 1u) ? VK_FORMAT_R8_SNORM : (nfmt == 4u) ? VK_FORMAT_R8_UINT : (nfmt == 5u) ? VK_FORMAT_R8_SINT : VK_FORMAT_R8_UNORM;
    case 2u:  *out_bpp = 2u; return (nfmt == 7u) ? VK_FORMAT_R16_SFLOAT : (nfmt == 1u) ? VK_FORMAT_R16_SNORM : (nfmt == 4u) ? VK_FORMAT_R16_UINT : (nfmt == 5u) ? VK_FORMAT_R16_SINT : VK_FORMAT_R16_UNORM;
    case 3u:  *out_bpp = 2u; return (nfmt == 1u) ? VK_FORMAT_R8G8_SNORM : (nfmt == 4u) ? VK_FORMAT_R8G8_UINT : (nfmt == 5u) ? VK_FORMAT_R8G8_SINT : VK_FORMAT_R8G8_UNORM;
    case 4u:  *out_bpp = 4u; return (nfmt == 4u) ? VK_FORMAT_R32_UINT : (nfmt == 5u) ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_SFLOAT;
    case 5u:  *out_bpp = 4u; return (nfmt == 7u) ? VK_FORMAT_R16G16_SFLOAT : (nfmt == 1u) ? VK_FORMAT_R16G16_SNORM : (nfmt == 4u) ? VK_FORMAT_R16G16_UINT : (nfmt == 5u) ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UNORM;
    case 6u:
    case 7u:  *out_bpp = 4u; return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 8u:
    case 9u:
        if (nfmt == 4u) { *out_bpp = 4u; return VK_FORMAT_A2B10G10R10_UINT_PACK32; }
        /* Promote SNORM/SINT 10_10_10_2 CBs to mandatory Vulkan 1.0 color-attachment formats
         * to preserve signed normals (A2B10G10R10_SNORM/SINT are not guaranteed CA formats). */
        if (nfmt == 1u) { *out_bpp = 8u; return VK_FORMAT_R16G16B16A16_SFLOAT; }
        if (nfmt == 5u) { *out_bpp = 8u; return VK_FORMAT_R16G16B16A16_SINT; }
        *out_bpp = 4u;
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 11u: *out_bpp = 8u; return (nfmt == 4u) ? VK_FORMAT_R32G32_UINT : (nfmt == 5u) ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_SFLOAT;
    case 12u: *out_bpp = 8u; return (nfmt == 7u) ? VK_FORMAT_R16G16B16A16_SFLOAT : (nfmt == 1u) ? VK_FORMAT_R16G16B16A16_SNORM : (nfmt == 4u) ? VK_FORMAT_R16G16B16A16_UINT : (nfmt == 5u) ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UNORM;
    case 14u: *out_bpp = 16u; return (nfmt == 4u) ? VK_FORMAT_R32G32B32A32_UINT : (nfmt == 5u) ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
    case 16u: *out_bpp = 2u; return VK_FORMAT_R5G6B5_UNORM_PACK16;
    default: break;
    }
    /* dfmt=10 (8_8_8_8); CB num_format=6 is SRGB */
    *out_bpp = 4u;
    if (nfmt == 6u) {
        return (swap == 1u) ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
    }
    if (nfmt == 1u) return VK_FORMAT_R8G8B8A8_SNORM;
    if (nfmt == 4u) return VK_FORMAT_R8G8B8A8_UINT;
    if (nfmt == 5u) return VK_FORMAT_R8G8B8A8_SINT;
    return (swap == 1u) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

static VkFormat map_tsharp_format(uint32_t dfmt, uint32_t nfmt, uint32_t *out_bpp, bool *out_bc,
                                  const VideoCore *vc = nullptr) {
    *out_bc = false;
    /* AMD GCN IMG_NUM_FORMAT: 1=SNORM, 6=SNORM_OGL, 9=SRGB (6 is SRGB only for CB_COLOR_INFO). */
    bool is_srgb = (nfmt == 9u);
    bool is_snorm = (nfmt == 1u || nfmt == 6u);
    switch (dfmt) {
    case 1u:  *out_bpp = 1u; return is_snorm ? VK_FORMAT_R8_SNORM : (nfmt == 4u) ? VK_FORMAT_R8_UINT : (nfmt == 5u) ? VK_FORMAT_R8_SINT : VK_FORMAT_R8_UNORM;
    case 2u:  *out_bpp = 2u; return (nfmt == 7u) ? VK_FORMAT_R16_SFLOAT : is_snorm ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM;
    case 3u:  *out_bpp = 2u; return is_snorm ? VK_FORMAT_R8G8_SNORM : (nfmt == 4u) ? VK_FORMAT_R8G8_UINT : (nfmt == 5u) ? VK_FORMAT_R8G8_SINT : VK_FORMAT_R8G8_UNORM;
    case 4u:  *out_bpp = 4u; return (nfmt == 4u) ? VK_FORMAT_R32_UINT : (nfmt == 5u) ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_SFLOAT;
    case 5u:  *out_bpp = 4u; return (nfmt == 7u) ? VK_FORMAT_R16G16_SFLOAT : is_snorm ? VK_FORMAT_R16G16_SNORM : (nfmt == 4u) ? VK_FORMAT_R16G16_UINT : (nfmt == 5u) ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UNORM;
    case 6u:
    case 7u:  *out_bpp = 4u; return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 8u:
    case 9u:
        *out_bpp = 4u;
        if (nfmt == 4u) return VK_FORMAT_A2B10G10R10_UINT_PACK32;
        if (is_snorm && vk_format_supports_sampled(vc, VK_FORMAT_A2B10G10R10_SNORM_PACK32)) {
            return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
        }
        if (nfmt == 5u && vk_format_supports_sampled(vc, VK_FORMAT_A2B10G10R10_SINT_PACK32)) {
            return VK_FORMAT_A2B10G10R10_SINT_PACK32;
        }
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 10u: *out_bpp = 4u; return is_srgb ? VK_FORMAT_R8G8B8A8_SRGB : is_snorm ? VK_FORMAT_R8G8B8A8_SNORM : (nfmt == 4u) ? VK_FORMAT_R8G8B8A8_UINT : (nfmt == 5u) ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UNORM;
    case 11u: *out_bpp = 8u; return (nfmt == 4u) ? VK_FORMAT_R32G32_UINT : (nfmt == 5u) ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_SFLOAT;
    case 12u: *out_bpp = 8u; return (nfmt == 7u) ? VK_FORMAT_R16G16B16A16_SFLOAT : is_snorm ? VK_FORMAT_R16G16B16A16_SNORM : (nfmt == 4u) ? VK_FORMAT_R16G16B16A16_UINT : (nfmt == 5u) ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UNORM;
    case 14u: *out_bpp = 16u; return (nfmt == 4u) ? VK_FORMAT_R32G32B32A32_UINT : (nfmt == 5u) ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
    case 16u: *out_bpp = 2u; return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 17u: *out_bpp = 2u; return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 18u: *out_bpp = 2u; return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
    case 22u: *out_bpp = 4u; return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 35u: *out_bpp = 8u; *out_bc = true; return is_srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 36u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case 37u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case 38u: *out_bpp = 8u; *out_bc = true; return is_snorm ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK;
    case 39u: *out_bpp = 16u; *out_bc = true; return is_snorm ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK;
    case 40u: *out_bpp = 16u; *out_bc = true; return is_snorm ? VK_FORMAT_BC6H_SFLOAT_BLOCK : VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 41u: *out_bpp = 16u; *out_bc = true; return is_srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    default:  *out_bpp = 4u; return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

/* PS4 Liverpool T# base_address_hi occupies bits [5:0]; bits [7:6] encode mtype_l2 (e.g. 0x40).
 * Prefer the 40-bit GPU VA first; only fall back to bits [7:0] if a 47-bit host test pointer is mapped there. */
static inline uint64_t decode_tsharp_addr(const VideoCore *vc, const uint32_t tsharp[8]) {
    uint64_t addr40 = (static_cast<uint64_t>(tsharp[0]) << 8) |
                      (static_cast<uint64_t>(tsharp[1] & 0x3Fu) << 40);
    if ((tsharp[1] & 0xC0u) != 0u && vc && vc->is_mapped_fn) {
        if (!vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr40), 1u)) {
            uint64_t addr48 = (static_cast<uint64_t>(tsharp[0]) << 8) |
                              (static_cast<uint64_t>(tsharp[1] & 0xFFu) << 40);
            if (vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr48), 1u)) {
                return addr48;
            }
        }
    }
    return addr40;
}

/* PS4 Liverpool V# base_address occupies 40 bits (dw[0] | (dw[1][7:0] << 32));
 * bits [15:8] encode GARLIC L2/MTYPE flags (e.g. 0x70). Prefer the 40-bit GPU VA first;
 * fall back to 48 bits if unmapped at 40 bits (or if no mapping callback is installed). */
static inline uint64_t decode_vsharp_addr(const VideoCore *vc, const uint32_t dw[4]) {
    uint64_t addr40 = static_cast<uint64_t>(dw[0]) |
                      (static_cast<uint64_t>(dw[1] & 0xFFu) << 32);
    if ((dw[1] & 0xFF00u) != 0u) {
        uint64_t addr48 = static_cast<uint64_t>(dw[0]) |
                          (static_cast<uint64_t>(dw[1] & 0xFFFFu) << 32);
        if (!vc || !vc->is_mapped_fn) {
            return addr48;
        }
        if (!vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr40), 1u) &&
            vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr48), 1u)) {
            return addr48;
        }
    }
    return addr40;
}

static uint8_t vk_format_num_type(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
        return 1u;
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return 2u;
    default:
        return 0u;
    }
}

static VkClearColorValue decode_cb_clear_color(const Pm4ColorTarget &cb, VkFormat vk_fmt, bool clear_valid) {
    VkClearColorValue out{};
    uint8_t nt = vk_format_num_type(vk_fmt);
    if (!clear_valid) {
        if (nt == 1u) out.uint32[0] = out.uint32[1] = out.uint32[2] = out.uint32[3] = 0u;
        else if (nt == 2u) out.int32[0] = out.int32[1] = out.int32[2] = out.int32[3] = 0;
        else { out.float32[0] = 0.0f; out.float32[1] = 0.0f; out.float32[2] = 0.0f; out.float32[3] = 1.0f; }
        return out;
    }

    uint32_t w0 = cb.clear_word0;
    uint32_t w1 = cb.clear_word1;
    uint32_t dfmt = cb.data_format;
    uint32_t nfmt = cb.num_format;
    uint32_t swap = cb.comp_swap;

    if (nt == 1u) {
        uint32_t raw[4] = { 0u, 0u, 0u, 0u };
        uint32_t swp[4] = { 0u, 0u, 0u, 0u };
        switch (dfmt) {
        case 1u: raw[0] = w0 & 0xFFu; break;
        case 2u: raw[0] = w0 & 0xFFFFu; break;
        case 3u: raw[0] = w0 & 0xFFu; raw[1] = (w0 >> 8) & 0xFFu; break;
        case 4u: raw[0] = w0; break;
        case 5u: raw[0] = w0 & 0xFFFFu; raw[1] = (w0 >> 16) & 0xFFFFu; break;
        case 8u:
            raw[0] = w0 & 0x3u; raw[1] = (w0 >> 2) & 0x3FFu;
            raw[2] = (w0 >> 12) & 0x3FFu; raw[3] = (w0 >> 22) & 0x3FFu;
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.uint32, swp, sizeof(swp));
            return out;
        case 9u:
            raw[0] = w0 & 0x3FFu; raw[1] = (w0 >> 10) & 0x3FFu;
            raw[2] = (w0 >> 20) & 0x3FFu; raw[3] = (w0 >> 30) & 0x3u;
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.uint32, swp, sizeof(swp));
            return out;
        case 11u: raw[0] = w0; raw[1] = w1; break;
        case 12u:
            raw[0] = w0 & 0xFFFFu; raw[1] = (w0 >> 16) & 0xFFFFu;
            raw[2] = w1 & 0xFFFFu; raw[3] = (w1 >> 16) & 0xFFFFu;
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.uint32, swp, sizeof(swp));
            return out;
        case 14u:
            raw[0] = w0; raw[1] = w1;
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.uint32, swp, sizeof(swp));
            return out;
        default:
            raw[0] = w0 & 0xFFu; raw[1] = (w0 >> 8) & 0xFFu;
            raw[2] = (w0 >> 16) & 0xFFu; raw[3] = (w0 >> 24) & 0xFFu;
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.uint32, swp, sizeof(swp));
            return out;
        }
        std::memcpy(out.uint32, raw, sizeof(raw));
        return out;
    }

    if (nt == 2u) {
        int32_t raw[4] = { 0, 0, 0, 0 };
        int32_t swp[4] = { 0, 0, 0, 0 };
        switch (dfmt) {
        case 1u: raw[0] = sext_n(w0, 8u); break;
        case 2u: raw[0] = sext_n(w0, 16u); break;
        case 3u: raw[0] = sext_n(w0, 8u); raw[1] = sext_n(w0 >> 8, 8u); break;
        case 4u: raw[0] = static_cast<int32_t>(w0); break;
        case 5u: raw[0] = sext_n(w0, 16u); raw[1] = sext_n(w0 >> 16, 16u); break;
        case 8u:
            raw[0] = sext_n(w0, 2u); raw[1] = sext_n(w0 >> 2, 10u);
            raw[2] = sext_n(w0 >> 12, 10u); raw[3] = sext_n(w0 >> 22, 10u);
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.int32, swp, sizeof(swp));
            return out;
        case 9u:
            raw[0] = sext_n(w0, 10u); raw[1] = sext_n(w0 >> 10, 10u);
            raw[2] = sext_n(w0 >> 20, 10u); raw[3] = sext_n(w0 >> 30, 2u);
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.int32, swp, sizeof(swp));
            return out;
        case 11u: raw[0] = static_cast<int32_t>(w0); raw[1] = static_cast<int32_t>(w1); break;
        case 12u:
            raw[0] = sext_n(w0, 16u); raw[1] = sext_n(w0 >> 16, 16u);
            raw[2] = sext_n(w1, 16u); raw[3] = sext_n(w1 >> 16, 16u);
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.int32, swp, sizeof(swp));
            return out;
        case 14u:
            raw[0] = static_cast<int32_t>(w0); raw[1] = static_cast<int32_t>(w1);
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.int32, swp, sizeof(swp));
            return out;
        default:
            raw[0] = sext_n(w0, 8u); raw[1] = sext_n(w0 >> 8, 8u);
            raw[2] = sext_n(w0 >> 16, 8u); raw[3] = sext_n(w0 >> 24, 8u);
            apply_cb_swap_4(swap, raw, swp);
            std::memcpy(out.int32, swp, sizeof(swp));
            return out;
        }
        std::memcpy(out.int32, raw, sizeof(raw));
        return out;
    }

    auto u32_f = [](uint32_t u) -> float {
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(f));
        return f;
    };
    float raw[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    float swp[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    bool do_swap = false;
    switch (dfmt) {
    case 1u:
        raw[0] = (nfmt == 1u) ? snorm_n(w0, 8u) : (static_cast<float>(w0 & 0xFFu) / 255.0f);
        break;
    case 2u:
        raw[0] = (nfmt == 7u) ? half_to_float(static_cast<uint16_t>(w0 & 0xFFFFu))
               : (nfmt == 1u) ? snorm_n(w0, 16u)
                              : (static_cast<float>(w0 & 0xFFFFu) / 65535.0f);
        break;
    case 3u:
        raw[0] = (nfmt == 1u) ? snorm_n(w0, 8u) : (static_cast<float>(w0 & 0xFFu) / 255.0f);
        raw[1] = (nfmt == 1u) ? snorm_n(w0 >> 8, 8u) : (static_cast<float>((w0 >> 8) & 0xFFu) / 255.0f);
        break;
    case 4u:
        raw[0] = u32_f(w0);
        break;
    case 5u:
        raw[0] = (nfmt == 7u) ? half_to_float(static_cast<uint16_t>(w0 & 0xFFFFu))
               : (nfmt == 1u) ? snorm_n(w0, 16u)
                              : (static_cast<float>(w0 & 0xFFFFu) / 65535.0f);
        raw[1] = (nfmt == 7u) ? half_to_float(static_cast<uint16_t>((w0 >> 16) & 0xFFFFu))
               : (nfmt == 1u) ? snorm_n(w0 >> 16, 16u)
                              : (static_cast<float>((w0 >> 16) & 0xFFFFu) / 65535.0f);
        break;
    case 6u: /* 10_11_11 float */
        raw[0] = u11f_to_float(w0 & 0x7FFu);
        raw[1] = u11f_to_float((w0 >> 11) & 0x7FFu);
        raw[2] = u10f_to_float((w0 >> 22) & 0x3FFu);
        raw[3] = 1.0f;
        break;
    case 7u: /* 11_11_10 float */
        raw[0] = u10f_to_float(w0 & 0x3FFu);
        raw[1] = u11f_to_float((w0 >> 10) & 0x7FFu);
        raw[2] = u11f_to_float((w0 >> 21) & 0x7FFu);
        raw[3] = 1.0f;
        break;
    case 8u: /* 10_10_10_2 */
        if (nfmt == 1u) {
            raw[0] = snorm_n(w0, 2u); raw[1] = snorm_n(w0 >> 2, 10u);
            raw[2] = snorm_n(w0 >> 12, 10u); raw[3] = snorm_n(w0 >> 22, 10u);
        } else {
            raw[0] = static_cast<float>(w0 & 0x3u) / 3.0f;
            raw[1] = static_cast<float>((w0 >> 2) & 0x3FFu) / 1023.0f;
            raw[2] = static_cast<float>((w0 >> 12) & 0x3FFu) / 1023.0f;
            raw[3] = static_cast<float>((w0 >> 22) & 0x3FFu) / 1023.0f;
        }
        do_swap = true;
        break;
    case 9u: /* 2_10_10_10 */
        if (nfmt == 1u) {
            raw[0] = snorm_n(w0, 10u); raw[1] = snorm_n(w0 >> 10, 10u);
            raw[2] = snorm_n(w0 >> 20, 10u); raw[3] = snorm_n(w0 >> 30, 2u);
        } else {
            raw[0] = static_cast<float>(w0 & 0x3FFu) / 1023.0f;
            raw[1] = static_cast<float>((w0 >> 10) & 0x3FFu) / 1023.0f;
            raw[2] = static_cast<float>((w0 >> 20) & 0x3FFu) / 1023.0f;
            raw[3] = static_cast<float>((w0 >> 30) & 0x3u) / 3.0f;
        }
        do_swap = true;
        break;
    case 11u:
        raw[0] = u32_f(w0);
        raw[1] = u32_f(w1);
        break;
    case 12u:
        if (nfmt == 7u) {
            raw[0] = half_to_float(static_cast<uint16_t>(w0 & 0xFFFFu));
            raw[1] = half_to_float(static_cast<uint16_t>((w0 >> 16) & 0xFFFFu));
            raw[2] = half_to_float(static_cast<uint16_t>(w1 & 0xFFFFu));
            raw[3] = half_to_float(static_cast<uint16_t>((w1 >> 16) & 0xFFFFu));
        } else if (nfmt == 1u) {
            raw[0] = snorm_n(w0, 16u); raw[1] = snorm_n(w0 >> 16, 16u);
            raw[2] = snorm_n(w1, 16u); raw[3] = snorm_n(w1 >> 16, 16u);
        } else {
            raw[0] = static_cast<float>(w0 & 0xFFFFu) / 65535.0f;
            raw[1] = static_cast<float>((w0 >> 16) & 0xFFFFu) / 65535.0f;
            raw[2] = static_cast<float>(w1 & 0xFFFFu) / 65535.0f;
            raw[3] = static_cast<float>((w1 >> 16) & 0xFFFFu) / 65535.0f;
        }
        do_swap = true;
        break;
    case 14u:
        raw[0] = u32_f(w0);
        raw[1] = u32_f(w1);
        raw[2] = 0.0f;
        raw[3] = 1.0f;
        do_swap = true;
        break;
    case 16u: /* 5_6_5 */
        raw[0] = static_cast<float>(w0 & 0x1Fu) / 31.0f;
        raw[1] = static_cast<float>((w0 >> 5) & 0x3Fu) / 63.0f;
        raw[2] = static_cast<float>((w0 >> 11) & 0x1Fu) / 31.0f;
        raw[3] = 1.0f;
        do_swap = true;
        break;
    default: /* 8_8_8_8 */
        if (nfmt == 1u) {
            raw[0] = snorm_n(w0, 8u); raw[1] = snorm_n(w0 >> 8, 8u);
            raw[2] = snorm_n(w0 >> 16, 8u); raw[3] = snorm_n(w0 >> 24, 8u);
        } else {
            raw[0] = static_cast<float>(w0 & 0xFFu) / 255.0f;
            raw[1] = static_cast<float>((w0 >> 8) & 0xFFu) / 255.0f;
            raw[2] = static_cast<float>((w0 >> 16) & 0xFFu) / 255.0f;
            raw[3] = static_cast<float>((w0 >> 24) & 0xFFu) / 255.0f;
        }
        do_swap = true;
        break;
    }
    if (do_swap) apply_cb_swap_4(swap, raw, swp);
    else std::memcpy(swp, raw, sizeof(swp));
    if (vk_fmt == VK_FORMAT_R8G8B8A8_SRGB || vk_fmt == VK_FORMAT_B8G8R8A8_SRGB) {
        swp[0] = srgb_to_linear(swp[0]);
        swp[1] = srgb_to_linear(swp[1]);
        swp[2] = srgb_to_linear(swp[2]);
    }
    std::memcpy(out.float32, swp, sizeof(swp));
    return out;
}

static bool vk_format_supports_linear(VideoCore *vc, VkFormat fmt) {
    if (!vc || fmt == VK_FORMAT_UNDEFINED) return true;
    auto it = vc->fmt_linear_cache.find(fmt);
    if (it != vc->fmt_linear_cache.end()) return it->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vc->vk->phys_device, fmt, &fp);
    bool ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u;
    vc->fmt_linear_cache.emplace(fmt, ok);
    return ok;
}

static VkCompareOp map_gcn_compare_op(uint32_t zfunc);

static bool vk_format_supports_depth_compare(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
        return true;
    default:
        return false;
    }
}

static VkSampler get_or_create_sampler(VideoCore *vc, const uint32_t ssharp[4],
                                       bool has_ssharp, bool force_nearest = false,
                                       bool cmp_enable = false, uint8_t cmp_op = 3u) {
    if (!has_ssharp && !force_nearest && !cmp_enable) return vc->default_sampler;
    uint32_t clamp_x = has_ssharp ? (ssharp[0] & 7u) : 2u;
    uint32_t clamp_y = has_ssharp ? ((ssharp[0] >> 3) & 7u) : 2u;
    uint32_t clamp_z = has_ssharp ? ((ssharp[0] >> 6) & 7u) : 2u;
    uint32_t max_aniso_ratio = has_ssharp ? ((ssharp[0] >> 9) & 7u) : 0u;
    uint32_t min_lod_raw = has_ssharp ? (ssharp[1] & 0xFFFu) : 0u;
    uint32_t max_lod_raw = has_ssharp ? ((ssharp[1] >> 12) & 0xFFFu) : 0xFFFu;
    if (has_ssharp && (ssharp[0] | ssharp[1] | ssharp[2] | ssharp[3]) == 0u) {
        max_lod_raw = 0xFFFu;
    }
    int32_t lod_bias_raw = has_ssharp ? sext_n(ssharp[2] & 0x3FFFu, 14) : 0;
    uint32_t mag_f = (!force_nearest && has_ssharp) ? ((ssharp[2] >> 20) & 3u) : 0u;
    uint32_t min_f = (!force_nearest && has_ssharp) ? ((ssharp[2] >> 22) & 3u) : 0u;
    uint32_t mip_f = (!force_nearest && has_ssharp) ? ((ssharp[2] >> 26) & 3u) : 0u;
    uint32_t border_type = has_ssharp ? ((ssharp[3] >> 30) & 3u) : 0u;
    bool use_aniso = (!force_nearest && vc->vk->caps.has_sampler_anisotropy && max_aniso_ratio > 0u);
    uint32_t eff_cmp_op = cmp_enable ? (cmp_op & 7u) : 0u;

    uint64_t key = 14695981039346656037ULL;
    auto mix_u = [&](uint64_t v) { key ^= v; key *= 0x100000001B3ULL; };
    mix_u(clamp_x | (clamp_y << 3) | (clamp_z << 6) | (mag_f << 9) | (min_f << 11) |
          (mip_f << 13) | (border_type << 16) | (max_aniso_ratio << 18) |
          (force_nearest ? (1u << 21) : 0u) | (cmp_enable ? (1u << 22) : 0u) |
          (eff_cmp_op << 23) | (use_aniso ? (1u << 26) : 0u));
    mix_u(min_lod_raw | (max_lod_raw << 16));
    mix_u(static_cast<uint32_t>(lod_bias_raw));

    auto it = vc->samplers.find(key);
    if (it != vc->samplers.end()) return it->second;

    auto map_wrap = [](uint32_t c) -> VkSamplerAddressMode {
        switch (c) {
        case 0u: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1u: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2u:
        case 3u:
        case 4u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 5u:
        case 6u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    auto map_border = [](uint32_t b) -> VkBorderColor {
        switch (b & 3u) {
        case 1u: return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        case 2u: return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        default: return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        }
    };
    float min_lod = static_cast<float>(min_lod_raw) / 256.0f;
    float max_lod = (max_lod_raw >= 0xF00u) ? VK_LOD_CLAMP_NONE : (static_cast<float>(max_lod_raw) / 256.0f);
    if (max_lod < min_lod) max_lod = min_lod;
    float lod_bias = std::clamp(static_cast<float>(lod_bias_raw) / 256.0f, -15.0f, 15.0f);

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = (!force_nearest && (mag_f == 1u || cmp_enable)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.minFilter = (!force_nearest && (min_f == 1u || cmp_enable)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = (!force_nearest && mip_f == 2u) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = map_wrap(clamp_x);
    sci.addressModeV = map_wrap(clamp_y);
    sci.addressModeW = map_wrap(clamp_z);
    sci.mipLodBias = lod_bias;
    sci.minLod = min_lod;
    sci.maxLod = max_lod;
    sci.borderColor = map_border(border_type);
    if (use_aniso) {
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = std::min(static_cast<float>(1u << std::min(max_aniso_ratio, 4u)),
                                     std::max(1.0f, vc->vk->caps.max_sampler_anisotropy));
    }
    if (cmp_enable) {
        sci.compareEnable = VK_TRUE;
        sci.compareOp = map_gcn_compare_op(eff_cmp_op);
    }
    VkSampler samp = VK_NULL_HANDLE;
    if (vkCreateSampler(vc->vk->device, &sci, nullptr, &samp) != VK_SUCCESS) {
        return vc->default_sampler;
    }
    vc->samplers.emplace(key, samp);
    return samp;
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
        size_t i = off;
        for (; i + 8u <= end; i += 8u) {
            uint64_t w = 0u;
            std::memcpy(&w, src + i, 8u);
            h ^= w;
            h *= 0x100000001B3ULL;
        }
        for (; i < end; ++i) {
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

/* AMD Sea Islands / PS4 Liverpool 2D Thin macro-tile addressing (P8_32x32_8x16).
 * Matches standard 8-pipe, pipe_interleave=256B, bank/pipe XOR micro->macro layout. */
static size_t compute_2d_thin_macro_offset(uint32_t x, uint32_t y,
                                           uint32_t pitch_elems, uint32_t elem_bytes,
                                           uint32_t num_banks, uint32_t bank_width,
                                           uint32_t bank_height, uint32_t macro_aspect,
                                           uint32_t bank_swizzle, uint32_t tile_split_bytes) {
    const uint32_t num_pipes = 8u;
    const uint32_t pipe_interleave = 256u;
    const uint32_t micro_bytes = 64u * elem_bytes;
    const uint32_t eff_split = (tile_split_bytes >= pipe_interleave && tile_split_bytes < micro_bytes)
        ? tile_split_bytes : micro_bytes;
    const uint32_t micro_tile_bytes = std::min(micro_bytes, eff_split);

    uint32_t tile_idx = morton_2d_8x8(x & 7u, y & 7u);
    uint32_t elem_off_in_tile = tile_idx * elem_bytes;
    uint32_t tile_split_slice = elem_off_in_tile / micro_tile_bytes;
    uint32_t elem_off_in_split = elem_off_in_tile % micro_tile_bytes;

    /* P8_32x32_8x16 pipe index from micro-tile coords (x>>3, y>>3). */
    uint32_t mtx = x >> 3;
    uint32_t mty = y >> 3;
    uint32_t p0 = ((mtx ^ mty) & 1u);
    uint32_t p1 = (((mtx >> 1) ^ (mty >> 1)) & 1u);
    uint32_t p2 = (((mtx >> 2) ^ (mty >> 1) ^ (mty & 1u)) & 1u);
    uint32_t pipe = p0 | (p1 << 1) | (p2 << 2);

    uint32_t bank_mask = num_banks - 1u;
    uint32_t bw = bank_width ? bank_width : 1u;
    uint32_t bh = bank_height ? bank_height : 1u;
    uint32_t ma = macro_aspect ? macro_aspect : 1u;
    uint32_t num_bank_bits = 0u;
    for (uint32_t t = num_banks; t > 1u; t >>= 1u) num_bank_bits++;

    uint32_t bx = x / (8u * bw);
    uint32_t by = y / (8u * bh);
    uint32_t bank = ((bx ^ (by >> 1)) ^ bank_swizzle) & bank_mask;

    uint32_t macro_w_tiles = num_pipes * bw * ma;
    uint32_t macro_h_tiles = (num_banks / std::max(1u, ma)) * bh;
    uint32_t macro_w_elems = std::max(8u, macro_w_tiles * 8u);
    uint32_t macro_h_elems = std::max(8u, macro_h_tiles * 8u);

    uint32_t macro_x = x / macro_w_elems;
    uint32_t macro_y = y / macro_h_elems;
    uint32_t macro_pitch = (pitch_elems + macro_w_elems - 1u) / macro_w_elems;
    size_t macro_tiles_per_block = static_cast<size_t>(macro_w_tiles) * macro_h_tiles;
    size_t macro_block_bytes = macro_tiles_per_block * micro_bytes;
    size_t macro_idx = static_cast<size_t>(macro_y) * macro_pitch + macro_x;

    uint32_t pipe_bits = 3u;
    size_t local_off = (elem_off_in_split & (pipe_interleave - 1u)) |
                       (static_cast<size_t>(pipe) << 8) |
                       ((static_cast<size_t>(elem_off_in_split) / pipe_interleave) << (8u + pipe_bits)) |
                       (static_cast<size_t>(bank) << (8u + pipe_bits + ((micro_tile_bytes > pipe_interleave) ? 1u : 0u)));
    size_t slice_stride = static_cast<size_t>(num_pipes) * num_banks * micro_tile_bytes;
    (void)num_bank_bits;
    size_t total_off = macro_idx * macro_block_bytes +
                       static_cast<size_t>(tile_split_slice) * slice_stride +
                       local_off;
    return total_off;
}

static size_t detile_2d_thin_macro_size(uint32_t width_elems, uint32_t height_elems,
                                        uint32_t pitch_elems, uint32_t elem_bytes,
                                        uint32_t num_banks, uint32_t bank_width,
                                        uint32_t bank_height, uint32_t macro_aspect) {
    uint32_t bw = bank_width ? bank_width : 1u;
    uint32_t bh = bank_height ? bank_height : 1u;
    uint32_t ma = macro_aspect ? macro_aspect : 1u;
    uint32_t macro_w_tiles = 8u * bw * ma;
    uint32_t macro_h_tiles = (num_banks / std::max(1u, ma)) * bh;
    uint32_t macro_w_elems = std::max(8u, macro_w_tiles * 8u);
    uint32_t macro_h_elems = std::max(8u, macro_h_tiles * 8u);
    uint32_t aligned_pitch = std::max(pitch_elems, width_elems);
    uint32_t mx = (aligned_pitch + macro_w_elems - 1u) / macro_w_elems;
    uint32_t my = (height_elems + macro_h_elems - 1u) / macro_h_elems;
    return static_cast<size_t>(mx) * my * macro_w_tiles * macro_h_tiles * 64u * elem_bytes;
}

static void detile_2d_thin_macro(const uint8_t *src, size_t src_cap, uint8_t *dst,
                                 uint32_t width_elems, uint32_t height_elems,
                                 uint32_t pitch_elems, uint32_t elem_bytes,
                                 uint32_t num_banks, uint32_t bank_width,
                                 uint32_t bank_height, uint32_t macro_aspect,
                                 uint32_t bank_swizzle, uint32_t tile_split_bytes) {
    for (uint32_t y = 0; y < height_elems; ++y) {
        for (uint32_t x = 0; x < width_elems; ++x) {
            size_t soff = compute_2d_thin_macro_offset(x, y, pitch_elems, elem_bytes,
                                                       num_banks, bank_width, bank_height,
                                                       macro_aspect, bank_swizzle, tile_split_bytes);
            size_t doff = (static_cast<size_t>(y) * width_elems + x) * elem_bytes;
            if (soff + elem_bytes <= src_cap) {
                std::memcpy(dst + doff, src + soff, elem_bytes);
            } else {
                std::memset(dst + doff, 0, elem_bytes);
            }
        }
    }
}

static bool is_2d_macro_tile_mode(uint32_t tiling) {
    /* Exclude 0x08 (linear) and 0x0D (1D thin micro-tile). */
    return tiling != 0x08u && tiling != 0x0Du &&
           (tiling <= 0x07u || tiling == 0x0Au || tiling == 0x0Bu || tiling == 0x0Eu ||
            (tiling >= 0x10u && tiling <= 0x18u));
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

    uint64_t base_addr = decode_tsharp_addr(vc, tsharp);
    uint32_t width = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t height = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t mips = ((tsharp[3] >> 12) & 0xFu) + 1u;
    uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
    uint32_t tiling = (tsharp[3] >> 20) & 0x1Fu;

    uint64_t est = 0;
    if (base_addr == 0 || !mlb_vma_check_image_limits(width, height, mips, bytes_per_pixel, &est)) {
        if (vc) const_cast<VideoCore *>(vc)->stats.rejected_tsharps++;
        DiagTsharpRejectReason r = (width == 0 || height == 0 || width > MLB17_MAX_TEXTURE_DIM || height > MLB17_MAX_TEXTURE_DIM)
            ? DIAG_TSHARP_REJ_DIMS : DIAG_TSHARP_REJ_SIZE;
        diag_tex_record_tsharp(false, r, dfmt, tiling, 0u);
        return false;
    }

    if (vc && vc->is_mapped_fn &&
        !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), est)) {
        const_cast<VideoCore *>(vc)->stats.rejected_tsharps++;
        diag_tex_record_tsharp(false, DIAG_TSHARP_REJ_UNMAPPED, dfmt, tiling, 0u);
        return false;
    }

    diag_tex_record_tsharp(true, DIAG_TSHARP_REJ_DIMS, dfmt, tiling, 0u);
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

static uint32_t vc_max_array_layers(const VideoCore *vc) {
    uint32_t lim = (vc && vc->vk && vc->vk->caps.max_image_array_layers)
        ? vc->vk->caps.max_image_array_layers : 2048u;
    return std::clamp(lim, 256u, 2048u);
}

static uint32_t vk_format_texel_bpp(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
        return 1u;
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
        return 2u;
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8u;
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16u;
    default:
        return 4u;
    }
}

static bool rt_is_slice_cleared(const CachedRenderTarget *rt, uint32_t slice) {
    if (!rt) return false;
    if (slice < rt->cleared_slices.size()) return rt->cleared_slices[slice] != 0u;
    return (slice == 0u) && rt->cleared_once;
}

static void rt_mark_slice_cleared(CachedRenderTarget *rt, uint32_t slice) {
    if (!rt) return;
    if (rt->cleared_slices.size() < rt->array_layers) {
        rt->cleared_slices.resize(rt->array_layers, 0u);
        if (rt->cleared_once && !rt->cleared_slices.empty()) rt->cleared_slices[0] = 1u;
    }
    if (slice < rt->cleared_slices.size()) rt->cleared_slices[slice] = 1u;
    if (slice == 0u) rt->cleared_once = true;
}

static void rt_mark_all_cleared(CachedRenderTarget *rt) {
    if (!rt) return;
    rt->cleared_slices.assign(std::max(rt->array_layers, 1u), 1u);
    rt->cleared_once = true;
}

static void rt_reset_all_clears(CachedRenderTarget *rt) {
    if (!rt) return;
    rt->cleared_slices.assign(std::max(rt->array_layers, 1u), 0u);
    rt->cleared_once = false;
}

static bool dt_is_slice_cleared(const CachedDepthTarget *dt, uint32_t slice) {
    if (!dt) return false;
    if (slice < dt->cleared_slices.size()) return dt->cleared_slices[slice] != 0u;
    return (slice == 0u) && dt->cleared_once;
}

static void dt_mark_slice_cleared(CachedDepthTarget *dt, uint32_t slice) {
    if (!dt) return;
    if (dt->cleared_slices.size() < dt->array_layers) {
        dt->cleared_slices.resize(dt->array_layers, 0u);
        if (dt->cleared_once && !dt->cleared_slices.empty()) dt->cleared_slices[0] = 1u;
    }
    if (slice < dt->cleared_slices.size()) dt->cleared_slices[slice] = 1u;
    if (slice == 0u) dt->cleared_once = true;
}

static void dt_reset_all_clears(CachedDepthTarget *dt) {
    if (!dt) return;
    dt->cleared_slices.assign(std::max(dt->array_layers, 1u), 0u);
    dt->cleared_once = false;
}

static VkImageView get_rt_slice_view(VideoCore *vc, CachedRenderTarget *rt, uint32_t slice) {
    if (!rt) return VK_NULL_HANDLE;
    if (slice == 0u || rt->is_3d || slice >= rt->array_layers) return rt->view;
    if (rt->slice_views.size() < rt->array_layers) {
        rt->slice_views.resize(rt->array_layers, VK_NULL_HANDLE);
    }
    if (rt->slice_views[slice] == VK_NULL_HANDLE) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = rt->image.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = rt->image.format;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, slice, 1u };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &rt->slice_views[slice]) != VK_SUCCESS) {
            return rt->view;
        }
    }
    return rt->slice_views[slice];
}

static VkImageView get_dt_slice_view(VideoCore *vc, CachedDepthTarget *dt, uint32_t slice) {
    if (!dt) return VK_NULL_HANDLE;
    if (slice == 0u || slice >= dt->array_layers) return dt->view;
    if (dt->slice_views.size() < dt->array_layers) {
        dt->slice_views.resize(dt->array_layers, VK_NULL_HANDLE);
    }
    if (dt->slice_views[slice] == VK_NULL_HANDLE) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = dt->image.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = dt->image.format;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, slice, 1u };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &dt->slice_views[slice]) != VK_SUCCESS) {
            return dt->view;
        }
    }
    return dt->slice_views[slice];
}

static uint32_t snap_array_layers(uint32_t layers, uint32_t max_l) {
    if (layers <= 1u) return 1u;
    if (layers <= 6u && max_l >= 6u) return 6u;
    uint32_t p = 8u;
    while (p < layers && p < max_l) p <<= 1u;
    return std::clamp(p, 1u, max_l);
}

static CachedRenderTarget *get_or_create_rt(VideoCore *vc,
                                            uint64_t base_addr,
                                            uint32_t w,
                                            uint32_t h,
                                            VkFormat fmt,
                                            uint32_t bpp,
                                            bool need_storage = false,
                                            uint32_t layers = 1u,
                                            bool is_3d = false) {
    uint32_t req_depth = is_3d ? std::clamp(layers, 1u, 512u) : 1u;
    uint32_t req_layers = 1u;
    if (!is_3d) {
        req_layers = snap_array_layers(layers, vc_max_array_layers(vc));
    }
    auto it = vc->render_targets.find(base_addr);
    if (it != vc->render_targets.end() &&
        it->second.image.width >= w &&
        it->second.image.height >= h &&
        it->second.image.format == fmt &&
        it->second.is_3d == is_3d &&
        it->second.depth >= req_depth &&
        it->second.array_layers >= req_layers &&
        (!need_storage || it->second.supports_storage)) {
        return &it->second;
    }

    bool is_layer_growth = (it != vc->render_targets.end() &&
                            !is_3d && !it->second.is_3d &&
                            it->second.image.width >= w &&
                            it->second.image.height >= h &&
                            it->second.image.format == fmt &&
                            it->second.array_layers < req_layers &&
                            (!need_storage || it->second.supports_storage) &&
                            it->second.layout != VK_IMAGE_LAYOUT_UNDEFINED);
    uint32_t new_w = is_layer_growth ? it->second.image.width : w;
    uint32_t new_h = is_layer_growth ? it->second.image.height : h;

    if (it != vc->render_targets.end() && !is_layer_growth) {
        flush_frame_locked(vc);
        destroy_rt_views(vc->vk->device, it->second);
        mlb_vma_destroy_image(vc->vma, &it->second.image);
        vc->render_targets.erase(it);
        it = vc->render_targets.end();
    }

    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vc->vk->phys_device, fmt, &fp);
    bool can_store = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u;

    CachedRenderTarget rt{};
    rt.base_addr = base_addr;
    rt.supports_storage = can_store;
    rt.is_3d = is_3d;
    rt.depth = req_depth;
    rt.array_layers = req_layers;
    rt.cleared_slices.assign(req_layers, 0u);
    VkImageUsageFlags usage = (is_3d ? 0u : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (can_store) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    bool created = is_3d
        ? mlb_vma_create_image_3d(vc->vma, new_w, new_h, req_depth, 1u, bpp, fmt, usage, &rt.image)
        : mlb_vma_create_image_2d_array(vc->vma, new_w, new_h, 1u, req_layers, bpp, fmt, usage, 0u, &rt.image);
    if (!created) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = rt.image.image;
    ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &rt.view) != VK_SUCCESS) {
        mlb_vma_destroy_image(vc->vma, &rt.image);
        return nullptr;
    }
    ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, req_layers };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &rt.view_array) != VK_SUCCESS) {
        vkDestroyImageView(vc->vk->device, rt.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &rt.image);
        return nullptr;
    }

    if (is_layer_growth && it != vc->render_targets.end()) {
        CachedRenderTarget &old_rt = it->second;
        uint32_t old_layers = old_rt.array_layers;
        VkImageLayout old_layout = old_rt.layout;
        end_active_render_pass_locked(vc);
        if (ensure_frame_cmd_locked(vc)) {
            VkCommandBuffer cmd = vc->frame_cmd;
            VkImageMemoryBarrier pre[2]{};
            pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pre[0].oldLayout = old_layout;
            pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].image = old_rt.image.image;
            pre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, old_layers };

            pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[1].srcAccessMask = 0u;
            pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].image = rt.image.image;
            pre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, req_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, pre);

            VkImageCopy ic{};
            ic.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, old_layers };
            ic.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, old_layers };
            ic.extent = { old_rt.image.width, old_rt.image.height, 1u };
            vkCmdCopyImage(cmd, old_rt.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           rt.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);

            VkImageMemoryBarrier post{};
            post.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            post.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            post.newLayout = old_layout;
            post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.image = rt.image.image;
            post.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, req_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &post);
            rt.layout = old_layout;
        }
        flush_frame_locked(vc);
        for (uint32_t l = 0; l < old_layers; ++l) {
            if (rt_is_slice_cleared(&old_rt, l)) rt.cleared_slices[l] = 1u;
        }
        rt.cleared_once = old_rt.cleared_once;
        rt.cmask_addr = old_rt.cmask_addr;
        rt.write_gen = old_rt.write_gen;
        destroy_rt_views(vc->vk->device, old_rt);
        mlb_vma_destroy_image(vc->vma, &old_rt.image);
        old_rt = std::move(rt);
        vc->stats.render_targets_created++;
        return &old_rt;
    }

    vc->stats.render_targets_created++;
    auto [ins, _] = vc->render_targets.emplace(base_addr, std::move(rt));
    return &ins->second;
}

static VkImageView get_dt_att_slice_view(VideoCore *vc, CachedDepthTarget *dt, uint32_t slice) {
    if (!dt) return VK_NULL_HANDLE;
    if (!dt->has_stencil) return get_dt_slice_view(vc, dt, slice);
    if (slice == 0u || slice >= dt->array_layers) return dt->att_view ? dt->att_view : dt->view;
    if (dt->att_slice_views.size() < dt->array_layers) {
        dt->att_slice_views.resize(dt->array_layers, VK_NULL_HANDLE);
    }
    if (dt->att_slice_views[slice] == VK_NULL_HANDLE) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = dt->image.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = dt->image.format;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0u, 1u, slice, 1u };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &dt->att_slice_views[slice]) != VK_SUCCESS) {
            return dt->att_view ? dt->att_view : dt->view;
        }
    }
    return dt->att_slice_views[slice];
}

static VkFormat map_db_z_format(VideoCore *vc, uint32_t db_z_info, uint32_t db_stencil_info,
                                uint64_t stencil_write_base, uint32_t *out_bpp,
                                bool *out_has_stencil) {
    uint32_t zfmt = db_z_info & 0x3u;
    bool want_stencil = ((db_stencil_info & 0xFu) != 0u) || (stencil_write_base >= 0x10000ULL);
    if (out_has_stencil) *out_has_stencil = false;
    if (want_stencil && vc && vc->vk) {
        auto supports_ds = [&](VkFormat fmt) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(vc->vk->phys_device, fmt, &fp);
            return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u;
        };
        if (zfmt == 1u && supports_ds(VK_FORMAT_D16_UNORM_S8_UINT)) {
            if (out_bpp) *out_bpp = 4u;
            if (out_has_stencil) *out_has_stencil = true;
            return VK_FORMAT_D16_UNORM_S8_UINT;
        }
        if (supports_ds(VK_FORMAT_D32_SFLOAT_S8_UINT)) {
            if (out_bpp) *out_bpp = 8u;
            if (out_has_stencil) *out_has_stencil = true;
            return VK_FORMAT_D32_SFLOAT_S8_UINT;
        }
        if (supports_ds(VK_FORMAT_D24_UNORM_S8_UINT)) {
            if (out_bpp) *out_bpp = 4u;
            if (out_has_stencil) *out_has_stencil = true;
            return VK_FORMAT_D24_UNORM_S8_UINT;
        }
    }
    if (zfmt == 1u) { if (out_bpp) *out_bpp = 2u; return VK_FORMAT_D16_UNORM; }
    if (zfmt == 3u) { if (out_bpp) *out_bpp = 4u; return VK_FORMAT_D32_SFLOAT; }
    if (out_bpp) *out_bpp = 4u;
    return VK_FORMAT_UNDEFINED;
}

static VkStencilOp map_gcn_stencil_op(uint32_t op) {
    switch (op & 0xFu) {
    case 0u: return VK_STENCIL_OP_KEEP;
    case 1u: return VK_STENCIL_OP_ZERO;
    case 2u: return VK_STENCIL_OP_REPLACE; /* ONES fallback */
    case 3u: return VK_STENCIL_OP_REPLACE; /* REPLACE_TESTVAL */
    case 4u: return VK_STENCIL_OP_REPLACE; /* REPLACE_OPVAL */
    case 5u: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 6u: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 7u: return VK_STENCIL_OP_INVERT;
    case 8u: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 9u: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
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
                                           uint32_t bpp,
                                           uint32_t layers = 1u,
                                           bool has_stencil = false) {
    uint32_t req_layers = snap_array_layers(layers, vc_max_array_layers(vc));
    auto it = vc->depth_targets.find(base_addr);
    if (it != vc->depth_targets.end() &&
        it->second.image.width >= w &&
        it->second.image.height >= h &&
        (it->second.image.format == fmt || (it->second.has_stencil && !has_stencil)) &&
        it->second.array_layers >= req_layers) {
        return &it->second;
    }
    bool is_layer_growth = (it != vc->depth_targets.end() &&
                            it->second.image.width >= w &&
                            it->second.image.height >= h &&
                            it->second.image.format == fmt &&
                            it->second.has_stencil == has_stencil &&
                            it->second.array_layers < req_layers &&
                            it->second.layout != VK_IMAGE_LAYOUT_UNDEFINED);
    uint32_t new_w = is_layer_growth ? it->second.image.width : w;
    uint32_t new_h = is_layer_growth ? it->second.image.height : h;

    if (it != vc->depth_targets.end() && !is_layer_growth) {
        flush_frame_locked(vc);
        destroy_dt_views(vc->vk->device, it->second);
        mlb_vma_destroy_image(vc->vma, &it->second.image);
        vc->depth_targets.erase(it);
        it = vc->depth_targets.end();
    }

    CachedDepthTarget dt{};
    dt.base_addr = base_addr;
    dt.array_layers = req_layers;
    dt.has_stencil = has_stencil;
    dt.cleared_slices.assign(req_layers, 0u);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!mlb_vma_create_image_2d_array(vc->vma, new_w, new_h, 1u, req_layers, bpp, fmt, usage, 0u, &dt.image)) {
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
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, req_layers };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &dt.view_array) != VK_SUCCESS) {
        vkDestroyImageView(vc->vk->device, dt.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &dt.image);
        return nullptr;
    }
    if (has_stencil) {
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &dt.att_view) != VK_SUCCESS) {
            destroy_dt_views(vc->vk->device, dt);
            mlb_vma_destroy_image(vc->vma, &dt.image);
            return nullptr;
        }
    } else {
        dt.att_view = dt.view;
    }

    if (is_layer_growth && it != vc->depth_targets.end()) {
        CachedDepthTarget &old_dt = it->second;
        uint32_t old_layers = old_dt.array_layers;
        VkImageLayout old_layout = old_dt.layout;
        VkImageAspectFlags asp = dt_aspect(&old_dt);
        end_active_render_pass_locked(vc);
        if (ensure_frame_cmd_locked(vc)) {
            VkCommandBuffer cmd = vc->frame_cmd;
            VkImageMemoryBarrier pre[2]{};
            pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pre[0].oldLayout = old_layout;
            pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].image = old_dt.image.image;
            pre[0].subresourceRange = { asp, 0, 1, 0, old_layers };

            pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[1].srcAccessMask = 0u;
            pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].image = dt.image.image;
            pre[1].subresourceRange = { asp, 0, 1, 0, req_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, pre);

            VkImageCopy ic{};
            ic.srcSubresource = { asp, 0, 0, old_layers };
            ic.dstSubresource = { asp, 0, 0, old_layers };
            ic.extent = { old_dt.image.width, old_dt.image.height, 1u };
            vkCmdCopyImage(cmd, old_dt.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dt.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);

            VkImageMemoryBarrier post{};
            post.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            post.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT;
            post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            post.newLayout = old_layout;
            post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post.image = dt.image.image;
            post.subresourceRange = { asp, 0, 1, 0, req_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &post);
            dt.layout = old_layout;
        }
        flush_frame_locked(vc);
        for (uint32_t l = 0; l < old_layers; ++l) {
            if (dt_is_slice_cleared(&old_dt, l)) dt.cleared_slices[l] = 1u;
        }
        dt.cleared_once = old_dt.cleared_once;
        dt.htile_addr = old_dt.htile_addr;
        destroy_dt_views(vc->vk->device, old_dt);
        mlb_vma_destroy_image(vc->vma, &old_dt.image);
        old_dt = std::move(dt);
        return &old_dt;
    }

    auto [ins, _] = vc->depth_targets.emplace(base_addr, std::move(dt));
    return &ins->second;
}

static CachedShader *get_or_compile_gfx_shader(VideoCore *vc,
                                               const GcnGraphicsRecompileInput &inp,
                                               uint64_t *out_hash,
                                               const GcnShaderStaticMeta *meta = nullptr) {
    uint64_t hash = meta ? gcn_hash_graphics_shader_fast(&inp, meta) : gcn_hash_graphics_shader(&inp);
    *out_hash = hash;
    auto it = vc->gfx_shaders.find(hash);
    if (it != vc->gfx_shaders.end()) {
        vc->stats.shader_cache_hits++;
        diag_shader_record_compile(inp.stage == GCN_STAGE_VS ? DIAG_SH_VS : DIAG_SH_PS,
                                   hash, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   true, it->second.is_fallback, true, 0u, 0u, 0u, nullptr);
        diag_shader_record_draw_use(hash);
        return &it->second;
    }
    vc->stats.shader_cache_misses++;

    uint64_t ts0 = diag_is_enabled() ? plat_time_ns() : 0u;
    GcnGraphicsRecompileOutput rec{};
    bool ok = gcn_recompile_graphics_sirit(&inp, &rec);
    bool fallback = false;
    char first_err[128]{};
    if (!ok) {
        std::strncpy(first_err, rec.error, sizeof(first_err) - 1);
        LOG_DEBUG_MSG(LOG_CAT_GCN, "Graphics shader compile failed (stage=%d): %s; using fallback",
                      (int)inp.stage, rec.error);
        GcnGraphicsRecompileInput fb{};
        fb.stage = inp.stage;
        fb.embedded_id = 0;
        fb.max_params_hint = inp.max_params_hint;
        ok = gcn_recompile_graphics_sirit(&fb, &rec);
        fallback = true;
    }
    if (!ok) {
        uint64_t cns = ts0 ? (plat_time_ns() - ts0) : 0u;
        diag_shader_record_compile(inp.stage == GCN_STAGE_VS ? DIAG_SH_VS : DIAG_SH_PS,
                                   hash, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   false, false, false, 0u, 0u, cns, first_err);
        if (cns) diag_frame_add_stage_ns(DIAG_STAGE_SHADER_COMPILE, cns);
        return nullptr;
    }

    uint32_t rec_insns = rec.instruction_count;
    uint32_t rec_unsup = rec.unsupported_ops;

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
    std::memcpy(cs.buf_is_writable, rec.buf_is_writable, sizeof(cs.buf_is_writable));
    std::memcpy(cs.buf_is_indirect, rec.buf_is_indirect, sizeof(cs.buf_is_indirect));
    std::memcpy(cs.buf_indirect_dw_off, rec.buf_indirect_dw_off, sizeof(cs.buf_indirect_dw_off));
    std::memcpy(cs.buf_origin, rec.buf_origin, sizeof(cs.buf_origin));
    cs.used_textures_mask = rec.used_textures_mask;
    cs.used_cmp_textures_mask = rec.used_cmp_textures_mask;
    cs.used_dref_textures_mask = rec.used_dref_textures_mask;
    std::memcpy(cs.tex_sgpr_base, rec.tex_sgpr_base, sizeof(cs.tex_sgpr_base));
    std::memcpy(cs.samp_sgpr_base, rec.samp_sgpr_base, sizeof(cs.samp_sgpr_base));
    std::memcpy(cs.tex_is_indirect, rec.tex_is_indirect, sizeof(cs.tex_is_indirect));
    std::memcpy(cs.tex_indirect_dw_off, rec.tex_indirect_dw_off, sizeof(cs.tex_indirect_dw_off));
    std::memcpy(cs.samp_is_indirect, rec.samp_is_indirect, sizeof(cs.samp_is_indirect));
    std::memcpy(cs.samp_indirect_dw_off, rec.samp_indirect_dw_off, sizeof(cs.samp_indirect_dw_off));
    std::memcpy(cs.tex_is_array, rec.tex_is_array, sizeof(cs.tex_is_array));
    std::memcpy(cs.tex_is_3d, rec.tex_is_3d, sizeof(cs.tex_is_3d));
    std::memcpy(cs.tex_origin, rec.tex_origin, sizeof(cs.tex_origin));
    std::memcpy(cs.samp_origin, rec.samp_origin, sizeof(cs.samp_origin));
    cs.used_storage_imgs_mask = rec.used_storage_imgs_mask;
    std::memcpy(cs.simg_sgpr_base, rec.simg_sgpr_base, sizeof(cs.simg_sgpr_base));
    std::memcpy(cs.simg_is_array, rec.simg_is_array, sizeof(cs.simg_is_array));
    std::memcpy(cs.simg_is_3d, rec.simg_is_3d, sizeof(cs.simg_is_3d));
    std::memcpy(cs.simg_origin, rec.simg_origin, sizeof(cs.simg_origin));
    cs.num_params_out = rec.num_params_out;
    cs.num_params_in = rec.num_params_in;
    cs.exported_mrt_mask = rec.exported_mrt_mask;
    cs.is_fallback = fallback;
    gcn_graphics_output_destroy(&rec);

    if (fallback) vc->stats.shader_compile_fallbacks++;
    else vc->stats.shader_compile_ok++;
    if (ts0 != 0u) {
        uint64_t cns = plat_time_ns() - ts0;
        diag_frame_add_stage_ns(DIAG_STAGE_SHADER_COMPILE, cns);
        diag_shader_record_compile(inp.stage == GCN_STAGE_VS ? DIAG_SH_VS : DIAG_SH_PS,
                                   hash, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   !fallback, fallback, false, rec_insns, rec_unsup, cns,
                                   fallback ? first_err : nullptr);
    }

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
        diag_pipeline_record(false, true, 0u);
        return it->second;
    }
    vc->stats.pipeline_cache_misses++;
    uint64_t tp0 = diag_is_enabled() ? plat_time_ns() : 0u;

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
    else if (key.prim_type == 0x03u) ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    else if (key.prim_type == 0x05u) ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    else if (key.prim_type == 0x06u) ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    else ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    ia.primitiveRestartEnable = (key.prim_restart != 0u &&
                                 (ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
                                  ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                                  ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN))
        ? VK_TRUE : VK_FALSE;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    uint32_t cm = key.cull_state & 0x3u;
    rs.cullMode = (cm == 1u) ? VK_CULL_MODE_FRONT_BIT
                : (cm == 2u) ? VK_CULL_MODE_BACK_BIT
                : (cm == 3u) ? VK_CULL_MODE_FRONT_AND_BACK
                             : VK_CULL_MODE_NONE;
    /* AMD PA_SU_SC_MODE_CNTL.FACE (bit 2): 0 = CCW, 1 = CW (matches Mesa radv/radeonsi
     * and PS4 GNM kPrimitiveSetupFrontFaceCcw = 0, kPrimitiveSetupFrontFaceCw = 1). */
    rs.frontFace = (key.cull_state & 0x4u) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthClampEnable = ((key.rast_flags & 1u) != 0u && vc->vk->caps.has_depth_clamp) ? VK_TRUE : VK_FALSE;
    rs.depthBiasEnable = ((key.rast_flags & 2u) != 0u) ? VK_TRUE : VK_FALSE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ms.alphaToCoverageEnable = ((key.rast_flags & 4u) != 0u) ? VK_TRUE : VK_FALSE;

    bool has_color = (key.color_att_count > 0u);
    (void)has_color;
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
        /* AMD GCN BlendFunc: 0=ADD, 1=SUBTRACT, 2=MIN, 3=MAX, 4=REVERSE_SUBTRACT */
        switch (op & 0x7u) {
        case 0u: return VK_BLEND_OP_ADD;
        case 1u: return VK_BLEND_OP_SUBTRACT;
        case 2u: return VK_BLEND_OP_MIN;
        case 3u: return VK_BLEND_OP_MAX;
        case 4u: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
        }
    };
    VkPipelineColorBlendAttachmentState cbas[8]{};
    VkFormat color_fmts[8]{};
    uint32_t color_cnt = key.color_att_count;
    if (color_cnt > 8u) color_cnt = 8u;
    for (uint32_t s = 0; s < color_cnt; ++s) {
        color_fmts[s] = static_cast<VkFormat>(key.rt_formats[s]);
        uint32_t nib = (key.cb_target_mask >> (s * 4u)) & 0xFu;
        VkColorComponentFlags wmask = 0u;
        if (nib & 1u) wmask |= VK_COLOR_COMPONENT_R_BIT;
        if (nib & 2u) wmask |= VK_COLOR_COMPONENT_G_BIT;
        if (nib & 4u) wmask |= VK_COLOR_COMPONENT_B_BIT;
        if (nib & 8u) wmask |= VK_COLOR_COMPONENT_A_BIT;
        cbas[s].colorWriteMask = wmask;
        uint32_t b = (s == 0u || vc->vk->caps.has_independent_blend) ? key.cb_blends[s] : key.cb_blends[0];
        if ((b & (1u << 30)) != 0u) {
            cbas[s].blendEnable = VK_TRUE;
            cbas[s].srcColorBlendFactor = map_gcn_blend_factor(b & 0x1Fu);
            cbas[s].colorBlendOp = map_gcn_blend_op((b >> 5) & 0x7u);
            cbas[s].dstColorBlendFactor = map_gcn_blend_factor((b >> 8) & 0x1Fu);
            if ((b & (1u << 29)) != 0u) { /* SEPARATE_ALPHA_BLEND */
                cbas[s].srcAlphaBlendFactor = map_gcn_blend_factor((b >> 16) & 0x1Fu);
                cbas[s].alphaBlendOp = map_gcn_blend_op((b >> 21) & 0x7u);
                cbas[s].dstAlphaBlendFactor = map_gcn_blend_factor((b >> 24) & 0x1Fu);
            } else {
                cbas[s].srcAlphaBlendFactor = cbas[s].srcColorBlendFactor;
                cbas[s].alphaBlendOp = cbas[s].colorBlendOp;
                cbas[s].dstAlphaBlendFactor = cbas[s].dstColorBlendFactor;
            }
        }
    }

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = color_cnt;
    cb.pAttachments = color_cnt ? cbas : nullptr;

    VkPipelineDepthStencilStateCreateInfo dss{};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = (key.depth_state & (1u << 0)) ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = (key.depth_state & (1u << 1)) ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = map_gcn_compare_op((key.depth_state >> 2) & 0x7u);
    if (key.has_stencil && (key.stencil_state & 1u) != 0u) {
        dss.stencilTestEnable = VK_TRUE;
        bool bf = (key.stencil_state & 2u) != 0u;
        dss.front.failOp = map_gcn_stencil_op(key.stencil_ops & 0xFu);
        dss.front.passOp = map_gcn_stencil_op((key.stencil_ops >> 4) & 0xFu);
        dss.front.depthFailOp = map_gcn_stencil_op((key.stencil_ops >> 8) & 0xFu);
        dss.front.compareOp = map_gcn_compare_op((key.stencil_state >> 2) & 0x7u);
        if (bf) {
            dss.back.failOp = map_gcn_stencil_op((key.stencil_ops >> 12) & 0xFu);
            dss.back.passOp = map_gcn_stencil_op((key.stencil_ops >> 16) & 0xFu);
            dss.back.depthFailOp = map_gcn_stencil_op((key.stencil_ops >> 20) & 0xFu);
            dss.back.compareOp = map_gcn_compare_op((key.stencil_state >> 5) & 0x7u);
        } else {
            dss.back = dss.front;
        }
    }

    const VkDynamicState dyn_states[7] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE
    };
    VkPipelineDynamicStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 7;
    ds.pDynamicStates = dyn_states;

    VkPipelineRenderingCreateInfo prci{};
    prci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    prci.colorAttachmentCount = color_cnt;
    prci.pColorAttachmentFormats = color_cnt ? color_fmts : nullptr;
    prci.depthAttachmentFormat = static_cast<VkFormat>(key.depth_format);
    prci.stencilAttachmentFormat = key.has_stencil ? static_cast<VkFormat>(key.depth_format) : VK_FORMAT_UNDEFINED;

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
    if (tp0 != 0u) {
        uint64_t pns = plat_time_ns() - tp0;
        diag_pipeline_record(false, false, pns);
        diag_frame_add_stage_ns(DIAG_STAGE_PIPELINE_CREATE, pns);
        if (pns > 500000000ULL) {
            diag_record_anomaly(DIAG_ANOMALY_STUTTER, "shader",
                                "Slow gfx pipeline compile: %.1f ms vs=0x%llx ps=0x%llx",
                                static_cast<double>(pns) / 1e6,
                                (unsigned long long)key.vs_hash,
                                (unsigned long long)key.ps_hash);
        }
    }
    vc->stats.graphics_pipelines_created++;
    vc->gfx_pipelines.emplace(key, pipe);
    return pipe;
}

static bool upload_vma_buf_padded(MlbVmaAllocator *vma, MlbVmaBuffer *vb,
                                  const uint8_t *src, size_t byte_sz, size_t padded_sz) {
    if (!vma || !vb || !src || padded_sz > vb->size || byte_sz > padded_sz) return false;
    if (vb->mapped) {
        std::memcpy(vb->mapped, src, byte_sz);
        if (padded_sz > byte_sz) {
            std::memset(static_cast<uint8_t *>(vb->mapped) + byte_sz, 0, padded_sz - byte_sz);
        }
        mlb_vma_flush_buffer(vma, vb, 0u, padded_sz);
        PROF_ADD_MEM_TRANSFER(padded_sz);
        return true;
    }
    if (padded_sz == byte_sz) {
        return mlb_vma_upload_buffer(vma, vb, src, byte_sz);
    }
    std::vector<uint8_t> padded(padded_sz, 0u);
    std::memcpy(padded.data(), src, byte_sz);
    return mlb_vma_upload_buffer(vma, vb, padded.data(), padded_sz);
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
    if (!upload_vma_buf_padded(vc->vma, vb,
                               reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr)),
                               byte_sz, alloc_sz)) {
        return nullptr;
    }
    return vb;
}

static bool sync_gpu_dirty_if_cpu_modified(VideoCore *vc,
                                           uint64_t gb_addr,
                                           CachedGuestBuffer &gb,
                                           bool force_recheck = false) {
    if (!gb.gpu_dirty) return false;
    if (!force_recheck && gb.last_validated_flush == vc->stats.frame_flushes) return true;
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(gb_addr), gb.byte_sz)) {
        gb.last_validated_flush = vc->stats.frame_flushes;
        return true;
    }
    const uint8_t *gb_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gb_addr));
    uint64_t cur_h = hash_guest_tex_sample(gb_src, gb.byte_sz);
    if (cur_h != gb.cpu_hash_at_write) {
        if (gb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
            flush_frame_locked(vc);
        }
        size_t up_pad = std::min<size_t>(static_cast<size_t>(gb.buf.size),
                                         std::max<size_t>(16u, (gb.byte_sz + 15u) & ~size_t(15u)));
        if (upload_vma_buf_padded(vc->vma, &gb.buf, gb_src, gb.byte_sz, up_pad)) {
            gb.gpu_dirty = false;
            gb.data_hash = cur_h;
            gb.cpu_hash_at_write = cur_h;
            gb.sub_hashes.clear();
            gb.last_validated_flush = vc->stats.frame_flushes;
            return false;
        }
    }
    gb.last_validated_flush = vc->stats.frame_flushes;
    return true;
}

static bool find_gpu_dirty_buf_for_range(VideoCore *vc,
                                         uint64_t addr,
                                         size_t req_bytes,
                                         CachedGuestBuffer **out_gb,
                                         uint64_t *out_gb_addr,
                                         bool force_recheck = false) {
    auto try_cand = [&](uint64_t gb_addr, CachedGuestBuffer &gb) -> bool {
        if (!gb.gpu_dirty || addr < gb_addr) return false;
        uint64_t rel = addr - gb_addr;
        if (rel + req_bytes > gb.buf.size || rel + req_bytes > gb.byte_sz) return false;
        if (!sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb, force_recheck)) return false;
        if (out_gb) *out_gb = &gb;
        if (out_gb_addr) *out_gb_addr = gb_addr;
        return true;
    };
    auto exact = vc->guest_bufs.find(addr);
    if (exact != vc->guest_bufs.end() && try_cand(addr, exact->second)) {
        return true;
    }
    auto pit = vc->guest_bufs.upper_bound(addr);
    for (int back = 0; back < 8 && pit != vc->guest_bufs.begin(); ++back) {
        --pit;
        if (try_cand(pit->first, pit->second)) {
            return true;
        }
    }
    auto lit = vc->large_slabs.upper_bound(addr);
    for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
        --lit;
        if (addr >= lit->first && addr + req_bytes <= lit->second) {
            auto g = vc->guest_bufs.find(lit->first);
            if (g != vc->guest_bufs.end() && try_cand(lit->first, g->second)) {
                return true;
            }
        }
    }
    return false;
}

static void evict_guest_bufs_locked(VideoCore *vc,
                                    size_t needed_bytes,
                                    uint64_t protect_seq,
                                    uint64_t protect_addr = 0u) {
    if (vc->guest_buf_cache_bytes + needed_bytes <= VideoCore::kMaxGuestBufCacheBytes) {
        return;
    }
    flush_frame_locked(vc);
    size_t target = (VideoCore::kMaxGuestBufCacheBytes * 3u) / 4u;
    auto evict_pass = [&](bool allow_stale_dirty) {
        if (vc->guest_buf_cache_bytes + needed_bytes <= target) return;
        std::vector<std::pair<uint64_t, uint64_t>> lru;
        lru.reserve(vc->guest_bufs.size());
        for (const auto &[k, gb] : vc->guest_bufs) {
            if (k == protect_addr || gb.last_used_seq == protect_seq) continue;
            if (!allow_stale_dirty) {
                if (gb.gpu_dirty) continue;
            } else {
                if (!gb.gpu_dirty || gb.last_used_flush + 64u >= vc->stats.frame_flushes) continue;
            }
            lru.emplace_back(gb.last_used_seq, k);
        }
        std::sort(lru.begin(), lru.end());
        for (const auto &[_, k] : lru) {
            if (vc->guest_buf_cache_bytes + needed_bytes <= target) break;
            auto eit = vc->guest_bufs.find(k);
            if (eit == vc->guest_bufs.end()) continue;
            size_t esz = static_cast<size_t>(eit->second.buf.size);
            mlb_vma_destroy_buffer(vc->vma, &eit->second.buf);
            vc->large_slabs.erase(k);
            vc->guest_bufs.erase(eit);
            vc->guest_buf_cache_bytes = (vc->guest_buf_cache_bytes >= esz)
                ? (vc->guest_buf_cache_bytes - esz) : 0u;
            vc->stats.buffer_cache_evictions++;
        }
    };
    evict_pass(false);
    evict_pass(true);
}

static bool vc_copy_unaligned_dirty_subslice(VideoCore *vc,
                                             CachedGuestBuffer &gb,
                                             uint64_t rel_off,
                                             size_t copy_bytes,
                                             size_t req_align,
                                             size_t bind_sz,
                                             VkBuffer *out_buf,
                                             VkDeviceSize *out_off,
                                             VkDeviceSize *out_sz) {
    if (!vc || vc->device_lost || vc->unaligned_scratch_buf.buffer == VK_NULL_HANDLE) return false;
    if (copy_bytes == 0u || rel_off + copy_bytes > gb.buf.size) return false;
    size_t align = std::max<size_t>(req_align, 16u);
    VkDeviceSize aligned_off = (vc->unaligned_scratch_off + align - 1u) & ~(static_cast<VkDeviceSize>(align) - 1u);
    size_t span = std::max<size_t>(bind_sz, (copy_bytes + 15u) & ~size_t(15u));
    if (aligned_off + span > VideoCore::kUnalignedScratchBytes) return false;
    end_active_render_pass_locked(vc);
    if (!ensure_frame_cmd_locked(vc)) return false;
    VkCommandBuffer cmd = vc->frame_cmd;

    VkBufferMemoryBarrier pre{};
    pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    pre.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.buffer = gb.buf.buffer;
    pre.offset = rel_off;
    pre.size = copy_bytes;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &pre, 0, nullptr);

    VkBufferCopy region{ rel_off, aligned_off, copy_bytes };
    vkCmdCopyBuffer(cmd, gb.buf.buffer, vc->unaligned_scratch_buf.buffer, 1, &region);

    VkBufferMemoryBarrier post{};
    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.buffer = vc->unaligned_scratch_buf.buffer;
    post.offset = aligned_off;
    post.size = span;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                         0, 0, nullptr, 1, &post, 0, nullptr);

    vc->unaligned_scratch_off = aligned_off + span;
    gb.last_used_flush = vc->stats.frame_flushes;
    vc->stats.unaligned_dirty_copies++;
    if (out_buf) *out_buf = vc->unaligned_scratch_buf.buffer;
    if (out_off) *out_off = aligned_off;
    if (out_sz) *out_sz = bind_sz;
    return true;
}

static bool vc_grow_gpu_dirty_buf(VideoCore *vc,
                                  CachedGuestBuffer &gb,
                                  const uint8_t *src,
                                  size_t new_byte_sz,
                                  size_t new_padded_sz,
                                  VkBufferUsageFlags usage) {
    size_t old_sz = static_cast<size_t>(gb.buf.size);
    size_t copy_sz = std::min(gb.byte_sz, old_sz);
    MlbVmaBuffer nb{};
    if (!mlb_vma_create_buffer(vc->vma, new_padded_sz, usage, VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
        return false;
    }
    if (!upload_vma_buf_padded(vc->vma, &nb, src, new_byte_sz, new_padded_sz)) {
        mlb_vma_destroy_buffer(vc->vma, &nb);
        return false;
    }
    end_active_render_pass_locked(vc);
    if (!ensure_frame_cmd_locked(vc)) {
        mlb_vma_destroy_buffer(vc->vma, &nb);
        return false;
    }
    VkCommandBuffer cmd = vc->frame_cmd;
    if (copy_sz > 0u) {
        VkBufferMemoryBarrier pre{};
        pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        pre.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre.buffer = gb.buf.buffer;
        pre.offset = 0u;
        pre.size = copy_sz;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &pre, 0, nullptr);
        VkBufferCopy cp{ 0u, 0u, copy_sz };
        vkCmdCopyBuffer(cmd, gb.buf.buffer, nb.buffer, 1, &cp);
        VkBufferMemoryBarrier post{};
        post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT;
        post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post.buffer = nb.buffer;
        post.offset = 0u;
        post.size = copy_sz;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 1, &post, 0, nullptr);
    }
    flush_frame_locked(vc);
    if (vc->guest_buf_cache_bytes >= old_sz) vc->guest_buf_cache_bytes -= old_sz;
    else vc->guest_buf_cache_bytes = 0u;
    mlb_vma_destroy_buffer(vc->vma, &gb.buf);
    gb.buf = nb;
    gb.byte_sz = new_byte_sz;
    gb.gpu_dirty = true;
    gb.cpu_hash_at_write = hash_guest_tex_sample(src, new_byte_sz);
    gb.data_hash = gb.cpu_hash_at_write;
    gb.sub_hashes.clear();
    gb.last_validated_flush = vc->stats.frame_flushes;
    vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
    return true;
}

static void decode_tsharp_array_range(const VideoCore *vc,
                                      const uint32_t tsharp[8],
                                      uint32_t ttype,
                                      uint32_t *out_base_array,
                                      uint32_t *out_layers) {
    uint32_t max_layers = vc_max_array_layers(vc);
    uint32_t depth_slices = (tsharp[4] & 0x1FFFu) + 1u;
    uint32_t base_array = tsharp[5] & 0x1FFFu;
    uint32_t last_array = (tsharp[5] >> 13) & 0x1FFFu;
    uint32_t arr_span = (last_array >= base_array) ? (last_array - base_array + 1u) : 1u;
    uint32_t layers = 1u;
    if (ttype == 12u || ttype == 13u) { /* 1D_ARRAY / 2D_ARRAY */
        layers = std::clamp(std::max(depth_slices, arr_span), 1u, max_layers);
    } else if (ttype == 11u) { /* CUBE / CUBE_ARRAY */
        layers = std::clamp(std::max(std::max(depth_slices, arr_span), 6u), 6u, max_layers);
    } else {
        base_array = 0u;
        layers = 1u;
    }
    if (out_base_array) *out_base_array = base_array;
    if (out_layers) *out_layers = layers;
}

static bool vk_format_supports_blit(VideoCore *vc, VkFormat fmt) {
    if (!vc || !vc->vk || fmt == VK_FORMAT_UNDEFINED) return false;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(vc->vk->phys_device, fmt, &fp);
    constexpr VkFormatFeatureFlags kReq = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                          VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (fp.optimalTilingFeatures & kReq) == kReq;
}

static uint32_t decode_tsharp_mip_count(const uint32_t tsharp[8],
                                        uint32_t w, uint32_t h, uint32_t d,
                                        bool is_bc, VideoCore *vc, VkFormat fmt) {
    if (is_bc || w == 0u || h == 0u) return 1u;
    uint32_t base_lvl = (tsharp[3] >> 12) & 0xFu;
    uint32_t last_lvl = (tsharp[3] >> 16) & 0xFu;
    if (last_lvl <= base_lvl) return 1u;
    if (!vk_format_supports_blit(vc, fmt)) return 1u;
    uint32_t max_dim = std::max(std::max(w, h), d ? d : 1u);
    uint32_t max_mips = 1u;
    while (max_dim > 1u) { max_dim >>= 1u; max_mips++; }
    return std::clamp(last_lvl - base_lvl + 1u, 1u, max_mips);
}

static void vc_record_generate_mips(VkCommandBuffer cmd,
                                    VkImage img,
                                    uint32_t w, uint32_t h, uint32_t d,
                                    uint32_t layers,
                                    uint32_t mip_levels) {
    if (mip_levels <= 1u) return;
    /* Mip 0 enters in TRANSFER_DST_OPTIMAL; mips 1..mip_levels-1 enter UNDEFINED/old layout. */
    uint32_t mw = w, mh = h, md = d ? d : 1u;
    for (uint32_t m = 1u; m < mip_levels; ++m) {
        uint32_t nw = std::max(1u, mw >> 1u);
        uint32_t nh = std::max(1u, mh >> 1u);
        uint32_t nd = std::max(1u, md >> 1u);
        VkImageMemoryBarrier pre[2]{};
        pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        pre[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[0].image = img;
        pre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, m - 1u, 1u, 0u, layers };

        pre[1] = pre[0];
        pre[1].srcAccessMask = 0u;
        pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, m, 1u, 0u, layers };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, pre);

        VkImageBlit blit{};
        blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m - 1u, 0u, layers };
        blit.srcOffsets[1] = { static_cast<int32_t>(mw), static_cast<int32_t>(mh), static_cast<int32_t>(md) };
        blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0u, layers };
        blit.dstOffsets[1] = { static_cast<int32_t>(nw), static_cast<int32_t>(nh), static_cast<int32_t>(nd) };
        vkCmdBlitImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_LINEAR);
        mw = nw; mh = nh; md = nd;
    }
    VkImageMemoryBarrier end[2]{};
    end[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    end[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    end[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    end[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    end[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    end[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    end[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    end[0].image = img;
    end[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels - 1u, 0u, layers };

    end[1] = end[0];
    end[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    end[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    end[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mip_levels - 1u, 1u, 0u, layers };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, end);
}

static CachedAliasedTexture *get_or_create_aliased_texture(VideoCore *vc,
                                                           const TexCacheKey &key,
                                                           uint32_t w,
                                                           uint32_t h,
                                                           uint32_t depth,
                                                           uint32_t layers,
                                                           uint32_t bpp,
                                                           VkFormat fmt,
                                                           bool is_3d = false,
                                                           uint32_t mip_levels = 1u) {
    auto it = vc->aliased_textures.find(key);
    if (it != vc->aliased_textures.end()) {
        return &it->second;
    }
    CachedAliasedTexture at{};
    at.base_addr = key.base_addr;
    at.width = w;
    at.height = h;
    at.depth = is_3d ? std::max(depth, 1u) : 1u;
    at.array_layers = is_3d ? 1u : layers;
    at.mip_levels = std::max(mip_levels, 1u);
    at.is_3d = is_3d;
    at.format = fmt;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (at.mip_levels > 1u) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    bool ok = is_3d
        ? mlb_vma_create_image_3d(vc->vma, w, h, at.depth, at.mip_levels, bpp, fmt, usage, &at.image)
        : mlb_vma_create_image_2d_array(vc->vma, w, h, at.mip_levels, at.array_layers, bpp, fmt, usage, 0u, &at.image);
    if (!ok) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = at.image.image;
    ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.components = {
        map_tsharp_swizzle(key.swizzle_bits >> 0),
        map_tsharp_swizzle(key.swizzle_bits >> 3),
        map_tsharp_swizzle(key.swizzle_bits >> 6),
        map_tsharp_swizzle(key.swizzle_bits >> 9)
    };
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, at.mip_levels, 0u, 1u };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &at.view) != VK_SUCCESS) {
        mlb_vma_destroy_image(vc->vma, &at.image);
        return nullptr;
    }
    ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, at.mip_levels, 0u, at.array_layers };
    if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &at.view_array) != VK_SUCCESS) {
        vkDestroyImageView(vc->vk->device, at.view, nullptr);
        mlb_vma_destroy_image(vc->vma, &at.image);
        return nullptr;
    }
    auto [ins, _] = vc->aliased_textures.emplace(key, at);
    return &ins->second;
}

static CachedAliasedTexture *vc_reinterpret_rt_as_texture(VideoCore *vc,
                                                          CachedRenderTarget *rt,
                                                          const uint32_t tsharp[8],
                                                          bool want_arr,
                                                          bool restore_general) {
    if (!vc || !rt || rt->is_3d || vc->device_lost) return nullptr;
    uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
    uint32_t nfmt = (tsharp[1] >> 26) & 0xFu;
    uint32_t t_w = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t t_h = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t swizzle_bits = tsharp[3] & 0xFFFu;
    uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
    if (ttype == 10u) return nullptr;
    uint32_t t_base_array = 0u, t_layers = 1u;
    decode_tsharp_array_range(vc, tsharp, ttype, &t_base_array, &t_layers);
    if (!want_arr || (t_layers <= rt->array_layers && t_base_array == 0u)) return nullptr;

    uint32_t t_bpp = 4u;
    bool t_is_bc = false;
    VkFormat t_fmt = map_tsharp_format(dfmt, nfmt, &t_bpp, &t_is_bc, vc);
    if (t_is_bc || t_w == 0u || t_h == 0u || t_w > MLB17_MAX_TEXTURE_DIM || t_h > MLB17_MAX_TEXTURE_DIM) {
        return nullptr;
    }
    uint32_t rt_bpp = vk_format_texel_bpp(rt->image.format);
    if (rt_bpp != t_bpp) return nullptr;
    uint64_t rt_texels = static_cast<uint64_t>(rt->image.width) * rt->image.height * rt->array_layers;
    uint64_t req_texels = static_cast<uint64_t>(t_w) * t_h * (static_cast<uint64_t>(t_base_array) + t_layers);
    if (rt_texels < req_texels) return nullptr;

    uint32_t t_mips = decode_tsharp_mip_count(tsharp, t_w, t_h, 1u, t_is_bc, vc, t_fmt);
    TexCacheKey key{ rt->base_addr, t_w, t_h, t_layers, t_base_array, static_cast<uint32_t>(t_fmt), swizzle_bits, t_mips, false };
    CachedAliasedTexture *at = get_or_create_aliased_texture(vc, key, t_w, t_h, 1u, t_layers, t_bpp, t_fmt, false, t_mips);
    if (!at) return nullptr;
    if (at->src_gen == rt->write_gen && at->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        return at;
    }

    bool fast_rows = (rt->image.width == t_w * t_h && rt->array_layers == 1u &&
                      rt->image.height >= t_base_array + t_layers);
    uint32_t src_off_y = fast_rows ? t_base_array : 0u;
    uint32_t src_ext_h = fast_rows ? t_layers : rt->image.height;
    uint32_t src_layers = fast_rows ? 1u : rt->array_layers;
    uint64_t buf_off = fast_rows ? 0u : (static_cast<uint64_t>(t_base_array) * t_w * t_h * t_bpp);
    uint64_t copy_bytes = static_cast<uint64_t>(rt->image.width) * src_ext_h * src_layers * t_bpp;
    if (copy_bytes == 0u || copy_bytes > MLB17_MAX_TEXTURE_BYTES) return nullptr;

    if (vc->alias_staging_buf.buffer == VK_NULL_HANDLE || vc->alias_staging_buf.size < copy_bytes) {
        if (vc->frame_recording && vc->alias_staging_last_flush == vc->stats.frame_flushes) {
            flush_frame_locked(vc);
            if (vc->device_lost) return nullptr;
        }
        mlb_vma_destroy_buffer(vc->vma, &vc->alias_staging_buf);
        if (!mlb_vma_create_buffer(vc->vma, copy_bytes,
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   VMA_BUF_DEVICE_LOCAL, &vc->alias_staging_buf)) {
            return nullptr;
        }
    }

    end_active_render_pass_locked(vc);
    if (!ensure_frame_cmd_locked(vc)) return nullptr;
    VkCommandBuffer cmd = vc->frame_cmd;

    VkImageLayout orig_layout = rt->layout;
    VkImageMemoryBarrier b_rt_src{};
    b_rt_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b_rt_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b_rt_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b_rt_src.oldLayout = orig_layout;
    b_rt_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b_rt_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_rt_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_rt_src.image = rt->image.image;
    b_rt_src.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, rt->array_layers };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b_rt_src);

    VkBufferImageCopy src_region{};
    src_region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, src_layers };
    src_region.imageOffset = { 0, static_cast<int32_t>(src_off_y), 0 };
    src_region.imageExtent = { rt->image.width, src_ext_h, 1 };
    vkCmdCopyImageToBuffer(cmd, rt->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vc->alias_staging_buf.buffer, 1, &src_region);

    VkBufferMemoryBarrier b_buf{};
    b_buf.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b_buf.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b_buf.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b_buf.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_buf.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_buf.buffer = vc->alias_staging_buf.buffer;
    b_buf.offset = 0u;
    b_buf.size = copy_bytes;

    VkImageMemoryBarrier b_at_dst{};
    b_at_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b_at_dst.srcAccessMask = (at->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
    b_at_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b_at_dst.oldLayout = at->layout;
    b_at_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b_at_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_at_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_at_dst.image = at->image.image;
    b_at_dst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, t_layers };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &b_buf, 1, &b_at_dst);

    VkBufferImageCopy dst_region{};
    dst_region.bufferOffset = buf_off;
    dst_region.bufferRowLength = t_w;
    dst_region.bufferImageHeight = t_h;
    dst_region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, t_layers };
    dst_region.imageExtent = { t_w, t_h, 1 };
    vkCmdCopyBufferToImage(cmd, vc->alias_staging_buf.buffer, at->image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dst_region);

    VkImageMemoryBarrier posts[2]{};
    VkImageLayout target_rt_layout = restore_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    posts[1] = b_rt_src;
    posts[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    posts[1].dstAccessMask = restore_general ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_SHADER_READ_BIT;
    posts[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    posts[1].newLayout = target_rt_layout;
    if (t_mips > 1u) {
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &posts[1]);
        vc_record_generate_mips(cmd, at->image.image, t_w, t_h, 1u, t_layers, t_mips);
        vc->stats.mip_gen_count++;
    } else {
        posts[0] = b_at_dst;
        posts[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        posts[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        posts[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        posts[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, posts);
    }

    rt->layout = target_rt_layout;
    at->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at->src_gen = rt->write_gen;
    vc->alias_staging_last_flush = vc->stats.frame_flushes;
    vc->stats.rt_alias_copies++;
    return at;
}

static CachedAliasedTexture *vc_copy_gpu_dirty_ssbo_to_texture(VideoCore *vc, const uint32_t tsharp[8]) {
    if (!vc || vc->device_lost) return nullptr;
    uint64_t base_addr = decode_tsharp_addr(vc, tsharp);
    if (base_addr < 0x10000ULL) return nullptr;

    uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
    uint32_t nfmt = (tsharp[1] >> 26) & 0xFu;
    uint32_t w = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t h = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t swizzle_bits = tsharp[3] & 0xFFFu;
    uint32_t tiling = (tsharp[3] >> 20) & 0x1Fu;
    uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
    /* Only alias linear (0x08) and 1D-Thin (0x0D) layouts; let 2D macro-tiled static textures fall through. */
    if (tiling != 0x08u && tiling != 0x0Du) return nullptr;

    uint32_t depth_slices = (tsharp[4] & 0x1FFFu) + 1u;
    uint32_t pitch = ((tsharp[4] >> 13) & 0x3FFFu) + 1u;
    if (ttype == 8u || ttype == 12u) {
        h = 1u;
        pitch = w;
    }
    bool is_3d = (ttype == 10u);
    uint32_t depth = is_3d ? std::clamp(depth_slices, 1u, 512u) : 1u;
    uint32_t base_array = 0u, layers = 1u;
    if (!is_3d) {
        decode_tsharp_array_range(vc, tsharp, ttype, &base_array, &layers);
    }
    uint32_t slices = is_3d ? depth : layers;

    uint32_t bpp = 4u;
    bool is_bc = false;
    VkFormat fmt = map_tsharp_format(dfmt, nfmt, &bpp, &is_bc, vc);
    if (is_bc || w == 0u || h == 0u || w > MLB17_MAX_TEXTURE_DIM || h > MLB17_MAX_TEXTURE_DIM) {
        return nullptr;
    }
    uint32_t row_px = (pitch >= w) ? pitch : w;
    uint32_t mip_levels = decode_tsharp_mip_count(tsharp, w, h, depth, is_bc, vc, fmt);

    uint64_t slice_src_sz = 0u;
    uint64_t slice_stride = 0u;
    uint64_t base_off = 0u;
    uint64_t total_src_sz = 0u;
    if (tiling == 0x0Du) {
        uint32_t tx = (row_px + 7u) / 8u;
        uint32_t ty = (h + 7u) / 8u;
        slice_src_sz = static_cast<uint64_t>(tx) * static_cast<uint64_t>(ty) * 64u * bpp;
        slice_stride = (slices > 1u || base_array > 0u) ? ((slice_src_sz + 255ULL) & ~255ULL) : slice_src_sz;
        base_off = static_cast<uint64_t>(base_array) * slice_stride;
        total_src_sz = (slices > 1u) ? (static_cast<uint64_t>(slices - 1u) * slice_stride + slice_src_sz) : slice_src_sz;
    } else {
        slice_src_sz = static_cast<uint64_t>(row_px) * h * bpp;
        slice_stride = slice_src_sz;
        base_off = static_cast<uint64_t>(base_array) * slice_stride;
        total_src_sz = static_cast<uint64_t>(slices) * slice_src_sz;
    }
    uint64_t total_req = base_off + total_src_sz;
    if (total_src_sz == 0u || total_req > MLB17_MAX_TEXTURE_BYTES) return nullptr;

    CachedGuestBuffer *gb = nullptr;
    uint64_t gb_addr = 0u;
    if (!find_gpu_dirty_buf_for_range(vc, base_addr, static_cast<size_t>(total_req), &gb, &gb_addr)) {
        return nullptr;
    }
    TexCacheKey key{ base_addr, w, h, layers, base_array, static_cast<uint32_t>(fmt), swizzle_bits, mip_levels, is_3d };
    CachedAliasedTexture *at = get_or_create_aliased_texture(vc, key, w, h, depth, layers, bpp, fmt, is_3d, mip_levels);
    if (!at) return nullptr;
    if (at->src_gen == gb->write_gen && at->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        return at;
    }

    uint64_t buf_off = (base_addr - gb_addr) + base_off;
    uint32_t img_layers = is_3d ? 1u : layers;
    if (tiling == 0x0Du) {
        if (vc->frame_recording && gb->last_used_flush == vc->stats.frame_flushes) {
            flush_frame_locked(vc);
            if (vc->device_lost) return nullptr;
        }
        std::vector<uint8_t> raw(static_cast<size_t>(total_src_sz));
        if (!mlb_vma_readback_buffer_range(vc->vma, &gb->buf, buf_off, raw.data(), raw.size())) {
            return nullptr;
        }
        size_t slice_lin_sz = static_cast<size_t>(w) * static_cast<size_t>(h) * bpp;
        std::vector<uint8_t> linear(slice_lin_sz * slices);
        for (uint32_t s = 0u; s < slices; ++s) {
            const uint8_t *lsrc = raw.data() + static_cast<size_t>(s) * static_cast<size_t>(slice_stride);
            uint8_t *ldst = linear.data() + static_cast<size_t>(s) * slice_lin_sz;
            detile_1d_thin_pitch(lsrc, ldst, w, h, row_px, bpp);
        }
        VkDeviceSize stage_off = 0u;
        uint8_t *stage_ptr = nullptr;
        if (alloc_frame_upload_locked(vc, linear.size(), true, &stage_off, &stage_ptr, nullptr) &&
            ensure_frame_cmd_locked(vc)) {
            end_active_render_pass_locked(vc);
            std::memcpy(stage_ptr, linear.data(), linear.size());
            VkCommandBuffer cmd = vc->frame_cmd;
            VkImageMemoryBarrier b_dst{};
            b_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b_dst.srcAccessMask = (at->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
            b_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b_dst.oldLayout = at->layout;
            b_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b_dst.image = at->image.image;
            b_dst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, img_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b_dst);
            VkBufferImageCopy region{};
            region.bufferOffset = stage_off;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, img_layers };
            region.imageExtent = { w, h, depth };
            vkCmdCopyBufferToImage(cmd, vc->frame_upload_buf.buffer, at->image.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            if (mip_levels > 1u) {
                vc_record_generate_mips(cmd, at->image.image, w, h, depth, img_layers, mip_levels);
                vc->stats.mip_gen_count++;
            } else {
                VkImageMemoryBarrier b_post = b_dst;
                b_post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b_post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b_post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b_post.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b_post);
            }
        } else {
            return nullptr;
        }
        at->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        at->src_gen = gb->write_gen;
        vc->stats.ssbo_tex_copies++;
        vc->stats.ssbo_tex_tiled_copies++;
        return at;
    }

    end_active_render_pass_locked(vc);
    if (!ensure_frame_cmd_locked(vc)) return nullptr;
    VkCommandBuffer cmd = vc->frame_cmd;

    VkBufferMemoryBarrier b_buf{};
    b_buf.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b_buf.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b_buf.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b_buf.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_buf.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_buf.buffer = gb->buf.buffer;
    b_buf.offset = buf_off;
    b_buf.size = total_src_sz;

    VkImageMemoryBarrier b_dst{};
    b_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b_dst.srcAccessMask = (at->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT : 0u;
    b_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b_dst.oldLayout = at->layout;
    b_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b_dst.image = at->image.image;
    b_dst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, img_layers };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &b_buf, 1, &b_dst);

    VkBufferImageCopy region{};
    region.bufferOffset = buf_off;
    region.bufferRowLength = row_px;
    region.bufferImageHeight = h;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, img_layers };
    region.imageExtent = { w, h, depth };
    vkCmdCopyBufferToImage(cmd, gb->buf.buffer, at->image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    if (mip_levels > 1u) {
        vc_record_generate_mips(cmd, at->image.image, w, h, depth, img_layers, mip_levels);
        vc->stats.mip_gen_count++;
    } else {
        VkImageMemoryBarrier b_post = b_dst;
        b_post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b_post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b_post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b_post.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b_post);
    }

    at->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at->src_gen = gb->write_gen;
    gb->last_used_flush = vc->stats.frame_flushes;
    vc->stats.ssbo_tex_copies++;
    return at;
}

static CachedTexture *upload_cpu_texture(VideoCore *vc, const uint32_t tsharp[8]) {
    uint64_t base_addr = decode_tsharp_addr(vc, tsharp);
    if (base_addr < 0x10000ULL) return nullptr;

    uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
    uint32_t nfmt = (tsharp[1] >> 26) & 0xFu;
    uint32_t w = (tsharp[2] & 0x3FFFu) + 1u;
    uint32_t h = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
    uint32_t swizzle_bits = tsharp[3] & 0xFFFu;
    uint32_t tiling = (tsharp[3] >> 20) & 0x1Fu;
    uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
    uint32_t depth_slices = (tsharp[4] & 0x1FFFu) + 1u;
    uint32_t pitch = ((tsharp[4] >> 13) & 0x3FFFu) + 1u;
    if (pitch < w) pitch = w;

    if (ttype == 8u || ttype == 12u) { /* SQ_RSRC_IMG_1D / 1D_ARRAY */
        h = 1u;
        pitch = w;
    }
    bool is_3d = (ttype == 10u);
    uint32_t depth = is_3d ? std::clamp(depth_slices, 1u, 512u) : 1u;
    uint32_t base_array = 0u;
    uint32_t layers = 1u;
    if (!is_3d) {
        decode_tsharp_array_range(vc, tsharp, ttype, &base_array, &layers);
    }
    uint32_t slices = is_3d ? depth : layers;

    uint32_t elem_bytes = 4u;
    bool is_bc = false;
    VkFormat fmt = map_tsharp_format(dfmt, nfmt, &elem_bytes, &is_bc, vc);
    bool is_macro_2d = is_2d_macro_tile_mode(tiling);
    uint32_t t_base_lvl = (tsharp[3] >> 12) & 0xFu;
    uint32_t t_last_lvl = (tsharp[3] >> 16) & 0xFu;
    uint32_t bc_mip_levels = 1u;
    if (is_bc && !is_3d && !is_macro_2d && t_last_lvl > t_base_lvl) {
        uint32_t max_dim = std::max(w, h);
        uint32_t max_mips = 1u;
        while (max_dim > 1u) { max_dim >>= 1u; max_mips++; }
        bc_mip_levels = std::clamp(t_last_lvl - t_base_lvl + 1u, 1u, max_mips);
    }
    uint32_t mip_levels = is_bc ? bc_mip_levels : decode_tsharp_mip_count(tsharp, w, h, depth, is_bc, vc, fmt);

    TexCacheKey tex_key{ base_addr, w, h, layers, base_array, static_cast<uint32_t>(fmt), swizzle_bits, mip_levels, is_3d };
    auto it = vc->textures.find(tex_key);
    if (it != vc->textures.end() && it->second.last_validated_flush == vc->stats.frame_flushes) {
        return &it->second;
    }

    auto log_rejected_tsharp = [&](const char *reason, uint64_t req_sz) {
        if (vc->rejected_tsharp_hashes.size() >= 16u) return;
        uint64_t kh = base_addr ^ (static_cast<uint64_t>(dfmt) << 40) ^
                      (static_cast<uint64_t>(tiling) << 48) ^ (static_cast<uint64_t>(w) << 16) ^ h;
        if (!vc->rejected_tsharp_hashes.insert(kh).second) return;
        diag_record_anomaly(DIAG_ANOMALY_TSHARP_REJECT, "rt",
                            "T# %s addr=0x%llx %ux%ux%u pitch=%u dfmt=%u nfmt=%u tile=0x%x type=%u sz=%llu raw=[%08x %08x %08x %08x %08x %08x %08x %08x]",
                            reason, (unsigned long long)base_addr, w, h, layers, pitch,
                            dfmt, nfmt, tiling, ttype, (unsigned long long)req_sz,
                            tsharp[0], tsharp[1], tsharp[2], tsharp[3],
                            tsharp[4], tsharp[5], tsharp[6], tsharp[7]);
    };

    uint64_t est = 0;
    if (!mlb_vma_check_image_limits(w, h, 1u, is_bc ? 1u : elem_bytes, &est)) {
        vc->stats.rejected_tsharps++;
        diag_tex_record_tsharp(false, DIAG_TSHARP_REJ_SIZE, dfmt, tiling, 0u);
        log_rejected_tsharp("SIZE", est);
        return nullptr;
    }

    uint32_t width_elems = is_bc ? ((w + 3u) / 4u) : w;
    uint32_t height_elems = is_bc ? ((h + 3u) / 4u) : h;
    uint32_t pitch_elems = is_bc ? ((pitch + 3u) / 4u) : pitch;
    if (pitch_elems < width_elems) pitch_elems = width_elems;

    size_t slice_linear_sz = static_cast<size_t>(width_elems) * static_cast<size_t>(height_elems) * elem_bytes;
    size_t slice_src_sz = 0u;
    if (tiling == 0x0Du) {
        uint32_t tx = (pitch_elems + 7u) / 8u;
        uint32_t ty = (height_elems + 7u) / 8u;
        slice_src_sz = static_cast<size_t>(tx) * static_cast<size_t>(ty) * 64u * elem_bytes;
    } else {
        slice_src_sz = static_cast<size_t>(pitch_elems) * static_cast<size_t>(height_elems) * elem_bytes;
    }
    if (slice_linear_sz == 0u || slice_src_sz == 0u) {
        vc->stats.rejected_tsharps++;
        diag_tex_record_tsharp(false, DIAG_TSHARP_REJ_SIZE, dfmt, tiling, 0u);
        log_rejected_tsharp("EMPTY", 0u);
        return nullptr;
    }

    size_t slice_stride = (tiling == 0x0Du && (slices > 1u || base_array > 0u))
        ? ((slice_src_sz + 255u) & ~size_t(255u))
        : slice_src_sz;
    auto fits_range = [&](uint32_t b, uint32_t l, size_t *out_base_off, size_t *out_src_sz) -> bool {
        if (l == 0u) return false;
        size_t stride = (tiling == 0x0Du && (l > 1u || b > 0u))
            ? ((slice_src_sz + 255u) & ~size_t(255u))
            : slice_src_sz;
        if (b > MLB17_MAX_TEXTURE_BYTES / stride) return false;
        size_t boff = static_cast<size_t>(b) * stride;
        if (l - 1u > (MLB17_MAX_TEXTURE_BYTES - boff) / stride) return false;
        size_t ssz = (l > 1u) ? (static_cast<size_t>(l - 1u) * stride + slice_src_sz) : slice_src_sz;
        if (ssz > MLB17_MAX_TEXTURE_BYTES - boff) return false;
        if (vc->is_mapped_fn &&
            !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), boff + ssz)) {
            return false;
        }
        if (out_base_off) *out_base_off = boff;
        if (out_src_sz) *out_src_sz = ssz;
        return true;
    };

    size_t base_off = 0u;
    size_t src_sz = 0u;
    bool key_changed = false;
    uint32_t last_array_w5 = (tsharp[5] >> 13) & 0x1FFFu;
    if (ttype == 11u && last_array_w5 == 0u && depth_slices > 1u && depth_slices <= 32u &&
        (depth_slices % 6u) != 0u && vc->is_mapped_fn != nullptr) {
        uint32_t cand_cubes = depth_slices * 6u;
        if (cand_cubes > layers && fits_range(base_array, cand_cubes, &base_off, &src_sz)) {
            layers = cand_cubes;
            key_changed = true;
        }
    }
    if (!fits_range(base_array, slices, &base_off, &src_sz)) {
        bool resolved = false;
        if (ttype == 11u && layers > 6u) {
            uint32_t cands[2] = { std::clamp(depth_slices, 6u, 256u), 6u };
            for (uint32_t cand_l : cands) {
                if (cand_l < layers && fits_range(base_array, cand_l, &base_off, &src_sz)) {
                    layers = cand_l;
                    key_changed = true;
                    resolved = true;
                    break;
                }
            }
        }
        if (!resolved && base_array > 0u && fits_range(0u, slices, &base_off, &src_sz)) {
            base_array = 0u;
            key_changed = true;
            resolved = true;
        }
        if (!resolved && ttype == 11u && base_array > 0u && layers > 6u) {
            uint32_t cands[2] = { std::clamp(depth_slices, 6u, 256u), 6u };
            for (uint32_t cand_l : cands) {
                if (cand_l < layers && fits_range(0u, cand_l, &base_off, &src_sz)) {
                    base_array = 0u;
                    layers = cand_l;
                    key_changed = true;
                    resolved = true;
                    break;
                }
            }
        }
        if (!resolved && slices > 1u && fits_range(0u, 1u, &base_off, &src_sz)) {
            base_array = 0u;
            layers = 1u;
            depth = 1u;
            key_changed = true;
            resolved = true;
        }
        if (!resolved) {
            base_off = 0u;
            src_sz = slice_src_sz;
            if (base_array > 0u) { base_array = 0u; key_changed = true; }
            if (layers > 1u) { layers = 1u; key_changed = true; }
            if (depth > 1u) { depth = 1u; key_changed = true; }
        }
        slices = is_3d ? depth : layers;
    }
    slice_stride = (tiling == 0x0Du && (slices > 1u || base_array > 0u))
        ? ((slice_src_sz + 255u) & ~size_t(255u))
        : slice_src_sz;

    if (key_changed) {
        if (is_3d) mip_levels = decode_tsharp_mip_count(tsharp, w, h, depth, is_bc, vc, fmt);
        tex_key.base_array = base_array;
        tex_key.array_layers = layers;
        tex_key.mip_levels = mip_levels;
        it = vc->textures.find(tex_key);
        if (it != vc->textures.end() && it->second.last_validated_flush == vc->stats.frame_flushes) {
            return &it->second;
        }
    }

    /* For BC1..BC7 multi-mip chains (linear 0x08 or 1D thin 0x0D), compute per-mip source/dst offsets. */
    struct BcMipLayout {
        uint32_t w = 0, h = 0, bw = 0, bh = 0, bp = 0;
        size_t src_off = 0, src_sz = 0;
        size_t dst_off = 0, dst_sz = 0;
    };
    std::vector<BcMipLayout> bc_mips;
    bool use_bc_mip_chain = false;
    size_t bc_chain_src_sz = 0u;
    size_t bc_chain_dst_sz = 0u;
    if (is_bc && mip_levels > 1u && slices == 1u && base_array == 0u) {
        bc_mips.reserve(mip_levels);
        size_t cur_src = 0u, cur_dst = 0u;
        for (uint32_t m = 0u; m < mip_levels; ++m) {
            uint32_t mw = std::max(1u, w >> m);
            uint32_t mh = std::max(1u, h >> m);
            uint32_t mbw = (mw + 3u) / 4u;
            uint32_t mbh = (mh + 3u) / 4u;
            uint32_t mbp = (m == 0u) ? pitch_elems : mbw;
            if (mbp < mbw) mbp = mbw;
            size_t m_dst_sz = static_cast<size_t>(mbw) * mbh * elem_bytes;
            size_t m_src_sz = 0u;
            if (tiling == 0x0Du) {
                uint32_t tx = (mbp + 7u) / 8u;
                uint32_t ty = (mbh + 7u) / 8u;
                m_src_sz = static_cast<size_t>(tx) * ty * 64u * elem_bytes;
                cur_src = (cur_src + 255u) & ~size_t(255u);
            } else {
                m_src_sz = static_cast<size_t>(mbp) * mbh * elem_bytes;
            }
            bc_mips.push_back({ mw, mh, mbw, mbh, mbp, cur_src, m_src_sz, cur_dst, m_dst_sz });
            cur_src += m_src_sz;
            cur_dst += m_dst_sz;
        }
        if (cur_src <= MLB17_MAX_TEXTURE_BYTES &&
            (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), cur_src))) {
            use_bc_mip_chain = true;
            bc_chain_src_sz = cur_src;
            bc_chain_dst_sz = cur_dst;
            src_sz = cur_src;
            base_off = 0u;
        } else {
            bc_mips.clear();
            mip_levels = 1u;
            tex_key.mip_levels = 1u;
            it = vc->textures.find(tex_key);
            if (it != vc->textures.end() && it->second.last_validated_flush == vc->stats.frame_flushes) {
                return &it->second;
            }
        }
    }

    size_t linear_sz = use_bc_mip_chain ? bc_chain_dst_sz : (slice_linear_sz * slices);
    if (linear_sz == 0u || src_sz == 0u || src_sz > MLB17_MAX_TEXTURE_BYTES) {
        vc->stats.rejected_tsharps++;
        diag_tex_record_tsharp(false, DIAG_TSHARP_REJ_SIZE, dfmt, tiling, 0u);
        log_rejected_tsharp("OVER", src_sz);
        return nullptr;
    }
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(base_addr), base_off + src_sz)) {
        vc->stats.rejected_tsharps++;
        diag_tex_record_tsharp(false, DIAG_TSHARP_REJ_UNMAPPED, dfmt, tiling, 0u);
        log_rejected_tsharp("UNMAP", base_off + src_sz);
        return nullptr;
    }

    const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(base_addr)) + base_off;
    uint64_t data_hash = hash_guest_tex_sample(src, src_sz);

    CachedTexture *reuse_target = nullptr;
    if (it != vc->textures.end()) {
        if (it->second.data_hash == data_hash) {
            it->second.last_validated_flush = vc->stats.frame_flushes;
            return &it->second;
        }
        reuse_target = &it->second;
    }

    uint64_t td0 = diag_is_enabled() ? plat_time_ns() : 0u;
    std::vector<uint8_t> linear(linear_sz);
    if (use_bc_mip_chain) {
        for (const BcMipLayout &ml : bc_mips) {
            const uint8_t *msrc = src + ml.src_off;
            uint8_t *mdst = linear.data() + ml.dst_off;
            if (tiling == 0x0Du) {
                detile_1d_thin_pitch(msrc, mdst, ml.bw, ml.bh, ml.bp, elem_bytes);
            } else {
                size_t row_bytes = static_cast<size_t>(ml.bw) * elem_bytes;
                size_t src_stride = static_cast<size_t>(ml.bp) * elem_bytes;
                for (uint32_t y = 0; y < ml.bh; ++y) {
                    std::memcpy(mdst + y * row_bytes, msrc + y * src_stride, row_bytes);
                }
            }
        }
        (void)bc_chain_src_sz;
    } else {
        uint32_t macro_banks = 8u;
        uint32_t macro_bw = 1u, macro_bh = 1u, macro_ma = 1u;
        uint32_t macro_swizzle = (tsharp[6] >> 4) & 7u;
        uint32_t macro_split = std::clamp(256u << ((tsharp[6] >> 0) & 3u), 256u, 4096u);
        for (uint32_t lyr = 0; lyr < slices; ++lyr) {
            const uint8_t *lsrc = src + static_cast<size_t>(lyr) * slice_stride;
            uint8_t *ldst = linear.data() + lyr * slice_linear_sz;
            if (tiling == 0x0Du) {
                detile_1d_thin_pitch(lsrc, ldst, width_elems, height_elems, pitch_elems, elem_bytes);
            } else if (is_macro_2d &&
                       detile_2d_thin_macro_size(width_elems, height_elems, pitch_elems, elem_bytes,
                                                 macro_banks, macro_bw, macro_bh, macro_ma) <= slice_src_sz) {
                detile_2d_thin_macro(lsrc, slice_src_sz, ldst, width_elems, height_elems, pitch_elems,
                                     elem_bytes, macro_banks, macro_bw, macro_bh, macro_ma,
                                     macro_swizzle, macro_split);
            } else {
                size_t row_bytes = static_cast<size_t>(width_elems) * elem_bytes;
                size_t src_stride = static_cast<size_t>(pitch_elems) * elem_bytes;
                for (uint32_t y = 0; y < height_elems; ++y) {
                    std::memcpy(ldst + y * row_bytes, lsrc + y * src_stride, row_bytes);
                }
            }
        }
    }
    uint64_t detile_ns = td0 ? (plat_time_ns() - td0) : 0u;
    diag_tex_record_tsharp(true, DIAG_TSHARP_REJ_DIMS, dfmt, tiling, detile_ns);

    CachedTexture *dst_tex = reuse_target;
    uint32_t img_layers = is_3d ? 1u : layers;
    if (!dst_tex) {
        CachedTexture tex{};
        tex.base_addr = base_addr;
        tex.width = w;
        tex.height = h;
        tex.depth = depth;
        tex.array_layers = img_layers;
        tex.mip_levels = mip_levels;
        tex.is_3d = is_3d;
        tex.format = fmt;
        tex.swizzle_bits = swizzle_bits;
        VkImageUsageFlags tex_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (mip_levels > 1u) tex_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImageCreateFlags cflags = (!is_3d && ttype == 11u && layers >= 6u && (layers % 6u) == 0u)
            ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
        bool created = is_3d
            ? mlb_vma_create_image_3d(vc->vma, w, h, depth, mip_levels, is_bc ? 1u : elem_bytes, fmt, tex_usage, &tex.image)
            : mlb_vma_create_image_2d_array(vc->vma, w, h, mip_levels, img_layers, is_bc ? 1u : elem_bytes, fmt, tex_usage, cflags, &tex.image);
        if (!created) {
            return nullptr;
        }
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = tex.image.image;
        ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.components = {
            map_tsharp_swizzle(swizzle_bits >> 0),
            map_tsharp_swizzle(swizzle_bits >> 3),
            map_tsharp_swizzle(swizzle_bits >> 6),
            map_tsharp_swizzle(swizzle_bits >> 9)
        };
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, 1u };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &tex.view) != VK_SUCCESS) {
            mlb_vma_destroy_image(vc->vma, &tex.image);
            return nullptr;
        }
        ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, img_layers };
        if (vkCreateImageView(vc->vk->device, &ivci, nullptr, &tex.view_array) != VK_SUCCESS) {
            vkDestroyImageView(vc->vk->device, tex.view, nullptr);
            mlb_vma_destroy_image(vc->vma, &tex.image);
            return nullptr;
        }
        auto [ins, _] = vc->textures.emplace(tex_key, tex);
        dst_tex = &ins->second;
    }

    VkDeviceSize stage_off = 0u;
    uint8_t *stage_ptr = nullptr;
    if (alloc_frame_upload_locked(vc, linear_sz, true, &stage_off, &stage_ptr, nullptr) &&
        ensure_frame_cmd_locked(vc)) {
        end_active_render_pass_locked(vc);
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
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, img_layers };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b1);
        if (use_bc_mip_chain) {
            std::vector<VkBufferImageCopy> regions;
            regions.reserve(bc_mips.size());
            for (uint32_t m = 0u; m < static_cast<uint32_t>(bc_mips.size()); ++m) {
                const BcMipLayout &ml = bc_mips[m];
                VkBufferImageCopy r{};
                r.bufferOffset = stage_off + ml.dst_off;
                r.bufferRowLength = ml.bw * 4u;
                r.bufferImageHeight = ml.bh * 4u;
                r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0u, 1u };
                r.imageExtent = { ml.w, ml.h, 1u };
                regions.push_back(r);
            }
            vkCmdCopyBufferToImage(cmd, vc->frame_upload_buf.buffer, dst_tex->image.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   static_cast<uint32_t>(regions.size()), regions.data());
            VkImageMemoryBarrier b2 = b1;
            b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b2);
        } else {
            VkBufferImageCopy region{};
            region.bufferOffset = stage_off;
            if (is_bc) {
                region.bufferRowLength = width_elems * 4u;
                region.bufferImageHeight = height_elems * 4u;
            }
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, img_layers };
            region.imageExtent = { w, h, depth };
            vkCmdCopyBufferToImage(cmd, vc->frame_upload_buf.buffer, dst_tex->image.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            if (mip_levels > 1u) {
                vc_record_generate_mips(cmd, dst_tex->image.image, w, h, depth, img_layers, mip_levels);
                vc->stats.mip_gen_count++;
            } else {
                VkImageMemoryBarrier b2 = b1;
                b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b2);
            }
        }
    } else {
        /* Fallback for oversized textures exceeding the ring buffer */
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
            b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, mip_levels, 0u, img_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b1);
            if (use_bc_mip_chain) {
                std::vector<VkBufferImageCopy> regions;
                regions.reserve(bc_mips.size());
                for (uint32_t m = 0u; m < static_cast<uint32_t>(bc_mips.size()); ++m) {
                    const BcMipLayout &ml = bc_mips[m];
                    VkBufferImageCopy r{};
                    r.bufferOffset = ml.dst_off;
                    r.bufferRowLength = ml.bw * 4u;
                    r.bufferImageHeight = ml.bh * 4u;
                    r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0u, 1u };
                    r.imageExtent = { ml.w, ml.h, 1u };
                    regions.push_back(r);
                }
                vkCmdCopyBufferToImage(cmd, staging.buffer, dst_tex->image.image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       static_cast<uint32_t>(regions.size()), regions.data());
                VkImageMemoryBarrier b2 = b1;
                b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b2);
            } else {
                VkBufferImageCopy region{};
                if (is_bc) {
                    region.bufferRowLength = width_elems * 4u;
                    region.bufferImageHeight = height_elems * 4u;
                }
                region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, img_layers };
                region.imageExtent = { w, h, depth };
                vkCmdCopyBufferToImage(cmd, staging.buffer, dst_tex->image.image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                if (mip_levels > 1u) {
                    vc_record_generate_mips(cmd, dst_tex->image.image, w, h, depth, img_layers, mip_levels);
                    vc->stats.mip_gen_count++;
                } else {
                    VkImageMemoryBarrier b2 = b1;
                    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &b2);
                }
            }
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
    dst_tex->last_validated_flush = vc->stats.frame_flushes;
    dst_tex->src_byte_sz = base_off + src_sz;
    diag_gpu_record_barrier(DIAG_BARRIER_TEX_UPLOAD);
    diag_io_record_gpu_transfer(DIAG_XFER_TEX_UPLOAD, linear_sz, detile_ns);
    if (detile_ns) diag_frame_add_stage_ns(DIAG_STAGE_TEX_UPLOAD, detile_ns);
    if (!reuse_target) {
        vc->stats.textures_uploaded++;
        if (is_bc) vc->stats.bc_textures_uploaded++;
    }
    return dst_tex;
}

static size_t measure_guest_shader(VideoCore *vc,
                                   uint64_t addr,
                                   const uint32_t **out_code,
                                   const GcnShaderStaticMeta **out_meta = nullptr) {
    if (out_meta) *out_meta = nullptr;
    if (addr < 0x10000ULL) return 0u;
    auto mit = vc->guest_shader_meta.find(addr);
    if (mit != vc->guest_shader_meta.end() && mit->second.dword_count > 0u) {
        size_t cached_dw = mit->second.dword_count;
        if (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), cached_dw * 4u)) {
            const uint32_t *code = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(addr));
            if (code[0] == mit->second.first_dw &&
                code[cached_dw / 2u] == mit->second.mid_dw &&
                code[cached_dw - 1u] == mit->second.last_dw) {
                *out_code = code;
                if (out_meta) *out_meta = &mit->second.meta;
                return cached_dw;
            }
        }
    }
    uint32_t prefetch_bytes = vc->attached_pm4 ? pm4_lookup_shader_prefetch(vc->attached_pm4, addr) : 0u;
    size_t max_bytes = 0u;
    if (prefetch_bytes >= 4u && prefetch_bytes <= 262144u) {
        if (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), prefetch_bytes)) {
            max_bytes = prefetch_bytes;
        }
    }
    if (max_bytes == 0u) {
        static const size_t k_probes[] = { 65536u, 16384u, 4096u, 256u };
        for (size_t p : k_probes) {
            if (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), p)) {
                max_bytes = p;
                break;
            }
        }
    }
    if (max_bytes == 0u) return 0u;
    const uint32_t *code = reinterpret_cast<const uint32_t *>(static_cast<uintptr_t>(addr));
    size_t dw = gcn_measure_shader_dwords(code, max_bytes / 4u);
    if (dw == 0u) return 0u;
    VideoCore::CachedGuestShaderMeta entry{};
    entry.code_addr = addr;
    entry.dword_count = dw;
    entry.first_dw = code[0];
    entry.mid_dw = code[dw / 2u];
    entry.last_dw = code[dw - 1u];
    gcn_analyze_shader_static_meta(code, dw, &entry.meta);
    auto [ins_it, _] = vc->guest_shader_meta.insert_or_assign(addr, entry);
    *out_code = code;
    if (out_meta) *out_meta = &ins_it->second.meta;
    return dw;
}

static bool read_desc_origin_words(VideoCore *vc,
                                   const uint32_t ud[16],
                                   const GcnDescOrigin &orig,
                                   uint32_t count,
                                   uint32_t *out_w,
                                   const char **out_fail_step = nullptr,
                                   uint64_t *out_tbl = nullptr,
                                   uint64_t *out_ptr2 = nullptr) {
    if (out_fail_step) *out_fail_step = nullptr;
    if (out_tbl) *out_tbl = 0u;
    if (out_ptr2) *out_ptr2 = 0u;
    if (orig.ind_depth == 0u) {
        if (static_cast<uint32_t>(orig.table_sgpr) + count > 16u) {
            if (out_fail_step) *out_fail_step = "OOB";
            return false;
        }
        std::memcpy(out_w, &ud[orig.table_sgpr], count * 4u);
        return true;
    }
    if (orig.table_sgpr + 1u >= 16u) {
        if (out_fail_step) *out_fail_step = "OOB";
        return false;
    }
    uint64_t tbl = static_cast<uint64_t>(ud[orig.table_sgpr]) |
                   (static_cast<uint64_t>(ud[orig.table_sgpr + 1u] & 0xFFFFu) << 32);
    if (out_tbl) *out_tbl = tbl;
    if (tbl < 0x10000ULL) {
        if (out_fail_step) *out_fail_step = "TBL_LOW";
        return false;
    }
    uint64_t src_addr = tbl + orig.off0_bytes;
    if (orig.ind_depth == 2u) {
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(src_addr), 8u)) {
            if (out_fail_step) *out_fail_step = "SRC_UNMAP";
            return false;
        }
        uint64_t ptr2 = 0u;
        std::memcpy(&ptr2, reinterpret_cast<const void *>(static_cast<uintptr_t>(src_addr)), 8u);
        ptr2 &= 0x0000FFFFFFFFFFFFULL;
        if (out_ptr2) *out_ptr2 = ptr2;
        if (ptr2 < 0x10000ULL) {
            if (out_fail_step) *out_fail_step = "PTR2_LOW";
            return false;
        }
        src_addr = ptr2 + orig.off1_bytes;
    }
    if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(src_addr), count * 4u)) {
        if (out_fail_step) *out_fail_step = "DST_UNMAP";
        return false;
    }
    std::memcpy(out_w, reinterpret_cast<const void *>(static_cast<uintptr_t>(src_addr)), count * 4u);
    return true;
}

static bool resolve_ptr_origin_addr(VideoCore *vc,
                                    const uint32_t ud[16],
                                    const GcnDescOrigin &orig,
                                    uint64_t *out_addr) {
    if (orig.ind_depth == 0u) {
        if (static_cast<uint32_t>(orig.table_sgpr) + 2u > 16u) return false;
        uint64_t base = static_cast<uint64_t>(ud[orig.table_sgpr]) |
                        (static_cast<uint64_t>(ud[orig.table_sgpr + 1u] & 0xFFFFu) << 32);
        *out_addr = base + orig.off0_bytes;
        return true;
    }
    uint32_t dw[2]{};
    if (!read_desc_origin_words(vc, ud, orig, 2u, dw)) return false;
    uint64_t ptr = static_cast<uint64_t>(dw[0]) | (static_cast<uint64_t>(dw[1] & 0xFFFFu) << 32);
    if (orig.ind_depth == 1u) ptr += orig.off1_bytes;
    *out_addr = ptr;
    return true;
}

static void log_desc_origin_fail(VideoCore *vc,
                                 const char *stage,
                                 uint32_t slot,
                                 const char *kind,
                                 const GcnDescOrigin &orig,
                                 const uint32_t ud[16],
                                 const uint32_t tsharp[8],
                                 const char *step = nullptr,
                                 uint64_t tbl = 0u,
                                 uint64_t ptr2 = 0u) {
    if (!vc || vc->desc_origin_fail_hashes.size() >= 16u) return;
    uint64_t kh = (static_cast<uint64_t>(slot) << 40) ^
                  (static_cast<uint64_t>(orig.ind_depth) << 32) ^
                  (static_cast<uint64_t>(orig.table_sgpr) << 24) ^
                  orig.off0_bytes ^ (static_cast<uint64_t>(orig.off1_bytes) << 12) ^
                  static_cast<uint64_t>(stage[0]);
    if (!vc->desc_origin_fail_hashes.insert(kh).second) return;
    uint32_t ud_lo = (orig.table_sgpr < 16u) ? ud[orig.table_sgpr] : 0u;
    uint32_t ud_hi = (orig.table_sgpr + 1u < 16u) ? ud[orig.table_sgpr + 1u] : 0u;
    diag_record_anomaly(DIAG_ANOMALY_TSHARP_REJECT, "rt",
                        "DESC_ORIGIN_%s(%s) %s slot=%u ind=%u tbl=s%u off0=0x%x off1=0x%x ud_pair=[%08x %08x] tbl_va=0x%llx ptr2=0x%llx ud=[%08x %08x %08x %08x] t#=[%08x %08x %08x %08x]",
                        kind, step ? step : "?", stage, slot, orig.ind_depth, orig.table_sgpr, orig.off0_bytes, orig.off1_bytes,
                        ud_lo, ud_hi, (unsigned long long)tbl, (unsigned long long)ptr2,
                        ud[0], ud[1], ud[2], ud[3],
                        tsharp ? tsharp[0] : 0u, tsharp ? tsharp[1] : 0u,
                        tsharp ? tsharp[2] : 0u, tsharp ? tsharp[3] : 0u);
}

static void vc_on_dma(void *udata, uint64_t src, uint64_t dst, uint32_t byte_cnt,
                      uint32_t src_sel, uint32_t dst_sel, uint32_t fill_data) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || byte_cnt == 0u) return;
    std::lock_guard<std::mutex> lk(vc->mu);

    auto refresh_cpu_hash = [&](uint64_t gb_addr, CachedGuestBuffer &gb) {
        if (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(gb_addr), gb.byte_sz)) {
            gb.cpu_hash_at_write = hash_guest_tex_sample(
                reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gb_addr)), gb.byte_sz);
        }
    };

    /* GDS DMA writes/fills (dst_sel == 1) and readbacks (src_sel == 1). */
    if (dst_sel == 1u) {
        uint64_t gds_off = dst & 0xFFFFu;
        uint64_t n = std::min<uint64_t>(byte_cnt, 65536ULL - gds_off);
        if (!vc->device_lost && n > 0u && vc->gds_buf.buffer != VK_NULL_HANDLE) {
            if (src_sel == 2u) {
                if ((gds_off % 4u) == 0u && (n % 4u) == 0u && ensure_frame_cmd_locked(vc)) {
                    end_active_render_pass_locked(vc);
                    VkCommandBuffer cmd = vc->frame_cmd;
                    VkBufferMemoryBarrier pre{};
                    pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre.buffer = vc->gds_buf.buffer;
                    pre.offset = gds_off;
                    pre.size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, 1, &pre, 0, nullptr);
                    vkCmdFillBuffer(cmd, vc->gds_buf.buffer, gds_off, n, fill_data);
                    VkBufferMemoryBarrier post{};
                    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
                    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.buffer = vc->gds_buf.buffer;
                    post.offset = gds_off;
                    post.size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0, 0, nullptr, 1, &post, 0, nullptr);
                } else if (vc->gds_buf.mapped) {
                    if (vc->frame_recording) flush_frame_locked(vc);
                    uint8_t *p = static_cast<uint8_t *>(vc->gds_buf.mapped) + gds_off;
                    for (uint64_t k = 0; k < n; ++k) {
                        p[k] = static_cast<uint8_t>((fill_data >> ((k & 3u) * 8u)) & 0xFFu);
                    }
                    mlb_vma_flush_buffer(vc->vma, &vc->gds_buf, gds_off, static_cast<size_t>(n));
                }
                vc->stats.gds_dma_ops++;
                vc->stats.dma_gpu_ops++;
            } else if (src_sel == 0u || src_sel == 3u) {
                CachedGuestBuffer *src_gb = nullptr;
                uint64_t src_gb_addr = 0u;
                if (find_gpu_dirty_buf_for_range(vc, src, static_cast<size_t>(n), &src_gb, &src_gb_addr, true) &&
                    ensure_frame_cmd_locked(vc)) {
                    end_active_render_pass_locked(vc);
                    VkCommandBuffer cmd = vc->frame_cmd;
                    uint64_t src_off = src - src_gb_addr;
                    VkBufferMemoryBarrier pre[2]{};
                    pre[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].buffer = src_gb->buf.buffer;
                    pre[0].offset = src_off;
                    pre[0].size = n;
                    pre[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[1].buffer = vc->gds_buf.buffer;
                    pre[1].offset = gds_off;
                    pre[1].size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, 2, pre, 0, nullptr);
                    VkBufferCopy cp{ src_off, gds_off, n };
                    vkCmdCopyBuffer(cmd, src_gb->buf.buffer, vc->gds_buf.buffer, 1, &cp);
                    VkBufferMemoryBarrier post{};
                    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
                    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.buffer = vc->gds_buf.buffer;
                    post.offset = gds_off;
                    post.size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0, 0, nullptr, 1, &post, 0, nullptr);
                    src_gb->last_used_flush = vc->stats.frame_flushes;
                    vc->stats.gds_dma_ops++;
                    vc->stats.dma_gpu_ops++;
                } else if (vc->gds_buf.mapped && src >= 0x10000ULL &&
                           (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(src), n))) {
                    if (vc->frame_recording) flush_frame_locked(vc);
                    std::memcpy(static_cast<uint8_t *>(vc->gds_buf.mapped) + gds_off,
                                reinterpret_cast<const void *>(static_cast<uintptr_t>(src)),
                                static_cast<size_t>(n));
                    mlb_vma_flush_buffer(vc->vma, &vc->gds_buf, gds_off, static_cast<size_t>(n));
                    vc->stats.gds_dma_ops++;
                    vc->stats.dma_gpu_ops++;
                }
            }
        }
        return;
    }
    if (src_sel == 1u) {
        uint64_t gds_off = src & 0xFFFFu;
        uint64_t n = std::min<uint64_t>(byte_cnt, 65536ULL - gds_off);
        if (!vc->device_lost && n > 0u && vc->gds_buf.buffer != VK_NULL_HANDLE &&
            dst >= 0x10000ULL &&
            (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(dst), n))) {
            if (vc->frame_recording) flush_frame_locked(vc);
            (void)mlb_vma_readback_buffer_range(vc->vma, &vc->gds_buf, gds_off,
                                                reinterpret_cast<void *>(static_cast<uintptr_t>(dst)),
                                                static_cast<size_t>(n));
            uint64_t end_g = dst + n;
            for (auto &[k, gb] : vc->guest_bufs) {
                if (k >= end_g || k + gb.byte_sz <= dst) continue;
                if (gb.gpu_dirty && dst >= k && end_g <= k + gb.byte_sz && end_g <= k + gb.buf.size &&
                    ensure_frame_cmd_locked(vc)) {
                    end_active_render_pass_locked(vc);
                    VkCommandBuffer cmd = vc->frame_cmd;
                    uint64_t dst_off = dst - k;
                    VkBufferMemoryBarrier pre[2]{};
                    pre[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].buffer = vc->gds_buf.buffer;
                    pre[0].offset = gds_off;
                    pre[0].size = n;
                    pre[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[1].buffer = gb.buf.buffer;
                    pre[1].offset = dst_off;
                    pre[1].size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, 2, pre, 0, nullptr);
                    VkBufferCopy cp{ gds_off, dst_off, n };
                    vkCmdCopyBuffer(cmd, vc->gds_buf.buffer, gb.buf.buffer, 1, &cp);
                    VkBufferMemoryBarrier post{};
                    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT;
                    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.buffer = gb.buf.buffer;
                    post.offset = dst_off;
                    post.size = n;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0, 0, nullptr, 1, &post, 0, nullptr);
                    gb.write_gen = ++vc->gpu_write_seq;
                    gb.last_used_flush = vc->stats.frame_flushes;
                    gb.last_validated_flush = vc->stats.frame_flushes;
                    refresh_cpu_hash(k, gb);
                } else {
                    gb.gpu_dirty = false;
                    gb.last_validated_flush = UINT64_MAX;
                    gb.sub_hashes.clear();
                }
            }
            vc->stats.gds_dma_ops++;
            vc->stats.dma_gpu_ops++;
        }
        return;
    }

    uint64_t end = dst + byte_cnt;
    bool handled_gpu_dst = false;

    auto find_containing_buf = [&](uint64_t addr, size_t req, uint64_t *out_addr) -> CachedGuestBuffer * {
        auto ex = vc->guest_bufs.find(addr);
        if (ex != vc->guest_bufs.end() && ex->second.byte_sz >= req && ex->second.buf.size >= req) {
            if (out_addr) *out_addr = addr;
            return &ex->second;
        }
        auto pit = vc->guest_bufs.upper_bound(addr);
        for (int back = 0; back < 8 && pit != vc->guest_bufs.begin(); ++back) {
            --pit;
            uint64_t rel = addr - pit->first;
            if (addr >= pit->first && rel + req <= pit->second.byte_sz && rel + req <= pit->second.buf.size) {
                if (out_addr) *out_addr = pit->first;
                return &pit->second;
            }
        }
        auto lit = vc->large_slabs.upper_bound(addr);
        for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
            --lit;
            if (addr >= lit->first && addr + req <= lit->second) {
                auto g = vc->guest_bufs.find(lit->first);
                if (g != vc->guest_bufs.end() && (addr - lit->first) + req <= g->second.buf.size) {
                    if (out_addr) *out_addr = lit->first;
                    return &g->second;
                }
            }
        }
        return nullptr;
    };

    if (!vc->device_lost && (src_sel == 0u || src_sel == 3u) && src >= 0x10000ULL && dst >= 0x10000ULL) {
        CachedGuestBuffer *src_gb = nullptr;
        uint64_t src_gb_addr = 0u;
        if (find_gpu_dirty_buf_for_range(vc, src, byte_cnt, &src_gb, &src_gb_addr, true)) {
            uint64_t dst_gb_addr = 0u;
            CachedGuestBuffer *dst_gb = find_containing_buf(dst, byte_cnt, &dst_gb_addr);
            if (!dst_gb && byte_cnt <= (64ULL * 1024ULL * 1024ULL)) {
                size_t padded = std::max<size_t>(256u, (static_cast<size_t>(byte_cnt) + 255u) & ~size_t(255u));
                MlbVmaBuffer nb{};
                VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                           VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                           VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                if (mlb_vma_create_buffer(vc->vma, padded, usage, VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                    CachedGuestBuffer entry{};
                    entry.buf = nb;
                    entry.byte_sz = byte_cnt;
                    entry.gpu_dirty = true;
                    entry.last_used_flush = vc->stats.frame_flushes;
                    entry.last_validated_flush = vc->stats.frame_flushes;
                    vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
                    if (byte_cnt >= VideoCore::kLargeBufCacheThreshold) {
                        vc->large_slabs[dst] = dst + byte_cnt;
                    }
                    auto [ins, _] = vc->guest_bufs.emplace(dst, std::move(entry));
                    dst_gb = &ins->second;
                    dst_gb_addr = dst;
                }
            }
            if (dst_gb && ensure_frame_cmd_locked(vc)) {
                end_active_render_pass_locked(vc);
                VkCommandBuffer cmd = vc->frame_cmd;
                uint64_t src_off = src - src_gb_addr;
                uint64_t dst_off = dst - dst_gb_addr;
                if (src_gb == dst_gb && !(src_off + byte_cnt <= dst_off || dst_off + byte_cnt <= src_off)) {
                    /* Overlapping GPU copy within same buffer — fall back to host path. */
                } else {
                    VkBufferMemoryBarrier pre[2]{};
                    pre[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    pre[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    pre[0].buffer = src_gb->buf.buffer;
                    pre[0].offset = src_off;
                    pre[0].size = byte_cnt;
                    uint32_t pre_cnt = 1u;
                    if (dst_gb != src_gb) {
                        pre[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                        pre[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                        pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        pre[1].buffer = dst_gb->buf.buffer;
                        pre[1].offset = dst_off;
                        pre[1].size = byte_cnt;
                        pre_cnt = 2u;
                    }
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, pre_cnt, pre, 0, nullptr);
                    VkBufferCopy cp{ src_off, dst_off, byte_cnt };
                    vkCmdCopyBuffer(cmd, src_gb->buf.buffer, dst_gb->buf.buffer, 1, &cp);
                    VkBufferMemoryBarrier post{};
                    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT;
                    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    post.buffer = dst_gb->buf.buffer;
                    post.offset = dst_off;
                    post.size = byte_cnt;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0, 0, nullptr, 1, &post, 0, nullptr);
                    src_gb->last_used_flush = vc->stats.frame_flushes;
                    dst_gb->gpu_dirty = true;
                    dst_gb->write_gen = ++vc->gpu_write_seq;
                    dst_gb->last_used_flush = vc->stats.frame_flushes;
                    dst_gb->last_validated_flush = vc->stats.frame_flushes;
                    refresh_cpu_hash(dst_gb_addr, *dst_gb);
                    for (auto &[ok, ogb] : vc->guest_bufs) {
                        if (&ogb != dst_gb && ok < end && ok + ogb.byte_sz > dst) {
                            ogb.gpu_dirty = false;
                            ogb.last_validated_flush = UINT64_MAX;
                            ogb.sub_hashes.clear();
                        }
                    }
                    vc->stats.dma_gpu_ops++;
                    handled_gpu_dst = true;
                }
            }
        } else {
            /* CPU-side DMA copy: patch contained gpu_dirty destinations and invalidate clean or partial overlaps. */
            for (auto &[k, gb] : vc->guest_bufs) {
                if (k >= end || k + gb.byte_sz <= dst) continue;
                if (!gb.gpu_dirty) {
                    gb.last_validated_flush = UINT64_MAX;
                    gb.sub_hashes.clear();
                    continue;
                }
                if (byte_cnt <= (4u * 1024u * 1024u) &&
                    dst >= k && end <= k + gb.byte_sz && end <= k + gb.buf.size &&
                    (!vc->is_mapped_fn || vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(dst), byte_cnt))) {
                    VkDeviceSize soff = 0u;
                    uint8_t *sptr = nullptr;
                    if (alloc_frame_upload_locked(vc, byte_cnt, true, &soff, &sptr, nullptr) &&
                        ensure_frame_cmd_locked(vc)) {
                        end_active_render_pass_locked(vc);
                        std::memcpy(sptr, reinterpret_cast<const void *>(static_cast<uintptr_t>(dst)), byte_cnt);
                        VkCommandBuffer cmd = vc->frame_cmd;
                        VkBufferMemoryBarrier pre{};
                        pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                        pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                        pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        pre.buffer = gb.buf.buffer;
                        pre.offset = dst - k;
                        pre.size = byte_cnt;
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             0, 0, nullptr, 1, &pre, 0, nullptr);
                        VkBufferCopy cp{ soff, dst - k, byte_cnt };
                        vkCmdCopyBuffer(cmd, vc->frame_upload_buf.buffer, gb.buf.buffer, 1, &cp);
                        VkBufferMemoryBarrier post{};
                        post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                        post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT;
                        post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        post.buffer = gb.buf.buffer;
                        post.offset = dst - k;
                        post.size = byte_cnt;
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                             0, 0, nullptr, 1, &post, 0, nullptr);
                        gb.write_gen = ++vc->gpu_write_seq;
                        gb.last_used_flush = vc->stats.frame_flushes;
                        gb.last_validated_flush = vc->stats.frame_flushes;
                        refresh_cpu_hash(k, gb);
                        vc->stats.dma_gpu_ops++;
                        continue;
                    }
                }
                gb.gpu_dirty = false;
                gb.last_validated_flush = UINT64_MAX;
                gb.sub_hashes.clear();
            }
            handled_gpu_dst = true;
        }
    } else if (!vc->device_lost && src_sel == 2u) {
        for (auto &[k, gb] : vc->guest_bufs) {
            if (k >= end || k + gb.byte_sz <= dst) continue;
            if (!gb.gpu_dirty) {
                gb.last_validated_flush = UINT64_MAX;
                gb.sub_hashes.clear();
                continue;
            }
            uint64_t rel = dst - k;
            if (dst >= k && end <= k + gb.byte_sz && end <= k + gb.buf.size &&
                (rel % 4u) == 0u && (byte_cnt % 4u) == 0u && ensure_frame_cmd_locked(vc)) {
                end_active_render_pass_locked(vc);
                VkCommandBuffer cmd = vc->frame_cmd;
                VkBufferMemoryBarrier pre{};
                pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                pre.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                pre.buffer = gb.buf.buffer;
                pre.offset = rel;
                pre.size = byte_cnt;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 1, &pre, 0, nullptr);
                vkCmdFillBuffer(cmd, gb.buf.buffer, rel, byte_cnt, fill_data);
                VkBufferMemoryBarrier post{};
                post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT;
                post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                post.buffer = gb.buf.buffer;
                post.offset = rel;
                post.size = byte_cnt;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     0, 0, nullptr, 1, &post, 0, nullptr);
                gb.write_gen = ++vc->gpu_write_seq;
                gb.last_used_flush = vc->stats.frame_flushes;
                gb.last_validated_flush = vc->stats.frame_flushes;
                refresh_cpu_hash(k, gb);
                vc->stats.dma_gpu_ops++;
            } else {
                gb.gpu_dirty = false;
                gb.last_validated_flush = UINT64_MAX;
                gb.sub_hashes.clear();
            }
        }
        handled_gpu_dst = true;
    }

    if (!handled_gpu_dst) {
        for (auto &[k, gb] : vc->guest_bufs) {
            if (k < end && k + gb.byte_sz > dst) {
                gb.gpu_dirty = false;
                gb.last_validated_flush = UINT64_MAX;
                gb.sub_hashes.clear();
            }
        }
    }
    for (auto &[tk, ct] : vc->textures) {
        if (ct.base_addr < end && ct.base_addr + ct.src_byte_sz > dst) {
            ct.last_validated_flush = UINT64_MAX;
        }
    }
    if (src_sel == 2u) {
        for (auto &[_, rt] : vc->render_targets) {
            if (rt.cmask_addr >= dst && rt.cmask_addr < end) {
                rt_reset_all_clears(&rt);
                vc->stats.rt_clears++;
            }
        }
        for (auto &[_, dt] : vc->depth_targets) {
            if (dt.htile_addr >= dst && dt.htile_addr < end) {
                dt_reset_all_clears(&dt);
                vc->stats.rt_clears++;
            }
        }
    }
}

static CachedShader *get_or_compile_cs_shader(VideoCore *vc,
                                              const GcnGraphicsRecompileInput &inp,
                                              uint64_t *out_hash,
                                              const GcnShaderStaticMeta *meta = nullptr) {
    uint64_t hash = meta ? gcn_hash_graphics_shader_fast(&inp, meta) : gcn_hash_graphics_shader(&inp);
    *out_hash = hash;
    auto it = vc->cs_shaders.find(hash);
    if (it != vc->cs_shaders.end()) {
        vc->stats.shader_cache_hits++;
        diag_shader_record_compile(DIAG_SH_CS, hash,
                                   static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   true, false, true, 0u, 0u, 0u, nullptr);
        return &it->second;
    }
    vc->stats.shader_cache_misses++;
    uint64_t ts0 = diag_is_enabled() ? plat_time_ns() : 0u;
    GcnGraphicsRecompileOutput rec{};
    if (!gcn_recompile_graphics_sirit(&inp, &rec)) {
        uint64_t cns = ts0 ? (plat_time_ns() - ts0) : 0u;
        diag_shader_record_compile(DIAG_SH_CS, hash,
                                   static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   false, false, false, 0u, 0u, cns, rec.error);
        return nullptr;
    }
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = rec.spv_word_count * sizeof(uint32_t);
    smci.pCode = rec.spv_words;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(vc->vk->device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) {
        gcn_graphics_output_destroy(&rec);
        vk_ctx_check_result(r, "vc:vkCreateShaderModule(cs)");
        return nullptr;
    }
    CachedShader cs{};
    cs.module = mod;
    cs.used_buffers_mask = rec.used_buffers_mask;
    std::memcpy(cs.buf_sgpr_base, rec.buf_sgpr_base, sizeof(cs.buf_sgpr_base));
    std::memcpy(cs.buf_is_ptr, rec.buf_is_ptr, sizeof(cs.buf_is_ptr));
    std::memcpy(cs.buf_is_writable, rec.buf_is_writable, sizeof(cs.buf_is_writable));
    std::memcpy(cs.buf_origin, rec.buf_origin, sizeof(cs.buf_origin));
    cs.used_textures_mask = rec.used_textures_mask;
    cs.used_cmp_textures_mask = rec.used_cmp_textures_mask;
    cs.used_dref_textures_mask = rec.used_dref_textures_mask;
    std::memcpy(cs.tex_sgpr_base, rec.tex_sgpr_base, sizeof(cs.tex_sgpr_base));
    std::memcpy(cs.samp_sgpr_base, rec.samp_sgpr_base, sizeof(cs.samp_sgpr_base));
    std::memcpy(cs.tex_is_array, rec.tex_is_array, sizeof(cs.tex_is_array));
    std::memcpy(cs.tex_is_3d, rec.tex_is_3d, sizeof(cs.tex_is_3d));
    std::memcpy(cs.tex_origin, rec.tex_origin, sizeof(cs.tex_origin));
    std::memcpy(cs.samp_origin, rec.samp_origin, sizeof(cs.samp_origin));
    cs.used_storage_imgs_mask = rec.used_storage_imgs_mask;
    std::memcpy(cs.simg_sgpr_base, rec.simg_sgpr_base, sizeof(cs.simg_sgpr_base));
    std::memcpy(cs.simg_is_array, rec.simg_is_array, sizeof(cs.simg_is_array));
    std::memcpy(cs.simg_is_3d, rec.simg_is_3d, sizeof(cs.simg_is_3d));
    std::memcpy(cs.simg_origin, rec.simg_origin, sizeof(cs.simg_origin));
    cs.uses_gds = rec.uses_gds;
    uint32_t rec_insns = rec.instruction_count;
    uint32_t rec_unsup = rec.unsupported_ops;
    gcn_graphics_output_destroy(&rec);
    vc->stats.shader_compile_ok++;
    if (ts0 != 0u) {
        uint64_t cns = plat_time_ns() - ts0;
        diag_frame_add_stage_ns(DIAG_STAGE_SHADER_COMPILE, cns);
        diag_shader_record_compile(DIAG_SH_CS, hash,
                                   static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inp.code)),
                                   true, false, false, rec_insns, rec_unsup, cns, nullptr);
    }
    auto [ins, _] = vc->cs_shaders.emplace(hash, cs);
    return &ins->second;
}

static VkPipeline get_or_create_general_cs_pipeline(VideoCore *vc, const CachedShader *sh, uint64_t hash) {
    auto it = vc->cs_pipelines.find(hash);
    if (it != vc->cs_pipelines.end()) {
        vc->stats.pipeline_cache_hits++;
        diag_pipeline_record(true, true, 0u);
        return it->second;
    }
    vc->stats.pipeline_cache_misses++;
    uint64_t tp0 = diag_is_enabled() ? plat_time_ns() : 0u;
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sh->module;
    cpci.stage.pName = "main";
    cpci.layout = vc->cs_layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = vkCreateComputePipelines(vc->vk->device, vc->vk->pipeline_cache, 1, &cpci, nullptr, &pipe);
    if (r != VK_SUCCESS) {
        vk_ctx_check_result(r, "vc:vkCreateComputePipelines(general)");
        return VK_NULL_HANDLE;
    }
    if (tp0 != 0u) {
        uint64_t pns = plat_time_ns() - tp0;
        diag_pipeline_record(true, false, pns);
        diag_frame_add_stage_ns(DIAG_STAGE_PIPELINE_CREATE, pns);
        if (pns > 500000000ULL) {
            diag_record_anomaly(DIAG_ANOMALY_STUTTER, "shader",
                                "Slow cs pipeline compile: %.1f ms cs=0x%llx",
                                static_cast<double>(pns) / 1e6,
                                (unsigned long long)hash);
        }
    }
    vc->cs_pipelines.emplace(hash, pipe);
    return pipe;
}

static bool vc_record_indirect_clamp(VideoCore *vc,
                                     VkCommandBuffer cmd,
                                     CachedGuestBuffer *igb,
                                     VkDeviceSize ind_off,
                                     uint32_t mode,
                                     uint32_t max_x,
                                     const uint32_t fb[5],
                                     VkDeviceSize *out_scratch_off) {
    if (!vc || !igb || vc->ind_clamp_pipe == VK_NULL_HANDLE ||
        vc->indirect_scratch_off + 32u > VideoCore::kIndirectScratchBytes ||
        vc->frame_sets_used >= VideoCore::kFrameMaxDescSets ||
        (ind_off & 3u) != 0u) {
        return false;
    }
    VkDevice dev = vc->vk->device;
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = vc->frame_dpool;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &vc->ind_clamp_dsl;
    VkDescriptorSet ic_dset = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &dsai, &ic_dset) != VK_SUCCESS) {
        return false;
    }
    vc->frame_sets_used++;

    VkDescriptorBufferInfo binfo[2]{
        { igb->buf.buffer, 0u, igb->buf.size },
        { vc->indirect_scratch_buf.buffer, 0u, vc->indirect_scratch_buf.size }
    };
    VkWriteDescriptorSet w[2]{};
    w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet = ic_dset;
    w[0].dstBinding = 0u;
    w[0].descriptorCount = 1u;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[0].pBufferInfo = &binfo[0];
    w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[1].dstSet = ic_dset;
    w[1].dstBinding = 1u;
    w[1].descriptorCount = 1u;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[1].pBufferInfo = &binfo[1];
    vkUpdateDescriptorSets(dev, 2u, w, 0u, nullptr);

    VkDeviceSize slot_off = vc->indirect_scratch_off;
    VkDeviceSize src_bytes = (mode == 0u) ? 12u : ((mode == 1u) ? 16u : 20u);
    VkBufferMemoryBarrier pre{};
    pre.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    pre.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.buffer = igb->buf.buffer;
    pre.offset = ind_off;
    pre.size = src_bytes;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 1, &pre, 0, nullptr);

    uint32_t pc[9]{
        static_cast<uint32_t>(ind_off / 4u),
        static_cast<uint32_t>(slot_off / 4u),
        mode,
        max_x,
        fb[0], fb[1], fb[2], fb[3], fb[4]
    };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vc->ind_clamp_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vc->ind_clamp_layout, 0u, 1u, &ic_dset, 0u, nullptr);
    vkCmdPushConstants(cmd, vc->ind_clamp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), pc);
    vkCmdDispatch(cmd, 1u, 1u, 1u);

    VkBufferMemoryBarrier post{};
    post.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    post.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    post.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.buffer = vc->indirect_scratch_buf.buffer;
    post.offset = slot_off;
    post.size = 32u;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0, 0, nullptr, 1, &post, 0, nullptr);

    igb->last_used_flush = vc->stats.frame_flushes;
    *out_scratch_off = slot_off;
    vc->indirect_scratch_off += 32u;
    return true;
}

static void vc_on_dispatch(void *udata, const Pm4DispatchInfo *disp) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || !vc->gfx_ready || vc->device_lost || !disp) return;

    /* Fast path: 1D CMASK/HTILE fast-clear dispatches (ASLR-independent). */
    if (disp->group_y == 1u && disp->group_z == 1u) {
        bool is_fast_clear_cs = ((disp->group_x == 48u || disp->group_x == 384u) &&
                                 (disp->cs.code_addr & 0xFFFFFFFFULL) == 0x1dff8500ULL);
        uint64_t clr_addr = decode_vsharp_addr(vc, disp->cs.user_data);
        std::lock_guard<std::mutex> lk(vc->mu);
        bool matched = false;
        if (clr_addr >= 0x10000ULL) {
            for (auto &[_, rt] : vc->render_targets) {
                if (rt.cmask_addr == clr_addr) {
                    rt_reset_all_clears(&rt);
                    vc->stats.rt_clears++;
                    matched = true;
                }
            }
            for (auto &[_, dt] : vc->depth_targets) {
                if (dt.htile_addr == clr_addr) {
                    dt_reset_all_clears(&dt);
                    vc->stats.rt_clears++;
                    matched = true;
                }
            }
        }
        if (is_fast_clear_cs && !matched) {
            uint64_t arena_hi = disp->cs.code_addr & 0xFF00000000ULL;
            if (disp->group_x == 48u) {
                auto it = vc->render_targets.find(arena_hi | 0x169e0000ULL);
                if (it != vc->render_targets.end()) {
                    rt_reset_all_clears(&it->second);
                    vc->stats.rt_clears++;
                }
            } else if (disp->group_x == 384u) {
                auto it = vc->depth_targets.find(arena_hi | 0x1b220000ULL);
                if (it != vc->depth_targets.end()) {
                    dt_reset_all_clears(&it->second);
                    vc->stats.rt_clears++;
                }
            }
        }
        if (is_fast_clear_cs || matched) {
            diag_gpu_record_pm4_dispatch(true);
            return;
        }
    }

    /* General Compute Dispatch execution via GCN -> SPIR-V recompiler */
    if (!vc->cs_layout || !vc->cs_dsl || disp->cs.code_addr < 0x10000ULL) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }
    bool is_indirect = (disp->indirect_addr >= 0x10000ULL);
    if (!is_indirect && (disp->group_x == 0u || disp->group_y == 0u || disp->group_z == 0u)) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }

    std::lock_guard<std::mutex> lk(vc->mu);
    const uint32_t *cs_code = nullptr;
    const GcnShaderStaticMeta *cs_meta = nullptr;
    size_t cs_dw = measure_guest_shader(vc, disp->cs.code_addr, &cs_code, &cs_meta);
    if (!cs_code || cs_dw == 0u) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }

    uint32_t lx = disp->local_x ? disp->local_x : 64u;
    uint32_t ly = disp->local_y ? disp->local_y : 1u;
    uint32_t lz = disp->local_z ? disp->local_z : 1u;
    uint32_t max_inv = vc->vk->caps.max_compute_wg_invocations ? vc->vk->caps.max_compute_wg_invocations : 1024u;
    lx = std::clamp(lx, 1u, vc->vk->caps.max_compute_wg_size[0] ? vc->vk->caps.max_compute_wg_size[0] : 1024u);
    ly = std::clamp(ly, 1u, vc->vk->caps.max_compute_wg_size[1] ? vc->vk->caps.max_compute_wg_size[1] : 1024u);
    lz = std::clamp(lz, 1u, vc->vk->caps.max_compute_wg_size[2] ? vc->vk->caps.max_compute_wg_size[2] : 64u);
    while (static_cast<uint64_t>(lx) * ly * lz > max_inv) {
        if (lz > 1u) lz = std::max(1u, lz / 2u);
        else if (ly > 1u) ly = std::max(1u, ly / 2u);
        else lx = std::max(1u, lx / 2u);
    }

    GcnGraphicsRecompileInput cs_in{};
    cs_in.stage = GCN_STAGE_CS;
    cs_in.code = cs_code;
    cs_in.dword_count = cs_dw;
    std::memcpy(cs_in.user_data, disp->cs.user_data, sizeof(cs_in.user_data));
    cs_in.is_mapped_fn = vc->is_mapped_fn;
    cs_in.is_mapped_ctx = vc->is_mapped_ctx;
    cs_in.embedded_id = -1;
    cs_in.has_subgroup_quad = vc->vk->caps.has_subgroup_quad;
    cs_in.has_subgroup_shuffle = vc->vk->caps.has_subgroup_shuffle;
    cs_in.has_storage_img_write_no_fmt = vc->vk->caps.has_storage_img_write_no_fmt;
    cs_in.cs_local_x = lx;
    cs_in.cs_local_y = ly;
    cs_in.cs_local_z = lz;
    cs_in.cs_rsrc2 = disp->cs.rsrc2;
    cs_in.cs_max_lds_bytes = vc->vk->caps.max_compute_shared_mem;

    uint64_t cs_hash = 0u;
    CachedShader *cs = get_or_compile_cs_shader(vc, cs_in, &cs_hash, cs_meta);
    if (!cs) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }

    if (vc->frame_sets_used >= (VideoCore::kFrameMaxDescSets - 16u) ||
        vc->frame_upload_off > ((VideoCore::kFrameUploadBytes * 3u) / 4u) ||
        vc->unaligned_scratch_off > ((VideoCore::kUnalignedScratchBytes * 3u) / 4u) ||
        vc->indirect_scratch_off + 32u > VideoCore::kIndirectScratchBytes ||
        vc->frame_dispatches >= 1024u) {
        flush_frame_locked(vc);
        if (vc->device_lost) return;
    }

    /* Resolve indirect/direct dispatch dimensions before any ring uploads. When the indirect
     * args live in a GPU-dirty buffer, record vkCmdDispatchIndirect directly on the GPU
     * (no CPU readback, no flush, no clamp). */
    uint32_t eff_gx = disp->group_x;
    uint32_t eff_gy = disp->group_y;
    uint32_t eff_gz = disp->group_z;
    bool gpu_indirect_dispatch = false;
    if (is_indirect) {
        CachedGuestBuffer *igb = nullptr;
        uint64_t igb_addr = 0u;
        if (find_gpu_dirty_buf_for_range(vc, disp->indirect_addr, 12u, &igb, &igb_addr, true) &&
            ((disp->indirect_addr - igb_addr) & 3u) == 0u) {
            gpu_indirect_dispatch = true;
            eff_gx = 1u;
            eff_gy = 1u;
            eff_gz = 1u;
        }
    }
    if (eff_gx == 0u || eff_gy == 0u || eff_gz == 0u) {
        diag_gpu_record_pm4_dispatch(true);
        return;
    }
    uint64_t total_wg = static_cast<uint64_t>(eff_gx) * eff_gy * eff_gz;
    if (eff_gx > 65535u || eff_gy > 65535u || eff_gz > 65535u || total_wg > 262144ULL) {
        vc->stats.indirect_clamps++;
        if (vc->last_clamp_msg[0] == '\0') {
            std::snprintf(vc->last_clamp_msg, sizeof(vc->last_clamp_msg),
                          "%s dispatch (%ux%ux%u, total=%llu) cs=0x%llx ind=0x%llx bc=%u b0=0x%x b1=0x%x sb0=0x%llx sb1=0x%llx",
                          is_indirect ? "indirect" : "direct",
                          eff_gx, eff_gy, eff_gz, (unsigned long long)total_wg,
                          (unsigned long long)cs_hash, (unsigned long long)disp->indirect_addr,
                          disp->indirect_body_cnt, disp->indirect_body0, disp->indirect_body1,
                          (unsigned long long)disp->indirect_set_base[0],
                          (unsigned long long)disp->indirect_set_base[1]);
        }
        if (vc->indirect_clamp_logs++ < 16u) {
            LOG_WARN_MSG(LOG_CAT_VK,
                         "Skipping absurd %s dispatch (%ux%ux%u, total=%llu) cs=0x%llx ind=0x%llx",
                         is_indirect ? "indirect" : "direct",
                         eff_gx, eff_gy, eff_gz, (unsigned long long)total_wg,
                         (unsigned long long)cs_hash, (unsigned long long)disp->indirect_addr);
        }
        diag_gpu_record_pm4_dispatch(false);
        return;
    }
    eff_gx = std::min(eff_gx, vc->vk->caps.max_compute_wg_count[0] ? vc->vk->caps.max_compute_wg_count[0] : 65535u);
    eff_gy = std::min(eff_gy, vc->vk->caps.max_compute_wg_count[1] ? vc->vk->caps.max_compute_wg_count[1] : 65535u);
    eff_gz = std::min(eff_gz, vc->vk->caps.max_compute_wg_count[2] ? vc->vk->caps.max_compute_wg_count[2] : 65535u);

    VkDescriptorBufferInfo buf_infos[GCN_MAX_SSBO_BINDINGS]{};
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        buf_infos[i] = { vc->dummy_ssbo.buffer, 0u, vc->dummy_ssbo.size };
    }
    VkDescriptorImageInfo tex_infos[GCN_STAGE_MAX_TEX]{};
    for (uint32_t i = 0; i < GCN_STAGE_MAX_TEX; ++i) {
        VkImageView dv = cs->tex_is_3d[i] ? vc->dummy_view_3d
                       : (cs->tex_is_array[i] ? vc->dummy_view_array : vc->dummy_view);
        tex_infos[i] = {
            vc->default_sampler,
            dv,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        };
    }
    VkDescriptorImageInfo simg_infos[GCN_MAX_STORAGE_IMGS]{};
    for (uint32_t i = 0; i < GCN_MAX_STORAGE_IMGS; ++i) {
        VkImageView dsv = cs->simg_is_3d[i] ? vc->dummy_storage_view_3d
                        : (cs->simg_is_array[i] ? vc->dummy_storage_view_array : vc->dummy_storage_view);
        simg_infos[i] = {
            VK_NULL_HANDLE,
            dsv,
            VK_IMAGE_LAYOUT_GENERAL
        };
    }

    std::vector<CachedRenderTarget *> sampled_rts;
    std::vector<CachedDepthTarget *> sampled_dts;
    std::vector<CachedRenderTarget *> written_rts;
    uint64_t cs_tex_uint_mask = 0u, cs_tex_sint_mask = 0u;
    uint64_t cs_tex_1d_mask = 0u, cs_tex_3d_mask = 0u, cs_tex_cube_mask = 0u, cs_tex_cmp_mask = 0u, cs_tex_dref_mask = 0u;
    uint8_t cs_tex_cmp_func[GCN_MAX_TEX_BINDINGS]{};
    uint32_t cs_simg_uint_mask = 0u, cs_simg_sint_mask = 0u, cs_simg_3d_mask = 0u;

    /* Pass 1: Allocate/recreate ALL storage image RTs FIRST so vc->render_targets cannot
     * invalidate any CachedRenderTarget pointer or VkImageView stored in tex_infos/sampled_rts. */
    uint64_t simg_rt_addrs[GCN_MAX_STORAGE_IMGS]{};
    uint32_t simg_rt_slice[GCN_MAX_STORAGE_IMGS]{};
    for (uint32_t slot = 0; slot < GCN_MAX_STORAGE_IMGS; ++slot) {
        if ((cs->used_storage_imgs_mask & (1u << slot)) == 0u) continue;
        uint32_t tsharp[8]{};
        const char *fail_step = nullptr;
        uint64_t f_tbl = 0u, f_ptr2 = 0u;
        if (!read_desc_origin_words(vc, disp->cs.user_data, cs->simg_origin[slot], 8u, tsharp, &fail_step, &f_tbl, &f_ptr2)) {
            log_desc_origin_fail(vc, "CS_SIMG", slot, "READ", cs->simg_origin[slot], disp->cs.user_data, nullptr, fail_step, f_tbl, f_ptr2);
            continue;
        }
        uint64_t img_addr = decode_tsharp_addr(vc, tsharp);
        if (img_addr < 0x10000ULL) {
            log_desc_origin_fail(vc, "CS_SIMG", slot, "ADDR", cs->simg_origin[slot], disp->cs.user_data, tsharp);
            continue;
        }
        uint32_t dfmt = (tsharp[1] >> 20) & 0x3Fu;
        uint32_t nfmt = (tsharp[1] >> 26) & 0xFu;
        uint32_t w = (tsharp[2] & 0x3FFFu) + 1u;
        uint32_t h = ((tsharp[2] >> 14) & 0x3FFFu) + 1u;
        uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
        bool simg_3d = (ttype == 10u);
        uint32_t simg_base = 0u, simg_layers = 1u;
        if (simg_3d) {
            simg_layers = std::clamp((tsharp[4] & 0x1FFFu) + 1u, 1u, 512u);
        } else {
            decode_tsharp_array_range(vc, tsharp, ttype, &simg_base, &simg_layers);
        }
        uint32_t bpp = 4u; bool is_bc = false;
        VkFormat fmt = map_tsharp_format(dfmt, nfmt, &bpp, &is_bc, vc);
        if (is_bc || img_addr < 0x10000ULL || w > MLB17_MAX_TEXTURE_DIM || h > MLB17_MAX_TEXTURE_DIM) continue;
        uint32_t req_rt_layers = simg_3d ? simg_layers : std::min<uint32_t>(simg_base + simg_layers, vc_max_array_layers(vc));
        CachedRenderTarget *wrt = get_or_create_rt(vc, img_addr, w, h, fmt, bpp, true, req_rt_layers, simg_3d);
        if (wrt && wrt->supports_storage) {
            simg_rt_addrs[slot] = img_addr;
            simg_rt_slice[slot] = simg_3d ? 0u : simg_base;
            if (simg_3d) cs_simg_3d_mask |= (1u << slot);
        }
    }

    auto push_unique_rt = [](std::vector<CachedRenderTarget *> &vec, CachedRenderTarget *ptr) {
        if (!ptr) return;
        for (CachedRenderTarget *e : vec) {
            if (e == ptr) return;
        }
        vec.push_back(ptr);
    };
    auto push_unique_dt = [](std::vector<CachedDepthTarget *> &vec, CachedDepthTarget *ptr) {
        if (!ptr) return;
        for (CachedDepthTarget *e : vec) {
            if (e == ptr) return;
        }
        vec.push_back(ptr);
    };
    auto is_written_rt = [&](const CachedRenderTarget *cand) {
        for (const CachedRenderTarget *wrt : written_rts) {
            if (wrt == cand) return true;
        }
        return false;
    };

    /* Pass 2: Populate storage image descriptors & written_rts now that no more RT erasures can occur. */
    for (uint32_t slot = 0; slot < GCN_MAX_STORAGE_IMGS; ++slot) {
        if (simg_rt_addrs[slot] == 0u) continue;
        auto wit = vc->render_targets.find(simg_rt_addrs[slot]);
        if (wit == vc->render_targets.end() || !wit->second.supports_storage) continue;
        CachedRenderTarget *wrt = &wit->second;
        rt_mark_all_cleared(wrt);
        wrt->write_gen = ++vc->gpu_write_seq;
        simg_infos[slot] = {
            VK_NULL_HANDLE,
            cs->simg_is_array[slot] ? wrt->view_array : get_rt_slice_view(vc, wrt, simg_rt_slice[slot]),
            VK_IMAGE_LAYOUT_GENERAL
        };
        push_unique_rt(written_rts, wrt);
        uint8_t nt = vk_format_num_type(wrt->image.format);
        if (nt == 1u) cs_simg_uint_mask |= (1u << slot);
        else if (nt == 2u) cs_simg_sint_mask |= (1u << slot);
    }

    /* Pass 3: Resolve sampled textures after storage RTs so any overlapping RT uses GENERAL directly. */
    for (uint32_t slot = 0; slot < GCN_STAGE_MAX_TEX; ++slot) {
        if ((cs->used_textures_mask & (1ULL << slot)) == 0u) continue;
        uint32_t tsharp[8]{};
        const char *fail_step = nullptr;
        uint64_t f_tbl = 0u, f_ptr2 = 0u;
        if (!read_desc_origin_words(vc, disp->cs.user_data, cs->tex_origin[slot], 8u, tsharp, &fail_step, &f_tbl, &f_ptr2)) {
            log_desc_origin_fail(vc, "CS_TEX", slot, "READ", cs->tex_origin[slot], disp->cs.user_data, nullptr, fail_step, f_tbl, f_ptr2);
            continue;
        }
        uint32_t ssharp[4]{};
        bool has_s = read_desc_origin_words(vc, disp->cs.user_data, cs->samp_origin[slot], 4u, ssharp);
        uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
        bool is_3d_t = (ttype == 10u);
        if (is_3d_t) {
            cs_tex_3d_mask |= (1ULL << slot);
            vc->stats.tex_3d_binds++;
        } else if (ttype == 8u || ttype == 12u) {
            cs_tex_1d_mask |= (1ULL << slot);
        } else if (ttype == 11u) {
            cs_tex_cube_mask |= (1ULL << slot);
        }
        bool want_arr = !is_3d_t && (cs->tex_is_array[slot] || (ttype == 11u));
        if (is_3d_t) {
            tex_infos[slot].imageView = vc->dummy_view_3d;
        } else if (tex_infos[slot].imageView == vc->dummy_view && want_arr) {
            tex_infos[slot].imageView = vc->dummy_view_array;
        }
        uint64_t tex_addr = decode_tsharp_addr(vc, tsharp);
        if (tex_addr < 0x10000ULL) {
            log_desc_origin_fail(vc, "CS_TEX", slot, "ADDR", cs->tex_origin[slot], disp->cs.user_data, tsharp);
        }
        uint32_t t_base_array = 0u, t_layers = 1u;
        if (!is_3d_t) decode_tsharp_array_range(vc, tsharp, ttype, &t_base_array, &t_layers);
        (void)t_layers;
        uint8_t cmp_f = has_s ? static_cast<uint8_t>((ssharp[0] >> 12) & 0x7u) : 0u;
        uint8_t eff_cmp_f = (has_s && cmp_f != 0u) ? cmp_f : 3u;
        bool want_dref = ((cs->used_dref_textures_mask & (1ULL << slot)) != 0u);
        VkFormat bound_fmt = VK_FORMAT_UNDEFINED;
        bool can_hw_dref = false;
        auto rtit = vc->render_targets.find(tex_addr);
        if (rtit != vc->render_targets.end() && rtit->second.is_3d == is_3d_t) {
            CachedRenderTarget *srt = &rtit->second;
            bool overlap = is_written_rt(srt);
            CachedAliasedTexture *at = vc_reinterpret_rt_as_texture(vc, srt, tsharp, want_arr, overlap);
            if (at) {
                bound_fmt = at->format;
                can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                tex_infos[slot] = {
                    samp,
                    want_arr ? at->view_array : at->view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                };
                vc->stats.rt_texture_reuses++;
            } else {
                bound_fmt = srt->image.format;
                can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                VkImageView rview = want_arr
                    ? srt->view_array
                    : ((!is_3d_t && t_base_array > 0u && t_base_array < srt->array_layers)
                           ? get_rt_slice_view(vc, srt, t_base_array) : srt->view);
                tex_infos[slot] = {
                    samp,
                    rview,
                    overlap ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                };
                if (!overlap) {
                    push_unique_rt(sampled_rts, srt);
                }
            }
        } else {
            auto dtit = vc->depth_targets.find(tex_addr);
            if (!is_3d_t && dtit != vc->depth_targets.end()) {
                CachedDepthTarget *sdt = &dtit->second;
                bound_fmt = sdt->image.format;
                can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                VkImageView dview = want_arr
                    ? sdt->view_array
                    : ((t_base_array > 0u && t_base_array < sdt->array_layers)
                           ? get_dt_slice_view(vc, sdt, t_base_array) : sdt->view);
                tex_infos[slot] = {
                    samp,
                    dview,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                };
                push_unique_dt(sampled_dts, sdt);
                vc->stats.rt_texture_reuses++;
            } else if (CachedAliasedTexture *at = vc_copy_gpu_dirty_ssbo_to_texture(vc, tsharp)) {
                bound_fmt = at->format;
                can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                tex_infos[slot] = {
                    samp,
                    want_arr ? at->view_array : at->view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                };
                vc->stats.rt_texture_reuses++;
            } else {
                CachedTexture *ct = upload_cpu_texture(vc, tsharp);
                if (ct) {
                    bound_fmt = ct->format;
                    can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                    bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                    VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                    tex_infos[slot] = {
                        samp,
                        want_arr ? ct->view_array : ct->view,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                    };
                }
            }
        }
        if (can_hw_dref) cs_tex_dref_mask |= (1ULL << slot);
        if ((cs->used_cmp_textures_mask & (1ULL << slot)) != 0u) {
            vc->stats.cmp_func_counts[cmp_f]++;
        }
        if (has_s && cmp_f != 0u) {
            cs_tex_cmp_mask |= (1ULL << slot);
            cs_tex_cmp_func[slot] = cmp_f;
        }
        uint8_t nt = vk_format_num_type(bound_fmt);
        if (nt == 1u) cs_tex_uint_mask |= (1ULL << slot);
        else if (nt == 2u) cs_tex_sint_mask |= (1ULL << slot);
    }

    uint64_t cs_eff_cmp_mask = cs_tex_cmp_mask & cs->used_cmp_textures_mask;
    bool cs_cmp_cfg_changed = false;
    if (cs_eff_cmp_mask != 0u) {
        for (uint32_t s = 0; s < GCN_STAGE_MAX_TEX; ++s) {
            if ((cs_eff_cmp_mask & (1ULL << s)) == 0u) continue;
            uint8_t want_op = cs_tex_cmp_func[s] & 7u;
            uint8_t cur_op = ((cs_in.tex_cmp_mask >> s) & 1ULL) ? (cs_in.tex_cmp_func[s] & 7u) : 3u;
            if (want_op != cur_op) {
                cs_cmp_cfg_changed = true;
                break;
            }
        }
    }
    if (cs_tex_uint_mask != cs_in.tex_uint_mask || cs_tex_sint_mask != cs_in.tex_sint_mask ||
        cs_tex_1d_mask != cs_in.tex_1d_mask || cs_tex_3d_mask != cs_in.tex_3d_mask ||
        cs_tex_cube_mask != cs_in.tex_cube_mask || cs_tex_dref_mask != cs_in.tex_dref_mask ||
        cs_cmp_cfg_changed ||
        cs_simg_uint_mask != cs_in.simg_uint_mask || cs_simg_sint_mask != cs_in.simg_sint_mask ||
        cs_simg_3d_mask != cs_in.simg_3d_mask) {
        cs_in.tex_uint_mask = cs_tex_uint_mask;
        cs_in.tex_sint_mask = cs_tex_sint_mask;
        cs_in.tex_1d_mask = cs_tex_1d_mask;
        cs_in.tex_3d_mask = cs_tex_3d_mask;
        cs_in.tex_cube_mask = cs_tex_cube_mask;
        cs_in.tex_dref_mask = cs_tex_dref_mask;
        if (cs_eff_cmp_mask != 0u) {
            cs_in.tex_cmp_mask |= cs_eff_cmp_mask;
            for (uint32_t s = 0; s < GCN_STAGE_MAX_TEX; ++s) {
                if ((cs_eff_cmp_mask & (1ULL << s)) != 0u) {
                    cs_in.tex_cmp_func[s] = cs_tex_cmp_func[s];
                }
            }
        }
        cs_in.simg_uint_mask = cs_simg_uint_mask;
        cs_in.simg_sint_mask = cs_simg_sint_mask;
        cs_in.simg_3d_mask = cs_simg_3d_mask;
        CachedShader *cs_spec = get_or_compile_cs_shader(vc, cs_in, &cs_hash, cs_meta);
        if (!cs_spec) {
            diag_gpu_record_pm4_dispatch(false);
            return;
        }
        cs = cs_spec;
    }

    VkPipeline pipe = get_or_create_general_cs_pipeline(vc, cs, cs_hash);
    if (pipe == VK_NULL_HANDLE) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }

    /* Flush proactively after Pass 3 texture uploads and before CS SSBO ring allocations
     * so allocating small read-only CS buffers from frame_upload_buf never triggers a mid-dispatch flush. */
    if (vc->frame_upload_off > ((VideoCore::kFrameUploadBytes * 3u) / 4u) ||
        vc->unaligned_scratch_off > ((VideoCore::kUnalignedScratchBytes * 3u) / 4u)) {
        flush_frame_locked(vc);
        if (vc->device_lost) return;
    }

    auto probe_mapped_ptr_size = [&](uint64_t ptr_addr, size_t max_probe = 16384u) -> size_t {
        if (ptr_addr < 0x10000ULL) return 0u;
        if (!vc->is_mapped_fn) return std::min<size_t>(4096u, max_probe);
        static const size_t k_probes[] = { 16384u, 4096u, 1024u, 256u, 64u };
        for (size_t p : k_probes) {
            if (p > max_probe) continue;
            if (vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(ptr_addr), p)) {
                return p;
            }
        }
        return 64u;
    };

    struct PendingCsBuf {
        uint64_t addr = 0u;
        size_t sz = 0u;
        uint32_t slot = 0u;
        bool writable = false;
    };
    PendingCsBuf pending_cs[GCN_MAX_SSBO_BINDINGS]{};
    uint32_t pending_cs_cnt = 0u;

    uint64_t ssbo_align = vc->vk->caps.min_ssbo_offset_align ? vc->vk->caps.min_ssbo_offset_align : 256u;
    uint64_t cur_seq = ++vc->draw_seq;
    for (uint32_t slot = 0; slot < GCN_MAX_SSBO_BINDINGS; ++slot) {
        if ((cs->used_buffers_mask & (1u << slot)) == 0u) continue;
        uint32_t dw[4]{};
        uint64_t addr = 0u;
        size_t sz = 0u;
        if (cs->buf_origin[slot].ind_depth == 3u) {
            addr = disp->cs.code_addr + cs->buf_origin[slot].off0_bytes;
            sz = probe_mapped_ptr_size(addr, 4096u);
        } else if (cs->buf_is_ptr[slot]) {
            if (!resolve_ptr_origin_addr(vc, disp->cs.user_data, cs->buf_origin[slot], &addr)) continue;
            sz = probe_mapped_ptr_size(addr, 16384u);
        } else {
            if (!read_desc_origin_words(vc, disp->cs.user_data, cs->buf_origin[slot], 4u, dw)) continue;
            addr = decode_vsharp_addr(vc, dw);
            uint32_t stride = (dw[1] >> 16) & 0x3FFFu;
            uint32_t num_rec = dw[2];
            sz = (stride > 0u) ? (num_rec > 0u ? static_cast<size_t>(stride) * num_rec : stride) : num_rec;
            if (sz < 16u && num_rec > 0u) sz = 16u;
            if (sz > (64ULL * 1024ULL * 1024ULL)) sz = 64ULL * 1024ULL * 1024ULL;
        }
        if (addr < 0x10000ULL || sz == 0u) continue;
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(addr), sz)) continue;
        pending_cs[pending_cs_cnt++] = { addr, sz, slot, cs->buf_is_writable[slot] };
    }

    auto try_cs_subslice = [&](uint64_t gb_addr, CachedGuestBuffer &gb, uint64_t addr, size_t sz,
                               size_t padded, bool writable, uint32_t slot, uint64_t sub_h) -> bool {
        if ((!gb.gpu_dirty && writable) || addr < gb_addr) return false;
        uint64_t rel_off = addr - gb_addr;
        if (rel_off + sz > gb.byte_sz) return false;
        if ((rel_off % ssbo_align) != 0u) {
            if (!writable && gb.gpu_dirty && rel_off + sz <= gb.buf.size &&
                sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) {
                VkBuffer cbuf = VK_NULL_HANDLE;
                VkDeviceSize coff = 0u, csz = 0u;
                if (vc_copy_unaligned_dirty_subslice(vc, gb, rel_off, sz, static_cast<size_t>(ssbo_align),
                                                     padded, &cbuf, &coff, &csz)) {
                    gb.last_used_seq = cur_seq;
                    vc->stats.buffer_cache_hits++;
                    vc->stats.buffer_subslice_hits++;
                    buf_infos[slot] = { cbuf, coff, csz };
                    return true;
                }
            }
            return false;
        }
        if (rel_off + padded > gb.buf.size) {
            return false;
        }
        if (gb.gpu_dirty) {
            if (!sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) return false;
            if (writable) {
                const uint8_t *gb_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gb_addr));
                gb.gpu_dirty = true;
                gb.write_gen = ++vc->gpu_write_seq;
                gb.cpu_hash_at_write = hash_guest_tex_sample(gb_src, gb.byte_sz);
                gb.last_validated_flush = vc->stats.frame_flushes;
            }
        } else {
            uint64_t skey = addr ^ (static_cast<uint64_t>(sz) << 40);
            auto sit = gb.sub_hashes.find(skey);
            if (sit != gb.sub_hashes.end()) {
                if (sit->second != sub_h) return false;
            } else {
                const uint8_t *gb_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gb_addr));
                if (hash_guest_tex_sample(gb_src, gb.byte_sz) != gb.data_hash) return false;
                gb.sub_hashes.emplace(skey, sub_h);
            }
        }
        gb.last_used_flush = vc->stats.frame_flushes;
        gb.last_used_seq = cur_seq;
        vc->stats.buffer_cache_hits++;
        if (rel_off != 0u) vc->stats.buffer_subslice_hits++;
        buf_infos[slot] = { gb.buf.buffer, rel_off, padded };
        return true;
    };

    /* Pass A: Persistent VMA buffers (large >= 64 KiB or writable CS outputs) first so LRU eviction
     * or growth flushes can never invalidate ring slices allocated in Pass B. */
    for (uint32_t i = 0; i < pending_cs_cnt; ++i) {
        const PendingCsBuf &pb = pending_cs[i];
        if (!pb.writable && pb.sz < VideoCore::kLargeBufCacheThreshold) continue;
        uint64_t addr = pb.addr;
        size_t sz = pb.sz;
        uint32_t slot = pb.slot;
        size_t padded = std::max<size_t>(256u, (sz + 15u) & ~size_t(15u));
        const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr));
        uint64_t sub_h = hash_guest_tex_sample(src, sz);
        auto git = vc->guest_bufs.find(addr);
        if (git != vc->guest_bufs.end() && git->second.buf.size >= padded) {
            CachedGuestBuffer &gb = git->second;
            if (!sync_gpu_dirty_if_cpu_modified(vc, addr, gb)) {
                if (sub_h != gb.data_hash || sz != gb.byte_sz) {
                    (void)upload_vma_buf_padded(vc->vma, &gb.buf, src, sz, padded);
                    gb.byte_sz = sz;
                    gb.data_hash = sub_h;
                    gb.sub_hashes.clear();
                }
            }
            if (pb.writable) {
                gb.gpu_dirty = true;
                gb.write_gen = ++vc->gpu_write_seq;
                gb.cpu_hash_at_write = (sz == gb.byte_sz) ? sub_h : hash_guest_tex_sample(src, gb.byte_sz);
                gb.last_validated_flush = vc->stats.frame_flushes;
            }
            gb.last_used_flush = vc->stats.frame_flushes;
            gb.last_used_seq = cur_seq;
            vc->stats.buffer_cache_hits++;
            buf_infos[slot] = { gb.buf.buffer, 0u, padded };
        } else {
            bool bound_sub = false;
            if (git == vc->guest_bufs.end()) {
                auto lit = vc->large_slabs.upper_bound(addr);
                for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
                    --lit;
                    if (addr >= lit->first && addr + sz <= lit->second) {
                        auto g = vc->guest_bufs.find(lit->first);
                        if (g != vc->guest_bufs.end() &&
                            try_cs_subslice(lit->first, g->second, addr, sz, padded, pb.writable, slot, sub_h)) {
                            bound_sub = true;
                            break;
                        }
                    }
                }
                if (!bound_sub) {
                    auto pit = vc->guest_bufs.upper_bound(addr);
                    for (int back = 0; back < 4 && pit != vc->guest_bufs.begin(); ++back) {
                        --pit;
                        if (try_cs_subslice(pit->first, pit->second, addr, sz, padded, pb.writable, slot, sub_h)) {
                            bound_sub = true;
                            break;
                        }
                    }
                }
            }
            if (bound_sub) continue;

            if (git != vc->guest_bufs.end()) {
                CachedGuestBuffer &gb = git->second;
                if (gb.gpu_dirty && sync_gpu_dirty_if_cpu_modified(vc, addr, gb)) {
                    VkBufferUsageFlags gusage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                                VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    if (vc_grow_gpu_dirty_buf(vc, gb, src, sz, padded, gusage)) {
                        if (pb.writable) {
                            gb.gpu_dirty = true;
                            gb.write_gen = ++vc->gpu_write_seq;
                            gb.cpu_hash_at_write = sub_h;
                        }
                        gb.last_used_flush = vc->stats.frame_flushes;
                        gb.last_used_seq = cur_seq;
                        if (sz >= VideoCore::kLargeBufCacheThreshold) {
                            vc->large_slabs[addr] = addr + sz;
                        } else {
                            vc->large_slabs.erase(addr);
                        }
                        vc->stats.buffer_cache_hits++;
                        buf_infos[slot] = { gb.buf.buffer, 0u, padded };
                        continue;
                    }
                }
                flush_frame_locked(vc);
                size_t old_sz = static_cast<size_t>(git->second.buf.size);
                mlb_vma_destroy_buffer(vc->vma, &git->second.buf);
                vc->guest_buf_cache_bytes = (vc->guest_buf_cache_bytes >= old_sz)
                    ? (vc->guest_buf_cache_bytes - old_sz) : 0u;
                vc->large_slabs.erase(addr);
                vc->guest_bufs.erase(git);
            }
            evict_guest_bufs_locked(vc, padded, cur_seq);
            MlbVmaBuffer nb{};
            VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (!mlb_vma_create_buffer(vc->vma, padded, usage, VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                continue;
            }
            vc->stats.buffer_cache_misses++;
            if (!upload_vma_buf_padded(vc->vma, &nb, src, sz, padded)) {
                mlb_vma_destroy_buffer(vc->vma, &nb);
                continue;
            }
            CachedGuestBuffer entry{};
            entry.buf = nb;
            entry.byte_sz = sz;
            entry.data_hash = sub_h;
            entry.cpu_hash_at_write = sub_h;
            entry.gpu_dirty = pb.writable;
            if (pb.writable) entry.write_gen = ++vc->gpu_write_seq;
            entry.last_used_flush = vc->stats.frame_flushes;
            entry.last_validated_flush = vc->stats.frame_flushes;
            entry.last_used_seq = cur_seq;
            vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
            if (sz >= VideoCore::kLargeBufCacheThreshold) {
                vc->large_slabs[addr] = addr + sz;
            }
            vc->guest_bufs.emplace(addr, std::move(entry));
            buf_infos[slot] = { nb.buffer, 0u, padded };
        }
    }

    /* Pass B: Small (< 64 KiB) read-only CS buffers. Reuse GPU-dirty outputs in guest_bufs first;
     * otherwise upload via per-frame ring upload buffer with deduplication. */
    for (uint32_t i = 0; i < pending_cs_cnt; ++i) {
        const PendingCsBuf &pb = pending_cs[i];
        if (pb.writable || pb.sz >= VideoCore::kLargeBufCacheThreshold) continue;
        uint64_t addr = pb.addr;
        size_t sz = pb.sz;
        uint32_t slot = pb.slot;
        size_t bind_sz = std::max<size_t>(16u, (sz + 15u) & ~size_t(15u));
        bool hit_dirty = false;
        auto try_cs_small_dirty = [&](uint64_t gb_addr, CachedGuestBuffer &gb) -> bool {
            if (!gb.gpu_dirty || addr < gb_addr) return false;
            uint64_t rel_off = addr - gb_addr;
            if (rel_off + sz > gb.byte_sz || rel_off + sz > gb.buf.size) {
                return false;
            }
            if (!sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) return false;
            if ((rel_off % ssbo_align) != 0u || rel_off + bind_sz > gb.buf.size) {
                VkBuffer cbuf = VK_NULL_HANDLE;
                VkDeviceSize coff = 0u, csz = 0u;
                if (vc_copy_unaligned_dirty_subslice(vc, gb, rel_off, sz, static_cast<size_t>(ssbo_align),
                                                     bind_sz, &cbuf, &coff, &csz)) {
                    gb.last_used_seq = cur_seq;
                    vc->stats.buffer_cache_hits++;
                    vc->stats.buffer_subslice_hits++;
                    buf_infos[slot] = { cbuf, coff, csz };
                    return true;
                }
                return false;
            }
            gb.last_used_flush = vc->stats.frame_flushes;
            gb.last_used_seq = cur_seq;
            vc->stats.buffer_cache_hits++;
            if (rel_off != 0u) vc->stats.buffer_subslice_hits++;
            buf_infos[slot] = { gb.buf.buffer, rel_off, bind_sz };
            return true;
        };
        auto git_s = vc->guest_bufs.find(addr);
        if (git_s != vc->guest_bufs.end() && try_cs_small_dirty(addr, git_s->second)) {
            hit_dirty = true;
        }
        if (!hit_dirty) {
            auto pit = vc->guest_bufs.upper_bound(addr);
            for (int back = 0; back < 8 && pit != vc->guest_bufs.begin(); ++back) {
                --pit;
                if (try_cs_small_dirty(pit->first, pit->second)) {
                    hit_dirty = true;
                    break;
                }
            }
        }
        if (!hit_dirty) {
            auto lit = vc->large_slabs.upper_bound(addr);
            for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
                --lit;
                if (addr >= lit->first && addr + sz <= lit->second) {
                    auto g = vc->guest_bufs.find(lit->first);
                    if (g != vc->guest_bufs.end() && try_cs_small_dirty(lit->first, g->second)) {
                        hit_dirty = true;
                        break;
                    }
                }
            }
        }
        if (hit_dirty) continue;

        const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr));
        uint64_t rkey = addr ^ (static_cast<uint64_t>(sz) << 40);
        uint64_t h = hash_guest_tex_sample(src, sz);
        auto rit = vc->frame_ring_cache.find(rkey);
        if (rit != vc->frame_ring_cache.end() && rit->second.data_hash == h) {
            vc->stats.buffer_cache_hits++;
            buf_infos[slot] = { vc->frame_upload_buf.buffer, rit->second.off, rit->second.sz };
            continue;
        }
        VkDeviceSize roff = 0u;
        uint8_t *rptr = nullptr;
        size_t padded = 0u;
        if (alloc_frame_upload_locked(vc, sz, false, &roff, &rptr, &padded)) {
            std::memcpy(rptr, src, sz);
            if (padded > sz) {
                size_t pad_tail = std::min<size_t>(padded - sz, 16u);
                std::memset(rptr + sz, 0, pad_tail);
            }
            vc->frame_ring_cache[rkey] = { roff, bind_sz, h };
            buf_infos[slot] = { vc->frame_upload_buf.buffer, roff, bind_sz };
        } else {
            MlbVmaBuffer *vb = upload_guest_buffer(vc, addr, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            if (vb) buf_infos[slot] = { vb->buffer, 0u, vb->size };
        }
    }

    VkDevice dev = vc->vk->device;
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = vc->frame_dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &vc->cs_dsl;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &dsai, &dset) != VK_SUCCESS) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }
    vc->frame_sets_used++;
    diag_mem_record_cache_event(DIAG_CACHE_DESC_ALLOC, 1u);

    constexpr uint32_t kCsTotalWrites = GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + GCN_MAX_STORAGE_IMGS + 1u;
    VkWriteDescriptorSet writes[kCsTotalWrites]{};
    VkDescriptorBufferInfo gds_info{ vc->gds_buf.buffer, 0u, 65536u };
    uint32_t wi = 0u;
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        if ((cs->used_buffers_mask & (1u << i)) == 0u) continue;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = i;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[wi].pBufferInfo = &buf_infos[i];
        wi++;
    }
    for (uint32_t i = 0; i < GCN_STAGE_MAX_TEX; ++i) {
        if ((cs->used_textures_mask & (1ULL << i)) == 0u) continue;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = GCN_MAX_SSBO_BINDINGS + i;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[wi].pImageInfo = &tex_infos[i];
        wi++;
    }
    for (uint32_t i = 0; i < GCN_MAX_STORAGE_IMGS; ++i) {
        if ((cs->used_storage_imgs_mask & (1u << i)) == 0u) continue;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = GCN_MAX_SSBO_BINDINGS + GCN_STAGE_MAX_TEX + i;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[wi].pImageInfo = &simg_infos[i];
        wi++;
    }
    if (cs->uses_gds && vc->gds_buf.buffer != VK_NULL_HANDLE) {
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = GCN_CS_GDS_BINDING;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[wi].pBufferInfo = &gds_info;
        wi++;
        vc->stats.gds_dispatches++;
    }
    if (wi > 0u) {
        vkUpdateDescriptorSets(dev, wi, writes, 0, nullptr);
        diag_mem_record_cache_event(DIAG_CACHE_DESC_UPDATE, wi);
    }

    if (!ensure_frame_cmd_locked(vc)) {
        diag_gpu_record_pm4_dispatch(false);
        return;
    }
    end_active_render_pass_locked(vc);
    VkCommandBuffer cmd = vc->frame_cmd;
    for (CachedRenderTarget *srt : sampled_rts) {
        if (!srt || srt->image.image == VK_NULL_HANDLE ||
            srt->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = srt->layout;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = srt->image.image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, srt->array_layers };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        srt->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    for (CachedDepthTarget *sdt : sampled_dts) {
        if (!sdt || sdt->image.image == VK_NULL_HANDLE ||
            sdt->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) continue;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = sdt->layout;
        b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = sdt->image.image;
        b.subresourceRange = { dt_aspect(sdt), 0, 1, 0, sdt->array_layers };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        sdt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }
    for (CachedRenderTarget *wrt : written_rts) {
        if (!wrt || wrt->image.image == VK_NULL_HANDLE ||
            wrt->layout == VK_IMAGE_LAYOUT_GENERAL) continue;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = wrt->layout;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = wrt->image.image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, wrt->array_layers };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        wrt->layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    VideoCore::FrameCmdRecord crec{};
    crec.is_cs = true;
    crec.is_indirect = is_indirect;
    crec.cs_hash = cs_hash;
    crec.gx = eff_gx;
    crec.gy = eff_gy;
    crec.gz = eff_gz;
    uint32_t cs_marker_idx = record_cmd_marker_begin(vc, cmd, crec);
    bool clamped_indirect_ready = false;
    VkDeviceSize ind_scratch_off = 0u;
    if (gpu_indirect_dispatch) {
        CachedGuestBuffer *igb = nullptr;
        uint64_t igb_addr = 0u;
        if (find_gpu_dirty_buf_for_range(vc, disp->indirect_addr, 12u, &igb, &igb_addr, true) &&
            ((disp->indirect_addr - igb_addr) & 3u) == 0u) {
            uint32_t max_x = std::min(65535u, vc->vk->caps.max_compute_wg_count[0]
                ? vc->vk->caps.max_compute_wg_count[0] : 65535u);
            bool cpu_plausible = (disp->group_x > 0u && disp->group_y > 0u && disp->group_z > 0u &&
                                  disp->group_x <= max_x && disp->group_y <= 65535u && disp->group_z <= 65535u &&
                                  static_cast<uint64_t>(disp->group_x) * disp->group_y * disp->group_z <= 262144ULL);
            uint32_t fb[5]{
                cpu_plausible ? disp->group_x : 0u,
                cpu_plausible ? disp->group_y : 0u,
                cpu_plausible ? disp->group_z : 0u,
                0u, 0u
            };
            clamped_indirect_ready = vc_record_indirect_clamp(
                vc, cmd, igb, disp->indirect_addr - igb_addr, 0u, max_x, fb, &ind_scratch_off);
        }
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vc->cs_layout, 0, 1, &dset, 0, nullptr);
    vkCmdPushConstants(cmd, vc->cs_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, 64u, disp->cs.user_data);
    if (clamped_indirect_ready) {
        vkCmdDispatchIndirect(cmd, vc->indirect_scratch_buf.buffer, ind_scratch_off);
    } else if (!gpu_indirect_dispatch) {
        vkCmdDispatch(cmd, eff_gx, eff_gy, eff_gz);
    } else {
        /* Clamp pre-pass unavailable; fall back to CPU dimensions only if plausible. */
        bool cpu_plausible = (disp->group_x > 0u && disp->group_y > 0u && disp->group_z > 0u &&
                              disp->group_x <= 65535u && disp->group_y <= 65535u && disp->group_z <= 65535u &&
                              static_cast<uint64_t>(disp->group_x) * disp->group_y * disp->group_z <= 262144ULL);
        if (cpu_plausible) {
            vkCmdDispatch(cmd, disp->group_x, disp->group_y, disp->group_z);
        }
    }
    record_cmd_marker_end(vc, cmd, cs_marker_idx);
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

    vc->last_cs_hash = cs_hash;
    vc->frame_dispatches++;
    vc->stats.dispatches++;
    diag_gpu_record_vk_compute_dispatch();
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
    end_active_render_pass_locked(vc);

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
    pre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, src_rt->array_layers };

    pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre[1].oldLayout = dst_rt->layout;
    pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].image = dst_rt->image.image;
    pre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, dst_rt->array_layers };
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
    rt_mark_slice_cleared(dst_rt, 0u);
    dst_rt->write_gen = ++vc->gpu_write_seq;
    diag_gpu_record_barrier(DIAG_BARRIER_RESOLVE);
    diag_gpu_record_cb_resolve();
    diag_gpu_record_draw_executed();
    diag_rt_record_target(draw->cb[1].base_addr, false, rt_w, rt_h, draw->cb[1].pitch_px,
                          static_cast<uint32_t>(dst_fmt), draw->cb[1].data_format,
                          draw->cb[1].num_format, draw->cb[1].tile_mode,
                          static_cast<uint32_t>(dst_rt->layout), false, false, true, false, false);
    vc->stats.cb_resolves++;
    vc->stats.draws_executed++;
}

static void vc_on_draw(void *udata, const Pm4DrawInfo *draw) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || !draw || !vc->gfx_ready || vc->device_lost || !vc->vk->caps.dynamic_rendering_enabled) {
        if (vc) vc->stats.draws_skipped++;
        diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_NOT_READY);
        return;
    }
    uint64_t t_draw0 = diag_is_enabled() ? plat_time_ns() : 0u;
    uint32_t cb_mode = (draw->cb_color_control >> 4) & 7u;
    CachedRenderTarget *rts[8]{};
    VkFormat rt_fmts[8]{};
    uint32_t rt_bpps[8]{};
    bool rt_active[8]{};
    uint32_t color_att_count = 0u;
    bool any_color = false;
    uint32_t eff_target_mask = (draw->cb_target_mask != 0u || draw->cb_shader_mask != 0u)
        ? draw->cb_target_mask : 0xFFFFFFFFu;
    if (cb_mode != 0u || draw->cb_color_control == 0u) {
        for (uint32_t s = 0; s < 8u; ++s) {
            if (!draw->cb[s].enabled) continue;
            uint32_t tnib = (eff_target_mask >> (s * 4u)) & 0xFu;
            if (tnib == 0u) continue;
            if (draw->cb_shader_mask != 0u && ((draw->cb_shader_mask >> (s * 4u)) & 0xFu) == 0u) continue;
            rt_active[s] = true;
            color_att_count = s + 1u;
            any_color = true;
        }
    }
    bool has_color = any_color;

    uint32_t db_bpp = 4u;
    bool db_has_stencil = false;
    VkFormat depth_fmt = map_db_z_format(vc, draw->db_z_info, draw->db_stencil_info,
                                         draw->db_stencil_write_base, &db_bpp, &db_has_stencil);
    bool z_enable = (draw->db_depth_control & (1u << 1)) != 0u;
    bool z_write = (draw->db_depth_control & (1u << 2)) != 0u;
    bool stencil_enable = (draw->db_depth_control & (1u << 0)) != 0u;
    uint32_t zfunc = (draw->db_depth_control >> 4) & 0x7u;
    bool is_depth_clear = ((draw->db_render_control & 1u) != 0u);
    bool is_stencil_clear = ((draw->db_render_control & 2u) != 0u);
    bool has_depth = (depth_fmt != VK_FORMAT_UNDEFINED &&
                      draw->db_z_write_base >= 0x10000ULL &&
                      (z_enable || z_write || stencil_enable || is_depth_clear || is_stencil_clear));

    bool has_indirect_arg = ((draw->kind == PM4_DRAW_INDEX_INDIRECT || draw->kind == PM4_DRAW_INDIRECT) &&
                             draw->indirect_addr >= 0x10000ULL);
    if ((draw->index_count == 0u && !has_indirect_arg) || (!has_color && !has_depth)) {
        vc->stats.draws_skipped++;
        diag_gpu_record_draw_skip((draw->index_count == 0u && !has_indirect_arg)
            ? DIAG_DRAW_SKIP_ZERO_INDEX_OR_INDIRECT
            : DIAG_DRAW_SKIP_NO_COLOR_OR_DEPTH);
        return;
    }

    std::lock_guard<std::mutex> lk(vc->mu);

    uint32_t first_rt_idx = 0u;
    for (uint32_t s = 0; s < 8u; ++s) {
        if (rt_active[s]) { first_rt_idx = s; break; }
    }
    uint32_t surf_w = 0u, surf_h = 0u;
    if (has_color) {
        surf_w = draw->cb[first_rt_idx].pitch_px;
        surf_h = draw->cb[first_rt_idx].height_est;
    } else if (draw->db_depth_size != 0u) {
        surf_w = ((draw->db_depth_size & 0x7FFu) + 1u) * 8u;
        surf_h = (((draw->db_depth_size >> 11) & 0x7FFu) + 1u) * 8u;
    }
    uint32_t rt_w = surf_w ? surf_w : 1024u;
    uint32_t rt_h = surf_h ? surf_h : 1024u;
    bool sc_full_origin = (draw->scissor.tl_x == 0 && draw->scissor.tl_y == 0 &&
                           draw->scissor.br_x > 0 && draw->scissor.br_y > 0);
    if (sc_full_origin) {
        uint32_t sw = static_cast<uint32_t>(draw->scissor.br_x);
        uint32_t sh = static_cast<uint32_t>(draw->scissor.br_y);
        if (surf_w == 0u || surf_h == 0u) {
            rt_w = sw;
            rt_h = sh;
        } else {
            bool w_close_or_larger = (sw >= surf_w) || (surf_w - sw <= 64u && sw * 4u >= surf_w * 3u);
            bool h_close_or_larger = (sh >= surf_h) || (surf_h - sh <= 64u && sh * 4u >= surf_h * 3u);
            if (w_close_or_larger) rt_w = sw;
            if (h_close_or_larger) rt_h = sh;
        }
    } else if (draw->scissor.br_x > 0 && draw->scissor.br_y > 0) {
        rt_w = std::max(rt_w, static_cast<uint32_t>(draw->scissor.br_x));
        rt_h = std::max(rt_h, static_cast<uint32_t>(draw->scissor.br_y));
    } else if (surf_w == 0u && draw->viewport.valid) {
        rt_w = static_cast<uint32_t>(std::fabs(draw->viewport.xscale) * 2.0f);
        rt_h = static_cast<uint32_t>(std::fabs(draw->viewport.yscale) * 2.0f);
    }
    rt_w = std::clamp(rt_w, 1u, MLB17_MAX_TEXTURE_DIM);
    rt_h = std::clamp(rt_h, 1u, MLB17_MAX_TEXTURE_DIM);

    /* Snap minor tile-alignment deltas (<= 64 px) to an existing RT/DT so sub-rect draws never wipe it. */
    if (has_color) {
        uint32_t tmp_bpp = 4u;
        VkFormat f0 = map_cb_format(draw->cb[first_rt_idx].data_format, draw->cb[first_rt_idx].num_format,
                                    draw->cb[first_rt_idx].comp_swap, &tmp_bpp);
        auto eit = vc->render_targets.find(draw->cb[first_rt_idx].base_addr);
        if (eit != vc->render_targets.end() && eit->second.image.format == f0) {
            uint32_t ew = eit->second.image.width, eh = eit->second.image.height;
            uint32_t req_sw = (draw->scissor.br_x > 0) ? static_cast<uint32_t>(draw->scissor.br_x) : 0u;
            uint32_t req_sh = (draw->scissor.br_y > 0) ? static_cast<uint32_t>(draw->scissor.br_y) : 0u;
            if (req_sw <= ew && req_sh <= eh && rt_w <= ew + 64u && rt_h <= eh + 64u) {
                rt_w = ew;
                rt_h = eh;
            }
        }
    } else if (has_depth) {
        auto dit = vc->depth_targets.find(draw->db_z_write_base);
        if (dit != vc->depth_targets.end() && dit->second.image.format == depth_fmt) {
            uint32_t ew = dit->second.image.width, eh = dit->second.image.height;
            uint32_t req_sw = (draw->scissor.br_x > 0) ? static_cast<uint32_t>(draw->scissor.br_x) : 0u;
            uint32_t req_sh = (draw->scissor.br_y > 0) ? static_cast<uint32_t>(draw->scissor.br_y) : 0u;
            if (req_sw <= ew && req_sh <= eh && rt_w <= ew + 64u && rt_h <= eh + 64u) {
                rt_w = ew;
                rt_h = eh;
            }
        }
    }

    /* CB_RESOLVE (mode 3): hardware resolve CB_COLOR0 -> CB_COLOR1 */
    if (cb_mode == 3u && draw->cb[0].enabled && draw->cb[1].enabled) {
        vc_execute_cb_resolve(vc, draw, rt_w, rt_h);
        return;
    }
    /* Ignore hardware CMASK/FMASK/DCC fast-clear eliminate & decompress draws (modes 2, 4, 5, 6). */
    if (cb_mode == 2u || cb_mode == 4u || cb_mode == 5u || cb_mode == 6u) {
        return;
    }

    /* Compile / fetch VS & PS first so stale CB1..7 slots not exported by PS are not bound. */
    const uint32_t *vs_code = nullptr;
    const GcnShaderStaticMeta *vs_meta = nullptr;
    size_t vs_dw = draw->vs.embedded ? 0u : measure_guest_shader(vc, draw->vs.code_addr, &vs_code, &vs_meta);
    GcnGraphicsRecompileInput vs_in{};
    vs_in.stage = GCN_STAGE_VS;
    vs_in.code = vs_code;
    vs_in.dword_count = vs_dw;
    std::memcpy(vs_in.user_data, draw->vs.user_data, sizeof(vs_in.user_data));
    vs_in.is_mapped_fn = vc->is_mapped_fn;
    vs_in.is_mapped_ctx = vc->is_mapped_ctx;
    vs_in.spi_vs_out_config = draw->spi_vs_out_config;
    vs_in.embedded_id = draw->vs.embedded ? static_cast<int32_t>(draw->vs.embedded_id) : (vs_dw ? -1 : 0);
    vs_in.gl_clip_space = draw->pa_cl_clip_cntl_valid && ((draw->pa_cl_clip_cntl & (1u << 19)) == 0u);
    vs_in.emit_point_size = (draw->prim_type == 0x01u);
    vs_in.has_subgroup_quad = vc->vk->caps.has_subgroup_quad;
    vs_in.has_subgroup_shuffle = vc->vk->caps.has_subgroup_shuffle;
    vs_in.has_storage_img_write_no_fmt = vc->vk->caps.has_storage_img_write_no_fmt;

    const uint32_t *ps_code = nullptr;
    const GcnShaderStaticMeta *ps_meta = nullptr;
    size_t ps_dw = draw->ps.embedded ? 0u : measure_guest_shader(vc, draw->ps.code_addr, &ps_code, &ps_meta);
    GcnGraphicsRecompileInput ps_in{};
    ps_in.stage = GCN_STAGE_PS;
    ps_in.code = ps_code;
    ps_in.dword_count = ps_dw;
    std::memcpy(ps_in.user_data, draw->ps.user_data, sizeof(ps_in.user_data));
    ps_in.is_mapped_fn = vc->is_mapped_fn;
    ps_in.is_mapped_ctx = vc->is_mapped_ctx;
    ps_in.spi_ps_input_ena = draw->spi_ps_input_ena;
    ps_in.spi_shader_col_format = draw->spi_shader_col_format;
    std::memcpy(ps_in.spi_ps_input_cntl, draw->spi_ps_input_cntl, sizeof(ps_in.spi_ps_input_cntl));
    ps_in.spi_ps_input_cntl_mask = draw->spi_ps_input_cntl_mask;
    ps_in.embedded_id = draw->ps.embedded ? static_cast<int32_t>(draw->ps.embedded_id) : (ps_dw ? -1 : 0);
    ps_in.has_subgroup_quad = vc->vk->caps.has_subgroup_quad;
    ps_in.has_subgroup_shuffle = vc->vk->caps.has_subgroup_shuffle;
    ps_in.has_storage_img_write_no_fmt = vc->vk->caps.has_storage_img_write_no_fmt;
    ps_in.suppress_color_exports = !has_color;
    for (uint32_t s = 0; s < 8u; ++s) {
        if (rt_active[s]) {
            uint32_t tmp_bpp = 4u;
            VkFormat cf = map_cb_format(draw->cb[s].data_format, draw->cb[s].num_format,
                                        draw->cb[s].comp_swap, &tmp_bpp);
            ps_in.mrt_num_type[s] = vk_format_num_type(cf);
        }
    }

    uint64_t vs_hash = 0, ps_hash = 0;
    CachedShader *vs = get_or_compile_gfx_shader(vc, vs_in, &vs_hash, vs_meta);
    if (!vs) { vc->stats.draws_skipped++; diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_SHADER_FAIL); return; }
    ps_in.max_params_hint = vs->num_params_out;
    CachedShader *ps = get_or_compile_gfx_shader(vc, ps_in, &ps_hash, ps_meta);
    if (!ps) { vc->stats.draws_skipped++; diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_SHADER_FAIL); return; }

    /* Filter color targets to slots actually exported by PS (prevents binding stale CB1..7
     * left over from CB_RESOLVE, and avoids OutputNotWritten/ShaderOutputNotConsumed VVL warnings). */
    if (!ps->is_fallback) {
        for (uint32_t s = 0; s < 8u; ++s) {
            if ((ps->exported_mrt_mask & (1u << s)) == 0u) rt_active[s] = false;
        }
    }
    color_att_count = 0u;
    for (uint32_t s = 0; s < 8u; ++s) {
        if (rt_active[s]) color_att_count = s + 1u;
    }

    uint32_t rt_slices[8]{};
    uint32_t max_rt_layers = vc_max_array_layers(vc);
    for (uint32_t s = 0; s < color_att_count; ++s) {
        if (!rt_active[s]) continue;
        rt_slices[s] = std::min<uint32_t>(draw->cb[s].slice_start, max_rt_layers - 1u);
        uint32_t cb_hint_layers = (draw->cb[s].slice_max >= draw->cb[s].slice_start && draw->cb[s].slice_max <= 15u)
            ? std::min<uint32_t>(draw->cb[s].slice_max + 1u, max_rt_layers)
            : (rt_slices[s] + 1u);
        rt_fmts[s] = map_cb_format(draw->cb[s].data_format, draw->cb[s].num_format, draw->cb[s].comp_swap, &rt_bpps[s]);
        rts[s] = get_or_create_rt(vc, draw->cb[s].base_addr, rt_w, rt_h, rt_fmts[s], rt_bpps[s], false, cb_hint_layers);
        if (!rts[s]) {
            rt_active[s] = false;
        } else if (draw->cb[s].cmask_addr >= 0x10000ULL) {
            rts[s]->cmask_addr = draw->cb[s].cmask_addr;
        }
    }
    /* Recompute trimmed color_att_count after RT allocation */
    color_att_count = 0u;
    for (uint32_t s = 0; s < 8u; ++s) {
        if (rts[s]) color_att_count = s + 1u;
    }
    CachedRenderTarget *rt = (color_att_count > 0u) ? rts[0] : nullptr;
    CachedRenderTarget *primary_rt = nullptr;
    bool any_cb_slice_nonzero = false;
    for (uint32_t s = 0; s < color_att_count; ++s) {
        if (rts[s]) {
            if (!primary_rt) primary_rt = rts[s];
            if (rt_slices[s] > 0u) any_cb_slice_nonzero = true;
        }
    }
    if (any_cb_slice_nonzero) vc->stats.cb_slice_nonzero++;
    VkFormat rt_fmt = primary_rt ? primary_rt->image.format : VK_FORMAT_UNDEFINED;

    uint32_t db_slice = std::min<uint32_t>(draw->db_slice_start, max_rt_layers - 1u);
    uint32_t db_hint_layers = (draw->db_slice_max >= draw->db_slice_start && draw->db_slice_max <= 15u)
        ? std::min<uint32_t>(draw->db_slice_max + 1u, max_rt_layers)
        : (db_slice + 1u);
    CachedDepthTarget *dt = has_depth ? get_or_create_dt(vc, draw->db_z_write_base, rt_w, rt_h, depth_fmt, db_bpp, db_hint_layers, db_has_stencil) : nullptr;
    if (has_depth && !dt) {
        has_depth = false;
        depth_fmt = VK_FORMAT_UNDEFINED;
    }
    if (dt && db_slice > 0u) vc->stats.db_slice_nonzero++;
    if (dt && draw->db_htile_base >= 0x10000ULL) {
        dt->htile_addr = draw->db_htile_base;
    }
    if (!primary_rt && !dt) {
        vc->stats.draws_skipped++;
        diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_RT_FAIL);
        return;
    }

    if ((is_depth_clear || is_stencil_clear) && dt != nullptr) {
        float z_clear_val = draw->db_depth_clear_valid
            ? std::clamp(draw->db_depth_clear, 0.0f, 1.0f)
            : ((zfunc == 4u || zfunc == 6u) ? 0.0f : 1.0f);
        if (!has_color || color_att_count == 0u) {
            if (ensure_frame_cmd_locked(vc)) {
                end_active_render_pass_locked(vc);
                VkCommandBuffer cmd = vc->frame_cmd;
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
                    b.subresourceRange = { dt_aspect(dt), 0, 1, 0, dt->array_layers };
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &b);
                    dt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                }
                VkRenderingAttachmentInfo datt{};
                datt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                datt.imageView = get_dt_att_slice_view(vc, dt, db_slice);
                datt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                datt.loadOp = is_depth_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                datt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                datt.clearValue.depthStencil = { z_clear_val, draw->db_stencil_clear };
                VkRenderingAttachmentInfo satt{};
                if (dt->has_stencil) {
                    satt = datt;
                    satt.loadOp = is_stencil_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                }
                VkRenderingInfo cri{};
                cri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                cri.renderArea = { { 0, 0 }, { dt->image.width, dt->image.height } };
                cri.layerCount = 1;
                cri.pDepthAttachment = &datt;
                cri.pStencilAttachment = dt->has_stencil ? &satt : nullptr;
                vkCmdBeginRendering(cmd, &cri);
                vkCmdEndRendering(cmd);
                dt_mark_slice_cleared(dt, db_slice);
                vc->stats.rt_clears++;
                vc->stats.draws_executed++;
                diag_gpu_record_draw_executed();
                return;
            }
        } else {
            if (db_slice < dt->cleared_slices.size()) dt->cleared_slices[db_slice] = 0u;
            if (db_slice == 0u) dt->cleared_once = false;
            vc->stats.rt_clears++;
            z_write = false;
        }
    }

    /* Optional RectList GS (DI_PT_RECTLIST = 0x11) */
    bool want_rect_gs = (draw->prim_type == 0x11u && vc->vk->caps.has_geometry_shader);
    VkShaderModule gs_mod = want_rect_gs ? get_or_compile_rect_gs(vc, vs->num_params_out) : VK_NULL_HANDLE;
    if (gs_mod == VK_NULL_HANDLE) want_rect_gs = false;

    uint32_t depth_state = 0u;
    if (has_depth) {
        if (z_enable) depth_state |= (1u << 0);
        if (z_write) depth_state |= (1u << 1);
        depth_state |= ((zfunc & 0x7u) << 2);
    }

    /* Resolve Texture bindings (both VS and PS) BEFORE buffer uploads so a texture flush cannot invalidate ring slices. */
    VkDescriptorImageInfo img_infos[GCN_MAX_TEX_BINDINGS]{};
    std::vector<CachedRenderTarget *> sampled_rts;
    std::vector<CachedDepthTarget *> sampled_dts;
    for (uint32_t i = 0; i < GCN_MAX_TEX_BINDINGS; ++i) {
        bool is_3d = ((i < GCN_PS_TEX_BASE) ? vs->tex_is_3d[i] : ps->tex_is_3d[i]);
        bool is_arr = ((i < GCN_PS_TEX_BASE) ? vs->tex_is_array[i] : ps->tex_is_array[i]);
        VkImageView dv = is_3d ? vc->dummy_view_3d : (is_arr ? vc->dummy_view_array : vc->dummy_view);
        img_infos[i] = { vc->default_sampler, dv,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }
    auto is_bound_rt = [&](const CachedRenderTarget *cand) {
        for (uint32_t s = 0; s < color_att_count; ++s) {
            if (rts[s] == cand) return true;
        }
        return false;
    };
    auto bind_stage_textures = [&](const CachedShader *sh, const uint32_t ud[16],
                                   uint32_t base_slot, const char *stage_name,
                                   uint64_t *out_uint_mask, uint64_t *out_sint_mask,
                                   uint64_t *out_1d_mask, uint64_t *out_3d_mask,
                                   uint64_t *out_cube_mask, uint64_t *out_cmp_mask,
                                   uint64_t *out_dref_mask,
                                   uint8_t out_cmp_func[GCN_MAX_TEX_BINDINGS]) {
        uint64_t u_mask = 0u, s_mask = 0u, t1d_mask = 0u, t3d_mask = 0u, tcube_mask = 0u, cmp_mask = 0u, dref_mask = 0u;
        for (uint32_t slot = base_slot; slot < base_slot + GCN_STAGE_MAX_TEX && slot < GCN_MAX_TEX_BINDINGS; ++slot) {
            if ((sh->used_textures_mask & (1ULL << slot)) == 0u) continue;
            uint32_t tsharp[8]{};
            const char *fail_step = nullptr;
            uint64_t f_tbl = 0u, f_ptr2 = 0u;
            if (!read_desc_origin_words(vc, ud, sh->tex_origin[slot], 8u, tsharp, &fail_step, &f_tbl, &f_ptr2)) {
                vc->stats.dummy_tex_read_fail++;
                log_desc_origin_fail(vc, stage_name, slot, "READ", sh->tex_origin[slot], ud, nullptr, fail_step, f_tbl, f_ptr2);
                continue;
            }
            if (sh->tex_origin[slot].ind_depth > 0u) vc->stats.indirect_textures_bound++;
            uint32_t ssharp[4]{};
            bool has_s = read_desc_origin_words(vc, ud, sh->samp_origin[slot], 4u, ssharp);
            uint32_t ttype = (tsharp[3] >> 28) & 0xFu;
            bool is_3d_t = (ttype == 10u);
            if (is_3d_t) {
                t3d_mask |= (1ULL << slot);
                vc->stats.tex_3d_binds++;
            } else if (ttype == 8u || ttype == 12u) {
                t1d_mask |= (1ULL << slot);
            } else if (ttype == 11u) {
                tcube_mask |= (1ULL << slot);
            }
            uint8_t cmp_f = has_s ? static_cast<uint8_t>((ssharp[0] >> 12) & 0x7u) : 0u;
            uint8_t eff_cmp_f = (has_s && cmp_f != 0u) ? cmp_f : 3u;
            bool want_dref = ((sh->used_dref_textures_mask & (1ULL << slot)) != 0u);
            if ((sh->used_cmp_textures_mask & (1ULL << slot)) != 0u) {
                vc->stats.cmp_func_counts[cmp_f]++;
            }
            if (has_s && cmp_f != 0u) {
                cmp_mask |= (1ULL << slot);
                out_cmp_func[slot] = cmp_f;
            }
            uint64_t tex_addr = decode_tsharp_addr(vc, tsharp);
            if (tex_addr < 0x10000ULL) {
                vc->stats.dummy_tex_addr_low++;
                log_desc_origin_fail(vc, stage_name, slot, "ADDR", sh->tex_origin[slot], ud, tsharp);
            }
            bool want_arr = !is_3d_t && (sh->tex_is_array[slot] || (ttype == 11u));
            if (is_3d_t) {
                img_infos[slot].imageView = vc->dummy_view_3d;
            } else if (img_infos[slot].imageView == vc->dummy_view && want_arr) {
                img_infos[slot].imageView = vc->dummy_view_array;
            }
            uint32_t t_base_array = 0u, t_layers = 1u;
            if (!is_3d_t) decode_tsharp_array_range(vc, tsharp, ttype, &t_base_array, &t_layers);
            (void)t_layers;
            VkFormat bound_fmt = VK_FORMAT_UNDEFINED;
            bool can_hw_dref = false;
            auto rtit = vc->render_targets.find(tex_addr);
            if (rtit != vc->render_targets.end() && !is_bound_rt(&rtit->second) && rtit->second.is_3d == is_3d_t) {
                CachedAliasedTexture *at = vc_reinterpret_rt_as_texture(vc, &rtit->second, tsharp, want_arr, false);
                if (at) {
                    bound_fmt = at->format;
                    can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                    bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                    VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                    img_infos[slot] = { samp, want_arr ? at->view_array : at->view,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    vc->stats.rt_texture_reuses++;
                } else {
                    bound_fmt = rtit->second.image.format;
                    can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                    bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                    VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                    VkImageView rview = want_arr
                        ? rtit->second.view_array
                        : ((!is_3d_t && t_base_array > 0u && t_base_array < rtit->second.array_layers)
                               ? get_rt_slice_view(vc, &rtit->second, t_base_array) : rtit->second.view);
                    img_infos[slot] = { samp, rview,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    sampled_rts.push_back(&rtit->second);
                    vc->stats.rt_texture_reuses++;
                }
            } else {
                auto dtit = vc->depth_targets.find(tex_addr);
                if (!is_3d_t && dtit != vc->depth_targets.end() && &dtit->second != dt) {
                    bound_fmt = dtit->second.image.format;
                    can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                    bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                    VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                    VkImageView dview = want_arr
                        ? dtit->second.view_array
                        : ((t_base_array > 0u && t_base_array < dtit->second.array_layers)
                               ? get_dt_slice_view(vc, &dtit->second, t_base_array) : dtit->second.view);
                    img_infos[slot] = { samp, dview,
                                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
                    sampled_dts.push_back(&dtit->second);
                    vc->stats.rt_texture_reuses++;
                } else if (CachedAliasedTexture *at = vc_copy_gpu_dirty_ssbo_to_texture(vc, tsharp)) {
                    bound_fmt = at->format;
                    can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                    bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                    VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                    img_infos[slot] = { samp, want_arr ? at->view_array : at->view,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    vc->stats.rt_texture_reuses++;
                } else {
                    CachedTexture *ct = upload_cpu_texture(vc, tsharp);
                    if (ct) {
                        bound_fmt = ct->format;
                        can_hw_dref = want_dref && vk_format_supports_depth_compare(bound_fmt);
                        bool force_nearest = !vk_format_supports_linear(vc, bound_fmt);
                        VkSampler samp = get_or_create_sampler(vc, ssharp, has_s, force_nearest && !can_hw_dref, can_hw_dref, eff_cmp_f);
                        img_infos[slot] = { samp, want_arr ? ct->view_array : ct->view,
                                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    }
                }
            }
            if (can_hw_dref) dref_mask |= (1ULL << slot);
            uint8_t nt = vk_format_num_type(bound_fmt);
            if (nt == 1u) u_mask |= (1ULL << slot);
            else if (nt == 2u) s_mask |= (1ULL << slot);
        }
        *out_uint_mask = u_mask;
        *out_sint_mask = s_mask;
        *out_1d_mask = t1d_mask;
        *out_3d_mask = t3d_mask;
        *out_cube_mask = tcube_mask;
        *out_cmp_mask = cmp_mask;
        *out_dref_mask = dref_mask;
    };
    uint64_t vs_u_mask = 0u, vs_s_mask = 0u, vs_1d_mask = 0u, vs_3d_mask = 0u, vs_cube_mask = 0u, vs_cmp_mask = 0u, vs_dref_mask = 0u;
    uint64_t ps_u_mask = 0u, ps_s_mask = 0u, ps_1d_mask = 0u, ps_3d_mask = 0u, ps_cube_mask = 0u, ps_cmp_mask = 0u, ps_dref_mask = 0u;
    uint8_t vs_cmp_func[GCN_MAX_TEX_BINDINGS]{};
    uint8_t ps_cmp_func[GCN_MAX_TEX_BINDINGS]{};
    bind_stage_textures(vs, draw->vs.user_data, GCN_VS_TEX_BASE, "VS_TEX",
                        &vs_u_mask, &vs_s_mask, &vs_1d_mask, &vs_3d_mask, &vs_cube_mask, &vs_cmp_mask, &vs_dref_mask, vs_cmp_func);
    bind_stage_textures(ps, draw->ps.user_data, GCN_PS_TEX_BASE, "PS_TEX",
                        &ps_u_mask, &ps_s_mask, &ps_1d_mask, &ps_3d_mask, &ps_cube_mask, &ps_cmp_mask, &ps_dref_mask, ps_cmp_func);
    auto cmp_cfg_changed = [](const CachedShader *sh, const GcnGraphicsRecompileInput &inp,
                              uint64_t c_mask, const uint8_t c_func[GCN_MAX_TEX_BINDINGS],
                              uint64_t *out_eff_mask) -> bool {
        uint64_t eff = c_mask & sh->used_cmp_textures_mask;
        *out_eff_mask = eff;
        if (eff == 0u) return false;
        for (uint32_t s = 0; s < GCN_MAX_TEX_BINDINGS; ++s) {
            if ((eff & (1ULL << s)) == 0u) continue;
            uint8_t want_op = c_func[s] & 7u;
            uint8_t cur_op = ((inp.tex_cmp_mask >> s) & 1ULL) ? (inp.tex_cmp_func[s] & 7u) : 3u;
            if (want_op != cur_op) return true;
        }
        return false;
    };
    uint64_t vs_eff_cmp = 0u, ps_eff_cmp = 0u;
    bool vs_cmp_chg = cmp_cfg_changed(vs, vs_in, vs_cmp_mask, vs_cmp_func, &vs_eff_cmp);
    bool ps_cmp_chg = cmp_cfg_changed(ps, ps_in, ps_cmp_mask, ps_cmp_func, &ps_eff_cmp);
    if (vs_u_mask != vs_in.tex_uint_mask || vs_s_mask != vs_in.tex_sint_mask ||
        vs_1d_mask != vs_in.tex_1d_mask || vs_3d_mask != vs_in.tex_3d_mask ||
        vs_cube_mask != vs_in.tex_cube_mask || vs_dref_mask != vs_in.tex_dref_mask || vs_cmp_chg) {
        vs_in.tex_uint_mask = vs_u_mask;
        vs_in.tex_sint_mask = vs_s_mask;
        vs_in.tex_1d_mask = vs_1d_mask;
        vs_in.tex_3d_mask = vs_3d_mask;
        vs_in.tex_cube_mask = vs_cube_mask;
        vs_in.tex_dref_mask = vs_dref_mask;
        if (vs_eff_cmp != 0u) {
            vs_in.tex_cmp_mask |= vs_eff_cmp;
            for (uint32_t s = 0; s < GCN_MAX_TEX_BINDINGS; ++s) {
                if ((vs_eff_cmp & (1ULL << s)) != 0u) vs_in.tex_cmp_func[s] = vs_cmp_func[s];
            }
        }
        CachedShader *vs_spec = get_or_compile_gfx_shader(vc, vs_in, &vs_hash, vs_meta);
        if (!vs_spec) { vc->stats.draws_skipped++; diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_SHADER_FAIL); return; }
        vs = vs_spec;
    }
    if (ps_u_mask != ps_in.tex_uint_mask || ps_s_mask != ps_in.tex_sint_mask ||
        ps_1d_mask != ps_in.tex_1d_mask || ps_3d_mask != ps_in.tex_3d_mask ||
        ps_cube_mask != ps_in.tex_cube_mask || ps_dref_mask != ps_in.tex_dref_mask || ps_cmp_chg) {
        ps_in.tex_uint_mask = ps_u_mask;
        ps_in.tex_sint_mask = ps_s_mask;
        ps_in.tex_1d_mask = ps_1d_mask;
        ps_in.tex_3d_mask = ps_3d_mask;
        ps_in.tex_cube_mask = ps_cube_mask;
        ps_in.tex_dref_mask = ps_dref_mask;
        if (ps_eff_cmp != 0u) {
            ps_in.tex_cmp_mask |= ps_eff_cmp;
            for (uint32_t s = 0; s < GCN_MAX_TEX_BINDINGS; ++s) {
                if ((ps_eff_cmp & (1ULL << s)) != 0u) ps_in.tex_cmp_func[s] = ps_cmp_func[s];
            }
        }
        CachedShader *ps_spec = get_or_compile_gfx_shader(vc, ps_in, &ps_hash, ps_meta);
        if (!ps_spec) { vc->stats.draws_skipped++; diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_SHADER_FAIL); return; }
        ps = ps_spec;
    }

    GfxPipelineKey key{};
    key.vs_hash = vs_hash;
    key.ps_hash = ps_hash;
    key.color_att_count = color_att_count;
    for (uint32_t s = 0; s < color_att_count; ++s) {
        key.rt_formats[s] = rts[s] ? static_cast<uint32_t>(rts[s]->image.format)
                                   : static_cast<uint32_t>(VK_FORMAT_UNDEFINED);
        key.cb_blends[s] = (rts[s] && (draw->cb_blend[s] & (1u << 30)) != 0u) ? draw->cb_blend[s] : 0u;
    }
    key.cb_target_mask = eff_target_mask;
    key.depth_format = has_depth ? static_cast<uint32_t>(depth_fmt) : 0u;
    key.depth_state = depth_state;
    key.has_stencil = (dt && dt->has_stencil) ? 1u : 0u;
    if (dt && dt->has_stencil) {
        uint32_t st_en = (draw->db_depth_control & 1u) ? 1u : 0u;
        uint32_t bf_en = (draw->db_depth_control & (1u << 7)) ? 1u : 0u;
        uint32_t st_func = (draw->db_depth_control >> 8) & 0x7u;
        uint32_t st_func_bf = (draw->db_depth_control >> 20) & 0x7u;
        key.stencil_state = st_en | (bf_en << 1) | (st_func << 2) | (st_func_bf << 5);
        key.stencil_ops = draw->db_stencil_control & 0xFFFFFFu;
    }
    key.rast_flags = 0u;
    if (draw->pa_cl_clip_cntl_valid && (draw->pa_cl_clip_cntl & ((1u << 26) | (1u << 27))) != 0u) {
        key.rast_flags |= (1u << 0); /* depthClamp */
    }
    if ((draw->pa_su_sc_mode_cntl & ((1u << 11) | (1u << 12))) != 0u) {
        key.rast_flags |= (1u << 1); /* depthBias */
    }
    if ((draw->db_alpha_to_mask & 1u) != 0u) {
        key.rast_flags |= (1u << 2); /* alphaToCoverage */
    }
    key.prim_type = draw->prim_type;
    bool is_strip_or_fan = (!want_rect_gs && (draw->prim_type == 0x03u || draw->prim_type == 0x05u || draw->prim_type == 0x06u));
    key.prim_restart = (draw->prim_restart_en && is_strip_or_fan) ? 1u : 0u;
    key.use_rect_gs = want_rect_gs ? 1u : 0u;
    key.cull_state = want_rect_gs ? 0u : (draw->pa_su_sc_mode_cntl & 0x7u);
    {
        uint32_t eff_cm = key.cull_state & 0x3u;
        if (eff_cm == 0u) vc->stats.cull_none_draws++;
        else if (eff_cm == 1u) vc->stats.cull_front_draws++;
        else if (eff_cm == 2u) vc->stats.cull_back_draws++;
    }

    VkPipeline pipe = get_or_create_gfx_pipeline(vc, vs, ps, gs_mod, key);
    if (pipe == VK_NULL_HANDLE) { vc->stats.draws_skipped++; diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_PIPELINE_FAIL); return; }

    /* Flush proactively if descriptor pool is near capacity or ring/scratch is > 75% full. */
    if (vc->frame_sets_used >= (VideoCore::kFrameMaxDescSets - 16u) ||
        vc->frame_upload_off > ((VideoCore::kFrameUploadBytes * 3u) / 4u) ||
        vc->unaligned_scratch_off > ((VideoCore::kUnalignedScratchBytes * 3u) / 4u) ||
        vc->indirect_scratch_off + 32u > VideoCore::kIndirectScratchBytes) {
        flush_frame_locked(vc);
        if (vc->device_lost) return;
    }

    /* Resolve indirect/direct draw arguments before collecting pending SSBOs/IB. When the indirect
     * args live in a GPU-dirty buffer, record vkCmdDraw*Indirect directly on the GPU. */
    uint32_t eff_index_count = draw->index_count;
    uint32_t eff_instance_count = draw->instance_count;
    uint32_t eff_first_index = draw->first_index;
    int32_t eff_vertex_offset = draw->vertex_offset;
    uint32_t eff_first_instance = draw->first_instance;
    bool gpu_indirect_draw = false;
    if ((draw->kind == PM4_DRAW_INDEX_INDIRECT || draw->kind == PM4_DRAW_INDIRECT) &&
        draw->indirect_addr >= 0x10000ULL) {
        size_t ind_bytes = (draw->kind == PM4_DRAW_INDEX_INDIRECT) ? 20u : 16u;
        CachedGuestBuffer *igb = nullptr;
        uint64_t igb_addr = 0u;
        if (find_gpu_dirty_buf_for_range(vc, draw->indirect_addr, ind_bytes, &igb, &igb_addr, true) &&
            ((draw->indirect_addr - igb_addr) & 3u) == 0u) {
            gpu_indirect_draw = true;
            eff_index_count = 1u;
            eff_instance_count = 1u;
        }
    }
    if (eff_index_count == 0u || eff_instance_count == 0u) {
        vc->stats.draws_skipped++;
        return;
    }
    if (eff_index_count > 4194304u || eff_instance_count > 65536u ||
        static_cast<uint64_t>(eff_index_count) * eff_instance_count > 16777216ULL) {
        vc->stats.indirect_clamps++;
        if (vc->last_clamp_msg[0] == '\0') {
            std::snprintf(vc->last_clamp_msg, sizeof(vc->last_clamp_msg),
                          "%s draw (idx=%u inst=%u) vs=0x%llx ps=0x%llx ind=0x%llx",
                          (draw->kind == PM4_DRAW_INDEX_INDIRECT) ? "indirect" : "direct",
                          eff_index_count, eff_instance_count,
                          (unsigned long long)key.vs_hash, (unsigned long long)key.ps_hash,
                          (unsigned long long)draw->indirect_addr);
        }
        if (vc->indirect_clamp_logs++ < 16u) {
            LOG_WARN_MSG(LOG_CAT_VK,
                         "Skipping absurd %s draw (idx=%u inst=%u) vs=0x%llx ps=0x%llx ind=0x%llx",
                         (draw->kind == PM4_DRAW_INDEX_INDIRECT) ? "indirect" : "direct",
                         eff_index_count, eff_instance_count,
                         (unsigned long long)key.vs_hash, (unsigned long long)key.ps_hash,
                         (unsigned long long)draw->indirect_addr);
        }
        vc->stats.draws_skipped++;
        return;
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

    auto probe_mapped_ptr_size = [&](uint64_t ptr_addr, size_t max_probe = 16384u) -> size_t {
        if (ptr_addr < 0x10000ULL) return 0u;
        if (!vc->is_mapped_fn) return std::min<size_t>(4096u, max_probe);
        static const size_t k_probes[] = { 16384u, 4096u, 1024u, 256u, 64u };
        for (size_t p : k_probes) {
            if (p > max_probe) continue;
            if (vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(ptr_addr), p)) {
                return p;
            }
        }
        return 64u;
    };

    auto collect_stage_ssbos = [&](const CachedShader *sh, const uint32_t ud[16],
                                   uint32_t base_slot, uint64_t stage_code_addr) {
        for (uint32_t slot = base_slot; slot < base_slot + GCN_STAGE_MAX_SSBOS && slot < GCN_MAX_SSBO_BINDINGS; ++slot) {
            if ((sh->used_buffers_mask & (1u << slot)) == 0u) continue;
            uint32_t dw[4]{};
            uint64_t addr = 0;
            size_t sz = 0;
            if (sh->buf_origin[slot].ind_depth == 3u) {
                addr = stage_code_addr + sh->buf_origin[slot].off0_bytes;
                sz = probe_mapped_ptr_size(addr, 4096u);
            } else if (sh->buf_is_ptr[slot]) {
                if (!resolve_ptr_origin_addr(vc, ud, sh->buf_origin[slot], &addr)) continue;
                sz = probe_mapped_ptr_size(addr, 16384u);
            } else {
                if (!read_desc_origin_words(vc, ud, sh->buf_origin[slot], 4u, dw)) continue;
                addr = decode_vsharp_addr(vc, dw);
                uint32_t stride = (dw[1] >> 16) & 0x3FFFu;
                uint32_t num_rec = dw[2];
                if (stride > 0u) {
                    sz = (num_rec > 0u) ? (static_cast<size_t>(stride) * num_rec) : static_cast<size_t>(stride);
                } else {
                    sz = static_cast<size_t>(num_rec);
                }
                if (sz < 16u && num_rec > 0u) sz = 16u;
                if (sz > (64ULL * 1024ULL * 1024ULL)) sz = 64ULL * 1024ULL * 1024ULL;
            }
            if (pending_cnt < (GCN_MAX_SSBO_BINDINGS + 1u)) {
                pending[pending_cnt++] = { addr, sz, false, slot };
            }
        }
    };
    collect_stage_ssbos(vs, draw->vs.user_data, GCN_VS_SSBO_BASE, draw->vs.code_addr);
    collect_stage_ssbos(ps, draw->ps.user_data, GCN_PS_SSBO_BASE, draw->ps.code_addr);

    bool need_index_buf = ((draw->kind == PM4_DRAW_INDEX_2 || draw->kind == PM4_DRAW_INDEX_INDIRECT) &&
                           draw->index_addr != 0u);
    VkIndexType vk_idx_type = (draw->index_type == 1u) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (need_index_buf && pending_cnt < (GCN_MAX_SSBO_BINDINGS + 1u)) {
        size_t elem_sz = (vk_idx_type == VK_INDEX_TYPE_UINT32) ? 4u : 2u;
        size_t idx_bytes = 0u;
        if (gpu_indirect_draw) {
            if (draw->index_buffer_size > 0u) {
                idx_bytes = std::min<size_t>(static_cast<size_t>(draw->index_buffer_size), 64ULL * 1024ULL * 1024ULL);
            } else if (!vc->is_mapped_fn) {
                idx_bytes = 65536u;
            } else {
                static const size_t k_ib_probes[] = { 4194304u, 1048576u, 262144u, 65536u, 16384u, 4096u, 1024u, 256u, 64u };
                idx_bytes = 64u;
                for (size_t p : k_ib_probes) {
                    if (vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(draw->index_addr), p)) {
                        idx_bytes = p;
                        break;
                    }
                }
            }
        } else {
            idx_bytes = static_cast<size_t>(eff_index_count ? eff_index_count : 1u) * elem_sz;
            if (eff_first_index > 0u) {
                idx_bytes += static_cast<size_t>(eff_first_index) * elem_sz;
            }
        }
        pending[pending_cnt++] = { draw->index_addr, idx_bytes, true, 0u };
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

    /* Pass 1: Large buffers (>= 64 KiB) via persistent sorted VMA cache with sub-slice reuse,
     * large_slabs index, 2 MiB slab alignment/growth (for mapped buffers >= 64 KiB), and LRU eviction. */
    constexpr uint64_t kSlabMinBytes = VideoCore::kLargeBufCacheThreshold;
    constexpr uint64_t kSlabAlign = 2ULL * 1024ULL * 1024ULL;
    constexpr size_t kMaxSlabBytes = 32ULL * 1024ULL * 1024ULL;
    uint64_t cur_draw_seq = ++vc->draw_seq;
    uint64_t ssbo_align = vc->vk->caps.min_ssbo_offset_align ? vc->vk->caps.min_ssbo_offset_align : 256u;
    for (uint32_t i = 0; i < pending_cnt; ++i) {
        const PendingBuf &pb = pending[i];
        if (pb.byte_sz < VideoCore::kLargeBufCacheThreshold) continue;
        if (pb.addr < 0x10000ULL || pb.byte_sz == 0u || pb.byte_sz > (64ULL * 1024ULL * 1024ULL)) continue;
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(pb.addr), pb.byte_sz)) {
            continue;
        }
        const uint8_t *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(pb.addr));
        size_t req_align = pb.is_index ? ((vk_idx_type == VK_INDEX_TYPE_UINT32) ? 4u : 2u) : static_cast<size_t>(ssbo_align);
        size_t bind_sz = pb.is_index
            ? ((pb.byte_sz + req_align - 1u) & ~(req_align - 1u))
            : std::max<size_t>(4u, (pb.byte_sz + 3u) & ~size_t(3u));
        size_t padded_sz = std::max<size_t>(16u, (bind_sz + 15u) & ~size_t(15u));
        uint64_t sub_h = hash_guest_tex_sample(src, pb.byte_sz);

        auto try_bind_subslice = [&](uint64_t gb_addr, CachedGuestBuffer &gb) -> bool {
            if (pb.addr < gb_addr) return false;
            uint64_t rel_off = pb.addr - gb_addr;
            if (rel_off + pb.byte_sz > gb.byte_sz) return false;
            if ((rel_off % req_align) != 0u) {
                if (gb.gpu_dirty && rel_off + pb.byte_sz <= gb.buf.size &&
                    sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) {
                    VkBuffer cbuf = VK_NULL_HANDLE;
                    VkDeviceSize coff = 0u, csz = 0u;
                    if (vc_copy_unaligned_dirty_subslice(vc, gb, rel_off, pb.byte_sz, req_align,
                                                         bind_sz, &cbuf, &coff, &csz)) {
                        gb.last_used_seq = cur_draw_seq;
                        vc->stats.buffer_cache_hits++;
                        vc->stats.buffer_subslice_hits++;
                        assign_resolved(pb, cbuf, coff, csz);
                        return true;
                    }
                }
                return false;
            }
            if (rel_off + bind_sz > gb.buf.size) {
                return false;
            }
            const uint8_t *gb_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(gb_addr));
            if (gb.gpu_dirty && sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) {
                gb.last_used_flush = vc->stats.frame_flushes;
                gb.last_used_seq = cur_draw_seq;
                vc->stats.buffer_cache_hits++;
                vc->stats.buffer_subslice_hits++;
                assign_resolved(pb, gb.buf.buffer, rel_off, bind_sz);
                return true;
            }
            if (gb.last_validated_flush != vc->stats.frame_flushes) {
                uint64_t parent_h = hash_guest_tex_sample(gb_src, gb.byte_sz);
                if (parent_h != gb.data_hash) {
                    if (gb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
                        flush_frame_locked(vc);
                    }
                    size_t parent_pad = std::min<size_t>(static_cast<size_t>(gb.buf.size),
                                                         (gb.byte_sz + 15u) & ~size_t(15u));
                    if (!upload_vma_buf_padded(vc->vma, &gb.buf, gb_src, gb.byte_sz, parent_pad)) {
                        return false;
                    }
                    gb.data_hash = parent_h;
                    gb.sub_hashes.clear();
                    vc->stats.buffer_cache_misses++;
                }
                gb.last_validated_flush = vc->stats.frame_flushes;
            }
            uint64_t skey = pb.addr ^ (static_cast<uint64_t>(pb.byte_sz) << 40);
            if (gb.sub_hashes.size() > 4096u) {
                gb.sub_hashes.clear();
            }
            auto sit = gb.sub_hashes.find(skey);
            if (sit == gb.sub_hashes.end()) {
                gb.sub_hashes.emplace(skey, sub_h);
            } else if (sit->second != sub_h) {
                if (gb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
                    flush_frame_locked(vc);
                }
                if (gb.buf.mapped) {
                    std::memcpy(static_cast<uint8_t *>(gb.buf.mapped) + rel_off, src, pb.byte_sz);
                    mlb_vma_flush_buffer(vc->vma, &gb.buf, rel_off, pb.byte_sz);
                    PROF_ADD_MEM_TRANSFER(pb.byte_sz);
                } else {
                    size_t parent_pad = std::min<size_t>(static_cast<size_t>(gb.buf.size),
                                                         (gb.byte_sz + 15u) & ~size_t(15u));
                    if (!upload_vma_buf_padded(vc->vma, &gb.buf, gb_src, gb.byte_sz, parent_pad)) {
                        return false;
                    }
                }
                sit->second = sub_h;
            }
            gb.last_used_flush = vc->stats.frame_flushes;
            gb.last_used_seq = cur_draw_seq;
            vc->stats.buffer_cache_hits++;
            vc->stats.buffer_subslice_hits++;
            assign_resolved(pb, gb.buf.buffer, rel_off, bind_sz);
            return true;
        };

        /* A) Exact-address lookup */
        auto git = vc->guest_bufs.find(pb.addr);
        if (git != vc->guest_bufs.end()) {
            CachedGuestBuffer &gb = git->second;
            if (gb.buf.size >= bind_sz && gb.byte_sz >= pb.byte_sz) {
                if (gb.gpu_dirty && sync_gpu_dirty_if_cpu_modified(vc, pb.addr, gb)) {
                    gb.last_used_flush = vc->stats.frame_flushes;
                    gb.last_used_seq = cur_draw_seq;
                    vc->stats.buffer_cache_hits++;
                    assign_resolved(pb, gb.buf.buffer, 0u, bind_sz);
                    continue;
                }
                if (gb.byte_sz == pb.byte_sz && gb.data_hash == sub_h) {
                    gb.last_used_flush = vc->stats.frame_flushes;
                    gb.last_validated_flush = vc->stats.frame_flushes;
                    gb.last_used_seq = cur_draw_seq;
                    vc->stats.buffer_cache_hits++;
                    assign_resolved(pb, gb.buf.buffer, 0u, bind_sz);
                    continue;
                }
                if (gb.byte_sz == pb.byte_sz) {
                    if (gb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
                        flush_frame_locked(vc);
                    }
                    size_t up_pad = std::min<size_t>(static_cast<size_t>(gb.buf.size), padded_sz);
                    if (!upload_vma_buf_padded(vc->vma, &gb.buf, src, pb.byte_sz, up_pad)) {
                        continue;
                    }
                    gb.data_hash = sub_h;
                    gb.sub_hashes.clear();
                    gb.last_used_flush = vc->stats.frame_flushes;
                    gb.last_validated_flush = vc->stats.frame_flushes;
                    gb.last_used_seq = cur_draw_seq;
                    vc->stats.buffer_cache_misses++;
                    assign_resolved(pb, gb.buf.buffer, 0u, bind_sz);
                    continue;
                }
                if (try_bind_subslice(pb.addr, gb)) {
                    continue;
                }
            } else {
                /* Entry exists at pb.addr but needs to grow */
                VkBufferUsageFlags gusage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                if (gb.gpu_dirty && sync_gpu_dirty_if_cpu_modified(vc, pb.addr, gb)) {
                    if (vc_grow_gpu_dirty_buf(vc, gb, src, pb.byte_sz, padded_sz, gusage)) {
                        gb.last_used_flush = vc->stats.frame_flushes;
                        gb.last_used_seq = cur_draw_seq;
                        if (pb.byte_sz >= kSlabMinBytes) {
                            vc->large_slabs[pb.addr] = pb.addr + pb.byte_sz;
                        } else {
                            vc->large_slabs.erase(pb.addr);
                        }
                        vc->stats.buffer_cache_hits++;
                        assign_resolved(pb, gb.buf.buffer, 0u, bind_sz);
                        continue;
                    }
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
                    if (!mlb_vma_create_buffer(vc->vma, padded_sz, gusage,
                                               VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                        vc->large_slabs.erase(pb.addr);
                        vc->guest_bufs.erase(git);
                        continue;
                    }
                    gb.buf = nb;
                    vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
                }
                if (!upload_vma_buf_padded(vc->vma, &gb.buf, src, pb.byte_sz, padded_sz)) {
                    continue;
                }
                gb.byte_sz = pb.byte_sz;
                gb.data_hash = sub_h;
                gb.sub_hashes.clear();
                gb.last_used_flush = vc->stats.frame_flushes;
                gb.last_validated_flush = vc->stats.frame_flushes;
                gb.last_used_seq = cur_draw_seq;
                if (pb.byte_sz >= kSlabMinBytes) {
                    vc->large_slabs[pb.addr] = pb.addr + pb.byte_sz;
                } else {
                    vc->large_slabs.erase(pb.addr);
                }
                vc->stats.buffer_cache_misses++;
                assign_resolved(pb, gb.buf.buffer, 0u, bind_sz);
                continue;
            }
        }

        /* B) Containing parent-buffer sub-slice lookup:
         *    1. Prefer any inner gpu_dirty entry in guest_bufs (up to 8 back) so a stale outer slab
         *       never shadows a compute-written sub-buffer.
         *    2. Search large_slabs index so small clean entries never hide a containing slab.
         *    3. Fall back to walking backwards up to 4 non-dirty entries in guest_bufs. */
        bool resolved = false;
        {
            auto pit = vc->guest_bufs.upper_bound(pb.addr);
            for (int back = 0; back < 8 && pit != vc->guest_bufs.begin(); ++back) {
                --pit;
                if (pit->second.gpu_dirty && try_bind_subslice(pit->first, pit->second)) {
                    resolved = true;
                    break;
                }
            }
        }
        if (!resolved) {
            auto lit = vc->large_slabs.upper_bound(pb.addr);
            for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
                --lit;
                if (pb.addr >= lit->first && pb.addr + pb.byte_sz <= lit->second) {
                    auto g = vc->guest_bufs.find(lit->first);
                    if (g != vc->guest_bufs.end() && try_bind_subslice(lit->first, g->second)) {
                        resolved = true;
                        break;
                    }
                }
            }
        }
        if (!resolved) {
            auto pit = vc->guest_bufs.upper_bound(pb.addr);
            for (int back = 0; back < 4 && pit != vc->guest_bufs.begin(); ++back) {
                --pit;
                if (!pit->second.gpu_dirty && try_bind_subslice(pit->first, pit->second)) {
                    resolved = true;
                    break;
                }
            }
        }
        if (resolved) continue;

        /* C) Cache miss — allocate new entry (with clean-range-clamped 2 MiB slab expansion / in-place growth) + LRU eviction */
        auto compute_clean_slab_bounds = [&](uint64_t s0, uint64_t s1, uint64_t *out_lo, uint64_t *out_hi) -> bool {
            uint64_t pb_lo = pb.addr;
            uint64_t pb_hi = pb.addr + bind_sz;
            uint64_t clean_lo = s0;
            uint64_t clean_hi = s1;
            auto clamp_dirty = [&](uint64_t k, uint64_t e) -> bool {
                if (k >= s1 || e <= s0) return true;
                if (k < pb_hi && e > pb_lo) return false;
                if (e <= pb_lo) {
                    uint64_t adj = (e + req_align - 1ULL) & ~(static_cast<uint64_t>(req_align) - 1ULL);
                    if (adj > clean_lo) clean_lo = adj;
                } else if (k >= pb_hi) {
                    uint64_t pg = k & ~4095ULL;
                    uint64_t adj = (pg >= pb_hi) ? pg : k;
                    if (adj < clean_hi) clean_hi = adj;
                }
                return true;
            };
            auto lit = vc->large_slabs.upper_bound(s0);
            for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
                --lit;
                if (lit->second <= s0) break;
                auto g = vc->guest_bufs.find(lit->first);
                if (g != vc->guest_bufs.end() && g->second.gpu_dirty) {
                    if (!clamp_dirty(lit->first, lit->second)) return false;
                }
            }
            for (auto fl = vc->large_slabs.lower_bound(s0); fl != vc->large_slabs.end() && fl->first < s1; ++fl) {
                auto g = vc->guest_bufs.find(fl->first);
                if (g != vc->guest_bufs.end() && g->second.gpu_dirty) {
                    if (!clamp_dirty(fl->first, fl->second)) return false;
                }
            }
            auto it_lo = vc->guest_bufs.upper_bound(s0);
            for (int back = 0; back < 16 && it_lo != vc->guest_bufs.begin(); ++back) {
                --it_lo;
                if (it_lo->second.gpu_dirty && !clamp_dirty(it_lo->first, it_lo->first + it_lo->second.byte_sz)) {
                    return false;
                }
            }
            for (auto fg = vc->guest_bufs.lower_bound(s0); fg != vc->guest_bufs.end() && fg->first < s1; ++fg) {
                if (fg->second.gpu_dirty && !clamp_dirty(fg->first, fg->first + fg->second.byte_sz)) {
                    return false;
                }
            }
            if (clean_lo > pb_lo || clean_hi < pb_hi || clean_hi <= clean_lo) return false;
            if ((pb_lo - clean_lo) % req_align != 0u || (clean_hi - clean_lo) > kMaxSlabBytes) return false;
            *out_lo = clean_lo;
            *out_hi = clean_hi;
            return true;
        };
        uint64_t alloc_addr = pb.addr;
        size_t alloc_byte_sz = pb.byte_sz;
        size_t alloc_padded_sz = padded_sz;
        if (vc->is_mapped_fn != nullptr && bind_sz >= kSlabMinBytes && (pb.addr % req_align) == 0u) {
            uint64_t s1 = (pb.addr + bind_sz + kSlabAlign - 1ULL) & ~(kSlabAlign - 1ULL);
            bool expanded = false;
            /* Prefer growing a partially-overlapping clean slab in-place; clamp away from gpu_dirty entries. */
            auto olit = vc->large_slabs.upper_bound(pb.addr);
            for (int back = 0; back < 4 && olit != vc->large_slabs.begin(); ++back) {
                --olit;
                if (olit->first <= pb.addr && olit->second > pb.addr &&
                    s1 > olit->first && (s1 - olit->first) <= kMaxSlabBytes &&
                    ((pb.addr - olit->first) % req_align) == 0u) {
                    auto og = vc->guest_bufs.find(olit->first);
                    if (og != vc->guest_bufs.end() && og->second.gpu_dirty) continue;
                    uint64_t clo = 0u, chi = 0u;
                    if (compute_clean_slab_bounds(olit->first, s1, &clo, &chi) &&
                        clo == olit->first && chi > pb.addr + bind_sz &&
                        vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(clo),
                                         static_cast<size_t>(chi - clo))) {
                        alloc_addr = clo;
                        alloc_byte_sz = static_cast<size_t>(chi - clo);
                        alloc_padded_sz = alloc_byte_sz;
                        expanded = true;
                        break;
                    }
                }
            }
            if (!expanded) {
                uint64_t s0 = pb.addr & ~(kSlabAlign - 1ULL);
                uint64_t clo = 0u, chi = 0u;
                if (s1 > s0 && (s1 - s0) <= kMaxSlabBytes && ((pb.addr - s0) % req_align) == 0u &&
                    compute_clean_slab_bounds(s0, s1, &clo, &chi) &&
                    (chi - clo) > bind_sz &&
                    vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(clo), static_cast<size_t>(chi - clo))) {
                    alloc_addr = clo;
                    alloc_byte_sz = static_cast<size_t>(chi - clo);
                    alloc_padded_sz = alloc_byte_sz;
                } else if (s1 > pb.addr && (s1 - pb.addr) <= kMaxSlabBytes &&
                           compute_clean_slab_bounds(pb.addr, s1, &clo, &chi) &&
                           clo == pb.addr && (chi - clo) > bind_sz &&
                           vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(clo),
                                            static_cast<size_t>(chi - clo))) {
                    alloc_addr = clo;
                    alloc_byte_sz = static_cast<size_t>(chi - clo);
                    alloc_padded_sz = alloc_byte_sz;
                }
            }
        }

        /* Handle collision if alloc_addr already exists in guest_bufs (grow in-place if safe). */
        auto existing = vc->guest_bufs.find(alloc_addr);
        if (existing != vc->guest_bufs.end()) {
            if (existing->second.last_used_seq == cur_draw_seq ||
                (existing->second.gpu_dirty && (alloc_addr != pb.addr || alloc_byte_sz != pb.byte_sz))) {
                alloc_addr = pb.addr;
                alloc_byte_sz = pb.byte_sz;
                alloc_padded_sz = padded_sz;
                existing = vc->guest_bufs.end();
            } else if (existing->second.byte_sz < alloc_byte_sz) {
                CachedGuestBuffer &egb = existing->second;
                const uint8_t *alloc_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(alloc_addr));
                VkBufferUsageFlags gusage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                if (alloc_addr == pb.addr && alloc_byte_sz <= (2ULL * 1024ULL * 1024ULL) &&
                    egb.gpu_dirty &&
                    (egb.last_used_flush + 4u >= vc->stats.frame_flushes) &&
                    sync_gpu_dirty_if_cpu_modified(vc, alloc_addr, egb, true)) {
                    if (vc_grow_gpu_dirty_buf(vc, egb, alloc_src, alloc_byte_sz, alloc_padded_sz, gusage)) {
                        egb.last_used_flush = vc->stats.frame_flushes;
                        egb.last_used_seq = cur_draw_seq;
                        if (alloc_byte_sz >= kSlabMinBytes) {
                            vc->large_slabs[alloc_addr] = alloc_addr + alloc_byte_sz;
                        } else {
                            vc->large_slabs.erase(alloc_addr);
                        }
                        vc->stats.buffer_cache_hits++;
                        assign_resolved(pb, egb.buf.buffer, pb.addr - alloc_addr, bind_sz);
                        continue;
                    }
                }
                if (egb.last_used_flush == vc->stats.frame_flushes && vc->frame_recording) {
                    flush_frame_locked(vc);
                }
                size_t old_sz = static_cast<size_t>(egb.buf.size);
                mlb_vma_destroy_buffer(vc->vma, &egb.buf);
                vc->guest_buf_cache_bytes = (vc->guest_buf_cache_bytes >= old_sz)
                    ? (vc->guest_buf_cache_bytes - old_sz) : 0u;
                vc->large_slabs.erase(alloc_addr);

                evict_guest_bufs_locked(vc, alloc_padded_sz, cur_draw_seq, alloc_addr);
                MlbVmaBuffer nb{};
                if (!mlb_vma_create_buffer(vc->vma, alloc_padded_sz, gusage,
                                           VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
                    vc->guest_bufs.erase(existing);
                    continue;
                }
                if (!upload_vma_buf_padded(vc->vma, &nb, alloc_src, alloc_byte_sz, alloc_padded_sz)) {
                    mlb_vma_destroy_buffer(vc->vma, &nb);
                    vc->guest_bufs.erase(existing);
                    continue;
                }
                vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
                egb.buf = nb;
                egb.byte_sz = alloc_byte_sz;
                egb.gpu_dirty = false;
                egb.data_hash = hash_guest_tex_sample(alloc_src, alloc_byte_sz);
                egb.sub_hashes.clear();
                egb.last_used_flush = vc->stats.frame_flushes;
                egb.last_validated_flush = vc->stats.frame_flushes;
                egb.last_used_seq = cur_draw_seq;
                if (alloc_addr != pb.addr || alloc_byte_sz != pb.byte_sz) {
                    uint64_t skey = pb.addr ^ (static_cast<uint64_t>(pb.byte_sz) << 40);
                    egb.sub_hashes.emplace(skey, sub_h);
                }
                if (alloc_byte_sz >= kSlabMinBytes) {
                    vc->large_slabs[alloc_addr] = alloc_addr + alloc_byte_sz;
                }
                vc->stats.buffer_cache_misses++;
                assign_resolved(pb, egb.buf.buffer, pb.addr - alloc_addr, bind_sz);
                continue;
            } else {
                alloc_addr = pb.addr;
                alloc_byte_sz = pb.byte_sz;
                alloc_padded_sz = padded_sz;
            }
        }

        evict_guest_bufs_locked(vc, alloc_padded_sz, cur_draw_seq);
        MlbVmaBuffer nb{};
        if (!mlb_vma_create_buffer(vc->vma, alloc_padded_sz,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   VMA_BUF_HOST_VISIBLE_SEQ_WRITE, &nb)) {
            continue;
        }
        const uint8_t *alloc_src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(alloc_addr));
        if (!upload_vma_buf_padded(vc->vma, &nb, alloc_src, alloc_byte_sz, alloc_padded_sz)) {
            mlb_vma_destroy_buffer(vc->vma, &nb);
            continue;
        }
        uint64_t alloc_h = (alloc_addr == pb.addr && alloc_byte_sz == pb.byte_sz)
            ? sub_h : hash_guest_tex_sample(alloc_src, alloc_byte_sz);
        vc->guest_buf_cache_bytes += static_cast<size_t>(nb.size);
        CachedGuestBuffer entry{};
        entry.buf = nb;
        entry.byte_sz = alloc_byte_sz;
        entry.data_hash = alloc_h;
        entry.last_used_flush = vc->stats.frame_flushes;
        entry.last_validated_flush = vc->stats.frame_flushes;
        entry.last_used_seq = cur_draw_seq;
        if (alloc_addr != pb.addr || alloc_byte_sz != pb.byte_sz) {
            uint64_t skey = pb.addr ^ (static_cast<uint64_t>(pb.byte_sz) << 40);
            entry.sub_hashes.emplace(skey, sub_h);
        }
        auto [ins, inserted] = vc->guest_bufs.emplace(alloc_addr, std::move(entry));
        if (!inserted) {
            size_t old_sz = static_cast<size_t>(ins->second.buf.size);
            mlb_vma_destroy_buffer(vc->vma, &ins->second.buf);
            vc->guest_buf_cache_bytes = (vc->guest_buf_cache_bytes >= old_sz)
                ? (vc->guest_buf_cache_bytes - old_sz) : 0u;
            ins->second = std::move(entry);
        }
        if (alloc_byte_sz >= kSlabMinBytes) {
            vc->large_slabs[alloc_addr] = alloc_addr + alloc_byte_sz;
        } else {
            vc->large_slabs.erase(alloc_addr);
        }
        vc->stats.buffer_cache_misses++;
        assign_resolved(pb, ins->second.buf.buffer, pb.addr - alloc_addr, bind_sz);
    }

    /* Pass 2: Small buffers (< 64 KiB). Preserve GPU-dirty compute outputs in guest_bufs first;
     * otherwise upload via per-frame ring upload buffer with deduplication. */
    for (uint32_t i = 0; i < pending_cnt; ++i) {
        const PendingBuf &pb = pending[i];
        if (pb.byte_sz >= VideoCore::kLargeBufCacheThreshold) continue;
        if (pb.addr < 0x10000ULL || pb.byte_sz == 0u || pb.byte_sz > (64ULL * 1024ULL * 1024ULL)) continue;
        if (vc->is_mapped_fn && !vc->is_mapped_fn(vc->is_mapped_ctx, static_cast<uintptr_t>(pb.addr), pb.byte_sz)) {
            continue;
        }
        size_t req_align = pb.is_index ? ((vk_idx_type == VK_INDEX_TYPE_UINT32) ? 4u : 2u) : static_cast<size_t>(ssbo_align);
        size_t bind_sz_small = pb.is_index
            ? ((pb.byte_sz + req_align - 1u) & ~(req_align - 1u))
            : std::max<size_t>(16u, (pb.byte_sz + 15u) & ~size_t(15u));
        bool hit_gpu_dirty = false;
        auto try_bind_small_gpu_dirty = [&](uint64_t gb_addr, CachedGuestBuffer &gb) -> bool {
            if (!gb.gpu_dirty || pb.addr < gb_addr) return false;
            uint64_t rel_off = pb.addr - gb_addr;
            if (rel_off + pb.byte_sz > gb.byte_sz || rel_off + pb.byte_sz > gb.buf.size) {
                return false;
            }
            if (!sync_gpu_dirty_if_cpu_modified(vc, gb_addr, gb)) return false;
            if ((rel_off % req_align) != 0u || rel_off + bind_sz_small > gb.buf.size) {
                VkBuffer cbuf = VK_NULL_HANDLE;
                VkDeviceSize coff = 0u, csz = 0u;
                if (vc_copy_unaligned_dirty_subslice(vc, gb, rel_off, pb.byte_sz, req_align,
                                                     bind_sz_small, &cbuf, &coff, &csz)) {
                    gb.last_used_seq = cur_draw_seq;
                    vc->stats.buffer_cache_hits++;
                    vc->stats.buffer_subslice_hits++;
                    assign_resolved(pb, cbuf, coff, csz);
                    return true;
                }
                return false;
            }
            gb.last_used_flush = vc->stats.frame_flushes;
            gb.last_used_seq = cur_draw_seq;
            vc->stats.buffer_cache_hits++;
            if (rel_off != 0u) vc->stats.buffer_subslice_hits++;
            assign_resolved(pb, gb.buf.buffer, rel_off, bind_sz_small);
            return true;
        };
        auto git_s = vc->guest_bufs.find(pb.addr);
        if (git_s != vc->guest_bufs.end() && try_bind_small_gpu_dirty(pb.addr, git_s->second)) {
            hit_gpu_dirty = true;
        }
        if (!hit_gpu_dirty) {
            auto pit = vc->guest_bufs.upper_bound(pb.addr);
            for (int back = 0; back < 8 && pit != vc->guest_bufs.begin(); ++back) {
                --pit;
                if (try_bind_small_gpu_dirty(pit->first, pit->second)) {
                    hit_gpu_dirty = true;
                    break;
                }
            }
        }
        if (!hit_gpu_dirty) {
            auto lit = vc->large_slabs.upper_bound(pb.addr);
            for (int back = 0; back < 8 && lit != vc->large_slabs.begin(); ++back) {
                --lit;
                if (pb.addr >= lit->first && pb.addr + pb.byte_sz <= lit->second) {
                    auto g = vc->guest_bufs.find(lit->first);
                    if (g != vc->guest_bufs.end() && try_bind_small_gpu_dirty(lit->first, g->second)) {
                        hit_gpu_dirty = true;
                        break;
                    }
                }
            }
        }
        if (hit_gpu_dirty) continue;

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
        diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_INDEX_BUF_FAIL);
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
        diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_DESC_ALLOC_FAIL);
        return;
    }
    vc->frame_sets_used++;
    diag_mem_record_cache_event(DIAG_CACHE_DESC_ALLOC, 1u);

    uint64_t t_du0 = diag_is_enabled() ? plat_time_ns() : 0u;
    uint32_t active_bufs = vs->used_buffers_mask | ps->used_buffers_mask;
    uint64_t active_texs = vs->used_textures_mask | ps->used_textures_mask;
    VkWriteDescriptorSet writes[GCN_MAX_SSBO_BINDINGS + GCN_MAX_TEX_BINDINGS]{};
    uint32_t wi = 0u;
    uint64_t dummy_ssbo_cnt = 0u, dummy_tex_cnt = 0u;
    for (uint32_t i = 0; i < GCN_MAX_SSBO_BINDINGS; ++i) {
        if ((active_bufs & (1u << i)) == 0u) continue;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = i;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[wi].pBufferInfo = &buf_infos[i];
        if (buf_infos[i].buffer == vc->dummy_ssbo.buffer) dummy_ssbo_cnt++;
        wi++;
    }
    for (uint32_t i = 0; i < GCN_MAX_TEX_BINDINGS; ++i) {
        if ((active_texs & (1ULL << i)) == 0u) continue;
        writes[wi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wi].dstSet = dset;
        writes[wi].dstBinding = GCN_MAX_SSBO_BINDINGS + i;
        writes[wi].descriptorCount = 1;
        writes[wi].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[wi].pImageInfo = &img_infos[i];
        if (img_infos[i].imageView == vc->dummy_view ||
            img_infos[i].imageView == vc->dummy_view_array ||
            img_infos[i].imageView == vc->dummy_view_3d) {
            dummy_tex_cnt++;
        }
        wi++;
    }
    if (wi > 0u) {
        vkUpdateDescriptorSets(dev, wi, writes, 0, nullptr);
    }
    vc->stats.dummy_ssbo_binds += dummy_ssbo_cnt;
    vc->stats.dummy_tex_binds += dummy_tex_cnt;
    if (t_du0 != 0u) {
        diag_frame_add_stage_ns(DIAG_STAGE_DESC_UPDATE, plat_time_ns() - t_du0);
        if (wi > 0u) diag_mem_record_cache_event(DIAG_CACHE_DESC_UPDATE, wi);
        if (dummy_ssbo_cnt) diag_mem_record_cache_event(DIAG_CACHE_DUMMY_SSBO, dummy_ssbo_cnt);
        if (dummy_tex_cnt) diag_mem_record_cache_event(DIAG_CACHE_DUMMY_TEX, dummy_tex_cnt);
    }

    if (!ensure_frame_cmd_locked(vc)) {
        vc->stats.draws_skipped++;
        diag_gpu_record_draw_skip(DIAG_DRAW_SKIP_CMD_FAIL);
        return;
    }
    VkCommandBuffer cmd = vc->frame_cmd;

    uint32_t render_w = rt_w;
    uint32_t render_h = rt_h;
    for (uint32_t s = 0; s < color_att_count; ++s) {
        if (rts[s]) {
            render_w = std::min(render_w, rts[s]->image.width);
            render_h = std::min(render_h, rts[s]->image.height);
        }
    }
    if (dt) {
        render_w = std::min(render_w, dt->image.width);
        render_h = std::min(render_h, dt->image.height);
    }
    render_w = std::max(render_w, 1u);
    render_h = std::max(render_h, 1u);

    bool can_reuse_rp = !gpu_indirect_draw &&
                        vc->active_rp &&
                        vc->active_rp_color_cnt == color_att_count &&
                        vc->active_rp_dt == dt &&
                        vc->active_rp_w == render_w &&
                        vc->active_rp_h == render_h;
    if (can_reuse_rp) {
        for (uint32_t s = 0; s < color_att_count; ++s) {
            if (vc->active_rp_rts[s] != rts[s] || vc->active_rp_rt_slices[s] != rt_slices[s]) {
                can_reuse_rp = false; break;
            }
            if (rts[s] && (!rt_is_slice_cleared(rts[s], rt_slices[s]) || rts[s]->layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)) {
                can_reuse_rp = false; break;
            }
        }
    }
    if (can_reuse_rp && dt) {
        if (vc->active_rp_dt_slice != db_slice ||
            !dt_is_slice_cleared(dt, db_slice) ||
            dt->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
            can_reuse_rp = false;
        }
    }
    if (can_reuse_rp) {
        for (CachedRenderTarget *srt : sampled_rts) {
            if (srt->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { can_reuse_rp = false; break; }
        }
    }
    if (can_reuse_rp) {
        for (CachedDepthTarget *sdt : sampled_dts) {
            if (sdt->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) { can_reuse_rp = false; break; }
        }
    }

    VkDeviceSize draw_ind_scratch_off = 0u;
    bool draw_ind_clamped_ready = false;
    if (!can_reuse_rp) {
        end_active_render_pass_locked(vc);

        /* Run GPU-side indirect clamp pre-pass BEFORE vkCmdBeginRendering (illegal inside RP). */
        if (gpu_indirect_draw) {
            uint32_t mode = (draw->kind == PM4_DRAW_INDEX_INDIRECT) ? 2u : 1u;
            size_t ind_bytes = (mode == 2u) ? 20u : 16u;
            CachedGuestBuffer *ind_gb_ready = nullptr;
            uint64_t igb_addr = 0u;
            if (find_gpu_dirty_buf_for_range(vc, draw->indirect_addr, ind_bytes, &ind_gb_ready, &igb_addr, true) &&
                ((draw->indirect_addr - igb_addr) & 3u) == 0u) {
                bool cpu_plausible = (draw->index_count > 0u && draw->instance_count > 0u &&
                                      draw->index_count <= 4194304u && draw->instance_count <= 65536u &&
                                      static_cast<uint64_t>(draw->index_count) * draw->instance_count <= 16777216ULL);
                uint32_t fb[5]{};
                if (cpu_plausible) {
                    fb[0] = draw->index_count;
                    fb[1] = draw->instance_count;
                    if (mode == 2u) {
                        fb[2] = draw->first_index;
                        fb[3] = static_cast<uint32_t>(draw->vertex_offset);
                        fb[4] = draw->first_instance;
                    } else {
                        fb[2] = static_cast<uint32_t>(draw->vertex_offset);
                        fb[3] = draw->first_instance;
                    }
                }
                draw_ind_clamped_ready = vc_record_indirect_clamp(
                    vc, cmd, ind_gb_ready, draw->indirect_addr - igb_addr, mode, 4194304u,
                    fb, &draw_ind_scratch_off);
                if (!draw_ind_clamped_ready) gpu_indirect_draw = false;
            } else {
                gpu_indirect_draw = false;
            }
        }

        /* Transition sampled RTs to SHADER_READ_ONLY_OPTIMAL */
        for (CachedRenderTarget *srt : sampled_rts) {
            if (srt->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) continue;
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = srt->layout;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = srt->image.image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, srt->array_layers };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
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
            b.subresourceRange = { dt_aspect(sdt), 0, 1, 0, sdt->array_layers };
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                 VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &b);
            sdt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        }

        /* Transition active color targets to COLOR_ATTACHMENT_OPTIMAL, or emit color-attachment hazard barrier. */
        VkRenderingAttachmentInfo color_atts[8]{};
        for (uint32_t s = 0; s < color_att_count; ++s) {
            CachedRenderTarget *crt = rts[s];
            if (!crt) {
                color_atts[s].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                color_atts[s].imageView = VK_NULL_HANDLE;
                color_atts[s].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                continue;
            }
            if (crt->layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                VkImageMemoryBarrier b{};
                b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                b.srcAccessMask = (crt->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? VK_ACCESS_SHADER_READ_BIT :
                                  (crt->layout == VK_IMAGE_LAYOUT_GENERAL) ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : 0u;
                b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                b.oldLayout = crt->layout;
                b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = crt->image.image;
                b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, crt->array_layers };
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b);
                crt->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                diag_gpu_record_barrier(DIAG_BARRIER_LAYOUT_TRANSITION);
            } else {
                VkImageMemoryBarrier hb{};
                hb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                hb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                hb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                hb.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                hb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hb.image = crt->image.image;
                hb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, crt->array_layers };
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &hb);
                diag_gpu_record_barrier(DIAG_BARRIER_COLOR_SELF_HAZARD);
            }
            bool slice_clr = rt_is_slice_cleared(crt, rt_slices[s]);
            uint32_t cf_nib = (draw->spi_shader_col_format >> (s * 4u)) & 0xFu;
            if (cf_nib < 10u) vc->stats.col_fmt_counts[cf_nib]++;
            color_atts[s].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            color_atts[s].imageView = get_rt_slice_view(vc, crt, rt_slices[s]);
            color_atts[s].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color_atts[s].loadOp = slice_clr ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            color_atts[s].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if (!slice_clr) {
                bool clr_valid = ((draw->cb_clear_valid_mask & (1u << s)) != 0u);
                color_atts[s].clearValue.color = decode_cb_clear_color(draw->cb[s], crt->image.format, clr_valid);
                if (clr_valid) vc->stats.cb_clear_valid_count++;
                else vc->stats.cb_clear_default_count++;
            } else {
                color_atts[s].clearValue.color = { { 0.0f, 0.0f, 0.0f, 1.0f } };
            }
            rt_mark_slice_cleared(crt, rt_slices[s]);
            crt->write_gen = ++vc->gpu_write_seq;
        }

        /* Transition active depth target to DEPTH_STENCIL_ATTACHMENT_OPTIMAL, or emit hazard barrier. */
        VkRenderingAttachmentInfo depth_att{};
        VkRenderingAttachmentInfo stencil_att{};
        if (dt) {
            VkImageAspectFlags d_asp = dt_aspect(dt);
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
                b.subresourceRange = { d_asp, 0, 1, 0, dt->array_layers };
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b);
                dt->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                diag_gpu_record_barrier(DIAG_BARRIER_LAYOUT_TRANSITION);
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
                hb.subresourceRange = { d_asp, 0, 1, 0, dt->array_layers };
                vkCmdPipelineBarrier(cmd,
                                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &hb);
                diag_gpu_record_barrier(DIAG_BARRIER_DEPTH_SELF_HAZARD);
            }
            bool dt_clr = dt_is_slice_cleared(dt, db_slice);
            float z_clear = draw->db_depth_clear_valid
                ? std::clamp(draw->db_depth_clear, 0.0f, 1.0f)
                : ((zfunc == 4u || zfunc == 6u) ? 0.0f : 1.0f);
            depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            depth_att.imageView = get_dt_att_slice_view(vc, dt, db_slice);
            depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth_att.loadOp = dt_clr ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            depth_att.clearValue.depthStencil = { z_clear, draw->db_stencil_clear };
            if (dt->has_stencil) {
                stencil_att = depth_att;
                stencil_att.loadOp = dt_clr ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            }
            dt_mark_slice_cleared(dt, db_slice);
        }

        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = { { 0, 0 }, { render_w, render_h } };
        ri.layerCount = 1;
        ri.colorAttachmentCount = color_att_count;
        ri.pColorAttachments = color_att_count ? color_atts : nullptr;
        ri.pDepthAttachment = dt ? &depth_att : nullptr;
        ri.pStencilAttachment = (dt && dt->has_stencil) ? &stencil_att : nullptr;
        vkCmdBeginRendering(cmd, &ri);
        diag_gpu_record_render_pass();

        vc->active_rp = true;
        vc->active_rp_color_cnt = color_att_count;
        for (uint32_t s = 0; s < 8u; ++s) {
            vc->active_rp_rts[s] = (s < color_att_count) ? rts[s] : nullptr;
            vc->active_rp_rt_slices[s] = (s < color_att_count) ? rt_slices[s] : 0u;
        }
        vc->active_rp_dt = dt;
        vc->active_rp_dt_slice = dt ? db_slice : 0u;
        vc->active_rp_w = render_w;
        vc->active_rp_h = render_h;
        vc->active_rp_pipe = VK_NULL_HANDLE;
    }

    VideoCore::FrameCmdRecord drec{};
    drec.is_cs = false;
    drec.is_indirect = (draw->kind == PM4_DRAW_INDEX_INDIRECT && draw->indirect_addr >= 0x10000ULL);
    drec.vs_hash = key.vs_hash;
    drec.ps_hash = key.ps_hash;
    drec.w = rt_w;
    drec.h = rt_h;
    uint32_t draw_marker_idx = record_cmd_marker_begin(vc, cmd, drec);

    if (pipe != vc->active_rp_pipe) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vc->active_rp_pipe = pipe;
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vc->gfx_layout, 0, 1, &dset, 0, nullptr);
    vkCmdSetBlendConstants(cmd, draw->cb_blend_constants);
    vkCmdSetDepthBias(cmd,
                      draw->poly_offset_front_offset,
                      vc->vk->caps.has_depth_bias_clamp ? draw->poly_offset_clamp : 0.0f,
                      draw->poly_offset_front_scale);
    {
        bool bf_en = (draw->db_depth_control & (1u << 7)) != 0u;
        uint32_t f_ref = draw->db_stencil_refmask & 0xFFu;
        uint32_t f_cmp = (draw->db_stencil_refmask >> 8) & 0xFFu;
        uint32_t f_wrt = (draw->db_stencil_refmask >> 16) & 0xFFu;
        uint32_t b_ref = bf_en ? (draw->db_stencil_refmask_bf & 0xFFu) : f_ref;
        uint32_t b_cmp = bf_en ? ((draw->db_stencil_refmask_bf >> 8) & 0xFFu) : f_cmp;
        uint32_t b_wrt = bf_en ? ((draw->db_stencil_refmask_bf >> 16) & 0xFFu) : f_wrt;
        if (!bf_en && f_ref == b_ref && f_cmp == b_cmp && f_wrt == b_wrt) {
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, f_cmp);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, f_wrt);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, f_ref);
        } else {
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, f_cmp);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, f_wrt);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, f_ref);
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, b_cmp);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, b_wrt);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, b_ref);
        }
    }

    uint32_t push[32];
    std::memcpy(&push[0], draw->vs.user_data, 64u);
    std::memcpy(&push[16], draw->ps.user_data, 64u);
    vkCmdPushConstants(cmd, vc->gfx_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(push), push);

    VkViewport vp{};
    bool inv_vp = false, neg_vp_h = false, zero_sc = false, clamped_sc = false;
    if (draw->viewport.valid) {
        vp.x = draw->viewport.xoffset - draw->viewport.xscale;
        vp.width = draw->viewport.xscale * 2.0f;
        vp.y = draw->viewport.yoffset - draw->viewport.yscale;
        vp.height = draw->viewport.yscale * 2.0f;
        float z0 = vs_in.gl_clip_space
            ? (draw->viewport.zoffset - draw->viewport.zscale)
            : draw->viewport.zoffset;
        float z1 = draw->viewport.zoffset + draw->viewport.zscale;
        if (draw->viewport.zscale != 0.0f) {
            vp.minDepth = std::clamp(z0, 0.0f, 1.0f);
            vp.maxDepth = std::clamp(z1, 0.0f, 1.0f);
        } else {
            vp.minDepth = 0.0f;
            vp.maxDepth = 1.0f;
        }
        if (vp.height < 0.0f) neg_vp_h = true;
    } else {
        vp = { 0.0f, 0.0f, static_cast<float>(rt_w), static_cast<float>(rt_h), 0.0f, 1.0f };
        inv_vp = true;
    }
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{ { 0, 0 }, { render_w, render_h } };
    int32_t sx0 = 0, sy0 = 0, sx1 = static_cast<int32_t>(render_w), sy1 = static_cast<int32_t>(render_h);
    if (draw->scissor.br_x > draw->scissor.tl_x && draw->scissor.br_y > draw->scissor.tl_y) {
        int32_t cx0 = std::clamp(draw->scissor.tl_x, 0, static_cast<int32_t>(render_w));
        int32_t cy0 = std::clamp(draw->scissor.tl_y, 0, static_cast<int32_t>(render_h));
        int32_t raw_w = draw->scissor.br_x - draw->scissor.tl_x;
        int32_t raw_h = draw->scissor.br_y - draw->scissor.tl_y;
        int32_t max_w = static_cast<int32_t>(render_w) - cx0;
        int32_t max_h = static_cast<int32_t>(render_h) - cy0;
        if (raw_w > max_w || raw_h > max_h) clamped_sc = true;
        sx0 = cx0;
        sy0 = cy0;
        sx1 = std::min(static_cast<int32_t>(render_w), draw->scissor.br_x);
        sy1 = std::min(static_cast<int32_t>(render_h), draw->scissor.br_y);
    }
    if (draw->window_scissor_valid &&
        draw->window_scissor.br_x > draw->window_scissor.tl_x &&
        draw->window_scissor.br_y > draw->window_scissor.tl_y) {
        sx0 = std::max(sx0, std::max(0, draw->window_scissor.tl_x));
        sy0 = std::max(sy0, std::max(0, draw->window_scissor.tl_y));
        sx1 = std::min(sx1, std::min(static_cast<int32_t>(render_w), draw->window_scissor.br_x));
        sy1 = std::min(sy1, std::min(static_cast<int32_t>(render_h), draw->window_scissor.br_y));
    }
    if (sx1 < sx0) sx1 = sx0;
    if (sy1 < sy0) sy1 = sy0;
    sc.offset.x = sx0;
    sc.offset.y = sy0;
    sc.extent.width = static_cast<uint32_t>(sx1 - sx0);
    sc.extent.height = static_cast<uint32_t>(sy1 - sy0);
    if (sc.extent.width == 0u || sc.extent.height == 0u) zero_sc = true;
    diag_rt_record_viewport_scissor(inv_vp, neg_vp_h, zero_sc, clamped_sc);
    vkCmdSetScissor(cmd, 0, 1, &sc);

    if (gpu_indirect_draw && draw_ind_clamped_ready) {
        if (idx_vk_buf != VK_NULL_HANDLE && draw->kind == PM4_DRAW_INDEX_INDIRECT) {
            vkCmdBindIndexBuffer(cmd, idx_vk_buf, idx_off, vk_idx_type);
            vkCmdDrawIndexedIndirect(cmd, vc->indirect_scratch_buf.buffer, draw_ind_scratch_off, 1u, 0u);
        } else {
            vkCmdDrawIndirect(cmd, vc->indirect_scratch_buf.buffer, draw_ind_scratch_off, 1u, 0u);
        }
    } else if (idx_vk_buf != VK_NULL_HANDLE) {
        vkCmdBindIndexBuffer(cmd, idx_vk_buf, idx_off, vk_idx_type);
        vkCmdDrawIndexed(cmd, eff_index_count, eff_instance_count,
                         eff_first_index, eff_vertex_offset, eff_first_instance);
    } else {
        uint32_t first_vert = (eff_vertex_offset > 0) ? static_cast<uint32_t>(eff_vertex_offset) : 0u;
        vkCmdDraw(cmd, eff_index_count, eff_instance_count, first_vert, eff_first_instance);
    }
    record_cmd_marker_end(vc, cmd, draw_marker_idx);

    vc->stats.draws_executed++;
    vc->last_vs_hash = key.vs_hash;
    vc->last_ps_hash = key.ps_hash;
    vc->last_draw_w = rt_w;
    vc->last_draw_h = rt_h;
    vc->frame_draws++;
    diag_gpu_record_draw_executed();
    if (rt) {
        vc->last_rt_addr = draw->cb[0].base_addr;
        diag_rt_record_target(draw->cb[0].base_addr, false, rt_w, rt_h, draw->cb[0].pitch_px,
                              static_cast<uint32_t>(rt_fmt), draw->cb[0].data_format,
                              draw->cb[0].num_format, draw->cb[0].tile_mode,
                              static_cast<uint32_t>(rt->layout), true, false, false, false, false);
    } else if (primary_rt) {
        vc->last_rt_addr = draw->cb[first_rt_idx].base_addr;
    }
    if (dt) {
        diag_rt_record_target(draw->db_z_write_base, true, rt_w, rt_h, rt_w,
                              static_cast<uint32_t>(depth_fmt), draw->db_z_info & 3u,
                              0u, 0u, static_cast<uint32_t>(dt->layout), true, false, false, false, false);
    }
    if (vc->frame_draws >= 2048u) {
        flush_frame_locked(vc);
    }
    if (t_draw0 != 0u) {
        uint64_t now = plat_time_ns();
        if (now > t_draw0) diag_frame_add_stage_ns(DIAG_STAGE_DRAW_ENCODE, now - t_draw0);
    }
}

static void vc_on_write_data(void *udata, uint64_t addr, uint32_t byte_cnt) {
    VideoCore *vc = static_cast<VideoCore *>(udata);
    if (!vc || addr < 0x10000ULL || byte_cnt == 0u) return;
    std::lock_guard<std::mutex> lk(vc->mu);
    uint64_t end = addr + static_cast<uint64_t>(byte_cnt);
    auto overlap = [](uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
        return a0 < b1 && b0 < a1;
    };
    auto git = vc->guest_bufs.upper_bound(end);
    while (git != vc->guest_bufs.begin()) {
        --git;
        uint64_t gb0 = git->first;
        uint64_t gb1 = gb0 + git->second.byte_sz;
        if (gb1 <= addr) {
            if (gb0 + (64ULL * 1024ULL * 1024ULL) < addr) break;
            continue;
        }
        if (overlap(gb0, gb1, addr, end)) {
            git->second.gpu_dirty = false;
            git->second.last_validated_flush = UINT64_MAX;
            git->second.sub_hashes.clear();
        }
    }
    for (auto &kv : vc->textures) {
        CachedTexture &ct = kv.second;
        uint64_t t0 = ct.base_addr;
        uint64_t t1 = t0 + ct.src_byte_sz;
        if (overlap(t0, t1, addr, end)) {
            ct.last_validated_flush = UINT64_MAX;
        }
    }
}

void vc_attach_pm4(VideoCore *vc, Pm4Processor *pm4) {
    if (!vc) return;
    if (vc->attached_pm4 && vc->attached_pm4 != pm4) {
        pm4_set_callbacks(vc->attached_pm4, nullptr);
    }
    vc->attached_pm4 = pm4;
    if (pm4) {
        Pm4Callbacks cbs{ vc_on_draw, vc_on_dispatch, vc_on_dma, vc_on_write_data, vc };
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
        if (diag_is_enabled() && vc->vma) {
            MlbVmaBudget bg{};
            if (mlb_vma_get_budget(vc->vma, &bg)) {
                diag_mem_update_vma_budget(bg.usage_bytes, bg.budget_bytes);
            }
        }
        return ok;
    }

    vc->stats.vk_presents_fallback++;
    return vk_ctx_present_rgba8(vc->vk, guest_addr, width, height, pitch_pixels);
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

bool vc_get_device_lost_info(const VideoCore *vc, char *out, size_t cap) {
    if (!vc || !out || cap == 0u) return false;
    if (!vc->device_lost && vc->device_lost_msg[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    std::snprintf(out, cap, "%s", vc->device_lost_msg);
    return true;
}

bool vc_get_last_clamp_info(const VideoCore *vc, char *out, size_t cap) {
    if (!vc || !out || cap == 0u) return false;
    if (vc->last_clamp_msg[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    std::snprintf(out, cap, "%s", vc->last_clamp_msg);
    return true;
}