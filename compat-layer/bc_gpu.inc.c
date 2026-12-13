/*
 * GPU compute BC1..BC7 decoder for VK_LAYER_mali_compat
 * (MALI_COMPAT_BC_GPU_DECODE=1, default ON when MALI_COMPAT_EMULATE_BC=1).
 *
 * Included by bc_emu.inc.c. When a destination BC image is uncompressed
 * (!e->info.etc — all formats when BC_TRANSCODE=0, plus BC4/5 SNORM and BC6H
 * when BC_TRANSCODE=1), vkCmdCopyBufferToImage(2) dispatches a Mali compute
 * shader directly inside the command buffer into a 256B-aligned staging slice
 * (row pitch = bw * 4 texels), followed by a barrier and vkCmdCopyBufferToImage
 * into the image.
 *
 * Benefits:
 *  - Zero CPU stall inside vkQueueSubmit (and works on non-host-visible
 *    DEVICE_LOCAL source buffers).
 *  - Preserves destination VkImage flags/AFBC (no STORAGE_BIT added to images).
 *  - Also handles non-BC (raw block) -> BC vkCmdCopyImage(2) on GPU.
 *  - Preserves and restores any bound COMPUTE pipeline/sets/push constants on
 *    the command buffer; falls back to CPU bcdec if compute push descriptors
 *    were already used by the app on the same command buffer.
 */

#include "bc_decode_spv.h"

static int g_bc_gpu = -1;
static int bc_gpu_enabled(void)
{
    if (g_bc_gpu < 0) {
        g_bc_gpu = env_flag("MALI_COMPAT_BC_GPU_DECODE", 1);
        if (g_bc_gpu && emu_bc_enabled())
            COMPAT_LOG("BCn GPU compute decode ENABLED (BC1-BC7 uncompressed)\n");
    }
    return g_bc_gpu;
}

static uint32_t bc_gpu_shader_kind(int kind)
{
    switch (kind) {
    case BCK_BC1: return 1u;
    case BCK_BC2: return 2u;
    case BCK_BC3: return 3u;
    case BCK_BC4: return 4u;
    case BCK_BC5:  return 5u;
    case BCK_BC6H: return 6u;
    case BCK_BC7:  return 7u;
    default:      return 0u;
    }
}

static int bc_gpu_supports_kind(int kind)
{
    return bc_gpu_shader_kind(kind) != 0u;
}

typedef struct {
    uint32_t src_byte_off;
    uint32_t dst_word_off;
    uint32_t bw;
    uint32_t bh;
    uint32_t slices;
    uint32_t src_bpr;
    uint32_t src_rows;
    uint32_t height;
    uint32_t mode_flags;
} BcGpuPC;

/* g_pool_compute is declared in bc_emu.inc.c alongside g_cmds. */

static int bc_gpu_pool_is_compute(DeviceEntry *de, VkCommandPool pool)
{
    if (!pool)
        return de && de->compute_qfam_mask != 0;
    pthread_mutex_lock(&g_bc_lock);
    void *v = u64map_get(&g_pool_compute, HKEY(pool));
    pthread_mutex_unlock(&g_bc_lock);
    if (!v)
        return de && de->compute_qfam_mask != 0;
    return (((uintptr_t)v) & 2u) != 0;
}

static int bc_gpu_pool_is_graphics(DeviceEntry *de, VkCommandPool pool)
{
    if (!pool)
        return de && de->graphics_qfam_mask != 0;
    pthread_mutex_lock(&g_bc_lock);
    void *v = u64map_get(&g_pool_compute, HKEY(pool));
    pthread_mutex_unlock(&g_bc_lock);
    if (!v)
        return de && de->graphics_qfam_mask != 0;
    return (((uintptr_t)v) & 4u) != 0;
}

static int bc_gpu_ensure_ready(DeviceEntry *de)
{
    if (!de || !bc_gpu_enabled())
        return 0;
    int st = __atomic_load_n(&de->bc_gpu_state, __ATOMIC_ACQUIRE);
    if (st != 0)
        return st > 0;

    pthread_mutex_lock(&de->bc_gpu_lock);
    if (de->bc_gpu_state != 0) {
        int ok = de->bc_gpu_state > 0;
        pthread_mutex_unlock(&de->bc_gpu_lock);
        return ok;
    }

    if (!de->next_CmdPushDescriptorSetKHR || !de->next_CmdDispatch ||
        !de->next_CmdPipelineBarrier || !de->next_CreateComputePipelines ||
        !de->next_CreateShaderModule || !de->next_DestroyShaderModule ||
        !de->next_CreateDescriptorSetLayout || !de->next_CreatePipelineLayout ||
        !de->next_CmdBindPipeline) {
        de->bc_gpu_state = -1;
        pthread_mutex_unlock(&de->bc_gpu_lock);
        return 0;
    }

    VkShaderModule sm = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(g_bc_decode_spv),
        .pCode = g_bc_decode_spv,
    };
    if (de->next_CreateShaderModule(de->device, &smci, NULL, &sm) != VK_SUCCESS)
        goto fail;

    VkDescriptorSetLayoutBinding bindings[2] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (de->next_CreateDescriptorSetLayout(de->device, &dslci, NULL, &dsl) != VK_SUCCESS)
        goto fail;

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(BcGpuPC),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (de->next_CreatePipelineLayout(de->device, &plci, NULL, &pl) != VK_SUCCESS)
        goto fail;

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = "main",
        },
        .layout = pl,
    };
    if (de->next_CreateComputePipelines(de->device, de->pcache, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
        goto fail;

    de->next_DestroyShaderModule(de->device, sm, NULL);
    de->bc_gpu_dsl = dsl;
    de->bc_gpu_pl = pl;
    de->bc_gpu_pipe = pipe;
    __atomic_store_n(&de->bc_gpu_state, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&de->bc_gpu_lock);
    COMPAT_LOG("BC gpu compute pipeline created\n");
    return 1;

fail:
    if (pipe && de->next_DestroyPipeline) de->next_DestroyPipeline(de->device, pipe, NULL);
    if (pl && de->next_DestroyPipelineLayout) de->next_DestroyPipelineLayout(de->device, pl, NULL);
    if (dsl && de->next_DestroyDescriptorSetLayout) de->next_DestroyDescriptorSetLayout(de->device, dsl, NULL);
    if (sm && de->next_DestroyShaderModule) de->next_DestroyShaderModule(de->device, sm, NULL);
    __atomic_store_n(&de->bc_gpu_state, -1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&de->bc_gpu_lock);
    return 0;
}

static void bc_gpu_destroy_device(DeviceEntry *de)
{
    if (!de)
        return;
    if (de->bc_gpu_pipe && de->next_DestroyPipeline)
        de->next_DestroyPipeline(de->device, de->bc_gpu_pipe, NULL);
    if (de->bc_gpu_pl && de->next_DestroyPipelineLayout)
        de->next_DestroyPipelineLayout(de->device, de->bc_gpu_pl, NULL);
    if (de->bc_gpu_dsl && de->next_DestroyDescriptorSetLayout)
        de->next_DestroyDescriptorSetLayout(de->device, de->bc_gpu_dsl, NULL);
    de->bc_gpu_pipe = VK_NULL_HANDLE;
    de->bc_gpu_pl = VK_NULL_HANDLE;
    de->bc_gpu_dsl = VK_NULL_HANDLE;
    de->bc_gpu_state = 0;
}

static void bc_gpu_reset_cmd_state(CmdRec *r)
{
    r->comp_pipe = VK_NULL_HANDLE;
    r->comp_set_layout = VK_NULL_HANDLE;
    memset(r->comp_sets, 0, sizeof(r->comp_sets));
    memset(r->comp_dyn_cnt, 0, sizeof(r->comp_dyn_cnt));
    r->comp_any_set = 0;
    r->comp_pc_layout = VK_NULL_HANDLE;
    r->comp_pc_stages = 0;
    r->comp_pc_off = 0;
    r->comp_pc_size = 0;
    r->comp_dirty = 0;
}

static void bc_gpu_mark_comp_push_desc(VkCommandBuffer cb)
{
    if (!emu_bc_enabled() || !bc_gpu_enabled())
        return;
    CmdRec *r = cmdrec_get(cb, 0, NULL);
    if (r)
        r->comp_dirty = 1;
}

static void bc_gpu_restore_compute_state(DeviceEntry *de, VkCommandBuffer cb, const CmdRec *r)
{
    if (!r)
        return;
    if (r->comp_pipe != VK_NULL_HANDLE && de->next_CmdBindPipeline)
        de->next_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r->comp_pipe);
    if (r->comp_any_set && r->comp_set_layout != VK_NULL_HANDLE && de->next_CmdBindDescriptorSets) {
        for (uint32_t s = 0; s < 8; s++) {
            if (r->comp_sets[s] != VK_NULL_HANDLE) {
                de->next_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
                                               r->comp_set_layout, s, 1, &r->comp_sets[s],
                                               r->comp_dyn_cnt[s],
                                               r->comp_dyn_cnt[s] ? r->comp_dyn_offs[s] : NULL);
            }
        }
    }
    if (r->comp_pc_size > 0 && r->comp_pc_layout != VK_NULL_HANDLE && de->next_CmdPushConstants) {
        de->next_CmdPushConstants(cb, r->comp_pc_layout, r->comp_pc_stages,
                                  r->comp_pc_off, r->comp_pc_size, r->comp_pc + r->comp_pc_off);
    }
}

/* ---- compute state & buffer/pool hooks ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *alloc, VkBuffer *buf)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateBuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkBufferCreateInfo m = *ci;
    int gpu_rd = 0;
    if (emu_bc_enabled() && bc_gpu_enabled() && (m.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
        m.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        gpu_rd = 1;
    }
    VkResult res = de->next_CreateBuffer(device, &m, alloc, buf);
    if (res != VK_SUCCESS && gpu_rd) {
        gpu_rd = 0;
        res = de->next_CreateBuffer(device, ci, alloc, buf);
    }
    if (res == VK_SUCCESS && gpu_rd && buf && *buf) {
        BufInfo *bi = (BufInfo *)calloc(1, sizeof(*bi));
        if (bi) {
            bi->gpu_readable = 1;
            bi->buf_size = ci->size;
            pthread_mutex_lock(&g_bc_lock);
            free(u64map_del(&g_bufs, HKEY(*buf)));
            u64map_put(&g_bufs, HKEY(*buf), bi);
            pthread_mutex_unlock(&g_bc_lock);
        }
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *alloc, VkCommandPool *pool)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateCommandPool)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = de->next_CreateCommandPool(device, ci, alloc, pool);
    if (res == VK_SUCCESS && pool && *pool && ci) {
        uintptr_t flags = 1u;
        if (ci->queueFamilyIndex < 32) {
            if ((de->compute_qfam_mask >> ci->queueFamilyIndex) & 1u)
                flags |= 2u;
            if ((de->graphics_qfam_mask >> ci->queueFamilyIndex) & 1u)
                flags |= 4u;
        }
        pthread_mutex_lock(&g_bc_lock);
        u64map_put(&g_pool_compute, HKEY(*pool), (void *)flags);
        pthread_mutex_unlock(&g_bc_lock);
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindPipeline(
    VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdBindPipeline)
        return;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        CmdRec *r = cmdrec_get(cb, 1, de);
        if (r)
            r->comp_pipe = pipe;
    }
    de->next_CmdBindPipeline(cb, bp, pipe);
}

static void bc_gpu_track_bind_sets(DeviceEntry *de, VkCommandBuffer cb, VkPipelineLayout layout,
                                   uint32_t firstSet, uint32_t count, const VkDescriptorSet *sets,
                                   uint32_t dynCount, const uint32_t *dynOffs)
{
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (!r)
        return;
    if (firstSet + count > 8 || (dynCount > 0 && count > 1) || dynCount > 16 ||
        (r->comp_any_set && r->comp_set_layout != layout)) {
        r->comp_dirty = 1;
        return;
    }
    r->comp_set_layout = layout;
    r->comp_any_set = 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t s = firstSet + i;
        r->comp_sets[s] = sets[i];
        if (dynCount > 0 && count == 1) {
            r->comp_dyn_cnt[s] = dynCount;
            memcpy(r->comp_dyn_offs[s], dynOffs, dynCount * sizeof(uint32_t));
        } else {
            r->comp_dyn_cnt[s] = 0;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindDescriptorSets(
    VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t count, const VkDescriptorSet *sets,
    uint32_t dynCount, const uint32_t *dynOffs)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdBindDescriptorSets)
        return;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE)
        bc_gpu_track_bind_sets(de, cb, layout, firstSet, count, sets, dynCount, dynOffs);
    de->next_CmdBindDescriptorSets(cb, bp, layout, firstSet, count, sets, dynCount, dynOffs);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindDescriptorSets2(
    VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdBindDescriptorSets2)
        return;
    if (info && (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT))
        bc_gpu_track_bind_sets(de, cb, info->layout, info->firstSet, info->descriptorSetCount,
                               info->pDescriptorSets, info->dynamicOffsetCount, info->pDynamicOffsets);
    de->next_CmdBindDescriptorSets2(cb, info);
}

static void bc_gpu_track_push_constants(DeviceEntry *de, VkCommandBuffer cb, VkPipelineLayout layout,
                                        VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                        const void *values)
{
    if (!(stages & VK_SHADER_STAGE_COMPUTE_BIT) || !size || !values)
        return;
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (!r)
        return;
    if (offset + size > sizeof(r->comp_pc) ||
        (r->comp_pc_size > 0 && (r->comp_pc_layout != layout || r->comp_pc_stages != stages))) {
        r->comp_dirty = 1;
        return;
    }
    memcpy(r->comp_pc + offset, values, size);
    if (r->comp_pc_size == 0) {
        r->comp_pc_layout = layout;
        r->comp_pc_stages = stages;
        r->comp_pc_off = offset;
        r->comp_pc_size = size;
    } else {
        uint32_t end = offset + size;
        uint32_t old_end = r->comp_pc_off + r->comp_pc_size;
        if (offset < r->comp_pc_off) r->comp_pc_off = offset;
        if (end > old_end) old_end = end;
        r->comp_pc_size = old_end - r->comp_pc_off;
    }
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushConstants(
    VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages,
    uint32_t offset, uint32_t size, const void *values)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdPushConstants)
        return;
    bc_gpu_track_push_constants(de, cb, layout, stages, offset, size, values);
    de->next_CmdPushConstants(cb, layout, stages, offset, size, values);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushConstants2(
    VkCommandBuffer cb, const VkPushConstantsInfo *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdPushConstants2)
        return;
    if (info)
        bc_gpu_track_push_constants(de, cb, info->layout, info->stageFlags, info->offset, info->size, info->pValues);
    de->next_CmdPushConstants2(cb, info);
}

/* ---- GPU decode execution helpers ---- */

static int bc_gpu_buf_readable(VkBuffer buf)
{
    pthread_mutex_lock(&g_bc_lock);
    BufInfo *bi = (BufInfo *)u64map_get(&g_bufs, HKEY(buf));
    int ok = bi && bi->gpu_readable;
    pthread_mutex_unlock(&g_bc_lock);
    return ok;
}

static int bc_gpu_can_decode(DeviceEntry *de, CmdRec *r, const EmuImage *e, VkBuffer src, int src_is_staging)
{
    if (!de || !r || !e || e->info.etc || !bc_gpu_supports_kind(e->info.kind))
        return 0;
    if (r->comp_dirty || !bc_gpu_pool_is_compute(de, r->pool))
        return 0;
    if (!src_is_staging && !bc_gpu_buf_readable(src))
        return 0;
    return bc_gpu_ensure_ready(de);
}

static int bc_gpu_decode_region(DeviceEntry *de, CmdRec *r, VkCommandBuffer cb,
                                VkBuffer src, VkDeviceSize src_off,
                                uint32_t row_len, uint32_t img_height,
                                VkExtent3D extent, uint32_t layers, const EmuImage *e,
                                VkBuffer *out_sb, VkDeviceSize *out_so, uint32_t *out_row_texels)
{
    if (layers == VK_REMAINING_ARRAY_LAYERS)
        layers = 1;
    uint32_t bw = (extent.width + 3u) / 4u;
    uint32_t bh = (extent.height + 3u) / 4u;
    uint32_t slices = extent.depth * layers;
    if (!bw || !bh || !slices || !extent.height)
        return 0;
    uint32_t rl = row_len ? row_len : extent.width;
    uint32_t ih = img_height ? img_height : extent.height;
    uint32_t src_bpr = (rl + 3u) / 4u;
    uint32_t src_rows = (ih + 3u) / 4u;
    VkDeviceSize dst_sz = (VkDeviceSize)bw * 4u * extent.height * slices * e->info.texel_bytes;

    uint8_t *unused_ptr = NULL;
    if (!stage_alloc(r, dst_sz, out_sb, out_so, &unused_ptr))
        return 0;

    /* Align source descriptor binding to 256 bytes and pass remainder in push constants. */
    VkDeviceSize src_base = src_off & ~(VkDeviceSize)255;
    uint32_t src_rel = (uint32_t)(src_off - src_base);

    VkBufferMemoryBarrier pre = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = src,
        .offset = src_base,
        .size = VK_WHOLE_SIZE,
    };
    de->next_CmdPipelineBarrier(cb,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, NULL, 1, &pre, 0, NULL);

    de->next_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, de->bc_gpu_pipe);

    VkDescriptorBufferInfo binfo[2] = {
        { .buffer = src,    .offset = src_base, .range = VK_WHOLE_SIZE },
        { .buffer = *out_sb, .offset = *out_so, .range = dst_sz },
    };
    VkWriteDescriptorSet writes[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &binfo[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &binfo[1] },
    };
    de->next_CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, de->bc_gpu_pl, 0, 2, writes);

    BcGpuPC pc = {
        .src_byte_off = src_rel,
        .dst_word_off = 0,
        .bw = bw,
        .bh = bh,
        .slices = slices,
        .src_bpr = src_bpr,
        .src_rows = src_rows,
        .height = extent.height,
        .mode_flags = (bc_gpu_shader_kind(e->info.kind) & 15u) | (e->info.is_signed ? 16u : 0u),
    };
    de->next_CmdPushConstants(cb, de->bc_gpu_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    de->next_CmdDispatch(cb, (bw + 7u) / 8u, (bh + 7u) / 8u, slices);

    VkBufferMemoryBarrier post = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = *out_sb,
        .offset = *out_so,
        .size = dst_sz,
    };
    de->next_CmdPipelineBarrier(cb,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 1, &post, 0, NULL);

    bc_gpu_restore_compute_state(de, cb, r);
    *out_row_texels = bw * 4u;
    return 1;
}

/* Handle non-BC raw-block image -> uncompressed BC image copy on GPU. */
static int bc_gpu_copy_nonbc_to_bc(DeviceEntry *de, VkCommandBuffer cb,
                                   VkImage src, VkImageLayout sl,
                                   VkImage dst, VkImageLayout dl, const EmuImage *dst_e,
                                   uint32_t count, const VkImageCopy *regions)
{
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (!de->next_CmdCopyImageToBuffer || !de->next_CmdCopyBufferToImage ||
        !bc_gpu_can_decode(de, r, dst_e, VK_NULL_HANDLE, 1))
        return 0;

    for (uint32_t i = 0; i < count; i++) {
        const VkImageCopy *rg = &regions[i];
        uint32_t bw = rg->extent.width, bh = rg->extent.height, depth = rg->extent.depth;
        uint32_t layers = rg->dstSubresource.layerCount;
        if (layers == VK_REMAINING_ARRAY_LAYERS)
            layers = rg->srcSubresource.layerCount;
        if (layers == VK_REMAINING_ARRAY_LAYERS)
            layers = 1;
        if (!bw || !bh || !depth || !layers)
            continue;

        VkDeviceSize raw_sz = (VkDeviceSize)bw * bh * depth * layers * dst_e->info.block_bytes;
        VkBuffer raw_buf = VK_NULL_HANDLE;
        VkDeviceSize raw_off = 0;
        uint8_t *unused_ptr = NULL;
        if (!stage_alloc(r, raw_sz, &raw_buf, &raw_off, &unused_ptr))
            return 0;

        VkBufferImageCopy to_buf = {
            .bufferOffset = raw_off,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = rg->srcSubresource,
            .imageOffset = rg->srcOffset,
            .imageExtent = { bw, bh, depth },
        };
        de->next_CmdCopyImageToBuffer(cb, src, sl, raw_buf, 1, &to_buf);

        uint32_t mip = rg->dstSubresource.mipLevel;
        uint32_t mip_w = dst_e->extent.width >> mip; if (!mip_w) mip_w = 1;
        uint32_t mip_h = dst_e->extent.height >> mip; if (!mip_h) mip_h = 1;
        uint32_t dst_w = bw * 4u, dst_h = bh * 4u;
        if ((uint32_t)rg->dstOffset.x < mip_w && dst_w > mip_w - (uint32_t)rg->dstOffset.x)
            dst_w = mip_w - (uint32_t)rg->dstOffset.x;
        if ((uint32_t)rg->dstOffset.y < mip_h && dst_h > mip_h - (uint32_t)rg->dstOffset.y)
            dst_h = mip_h - (uint32_t)rg->dstOffset.y;

        VkBuffer dec_buf = VK_NULL_HANDLE;
        VkDeviceSize dec_off = 0;
        uint32_t row_texels = 0;
        VkExtent3D dst_ext = { dst_w, dst_h, depth };
        if (!bc_gpu_decode_region(de, r, cb, raw_buf, raw_off, bw * 4u, bh * 4u,
                                  dst_ext, layers, dst_e, &dec_buf, &dec_off, &row_texels))
            return 0;

        VkBufferImageCopy to_img = {
            .bufferOffset = dec_off,
            .bufferRowLength = row_texels,
            .bufferImageHeight = dst_h,
            .imageSubresource = rg->dstSubresource,
            .imageOffset = rg->dstOffset,
            .imageExtent = dst_ext,
        };
        de->next_CmdCopyBufferToImage(cb, dec_buf, dst, dl, 1, &to_img);
    }
    BC_LOG_ONCE(l_gpucpy, "BC emu: decoded non-BC -> BC image copy on GPU\n");
    return 1;
}
