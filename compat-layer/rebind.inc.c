/* ---- MALI_COMPAT_REBIND_COMPUTE=1: re-emit compute state before every dispatch ----
 * MH Rise (vkd3d-proton) faults in the Attribute Descriptor Cache reading 0 + index*32
 * (descriptor table base NULL) in a compute copy shader, although the app's compute
 * bindings are correct at every dispatch (MALI_COMPAT_TRACE_WATCH, 43k dispatches).
 * Suspected libmali bug: an internal meta operation (copy/fill/clear done with driver
 * compute shaders) or a state flush leaves a resource table unset. Workaround: remember
 * the app's compute pipeline, descriptor sets and push constants per command buffer and
 * bind them again right before each vkCmdDispatch*. */
typedef struct {
    VkPipeline pipe;
    VkPipelineLayout lay[8];
    VkDescriptorSet set[8];
    uint32_t ndyn[8], dyn[8][8];
    VkPipelineLayout pclay;
    VkShaderStageFlags pcst;
    uint8_t pc[256];
    uint32_t pclen;          /* highest byte written + 1 */
} RbCb;

static U64Map g_rbcbs;
static pthread_mutex_t g_rblock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_rb_count;

static int rebind_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_REBIND_COMPUTE");
        v = e && e[0] == '1';
        if (v) fprintf(stderr, "mali-compat: compute pipeline/descriptor sets/push constants re-bound before every dispatch (MALI_COMPAT_REBIND_COMPUTE=1)\n");
    }
    return v;
}

static RbCb *rb_cb(VkCommandBuffer cb, int create)   /* g_rblock held */
{
    RbCb *r = (RbCb *)u64map_get(&g_rbcbs, HKEY(cb));
    if (!r && create) { r = (RbCb *)calloc(1, sizeof(*r)); if (r) u64map_put(&g_rbcbs, HKEY(cb), r); }
    return r;
}

static void rebind_cb_begin(VkCommandBuffer cb)
{
    if (!rebind_enabled()) return;
    pthread_mutex_lock(&g_rblock);
    RbCb *r = rb_cb(cb, 0);
    if (r) memset(r, 0, sizeof(*r));
    pthread_mutex_unlock(&g_rblock);
}

static void rebind_cb_free(VkCommandBuffer cb)
{
    if (!rebind_enabled()) return;
    pthread_mutex_lock(&g_rblock);
    free(u64map_del(&g_rbcbs, HKEY(cb)));
    pthread_mutex_unlock(&g_rblock);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        pthread_mutex_lock(&g_rblock);
        RbCb *r = rb_cb(cb, 1);
        if (r) r->pipe = p;
        pthread_mutex_unlock(&g_rblock);
    }
    de->rb_next_CmdBindPipeline(cb, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout lay,
                                                              uint32_t first, uint32_t n, const VkDescriptorSet *sets,
                                                              uint32_t ndyn, const uint32_t *dyn)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        pthread_mutex_lock(&g_rblock);
        RbCb *r = rb_cb(cb, 1);
        /* dynamic offsets: only kept when each set has at most 8 (vkd3d bindless sets have none) */
        uint32_t used = 0;
        for (uint32_t i = 0; r && i < n && first + i < 8; i++) {
            r->set[first + i] = sets[i];
            r->lay[first + i] = lay;
            r->ndyn[first + i] = 0;
        }
        if (r && ndyn && n == 1 && first < 8 && ndyn <= 8) {
            r->ndyn[first] = ndyn;
            memcpy(r->dyn[first], dyn, ndyn * 4);
            used = ndyn;
        }
        (void)used;
        pthread_mutex_unlock(&g_rblock);
    }
    de->rb_next_CmdBindDescriptorSets(cb, bp, lay, first, n, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout lay, VkShaderStageFlags st,
                                                         uint32_t off, uint32_t size, const void *v)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if ((st & VK_SHADER_STAGE_COMPUTE_BIT) && off + size <= 256) {
        pthread_mutex_lock(&g_rblock);
        RbCb *r = rb_cb(cb, 1);
        if (r) {
            if (r->pclay != lay) { r->pclen = 0; }
            r->pclay = lay; r->pcst = st;
            memcpy(r->pc + off, v, size);
            if (off + size > r->pclen) r->pclen = off + size;
        }
        pthread_mutex_unlock(&g_rblock);
    }
    de->rb_next_CmdPushConstants(cb, lay, st, off, size, v);
}

/* re-emit before a dispatch */
static void rb_reemit(DeviceEntry *de, VkCommandBuffer cb)
{
    RbCb c;
    pthread_mutex_lock(&g_rblock);
    RbCb *r = rb_cb(cb, 0);
    int have = r != NULL;
    if (have) c = *r;
    pthread_mutex_unlock(&g_rblock);
    if (!have) return;
    if (c.pipe) de->rb_next_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pipe);
    for (uint32_t i = 0; i < 8; i++)
        if (c.set[i])
            de->rb_next_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.lay[i], i, 1, &c.set[i],
                                              c.ndyn[i], c.ndyn[i] ? c.dyn[i] : NULL);
    if (c.pclay && c.pclen)
        de->rb_next_CmdPushConstants(cb, c.pclay, c.pcst, 0, c.pclen, c.pc);
    uint64_t n = __atomic_add_fetch(&g_rb_count, 1, __ATOMIC_RELAXED);
    if ((n & (n - 1)) == 0)
        fprintf(stderr, "mali-compat: REBIND_COMPUTE: %llu dispatches re-bound\n", (unsigned long long)n);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    rb_reemit(de, cb);
    de->rb_next_CmdDispatch(cb, x, y, z);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    rb_reemit(de, cb);
    de->rb_next_CmdDispatchIndirect(cb, b, o);
}

static VKAPI_ATTR void VKAPI_CALL rb_vkCmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz,
                                                        uint32_t x, uint32_t y, uint32_t z)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    rb_reemit(de, cb);
    de->rb_next_CmdDispatchBase(cb, bx, by, bz, x, y, z);
}

#define RB_PROC(fname, field, fn) \
    if (strcmp(pName, fname) == 0) return de->field ? (PFN_vkVoidFunction)fn : NULL
/* Called from compat_GetDeviceProcAddr BEFORE the trace hooks; when it returns a hook, the
 * next_* pointers it calls are the ones the trace layer would have called. */
static PFN_vkVoidFunction rebind_device_proc(DeviceEntry *de, const char *pName)
{
    if (!rebind_enabled() || strncmp(pName, "vkCmd", 5) != 0)
        return NULL;
    RB_PROC("vkCmdBindPipeline", rb_next_CmdBindPipeline, rb_vkCmdBindPipeline);
    RB_PROC("vkCmdBindDescriptorSets", rb_next_CmdBindDescriptorSets, rb_vkCmdBindDescriptorSets);
    RB_PROC("vkCmdPushConstants", rb_next_CmdPushConstants, rb_vkCmdPushConstants);
    RB_PROC("vkCmdDispatch", rb_next_CmdDispatch, rb_vkCmdDispatch);
    RB_PROC("vkCmdDispatchIndirect", rb_next_CmdDispatchIndirect, rb_vkCmdDispatchIndirect);
    RB_PROC("vkCmdDispatchBase", rb_next_CmdDispatchBase, rb_vkCmdDispatchBase);
    RB_PROC("vkCmdDispatchBaseKHR", rb_next_CmdDispatchBase, rb_vkCmdDispatchBase);
    return NULL;
}
#undef RB_PROC
