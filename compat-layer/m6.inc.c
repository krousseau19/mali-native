/* ---- MALI_COMPAT_SPLIT_BIND2=1: VK_KHR_maintenance6 binds -> classic calls ----
 * vkCmdBindDescriptorSets2 / vkCmdPushConstants2 bind for several stages (graphics AND
 * compute) in one call. libmali r51p0's maintenance6 is known to be unstable (hidden for
 * Zink). MH Rise faults in a compute shader (99f068acdb903b6e) whose descriptor table base
 * is NULL (ADC fault VA = 0 + index * 32 for 25/25 crashes): a set that never reached the
 * compute bind point. This turns each maintenance6 call into one classic call per bind point. */
static int split_bind2_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_SPLIT_BIND2");
        v = e && e[0] == '1';
        if (v) fprintf(stderr, "mali-compat: maintenance6 descriptor/push-constant binds split per bind point (MALI_COMPAT_SPLIT_BIND2=1)\n");
    }
    return v;
}

#define M6_GFX_STAGES (VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT)

static void m6_note(const char *what)
{
    static uint64_t n;
    uint64_t c = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
    if ((c & (c - 1)) == 0)
        fprintf(stderr, "mali-compat: SPLIT_BIND2: %llu maintenance6 calls split (last: %s)\n", (unsigned long long)c, what);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (!info->layout || !de->next_CmdBindDescriptorSets) {     /* dynamicPipelineLayout: leave it */
        de->next_CmdBindDescriptorSets2(cb, info);
        return;
    }
    if (info->stageFlags & M6_GFX_STAGES)
        de->next_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, info->firstSet,
                                       info->descriptorSetCount, info->pDescriptorSets,
                                       info->dynamicOffsetCount, info->pDynamicOffsets);
    if (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
        de->next_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, info->layout, info->firstSet,
                                       info->descriptorSetCount, info->pDescriptorSets,
                                       info->dynamicOffsetCount, info->pDynamicOffsets);
    if (info->stageFlags & ~(M6_GFX_STAGES | VK_SHADER_STAGE_COMPUTE_BIT))   /* ray tracing etc. */
        de->next_CmdBindDescriptorSets2(cb, info);
    m6_note("vkCmdBindDescriptorSets2");
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushConstants2(VkCommandBuffer cb, const VkPushConstantsInfo *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (!info->layout || !de->next_CmdPushConstants) {
        de->next_CmdPushConstants2(cb, info);
        return;
    }
    de->next_CmdPushConstants(cb, info->layout, info->stageFlags, info->offset, info->size, info->pValues);
    m6_note("vkCmdPushConstants2");
}

static PFN_vkVoidFunction m6_device_proc(DeviceEntry *de, const char *pName)
{
    if (!split_bind2_enabled())
        return NULL;
    if (strcmp(pName, "vkCmdBindDescriptorSets2") == 0 || strcmp(pName, "vkCmdBindDescriptorSets2KHR") == 0)
        return de->next_CmdBindDescriptorSets2 ? (PFN_vkVoidFunction)compat_vkCmdBindDescriptorSets2 : NULL;
    if (strcmp(pName, "vkCmdPushConstants2") == 0 || strcmp(pName, "vkCmdPushConstants2KHR") == 0)
        return de->next_CmdPushConstants2 ? (PFN_vkVoidFunction)compat_vkCmdPushConstants2 : NULL;
    return NULL;
}
