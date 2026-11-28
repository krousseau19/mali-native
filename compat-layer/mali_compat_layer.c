#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/*
 * Mali Compatibility Layer for ChromeOS libmali (r51p0) + Mesa Zink
 *
 * Based on Sky1-Linux vk-compat-layer, extended with full VK_EXT_robustness2
 * (nullDescriptor) emulation so Mesa 26+ Zink (OpenGL 4.6 on Vulkan) runs
 * natively on ChromeOS's proprietary Mali-G925-Immortalis driver.
 *
 * Features:
 *   - Emulates VK_EXT_robustness2 (nullDescriptor = VK_TRUE) using per-device
 *     zero-filled dummy buffer / bufferView / imageView / sampler substituted
 *     for VK_NULL_HANDLE in vkUpdateDescriptorSets, vkCmdPushDescriptorSetKHR,
 *     vkUpdateDescriptorSetWithTemplate(KHR), vkCmdPushDescriptorSetWithTemplateKHR,
 *     vkCmdBindVertexBuffers, and vkCmdBindVertexBuffers2(EXT).
 *   - Advertises and injects VK_EXT_physical_device_drm pointing to /dev/dri/renderD*
 *     so Mesa Zink can match Mali Vulkan to the DRM render node.
 *   - Strips unsupported fillModeNonSolid / extendedDynamicState3PolygonMode and
 *     provides a no-op vkCmdSetPolygonModeEXT stub.
 *   - Emulates COMPOSITE_ALPHA_OPAQUE via PRE_MULTIPLIED.
 *   - Fixes VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT reporting 0.
 *   - Advertises VK_EXT_vertex_attribute_divisor (mapped to libmali's KHR) and
 *     emulates vertexAttributeInstanceRateZeroDivisor by rewriting divisor 0
 *     to UINT32_MAX (identical result: index = firstInstance) in pipelines and
 *     vkCmdSetVertexInputEXT. Required by vkd3d-proton (D3D12).
 *   - MALI_COMPAT_FAKE_TEXEL_ALIGN=1: report storageTexelBufferOffsetSingleTexelAlignment
 *     (libmali needs 64-byte storage texel buffer offsets). NOT exact: misaligned
 *     storage texel views are counted and reported on stderr. Only for vkd3d-proton.
 *   - MALI_COMPAT_FAKE_ROBUSTNESS2=1: report robustBufferAccess2/robustImageAccess2
 *     (required by vkd3d-proton); core robustBufferAccess is enabled instead.
 *   - MALI_COMPAT_EMULATE_BC=1: BC1..BC7 texture emulation (see bc_emu.inc.c).
 *   - MALI_COMPAT_FAKE_CLIPCULL=1: report shaderClip/CullDistance (stripped at device creation).
 */

static int g_debug = -1;
static int debug_enabled(void)
{
    if (g_debug < 0)
        g_debug = (getenv("MALI_COMPAT_DEBUG") != NULL) ? 1 : 0;
    return g_debug;
}

static int g_zink_safe = -1;
static int zink_safe_enabled(void)
{
    if (g_zink_safe < 0) {
        const char *env = getenv("MALI_COMPAT_ZINK_SAFE");
        g_zink_safe = (env && env[0] == '1') ? 1 : 0;
    }
    return g_zink_safe;
}

/* multiViewport is faked (only viewport 0 is real) so that DXVK/vkd3d accept the
 * device. Apps that really use gl_ViewportIndex / viewport arrays (Blender EEVEE
 * shadows) then write out of bounds -> DATA_INVALID_FAULT / DEVICE_LOST.
 * MALI_COMPAT_FAKE_MULTIVIEWPORT=0 reports the real limit (1). */
static int g_fake_mv = -1;
static int fake_multiviewport_enabled(void)
{
    if (g_fake_mv < 0) {
        const char *env = getenv("MALI_COMPAT_FAKE_MULTIVIEWPORT");
        g_fake_mv = (env && env[0] == '0') ? 0 : !zink_safe_enabled();
    }
    return g_fake_mv;
}

static int g_fake_texel_align = -1;
static int fake_texel_align_enabled(void)
{
    if (g_fake_texel_align < 0) {
        const char *env = getenv("MALI_COMPAT_FAKE_TEXEL_ALIGN");
        g_fake_texel_align = (env && env[0] == '1') ? 1 : 0;
    }
    return g_fake_texel_align;
}

static int g_fake_rb2 = -1;
static int fake_rb2_enabled(void)
{
    if (g_fake_rb2 < 0) {
        const char *env = getenv("MALI_COMPAT_FAKE_ROBUSTNESS2");
        g_fake_rb2 = (env && env[0] == '1') ? 1 : 0;
    }
    return g_fake_rb2;
}

static int g_fake_clipcull = -1;
static int fake_clipcull_enabled(void)
{
    if (g_fake_clipcull < 0) {
        const char *env = getenv("MALI_COMPAT_FAKE_CLIPCULL");
        const char *env2 = getenv("MALI_COMPAT_EMULATE_CLIP");
        g_fake_clipcull = ((env && env[0] == '1') || (env2 && env2[0] == '1')) ? 1 : 0;
    }
    return g_fake_clipcull;
}

#define MAX_INFLIGHT_QUEUES 8
#define MAX_INFLIGHT_RING   16

static int g_max_inflight = -1;
static int max_inflight_limit(void)
{
    if (g_max_inflight < 0) {
        const char *env = getenv("MALI_COMPAT_MAX_INFLIGHT");
        if (env && *env) {
            int v = atoi(env);
            if (v < 0) v = 0;
            if (v > MAX_INFLIGHT_RING) v = MAX_INFLIGHT_RING;
            g_max_inflight = v;
        } else {
            /* On ChromeOS libmali r51p0, each live VkCommandBuffer with a
             * renderpass pins 4-5 x 16MB of /dev/mali0 CSF memory forever
             * (high-water mark cached until vkDestroyDevice), and each
             * zink_batch_state adds ~12MB of descriptor pools (~20MB RSS
             * total). Throttling in-flight submissions to 3 prevents Zink
             * from piling up hundreds of batch states during Unity/DX11
             * loading bursts (which otherwise exhausts 15GB RAM and freezes
             * the Chromebook). */
            g_max_inflight = zink_safe_enabled() ? 3 : 0;
        }
    }
    return g_max_inflight;
}

static int ext_in_csv(const char *csv, const char *name)
{
    if (!csv || !*csv || !name)
        return 0;
    size_t nlen = strlen(name);
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == nlen && memcmp(p, name, nlen) == 0)
            return 1;
        if (!comma)
            break;
        p = comma + 1;
    }
    return 0;
}

/* Extensions exposed by ChromeOS libmali r51p0 that trigger CSF command-stream
 * faults (CS_BUS_FAULT / FATAL_CS_INVALID_INSTRUCTION / VK_ERROR_DEVICE_LOST)
 * when driven by Mesa 26.x Zink on Unity/DX11 games. Hidden when
 * MALI_COMPAT_ZINK_SAFE=1 so Zink uses battle-tested Vulkan 1.2/1.3 paths. */
static int is_zink_unsafe_ext(const char *name)
{
    if (!name)
        return 0;
    const char *custom = getenv("MALI_COMPAT_HIDE_EXTS");
    if (custom)
        return ext_in_csv(custom, name);
    if (!zink_safe_enabled())
        return 0;
    if (strcmp(name, "VK_EXT_host_image_copy") == 0 ||
        strcmp(name, "VK_EXT_vertex_input_dynamic_state") == 0 ||
        strcmp(name, "VK_EXT_extended_dynamic_state3") == 0 ||
        strcmp(name, "VK_KHR_dynamic_rendering") == 0 ||
        strcmp(name, "VK_KHR_dynamic_rendering_local_read") == 0 ||
        strcmp(name, "VK_EXT_dynamic_rendering_unused_attachments") == 0 ||
        strcmp(name, "VK_EXT_multisampled_render_to_single_sampled") == 0 ||
        strcmp(name, "VK_KHR_maintenance6") == 0 ||
        strcmp(name, "VK_KHR_pipeline_library") == 0) {
        return 1;
    }
    const char *no_push = getenv("MALI_COMPAT_NO_PUSH_DESC");
    if (no_push && no_push[0] == '1' && strcmp(name, "VK_KHR_push_descriptor") == 0)
        return 1;
    const char *no_afbc = getenv("MALI_COMPAT_NO_AFBC");
    if (no_afbc && no_afbc[0] == '1' &&
        (strcmp(name, "VK_EXT_image_compression_control") == 0 ||
         strcmp(name, "VK_EXT_image_compression_control_swapchain") == 0))
        return 1;
    return 0;
}

#define COMPAT_LOG(...) do { if (debug_enabled()) fprintf(stderr, "mali-compat: " __VA_ARGS__); } while (0)

/* ---- Cached DRM render node major/minor ---- */

static int64_t g_render_major = -1;
static int64_t g_render_minor = -1;

static void detect_render_node(void)
{
    if (g_render_major >= 0)
        return;

    DIR *dir = opendir("/dev/dri");
    if (!dir) {
        g_render_major = 0;
        g_render_minor = 0;
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "renderD", 7) != 0)
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/dri/%s", ent->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISCHR(st.st_mode)) {
            g_render_major = major(st.st_rdev);
            g_render_minor = minor(st.st_rdev);
            closedir(dir);
            return;
        }
    }

    closedir(dir);
    g_render_major = 0;
    g_render_minor = 0;
}

/* ---- Dispatch tables (per-instance / per-device) ---- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr next_gipa;
} InstanceEntry;

#define MAX_INSTANCES 16
static InstanceEntry g_instances[MAX_INSTANCES];

static void *dispatch_key(void *obj)
{
    return *(void **)obj;
}

static InstanceEntry *find_instance_by_key_locked(void *key)
{
    for (int i = 0; i < MAX_INSTANCES; i++) {
        if (g_instances[i].instance && dispatch_key(g_instances[i].instance) == key)
            return &g_instances[i];
    }
    /* Fallback to first valid instance if key lookup fails */
    for (int i = 0; i < MAX_INSTANCES; i++) {
        if (g_instances[i].instance)
            return &g_instances[i];
    }
    return NULL;
}

static InstanceEntry *get_instance_entry(void *obj)
{
    pthread_mutex_lock(&g_lock);
    InstanceEntry *e = find_instance_by_key_locked(obj ? dispatch_key(obj) : NULL);
    pthread_mutex_unlock(&g_lock);
    return e;
}

typedef struct TemplateEntry {
    VkDescriptorUpdateTemplate handle;
    uint32_t entry_count;
    VkDescriptorUpdateTemplateEntry *entries;
    size_t max_data_size;
    struct TemplateEntry *next;
} TemplateEntry;

typedef struct {
    VkDevice device;
    VkPhysicalDevice phys_dev;
    PFN_vkGetDeviceProcAddr next_gdpa;

    /* Next function pointers used on hot paths */
    PFN_vkUpdateDescriptorSets next_UpdateDescriptorSets;
    PFN_vkCmdPushDescriptorSetKHR next_CmdPushDescriptorSetKHR;
    PFN_vkCmdPushDescriptorSet2 next_CmdPushDescriptorSet2;
    PFN_vkCmdBindDescriptorSets next_CmdBindDescriptorSets;
    PFN_vkCmdBindPipeline rb_next_CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets rb_next_CmdBindDescriptorSets;
    PFN_vkCmdPushConstants rb_next_CmdPushConstants;
    PFN_vkCmdDispatch rb_next_CmdDispatch;
    PFN_vkCmdDispatchIndirect rb_next_CmdDispatchIndirect;
    PFN_vkCmdDispatchBase rb_next_CmdDispatchBase;
    PFN_vkCmdBindDescriptorSets2 next_CmdBindDescriptorSets2;
    PFN_vkCmdPushConstants next_CmdPushConstants;
    PFN_vkCmdPushConstants2 next_CmdPushConstants2;
    PFN_vkCreateDescriptorUpdateTemplate next_CreateDescriptorUpdateTemplate;
    PFN_vkDestroyDescriptorUpdateTemplate next_DestroyDescriptorUpdateTemplate;
    PFN_vkUpdateDescriptorSetWithTemplate next_UpdateDescriptorSetWithTemplate;
    PFN_vkCmdPushDescriptorSetWithTemplateKHR next_CmdPushDescriptorSetWithTemplateKHR;
    PFN_vkCmdPushDescriptorSetWithTemplate2 next_CmdPushDescriptorSetWithTemplate2;
    PFN_vkCmdBindVertexBuffers next_CmdBindVertexBuffers;
    PFN_vkCmdBindVertexBuffers2 next_CmdBindVertexBuffers2;
    PFN_vkCmdBindIndexBuffer next_CmdBindIndexBuffer;
    PFN_vkCmdBindIndexBuffer2 next_CmdBindIndexBuffer2;
    PFN_vkCmdSetViewport next_CmdSetViewport;
    PFN_vkCmdSetScissor next_CmdSetScissor;
    PFN_vkCmdSetViewportWithCount next_CmdSetViewportWithCount;
    PFN_vkCmdSetScissorWithCount next_CmdSetScissorWithCount;
    PFN_vkCreateGraphicsPipelines next_CreateGraphicsPipelines;
    PFN_vkCmdSetVertexInputEXT next_CmdSetVertexInputEXT;
    PFN_vkCreateBufferView next_CreateBufferView;
    uint32_t real_storage_texel_align;
    PFN_vkCreateSwapchainKHR next_CreateSwapchainKHR;
    PFN_vkQueueSubmit next_QueueSubmit;
    PFN_vkQueueSubmit2 next_QueueSubmit2;
    PFN_vkCreateFence next_CreateFence;
    PFN_vkDestroyFence next_DestroyFence;
    PFN_vkWaitForFences next_WaitForFences;
    PFN_vkWaitSemaphores next_WaitSemaphores;
    PFN_vkGetFenceStatus next_GetFenceStatus;
    PFN_vkQueueWaitIdle next_QueueWaitIdle;
    PFN_vkDeviceWaitIdle next_DeviceWaitIdle;
    PFN_vkResetFences next_ResetFences;
    PFN_vkDestroyDevice next_DestroyDevice;

    /* Per-queue in-flight fence ring to cap libmali CSF 16MB pool high-water mark */
    pthread_mutex_t throttle_lock;
    int throttle_lock_init;
    struct {
        VkQueue queue;
        VkFence fences[MAX_INFLIGHT_RING];
        uint8_t pending[MAX_INFLIGHT_RING];
        uint32_t next_slot;
        int ring_size;
        void *dbg[MAX_INFLIGHT_RING];
    } qthrottle[MAX_INFLIGHT_QUEUES];

    /* Dummy zeroed resources for nullDescriptor emulation */
    int dummy_ready;
    int device_lost_logged;
    VkDeviceSize dummy_buf_size;
    VkBuffer dummy_buf;
    VkDeviceMemory dummy_buf_mem;
    VkBufferView dummy_buf_view;
    VkImage dummy_img;
    VkDeviceMemory dummy_img_mem;
    VkImageView dummy_img_view;
    VkSampler dummy_sampler;

    pthread_rwlock_t templates_lock;
    int templates_lock_init;
    TemplateEntry *templates;

    /* BCn emulation (bc_emu.inc.c) */
    VkPhysicalDeviceMemoryProperties memprops;
    pthread_mutex_t stage_lock;
    struct StageChunk *free_chunks;
    VkDeviceSize free_bytes;
    PFN_vkCreateImage next_CreateImage;
    PFN_vkGetImageMemoryRequirements next_GetImageMemoryRequirements;
    PFN_vkDestroyImage next_DestroyImage;
    PFN_vkCreateImageView next_CreateImageView;
    PFN_vkGetDeviceImageMemoryRequirements next_GetDeviceImageMemoryRequirements;
    PFN_vkCmdCopyBufferToImage next_CmdCopyBufferToImage;
    PFN_vkCmdCopyBufferToImage2 next_CmdCopyBufferToImage2;
    PFN_vkCmdCopyImage next_CmdCopyImage;
    PFN_vkCmdCopyImage2 next_CmdCopyImage2;
    PFN_vkCmdCopyImageToBuffer next_CmdCopyImageToBuffer;
    PFN_vkCmdCopyImageToBuffer2 next_CmdCopyImageToBuffer2;
    PFN_vkAllocateMemory next_AllocateMemory;
    PFN_vkFreeMemory next_FreeMemory;
    PFN_vkMapMemory next_MapMemory;
    PFN_vkUnmapMemory next_UnmapMemory;
    PFN_vkMapMemory2 next_MapMemory2;
    PFN_vkUnmapMemory2 next_UnmapMemory2;
    PFN_vkCreateBuffer next_CreateBuffer;
    PFN_vkDestroyBuffer next_DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements next_GetBufferMemoryRequirements;
    PFN_vkBindBufferMemory next_BindBufferMemory;
    PFN_vkBindBufferMemory2 next_BindBufferMemory2;
    PFN_vkAllocateCommandBuffers next_AllocateCommandBuffers;
    PFN_vkFreeCommandBuffers next_FreeCommandBuffers;
    PFN_vkBeginCommandBuffer next_BeginCommandBuffer;
    PFN_vkResetCommandBuffer next_ResetCommandBuffer;
    PFN_vkResetCommandPool next_ResetCommandPool;
    PFN_vkDestroyCommandPool next_DestroyCommandPool;
    PFN_vkCmdExecuteCommands next_CmdExecuteCommands;
    PFN_vkCmdDraw next_CmdDraw;
    PFN_vkCmdDrawIndexed next_CmdDrawIndexed;
    PFN_vkCmdDrawIndirect next_CmdDrawIndirect;
    PFN_vkCmdDrawIndexedIndirect next_CmdDrawIndexedIndirect;
    PFN_vkCmdDrawIndirectCount next_CmdDrawIndirectCount;
    PFN_vkCmdDrawIndexedIndirectCount next_CmdDrawIndexedIndirectCount;
    PFN_vkCmdBeginRendering next_CmdBeginRendering;
    PFN_vkCmdEndRendering next_CmdEndRendering;
    PFN_vkGetDeviceFaultInfoEXT next_GetDeviceFaultInfoEXT;
    PFN_vkCreateDescriptorSetLayout next_CreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout next_DestroyDescriptorSetLayout;
    PFN_vkAllocateDescriptorSets next_AllocateDescriptorSets;
    PFN_vkGetBufferDeviceAddress next_GetBufferDeviceAddress;
    int fault_enabled;
    int fault_reported;
    PFN_vkCreateShaderModule next_CreateShaderModule;
    PFN_vkDestroyShaderModule next_DestroyShaderModule;
    /* persistent driver pipeline cache (MALI_COMPAT_PIPELINE_CACHE) */
    PFN_vkCreateComputePipelines next_CreateComputePipelines;
    PFN_vkCreatePipelineCache next_CreatePipelineCache;
    PFN_vkDestroyPipelineCache next_DestroyPipelineCache;
    PFN_vkGetPipelineCacheData next_GetPipelineCacheData;
    VkPipelineCache pcache;
    pthread_mutex_t pcache_lock;
    uint64_t pcache_new;
    double pcache_last_save;
    struct DeferState *defer;   /* MALI_COMPAT_DEFER_DESTROY (defer.inc.c) */
    PFN_vkCmdBindPipeline next_CmdBindPipeline;       /* MALI_COMPAT_TRACE (trace.inc.c) */
    PFN_vkCmdDispatch next_CmdDispatch;
    PFN_vkCmdDispatchIndirect next_CmdDispatchIndirect;
} DeviceEntry;

#define MAX_DEVICES 16
static DeviceEntry g_devices[MAX_DEVICES];

static DeviceEntry *find_device_by_key_locked(void *key)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i].device && dispatch_key(g_devices[i].device) == key)
            return &g_devices[i];
    }
    return NULL;
}

static DeviceEntry *get_device_entry(void *obj)
{
    if (!obj)
        return NULL;
    pthread_mutex_lock(&g_lock);
    DeviceEntry *e = find_device_by_key_locked(dispatch_key(obj));
    pthread_mutex_unlock(&g_lock);
    return e;
}

/* ---- Dummy zeroed resource creation / cleanup ---- */

static uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties *props,
                                 uint32_t type_bits,
                                 VkMemoryPropertyFlags required)
{
    for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (props->memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
        if (type_bits & (1u << i))
            return i;
    }
    return UINT32_MAX;
}

static void device_lost_hit(DeviceEntry *de, const char *where);
static int emu_bc_enabled(void);
static void trace_cb_begin(VkCommandBuffer cb);
static void trace_cb_free(VkCommandBuffer cb);
static void trace_note_pipeline(VkPipeline pipe, int bp, uint32_t nst, const VkPipelineShaderStageCreateInfo *st);
#include "defer.inc.c"
#include "stall.inc.c"
#include "m6.inc.c"
static void rebind_cb_begin(VkCommandBuffer cb);
static void rebind_cb_free(VkCommandBuffer cb);
#include "bc_emu.inc.c"
#include "rebind.inc.c"
static void crashlog_install(void);
static void pcache_init(DeviceEntry *de);
static void pcache_save(DeviceEntry *de, const char *why);

static void transition_dummy_image_to_general(DeviceEntry *de, uint32_t queue_family_index, VkImageLayout old_layout)
{
    if (!de->dummy_img)
        return;

    PFN_vkGetDeviceQueue fn_get_queue =
        (PFN_vkGetDeviceQueue)de->next_gdpa(de->device, "vkGetDeviceQueue");
    PFN_vkCreateCommandPool fn_create_pool =
        (PFN_vkCreateCommandPool)de->next_gdpa(de->device, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool fn_destroy_pool =
        (PFN_vkDestroyCommandPool)de->next_gdpa(de->device, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers fn_alloc_cb =
        (PFN_vkAllocateCommandBuffers)de->next_gdpa(de->device, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer fn_begin_cb =
        (PFN_vkBeginCommandBuffer)de->next_gdpa(de->device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer fn_end_cb =
        (PFN_vkEndCommandBuffer)de->next_gdpa(de->device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier fn_barrier =
        (PFN_vkCmdPipelineBarrier)de->next_gdpa(de->device, "vkCmdPipelineBarrier");
    PFN_vkQueueSubmit fn_submit = de->next_QueueSubmit;
    PFN_vkQueueWaitIdle fn_qwait =
        (PFN_vkQueueWaitIdle)de->next_gdpa(de->device, "vkQueueWaitIdle");

    if (!fn_get_queue || !fn_create_pool || !fn_destroy_pool || !fn_alloc_cb ||
        !fn_begin_cb || !fn_end_cb || !fn_barrier || !fn_submit || !fn_qwait)
        return;

    VkQueue q = VK_NULL_HANDLE;
    fn_get_queue(de->device, queue_family_index, 0, &q);
    if (!q)
        return;

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = queue_family_index,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    if (fn_create_pool(de->device, &cpci, NULL, &pool) != VK_SUCCESS)
        return;

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (fn_alloc_cb(de->device, &cbai, &cb) == VK_SUCCESS) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        if (fn_begin_cb(cb, &bi) == VK_SUCCESS) {
            VkImageMemoryBarrier bar = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = old_layout,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = de->dummy_img,
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            };
            fn_barrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0, 0, NULL, 0, NULL, 1, &bar);
            if (fn_end_cb(cb) == VK_SUCCESS) {
                VkSubmitInfo si = {
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .commandBufferCount = 1,
                    .pCommandBuffers = &cb,
                };
                if (fn_submit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS) {
                    fn_qwait(q);
                    COMPAT_LOG("dummy_img transitioned to VK_IMAGE_LAYOUT_GENERAL\n");
                }
            }
        }
    }
    fn_destroy_pool(de->device, pool, NULL);
}

static void init_dummy_resources(DeviceEntry *de, InstanceEntry *ie, uint32_t queue_family_index)
{
    PFN_vkGetPhysicalDeviceMemoryProperties fn_mem_props =
        (PFN_vkGetPhysicalDeviceMemoryProperties)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateBuffer fn_create_buf =
        (PFN_vkCreateBuffer)de->next_gdpa(de->device, "vkCreateBuffer");
    PFN_vkGetBufferMemoryRequirements fn_buf_req =
        (PFN_vkGetBufferMemoryRequirements)de->next_gdpa(de->device, "vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory fn_alloc_mem =
        (PFN_vkAllocateMemory)de->next_gdpa(de->device, "vkAllocateMemory");
    PFN_vkBindBufferMemory fn_bind_buf =
        (PFN_vkBindBufferMemory)de->next_gdpa(de->device, "vkBindBufferMemory");
    PFN_vkMapMemory fn_map_mem =
        (PFN_vkMapMemory)de->next_gdpa(de->device, "vkMapMemory");
    PFN_vkUnmapMemory fn_unmap_mem =
        (PFN_vkUnmapMemory)de->next_gdpa(de->device, "vkUnmapMemory");
    PFN_vkCreateBufferView fn_create_bview =
        (PFN_vkCreateBufferView)de->next_gdpa(de->device, "vkCreateBufferView");
    PFN_vkCreateImage fn_create_img =
        (PFN_vkCreateImage)de->next_gdpa(de->device, "vkCreateImage");
    PFN_vkGetImageMemoryRequirements fn_img_req =
        (PFN_vkGetImageMemoryRequirements)de->next_gdpa(de->device, "vkGetImageMemoryRequirements");
    PFN_vkBindImageMemory fn_bind_img =
        (PFN_vkBindImageMemory)de->next_gdpa(de->device, "vkBindImageMemory");
    PFN_vkCreateImageView fn_create_iview =
        (PFN_vkCreateImageView)de->next_gdpa(de->device, "vkCreateImageView");
    PFN_vkCreateSampler fn_create_sampler =
        (PFN_vkCreateSampler)de->next_gdpa(de->device, "vkCreateSampler");

    if (!fn_mem_props || !fn_create_buf || !fn_buf_req || !fn_alloc_mem ||
        !fn_bind_buf || !fn_create_bview || !fn_create_img || !fn_img_req ||
        !fn_bind_img || !fn_create_iview || !fn_create_sampler) {
        return;
    }

    VkPhysicalDeviceMemoryProperties mem_props = {0};
    fn_mem_props(de->phys_dev, &mem_props);

    /* 1. Dummy 256KB zeroed buffer + buffer view (large enough to absorb OOB
     * reads from unbound vertex/index/uniform/storage buffers safely). */
    de->dummy_buf_size = 262144;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = de->dummy_buf_size,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (fn_create_buf(de->device, &bci, NULL, &de->dummy_buf) == VK_SUCCESS) {
        VkMemoryRequirements req = {0};
        fn_buf_req(de->device, de->dummy_buf, &req);
        uint32_t mtype = find_memory_type(&mem_props, req.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mtype != UINT32_MAX) {
            VkMemoryAllocateInfo mai = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = req.size,
                .memoryTypeIndex = mtype,
            };
            if (fn_alloc_mem(de->device, &mai, NULL, &de->dummy_buf_mem) == VK_SUCCESS) {
                if (fn_map_mem && fn_unmap_mem &&
                    (mem_props.memoryTypes[mtype].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                    void *ptr = NULL;
                    if (fn_map_mem(de->device, de->dummy_buf_mem, 0, req.size, 0, &ptr) == VK_SUCCESS && ptr) {
                        memset(ptr, 0, req.size);
                        fn_unmap_mem(de->device, de->dummy_buf_mem);
                    }
                }
                fn_bind_buf(de->device, de->dummy_buf, de->dummy_buf_mem, 0);

                VkBufferViewCreateInfo bvci = {
                    .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
                    .buffer = de->dummy_buf,
                    .format = VK_FORMAT_R8G8B8A8_UNORM,
                    .offset = 0,
                    .range = VK_WHOLE_SIZE,
                };
                fn_create_bview(de->device, &bvci, NULL, &de->dummy_buf_view);
            }
        }
    }

    /* 2. Dummy 1x1x1 linear zeroed image + imageView + sampler.
     * Use VK_IMAGE_TILING_LINEAR + VK_IMAGE_LAYOUT_PREINITIALIZED (verified supported
     * for R8G8B8A8_UNORM SAMPLED|STORAGE|TRANSFER_DST on Mali-G925) so CPU-zeroed
     * texels are valid in GENERAL layout without corrupting Mali AFBC headers. */
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { 1, 1, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    VkResult img_res = fn_create_img(de->device, &ici, NULL, &de->dummy_img);
    if (img_res != VK_SUCCESS) {
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        img_res = fn_create_img(de->device, &ici, NULL, &de->dummy_img);
    }
    if (img_res == VK_SUCCESS) {
        VkMemoryRequirements req = {0};
        fn_img_req(de->device, de->dummy_img, &req);
        uint32_t mtype = find_memory_type(&mem_props, req.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mtype != UINT32_MAX) {
            VkMemoryAllocateInfo mai = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = req.size,
                .memoryTypeIndex = mtype,
            };
            if (fn_alloc_mem(de->device, &mai, NULL, &de->dummy_img_mem) == VK_SUCCESS) {
                if (fn_map_mem && fn_unmap_mem &&
                    (mem_props.memoryTypes[mtype].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                    void *ptr = NULL;
                    if (fn_map_mem(de->device, de->dummy_img_mem, 0, req.size, 0, &ptr) == VK_SUCCESS && ptr) {
                        memset(ptr, 0, req.size);
                        fn_unmap_mem(de->device, de->dummy_img_mem);
                    }
                }
                fn_bind_img(de->device, de->dummy_img, de->dummy_img_mem, 0);

                VkImageViewCreateInfo ivci = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                    .image = de->dummy_img,
                    .viewType = VK_IMAGE_VIEW_TYPE_2D,
                    .format = VK_FORMAT_R8G8B8A8_UNORM,
                    .subresourceRange = {
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .baseMipLevel = 0,
                        .levelCount = 1,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                };
                fn_create_iview(de->device, &ivci, NULL, &de->dummy_img_view);
                transition_dummy_image_to_general(de, queue_family_index, ici.initialLayout);
            }
        }
    }

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    fn_create_sampler(de->device, &sci, NULL, &de->dummy_sampler);

    de->dummy_ready = (de->dummy_buf != VK_NULL_HANDLE &&
                       de->dummy_buf_view != VK_NULL_HANDLE &&
                       de->dummy_img_view != VK_NULL_HANDLE &&
                       de->dummy_sampler != VK_NULL_HANDLE);
    COMPAT_LOG("dummy nullDescriptor resources initialized: ready=%d tiling=%d zink_safe=%d\n",
               de->dummy_ready, (int)ici.tiling, zink_safe_enabled());
}

static void destroy_dummy_resources(DeviceEntry *de)
{
    if (!de->next_gdpa)
        return;

    PFN_vkDestroySampler fn_ds = (PFN_vkDestroySampler)de->next_gdpa(de->device, "vkDestroySampler");
    PFN_vkDestroyImageView fn_div = (PFN_vkDestroyImageView)de->next_gdpa(de->device, "vkDestroyImageView");
    PFN_vkDestroyImage fn_di = (PFN_vkDestroyImage)de->next_gdpa(de->device, "vkDestroyImage");
    PFN_vkDestroyBufferView fn_dbv = (PFN_vkDestroyBufferView)de->next_gdpa(de->device, "vkDestroyBufferView");
    PFN_vkDestroyBuffer fn_db = (PFN_vkDestroyBuffer)de->next_gdpa(de->device, "vkDestroyBuffer");
    PFN_vkFreeMemory fn_fm = (PFN_vkFreeMemory)de->next_gdpa(de->device, "vkFreeMemory");

    if (de->dummy_sampler && fn_ds) fn_ds(de->device, de->dummy_sampler, NULL);
    if (de->dummy_img_view && fn_div) fn_div(de->device, de->dummy_img_view, NULL);
    if (de->dummy_img && fn_di) fn_di(de->device, de->dummy_img, NULL);
    if (de->dummy_img_mem && fn_fm) fn_fm(de->device, de->dummy_img_mem, NULL);
    if (de->dummy_buf_view && fn_dbv) fn_dbv(de->device, de->dummy_buf_view, NULL);
    if (de->dummy_buf && fn_db) fn_db(de->device, de->dummy_buf, NULL);
    if (de->dummy_buf_mem && fn_fm) fn_fm(de->device, de->dummy_buf_mem, NULL);

    TemplateEntry *t = de->templates;
    while (t) {
        TemplateEntry *next = t->next;
        free(t->entries);
        free(t);
        t = next;
    }
    de->templates = NULL;
    if (de->templates_lock_init) {
        pthread_rwlock_destroy(&de->templates_lock);
        de->templates_lock_init = 0;
    }
    if (de->next_DestroyFence) {
        for (int q = 0; q < MAX_INFLIGHT_QUEUES; q++) {
            for (int f = 0; f < de->qthrottle[q].ring_size; f++) {
                if (de->qthrottle[q].fences[f]) {
                    de->next_DestroyFence(de->device, de->qthrottle[q].fences[f], NULL);
                    de->qthrottle[q].fences[f] = VK_NULL_HANDLE;
                }
            }
            de->qthrottle[q].ring_size = 0;
            de->qthrottle[q].queue = VK_NULL_HANDLE;
        }
    }
    if (de->throttle_lock_init) {
        pthread_mutex_destroy(&de->throttle_lock);
        de->throttle_lock_init = 0;
    }
    de->dummy_ready = 0;
}

/* ---- Helpers for nullDescriptor descriptor patching ---- */

static int is_buffer_desc(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
           t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

static int is_texel_desc(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}

static int is_image_desc(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
           t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT ||
           t == VK_DESCRIPTOR_TYPE_SAMPLER;
}

static int writes_need_patch(uint32_t count, const VkWriteDescriptorSet *writes)
{
    for (uint32_t i = 0; i < count; i++) {
        const VkWriteDescriptorSet *w = &writes[i];
        if (is_buffer_desc(w->descriptorType) && w->pBufferInfo) {
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->pBufferInfo[j].buffer == VK_NULL_HANDLE)
                    return 1;
            }
        } else if (is_texel_desc(w->descriptorType) && w->pTexelBufferView) {
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->pTexelBufferView[j] == VK_NULL_HANDLE)
                    return 1;
            }
        } else if (is_image_desc(w->descriptorType) && w->pImageInfo) {
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    if (w->pImageInfo[j].sampler == VK_NULL_HANDLE)
                        return 1;
                } else if (w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                    if (w->pImageInfo[j].imageView == VK_NULL_HANDLE ||
                        w->pImageInfo[j].sampler == VK_NULL_HANDLE)
                        return 1;
                } else {
                    if (w->pImageInfo[j].imageView == VK_NULL_HANDLE)
                        return 1;
                }
            }
        }
    }
    return 0;
}

static VkWriteDescriptorSet *patch_writes(DeviceEntry *de, uint32_t count,
                                          const VkWriteDescriptorSet *writes,
                                          void **aux_allocs, uint32_t *aux_count)
{
    VkWriteDescriptorSet *out = (VkWriteDescriptorSet *)malloc(count * sizeof(VkWriteDescriptorSet));
    if (!out)
        return NULL;
    memcpy(out, writes, count * sizeof(VkWriteDescriptorSet));

    for (uint32_t i = 0; i < count; i++) {
        VkWriteDescriptorSet *w = &out[i];
        if (is_buffer_desc(w->descriptorType) && w->pBufferInfo) {
            int need = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->pBufferInfo[j].buffer == VK_NULL_HANDLE) { need = 1; break; }
            }
            if (need) {
                VkDescriptorBufferInfo *bi = (VkDescriptorBufferInfo *)malloc(
                    w->descriptorCount * sizeof(VkDescriptorBufferInfo));
                memcpy(bi, w->pBufferInfo, w->descriptorCount * sizeof(VkDescriptorBufferInfo));
                for (uint32_t j = 0; j < w->descriptorCount; j++) {
                    if (bi[j].buffer == VK_NULL_HANDLE) {
                        bi[j].buffer = de->dummy_buf;
                        bi[j].offset = 0;
                        bi[j].range = VK_WHOLE_SIZE;
                    }
                }
                w->pBufferInfo = bi;
                aux_allocs[(*aux_count)++] = bi;
            }
        } else if (is_texel_desc(w->descriptorType) && w->pTexelBufferView) {
            int need = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->pTexelBufferView[j] == VK_NULL_HANDLE) { need = 1; break; }
            }
            if (need) {
                VkBufferView *bv = (VkBufferView *)malloc(w->descriptorCount * sizeof(VkBufferView));
                memcpy(bv, w->pTexelBufferView, w->descriptorCount * sizeof(VkBufferView));
                for (uint32_t j = 0; j < w->descriptorCount; j++) {
                    if (bv[j] == VK_NULL_HANDLE)
                        bv[j] = de->dummy_buf_view;
                }
                w->pTexelBufferView = bv;
                aux_allocs[(*aux_count)++] = bv;
            }
        } else if (is_image_desc(w->descriptorType) && w->pImageInfo) {
            int need = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    if (w->pImageInfo[j].sampler == VK_NULL_HANDLE) { need = 1; break; }
                } else if (w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                    if (w->pImageInfo[j].imageView == VK_NULL_HANDLE ||
                        w->pImageInfo[j].sampler == VK_NULL_HANDLE) { need = 1; break; }
                } else if (w->pImageInfo[j].imageView == VK_NULL_HANDLE) {
                    need = 1; break;
                }
            }
            if (need) {
                VkDescriptorImageInfo *ii = (VkDescriptorImageInfo *)malloc(
                    w->descriptorCount * sizeof(VkDescriptorImageInfo));
                memcpy(ii, w->pImageInfo, w->descriptorCount * sizeof(VkDescriptorImageInfo));
                for (uint32_t j = 0; j < w->descriptorCount; j++) {
                    if (w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                        if (ii[j].sampler == VK_NULL_HANDLE)
                            ii[j].sampler = de->dummy_sampler;
                    } else {
                        if (ii[j].imageView == VK_NULL_HANDLE) {
                            ii[j].imageView = de->dummy_img_view;
                            ii[j].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                        }
                        if (w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                            ii[j].sampler == VK_NULL_HANDLE) {
                            ii[j].sampler = de->dummy_sampler;
                        }
                    }
                }
                w->pImageInfo = ii;
                aux_allocs[(*aux_count)++] = ii;
            }
        }
    }
    return out;
}

static size_t template_elem_size(VkDescriptorType t)
{
    if (is_buffer_desc(t)) return sizeof(VkDescriptorBufferInfo);
    if (is_texel_desc(t)) return sizeof(VkBufferView);
    if (is_image_desc(t)) return sizeof(VkDescriptorImageInfo);
    return 0;
}

static int template_data_needs_patch(const TemplateEntry *te, const void *pData)
{
    const uint8_t *base = (const uint8_t *)pData;
    for (uint32_t i = 0; i < te->entry_count; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &te->entries[i];
        size_t stride = e->stride ? e->stride : template_elem_size(e->descriptorType);
        if (is_buffer_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                const VkDescriptorBufferInfo *bi =
                    (const VkDescriptorBufferInfo *)(base + e->offset + j * stride);
                if (bi->buffer == VK_NULL_HANDLE) return 1;
            }
        } else if (is_texel_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                const VkBufferView *bv =
                    (const VkBufferView *)(base + e->offset + j * stride);
                if (*bv == VK_NULL_HANDLE) return 1;
            }
        } else if (is_image_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                const VkDescriptorImageInfo *ii =
                    (const VkDescriptorImageInfo *)(base + e->offset + j * stride);
                if (e->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    if (ii->sampler == VK_NULL_HANDLE) return 1;
                } else if (e->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                    if (ii->imageView == VK_NULL_HANDLE || ii->sampler == VK_NULL_HANDLE) return 1;
                } else if (ii->imageView == VK_NULL_HANDLE) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static void patch_template_data(DeviceEntry *de, const TemplateEntry *te, uint8_t *buf)
{
    for (uint32_t i = 0; i < te->entry_count; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &te->entries[i];
        size_t stride = e->stride ? e->stride : template_elem_size(e->descriptorType);
        if (is_buffer_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                VkDescriptorBufferInfo *bi =
                    (VkDescriptorBufferInfo *)(buf + e->offset + j * stride);
                if (bi->buffer == VK_NULL_HANDLE) {
                    bi->buffer = de->dummy_buf;
                    bi->offset = 0;
                    bi->range = VK_WHOLE_SIZE;
                }
            }
        } else if (is_texel_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                VkBufferView *bv = (VkBufferView *)(buf + e->offset + j * stride);
                if (*bv == VK_NULL_HANDLE)
                    *bv = de->dummy_buf_view;
            }
        } else if (is_image_desc(e->descriptorType)) {
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                VkDescriptorImageInfo *ii =
                    (VkDescriptorImageInfo *)(buf + e->offset + j * stride);
                if (e->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    if (ii->sampler == VK_NULL_HANDLE)
                        ii->sampler = de->dummy_sampler;
                } else {
                    if (ii->imageView == VK_NULL_HANDLE) {
                        ii->imageView = de->dummy_img_view;
                        ii->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                    }
                    if (e->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                        ii->sampler == VK_NULL_HANDLE) {
                        ii->sampler = de->dummy_sampler;
                    }
                }
            }
        }
    }
}

/* ---- No-op stub for vkCmdSetPolygonModeEXT ---- */

static VKAPI_ATTR void VKAPI_CALL stub_vkCmdSetPolygonModeEXT(
    VkCommandBuffer commandBuffer, VkPolygonMode polygonMode)
{
    (void)commandBuffer;
    (void)polygonMode;
}

/* ---- Instance intercepts ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    VkLayerInstanceCreateInfo *chain_info =
        (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
    while (chain_info &&
           !(chain_info->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
             chain_info->function == VK_LAYER_LINK_INFO)) {
        chain_info = (VkLayerInstanceCreateInfo *)chain_info->pNext;
    }
    if (!chain_info)
        return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa =
        chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    PFN_vkCreateInstance next_create =
        (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    if (!next_create)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult result = next_create(pCreateInfo, pAllocator, pInstance);
    if (result != VK_SUCCESS)
        return result;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_INSTANCES; i++) {
        if (!g_instances[i].instance) {
            g_instances[i].instance = *pInstance;
            g_instances[i].next_gipa = next_gipa;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    PFN_vkGetInstanceProcAddr next_gipa = NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_INSTANCES; i++) {
        if (g_instances[i].instance == instance) {
            next_gipa = g_instances[i].next_gipa;
            g_instances[i].instance = VK_NULL_HANDLE;
            g_instances[i].next_gipa = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (next_gipa) {
        PFN_vkDestroyInstance next_destroy =
            (PFN_vkDestroyInstance)next_gipa(instance, "vkDestroyInstance");
        if (next_destroy)
            next_destroy(instance, pAllocator);
    }
}

/* ---- Device extension enumeration ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties)
{
    static const VkExtensionProperties extra_exts[] = {
        { VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, 1 },
        { VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME, 1 },
    };
    const uint32_t extra_total = (uint32_t)(sizeof(extra_exts) / sizeof(extra_exts[0]));

    if (pLayerName && strcmp(pLayerName, "VK_LAYER_mali_compat") == 0) {
        if (!pProperties) {
            *pPropertyCount = extra_total;
            return VK_SUCCESS;
        }
        uint32_t to_copy = *pPropertyCount < extra_total ? *pPropertyCount : extra_total;
        memcpy(pProperties, extra_exts, to_copy * sizeof(VkExtensionProperties));
        *pPropertyCount = to_copy;
        return to_copy < extra_total ? VK_INCOMPLETE : VK_SUCCESS;
    }

    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkEnumerateDeviceExtensionProperties next_fn =
        (PFN_vkEnumerateDeviceExtensionProperties)ie->next_gipa(
            ie->instance, "vkEnumerateDeviceExtensionProperties");
    if (!next_fn)
        return VK_ERROR_INITIALIZATION_FAILED;

    if (pLayerName != NULL)
        return next_fn(physicalDevice, pLayerName, pPropertyCount, pProperties);

    uint32_t base_count = 0;
    VkResult res = next_fn(physicalDevice, NULL, &base_count, NULL);
    if (res != VK_SUCCESS)
        return res;

    VkExtensionProperties *base = (VkExtensionProperties *)malloc(
        (base_count + extra_total + 1) * sizeof(VkExtensionProperties));
    if (!base)
        return VK_ERROR_OUT_OF_HOST_MEMORY;

    res = next_fn(physicalDevice, NULL, &base_count, base);
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        free(base);
        return res;
    }

    uint32_t total = 0;
    for (uint32_t i = 0; i < base_count; i++) {
        if (is_zink_unsafe_ext(base[i].extensionName)) {
            COMPAT_LOG("hiding unsafe Mali ext for Zink: %s\n", base[i].extensionName);
            continue;
        }
        if (total != i)
            base[total] = base[i];
        total++;
    }
    uint32_t filtered_base = total;
    for (uint32_t e = 0; e < extra_total; e++) {
        int found = 0;
        for (uint32_t i = 0; i < filtered_base; i++) {
            if (strcmp(base[i].extensionName, extra_exts[e].extensionName) == 0) {
                found = 1;
                break;
            }
        }
        if (!found)
            base[total++] = extra_exts[e];
    }

    /* vkd3d-proton only knows the EXT name; libmali r51p0 only exposes the KHR
     * promotion (same structs/sTypes). Advertise the EXT alias. */
    {
        int has_khr = 0, has_ext = 0;
        for (uint32_t i = 0; i < total; i++) {
            if (strcmp(base[i].extensionName, "VK_KHR_vertex_attribute_divisor") == 0)
                has_khr = 1;
            else if (strcmp(base[i].extensionName, "VK_EXT_vertex_attribute_divisor") == 0)
                has_ext = 1;
        }
        if (has_khr && !has_ext) {
            memset(&base[total], 0, sizeof(base[total]));
            strcpy(base[total].extensionName, "VK_EXT_vertex_attribute_divisor");
            base[total].specVersion = 3;
            total++;
        }
    }

    if (!pProperties) {
        *pPropertyCount = total;
        free(base);
        return VK_SUCCESS;
    }

    uint32_t to_copy = *pPropertyCount < total ? *pPropertyCount : total;
    memcpy(pProperties, base, to_copy * sizeof(VkExtensionProperties));
    *pPropertyCount = to_copy;
    free(base);
    return to_copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

/* ---- Physical device properties 1.0 intercept (Zink Kopper Wayland pdev selection) ---- */

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties *pProperties)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return;

    PFN_vkGetPhysicalDeviceProperties next_fn =
        (PFN_vkGetPhysicalDeviceProperties)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceProperties");
    if (!next_fn)
        return;

    next_fn(physicalDevice, pProperties);

    /* When running Mesa Zink with LIBGL_ALWAYS_SOFTWARE=1 to trigger Kopper
     * (VK_KHR_wayland_surface zero-copy DMA-BUF) on compositors without
     * wl_drm/dmabuf-v4 (such as ChromeOS exo), Zink's zink_get_cpu_device_type()
     * queries vkGetPhysicalDeviceProperties (1.0) looking for CPU type while
     * zink_get_physical_device_info() queries vkGetPhysicalDeviceProperties2. */
    if (getenv("MALI_ZINK_KOPPER_WAYLAND")) {
        pProperties->deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
        COMPAT_LOG("spoofed vkGetPhysicalDeviceProperties deviceType=CPU for Zink Kopper\n");
    }
    if (fake_multiviewport_enabled() && pProperties->limits.maxViewports < 16)
        pProperties->limits.maxViewports = 16;
}

/* ---- Physical device features / properties intercepts ---- */

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures *pFeatures)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return;

    PFN_vkGetPhysicalDeviceFeatures next_fn =
        (PFN_vkGetPhysicalDeviceFeatures)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceFeatures");
    if (!next_fn)
        return;

    next_fn(physicalDevice, pFeatures);

    /* Emulate fillModeNonSolid (and multiViewport unless MALI_COMPAT_ZINK_SAFE=1). */
    pFeatures->fillModeNonSolid = VK_TRUE;
    if (fake_multiviewport_enabled())
        pFeatures->multiViewport = VK_TRUE;
    if (emu_bc_enabled())
        pFeatures->textureCompressionBC = VK_TRUE;
    if (fake_clipcull_enabled()) {
        pFeatures->shaderClipDistance = VK_TRUE;
        pFeatures->shaderCullDistance = VK_TRUE;
    }
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2 *pFeatures)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return;

    PFN_vkGetPhysicalDeviceFeatures2 next_fn =
        (PFN_vkGetPhysicalDeviceFeatures2)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceFeatures2");
    if (!next_fn)
        next_fn = (PFN_vkGetPhysicalDeviceFeatures2)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceFeatures2KHR");
    if (!next_fn)
        return;

    next_fn(physicalDevice, pFeatures);

    /* Emulate fillModeNonSolid (and multiViewport unless MALI_COMPAT_ZINK_SAFE=1). */
    pFeatures->features.fillModeNonSolid = VK_TRUE;
    if (fake_multiviewport_enabled())
        pFeatures->features.multiViewport = VK_TRUE;
    if (emu_bc_enabled())
        pFeatures->features.textureCompressionBC = VK_TRUE;
    /* MALI_COMPAT_FAKE_CLIPCULL=1: DXVK's dxgi.dll requires these to list the
     * adapter (needed for vkd3d-proton swapchains). Stripped at vkCreateDevice. */
    if (fake_clipcull_enabled()) {
        pFeatures->features.shaderClipDistance = VK_TRUE;
        pFeatures->features.shaderCullDistance = VK_TRUE;
    }

    int safe = zink_safe_enabled();
    VkBaseOutStructure *cur = (VkBaseOutStructure *)pFeatures->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR) {
            VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR *vad =
                (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR *)cur;
            if (vad->vertexAttributeInstanceRateDivisor) {
                vad->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
                COMPAT_LOG("reported vertexAttributeInstanceRateZeroDivisor=VK_TRUE (emulated)\n");
            }
            cur = cur->pNext;
            continue;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            VkPhysicalDeviceRobustness2FeaturesEXT *rb2 =
                (VkPhysicalDeviceRobustness2FeaturesEXT *)cur;
            /* MALI_COMPAT_FAKE_ROBUSTNESS2=1 (vkd3d-proton): claim robust*Access2;
             * vkCreateDevice then enables core robustBufferAccess instead. */
            rb2->robustBufferAccess2 = fake_rb2_enabled() ? VK_TRUE : VK_FALSE;
            rb2->robustImageAccess2 = fake_rb2_enabled() ? VK_TRUE : VK_FALSE;
            rb2->nullDescriptor = VK_TRUE;
            COMPAT_LOG("reported nullDescriptor=VK_TRUE\n");
        } else if (safe || getenv("MALI_COMPAT_HIDE_EXTS")) {
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES &&
                is_zink_unsafe_ext("VK_KHR_dynamic_rendering")) {
                VkPhysicalDeviceVulkan13Features *v13 =
                    (VkPhysicalDeviceVulkan13Features *)cur;
                v13->dynamicRendering = VK_FALSE;
                COMPAT_LOG("zink-safe: cleared Vulkan13.dynamicRendering\n");
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES &&
                       is_zink_unsafe_ext("VK_KHR_dynamic_rendering")) {
                VkPhysicalDeviceDynamicRenderingFeatures *dr =
                    (VkPhysicalDeviceDynamicRenderingFeatures *)cur;
                dr->dynamicRendering = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR &&
                       is_zink_unsafe_ext("VK_KHR_dynamic_rendering_local_read")) {
                VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *drlr =
                    (VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *)cur;
                drlr->dynamicRenderingLocalRead = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT &&
                       is_zink_unsafe_ext("VK_EXT_dynamic_rendering_unused_attachments")) {
                VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT *drua =
                    (VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT *)cur;
                drua->dynamicRenderingUnusedAttachments = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT &&
                       is_zink_unsafe_ext("VK_EXT_vertex_input_dynamic_state")) {
                VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT *vids =
                    (VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT *)cur;
                vids->vertexInputDynamicState = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT &&
                       is_zink_unsafe_ext("VK_EXT_host_image_copy")) {
                VkPhysicalDeviceHostImageCopyFeaturesEXT *hic =
                    (VkPhysicalDeviceHostImageCopyFeaturesEXT *)cur;
                hic->hostImageCopy = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR &&
                       is_zink_unsafe_ext("VK_KHR_maintenance5")) {
                VkPhysicalDeviceMaintenance5FeaturesKHR *m5 =
                    (VkPhysicalDeviceMaintenance5FeaturesKHR *)cur;
                m5->maintenance5 = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR &&
                       is_zink_unsafe_ext("VK_KHR_maintenance6")) {
                VkPhysicalDeviceMaintenance6FeaturesKHR *m6 =
                    (VkPhysicalDeviceMaintenance6FeaturesKHR *)cur;
                m6->maintenance6 = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT &&
                       is_zink_unsafe_ext("VK_EXT_multisampled_render_to_single_sampled")) {
                VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT *mrss =
                    (VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT *)cur;
                mrss->multisampledRenderToSingleSampled = VK_FALSE;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT &&
                       is_zink_unsafe_ext("VK_EXT_extended_dynamic_state3")) {
                VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *eds3 =
                    (VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *)cur;
                VkBaseOutStructure saved_hdr = *(VkBaseOutStructure *)eds3;
                memset(eds3, 0, sizeof(*eds3));
                *(VkBaseOutStructure *)eds3 = saved_hdr;
            }
        }
        cur = cur->pNext;
    }
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2 *pProperties)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return;

    PFN_vkGetPhysicalDeviceProperties2 next_fn =
        (PFN_vkGetPhysicalDeviceProperties2)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceProperties2");
    if (!next_fn)
        next_fn = (PFN_vkGetPhysicalDeviceProperties2)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceProperties2KHR");
    if (!next_fn)
        return;

    next_fn(physicalDevice, pProperties);

    if (fake_multiviewport_enabled() && pProperties->properties.limits.maxViewports < 16)
        pProperties->properties.limits.maxViewports = 16;

    VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR *khr_props = NULL;
    VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *ext_props = NULL;

    VkBaseOutStructure *cur = (VkBaseOutStructure *)pProperties->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR)
            khr_props = (VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR *)cur;
        else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT)
            ext_props = (VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *)cur;
        else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES &&
                 fake_texel_align_enabled()) {
            VkPhysicalDeviceTexelBufferAlignmentProperties *tba =
                (VkPhysicalDeviceTexelBufferAlignmentProperties *)cur;
            tba->storageTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
            tba->uniformTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
        } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES &&
                   fake_texel_align_enabled()) {
            VkPhysicalDeviceVulkan13Properties *v13p = (VkPhysicalDeviceVulkan13Properties *)cur;
            v13p->storageTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
            v13p->uniformTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
        }
        else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT) {
            VkPhysicalDeviceRobustness2PropertiesEXT *rb2p =
                (VkPhysicalDeviceRobustness2PropertiesEXT *)cur;
            rb2p->robustStorageBufferAccessSizeAlignment = 256;
            rb2p->robustUniformBufferAccessSizeAlignment = 256;
        } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT) {
            VkPhysicalDeviceDrmPropertiesEXT *drm =
                (VkPhysicalDeviceDrmPropertiesEXT *)cur;
            detect_render_node();
            if (g_render_major > 0) {
                drm->hasPrimary = VK_FALSE;
                drm->hasRender = VK_TRUE;
                drm->primaryMajor = 0;
                drm->primaryMinor = 0;
                drm->renderMajor = g_render_major;
                drm->renderMinor = g_render_minor;
                COMPAT_LOG("injected DRM props render=%ld:%ld\n",
                           (long)g_render_major, (long)g_render_minor);
            }
        }
        cur = cur->pNext;
    }

    if (ext_props && ext_props->maxVertexAttribDivisor == 0) {
        ext_props->maxVertexAttribDivisor =
            khr_props ? khr_props->maxVertexAttribDivisor : UINT32_MAX;
    }
}

/* ---- Surface capabilities intercepts ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice, VkSurfaceKHR surface,
    VkSurfaceCapabilitiesKHR *pSurfaceCapabilities)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR next_fn =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!next_fn)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult result = next_fn(physicalDevice, surface, pSurfaceCapabilities);
    if (result != VK_SUCCESS)
        return result;

    if ((pSurfaceCapabilities->supportedCompositeAlpha &
         VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) &&
        !(pSurfaceCapabilities->supportedCompositeAlpha &
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        pSurfaceCapabilities->supportedCompositeAlpha |=
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkGetPhysicalDeviceSurfaceCapabilities2KHR(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
    VkSurfaceCapabilities2KHR *pSurfaceCapabilities)
{
    InstanceEntry *ie = get_instance_entry(physicalDevice);
    if (!ie)
        return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR next_fn =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)ie->next_gipa(
            ie->instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    if (!next_fn)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult result = next_fn(physicalDevice, pSurfaceInfo, pSurfaceCapabilities);
    if (result != VK_SUCCESS)
        return result;

    if ((pSurfaceCapabilities->surfaceCapabilities.supportedCompositeAlpha &
         VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) &&
        !(pSurfaceCapabilities->surfaceCapabilities.supportedCompositeAlpha &
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        pSurfaceCapabilities->surfaceCapabilities.supportedCompositeAlpha |=
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
    return VK_SUCCESS;
}

/* ---- vkCreateDevice / vkDestroyDevice intercepts ---- */

static int rb2_requested_access2(const void *chain_a, const void *chain_b)
{
    const void *chains[2] = { chain_a, chain_b };
    for (int c = 0; c < 2; c++) {
        const VkBaseInStructure *cur = (const VkBaseInStructure *)chains[c];
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
                const VkPhysicalDeviceRobustness2FeaturesEXT *r =
                    (const VkPhysicalDeviceRobustness2FeaturesEXT *)cur;
                return r->robustBufferAccess2 || r->robustImageAccess2;
            }
            cur = cur->pNext;
        }
    }
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice)
{
    VkLayerDeviceCreateInfo *chain_info =
        (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
    while (chain_info &&
           !(chain_info->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
             chain_info->function == VK_LAYER_LINK_INFO)) {
        chain_info = (VkLayerDeviceCreateInfo *)chain_info->pNext;
    }
    if (!chain_info)
        return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa =
        chain_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa =
        chain_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain_info->u.pLayerInfo = chain_info->u.pLayerInfo->pNext;

    InstanceEntry *ie = get_instance_entry(physicalDevice);
    VkInstance inst = ie ? ie->instance : VK_NULL_HANDLE;

    PFN_vkCreateDevice next_create =
        (PFN_vkCreateDevice)next_gipa(inst, "vkCreateDevice");
    if (!next_create)
        return VK_ERROR_INITIALIZATION_FAILED;

    /* Copy VkDeviceCreateInfo and strip extensions we emulate or hide for Zink stability */
    VkDeviceCreateInfo mod_ci = *pCreateInfo;
    const char **filtered_exts = NULL;
    if (pCreateInfo->enabledExtensionCount > 0 && pCreateInfo->ppEnabledExtensionNames) {
        filtered_exts = (const char **)malloc(
            (pCreateInfo->enabledExtensionCount + 1) * sizeof(const char *));
        uint32_t out_cnt = 0;
        int khr_div_requested = 0;
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++)
            if (strcmp(pCreateInfo->ppEnabledExtensionNames[i], "VK_KHR_vertex_attribute_divisor") == 0)
                khr_div_requested = 1;
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
            const char *name = pCreateInfo->ppEnabledExtensionNames[i];
            if (strcmp(name, "VK_EXT_vertex_attribute_divisor") == 0) {
                if (!khr_div_requested) {
                    COMPAT_LOG("mapping VK_EXT_vertex_attribute_divisor -> KHR\n");
                    filtered_exts[out_cnt++] = "VK_KHR_vertex_attribute_divisor";
                    khr_div_requested = 1;
                }
                continue;
            }
            if (strcmp(name, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) == 0 ||
                strcmp(name, "VK_KHR_robustness2") == 0 ||
                strcmp(name, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0 ||
                is_zink_unsafe_ext(name)) {
                COMPAT_LOG("stripping extension from vkCreateDevice: %s\n", name);
                continue;
            }
            filtered_exts[out_cnt++] = name;
        }
        mod_ci.enabledExtensionCount = out_cnt;
        mod_ci.ppEnabledExtensionNames = filtered_exts;
    }
    /* MALI_COMPAT_FAULT_REPORT=1: enable VK_EXT_device_fault to dump libmali's fault report on DEVICE_LOST */
    VkPhysicalDeviceFaultFeaturesEXT fault_feat = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    int want_fault = 0;
    {
        const char *fe = getenv("MALI_COMPAT_FAULT_REPORT");
        if (fe && fe[0] == '1') {
            want_fault = 1;
            int have = 0;
            for (uint32_t i = 0; i < mod_ci.enabledExtensionCount; i++)
                if (strcmp(mod_ci.ppEnabledExtensionNames[i], "VK_EXT_device_fault") == 0) have = 1;
            for (const VkBaseInStructure *c = (const VkBaseInStructure *)pCreateInfo->pNext; c; c = c->pNext)
                if (c->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT) want_fault = 0;   /* app manages it */
            if (want_fault) {
                if (!filtered_exts) {
                    filtered_exts = (const char **)malloc(sizeof(const char *));
                    mod_ci.enabledExtensionCount = 0;
                    mod_ci.ppEnabledExtensionNames = filtered_exts;
                }
                if (!have && filtered_exts)
                    filtered_exts[mod_ci.enabledExtensionCount++] = "VK_EXT_device_fault";
                fault_feat.deviceFault = VK_TRUE;
                fault_feat.pNext = (void *)mod_ci.pNext;
                mod_ci.pNext = &fault_feat;
            }
        }
    }

    /* Temporarily unlink VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT
     * and strip fillModeNonSolid / extendedDynamicState3PolygonMode / unsafe Zink features. */
    VkBaseOutStructure *rb2_prev = NULL;
    VkBaseOutStructure *rb2_node = NULL;
    VkBool32 saved_poly = VK_FALSE;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *eds3_node = NULL;
    VkBool32 saved_fill2 = VK_FALSE;
    VkBool32 saved_mv2 = VK_FALSE;
    VkBool32 saved_clip2 = VK_FALSE;
    VkBool32 saved_cull2 = VK_FALSE;
    VkBool32 saved_rba2 = VK_FALSE;
    VkBool32 saved_bc2 = VK_FALSE;
    VkPhysicalDeviceFeatures2 *f2_node = NULL;
    VkPhysicalDeviceVulkan13Features *v13_node = NULL;
    VkBool32 saved_v13_dr = VK_FALSE;
    VkPhysicalDeviceDynamicRenderingFeatures *dr_node = NULL;
    VkBool32 saved_dr = VK_FALSE;
    VkPhysicalDeviceFeatures mod_legacy_features = {0};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR *vad_node = NULL;
    VkBool32 saved_vad_zero = VK_FALSE;
    int safe = zink_safe_enabled();
    /* Scan BEFORE the chain is modified below. */
    int want_rba = fake_rb2_enabled() && rb2_requested_access2(pCreateInfo->pNext, NULL);
    if (want_rba)
        COMPAT_LOG("fake robustness2: enabling core robustBufferAccess instead\n");

    VkBaseOutStructure *prev = (VkBaseOutStructure *)&mod_ci;
    VkBaseOutStructure *cur = (VkBaseOutStructure *)mod_ci.pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            rb2_prev = prev;
            rb2_node = cur;
            prev->pNext = cur->pNext;
            cur = cur->pNext;
            continue;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR) {
            vad_node = (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR *)cur;
            saved_vad_zero = vad_node->vertexAttributeInstanceRateZeroDivisor;
            vad_node->vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) {
            eds3_node = (VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *)cur;
            saved_poly = eds3_node->extendedDynamicState3PolygonMode;
            eds3_node->extendedDynamicState3PolygonMode = VK_FALSE;
        }
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            f2_node = (VkPhysicalDeviceFeatures2 *)cur;
            saved_fill2 = f2_node->features.fillModeNonSolid;
            saved_mv2 = f2_node->features.multiViewport;
            saved_clip2 = f2_node->features.shaderClipDistance;
            saved_cull2 = f2_node->features.shaderCullDistance;
            saved_rba2 = f2_node->features.robustBufferAccess;
            saved_bc2 = f2_node->features.textureCompressionBC;
            if (emu_bc_enabled())
                f2_node->features.textureCompressionBC = VK_FALSE;
            f2_node->features.fillModeNonSolid = VK_FALSE;
            f2_node->features.multiViewport = VK_FALSE;
            f2_node->features.shaderClipDistance = VK_FALSE;
            f2_node->features.shaderCullDistance = VK_FALSE;
            if (safe || want_rba)
                f2_node->features.robustBufferAccess = VK_TRUE;
        }
        if (is_zink_unsafe_ext("VK_KHR_dynamic_rendering") &&
            cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            v13_node = (VkPhysicalDeviceVulkan13Features *)cur;
            saved_v13_dr = v13_node->dynamicRendering;
            v13_node->dynamicRendering = VK_FALSE;
        }
        if (is_zink_unsafe_ext("VK_KHR_dynamic_rendering") &&
            cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES) {
            dr_node = (VkPhysicalDeviceDynamicRenderingFeatures *)cur;
            saved_dr = dr_node->dynamicRendering;
            dr_node->dynamicRendering = VK_FALSE;
        }
        prev = cur;
        cur = cur->pNext;
    }

    if (pCreateInfo->pEnabledFeatures) {
        mod_legacy_features = *pCreateInfo->pEnabledFeatures;
        mod_legacy_features.fillModeNonSolid = VK_FALSE;
        mod_legacy_features.multiViewport = VK_FALSE;
        if (emu_bc_enabled())
            mod_legacy_features.textureCompressionBC = VK_FALSE;
        mod_legacy_features.shaderClipDistance = VK_FALSE;
        mod_legacy_features.shaderCullDistance = VK_FALSE;
        if (safe || want_rba)
            mod_legacy_features.robustBufferAccess = VK_TRUE;
        mod_ci.pEnabledFeatures = &mod_legacy_features;
    }

    VkResult result = next_create(physicalDevice, &mod_ci, pAllocator, pDevice);

    /* Restore caller's pNext chain & flags */
    if (rb2_node && rb2_prev && rb2_prev != (VkBaseOutStructure *)&mod_ci)
        rb2_prev->pNext = rb2_node;
    if (eds3_node)
        eds3_node->extendedDynamicState3PolygonMode = saved_poly;
    if (f2_node) {
        f2_node->features.fillModeNonSolid = saved_fill2;
        f2_node->features.multiViewport = saved_mv2;
        f2_node->features.shaderClipDistance = saved_clip2;
        f2_node->features.shaderCullDistance = saved_cull2;
        f2_node->features.robustBufferAccess = saved_rba2;
        f2_node->features.textureCompressionBC = saved_bc2;
    }
    if (vad_node)
        vad_node->vertexAttributeInstanceRateZeroDivisor = saved_vad_zero;
    if (v13_node)
        v13_node->dynamicRendering = saved_v13_dr;
    if (dr_node)
        dr_node->dynamicRendering = saved_dr;
    free(filtered_exts);

    if (result != VK_SUCCESS)
        return result;

    DeviceEntry *slot = NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!g_devices[i].device) {
            slot = &g_devices[i];
            memset(slot, 0, sizeof(*slot));
            pthread_rwlock_init(&slot->templates_lock, NULL);
            slot->templates_lock_init = 1;
            slot->device = *pDevice;
            slot->phys_dev = physicalDevice;
            slot->next_gdpa = next_gdpa;
            slot->next_UpdateDescriptorSets =
                (PFN_vkUpdateDescriptorSets)next_gdpa(*pDevice, "vkUpdateDescriptorSets");
            slot->next_CmdPushDescriptorSetKHR =
                (PFN_vkCmdPushDescriptorSetKHR)next_gdpa(*pDevice, "vkCmdPushDescriptorSetKHR");
            slot->next_CmdBindDescriptorSets = (PFN_vkCmdBindDescriptorSets)next_gdpa(*pDevice, "vkCmdBindDescriptorSets");
            slot->rb_next_CmdBindPipeline = (PFN_vkCmdBindPipeline)next_gdpa(*pDevice, "vkCmdBindPipeline");
            slot->rb_next_CmdBindDescriptorSets = slot->next_CmdBindDescriptorSets;
            slot->rb_next_CmdPushConstants = (PFN_vkCmdPushConstants)next_gdpa(*pDevice, "vkCmdPushConstants");
            slot->rb_next_CmdDispatch = (PFN_vkCmdDispatch)next_gdpa(*pDevice, "vkCmdDispatch");
            slot->rb_next_CmdDispatchIndirect = (PFN_vkCmdDispatchIndirect)next_gdpa(*pDevice, "vkCmdDispatchIndirect");
            slot->rb_next_CmdDispatchBase = (PFN_vkCmdDispatchBase)next_gdpa(*pDevice, "vkCmdDispatchBase");
            if (!slot->rb_next_CmdDispatchBase)
                slot->rb_next_CmdDispatchBase = (PFN_vkCmdDispatchBase)next_gdpa(*pDevice, "vkCmdDispatchBaseKHR");
            slot->next_CmdBindDescriptorSets2 = (PFN_vkCmdBindDescriptorSets2)next_gdpa(*pDevice, "vkCmdBindDescriptorSets2");
            if (!slot->next_CmdBindDescriptorSets2)
                slot->next_CmdBindDescriptorSets2 = (PFN_vkCmdBindDescriptorSets2)next_gdpa(*pDevice, "vkCmdBindDescriptorSets2KHR");
            slot->next_CmdPushConstants = (PFN_vkCmdPushConstants)next_gdpa(*pDevice, "vkCmdPushConstants");
            slot->next_CmdPushConstants2 = (PFN_vkCmdPushConstants2)next_gdpa(*pDevice, "vkCmdPushConstants2");
            if (!slot->next_CmdPushConstants2)
                slot->next_CmdPushConstants2 = (PFN_vkCmdPushConstants2)next_gdpa(*pDevice, "vkCmdPushConstants2KHR");
            slot->next_CmdPushDescriptorSet2 =
                (PFN_vkCmdPushDescriptorSet2)next_gdpa(*pDevice, "vkCmdPushDescriptorSet2");
            if (!slot->next_CmdPushDescriptorSet2)
                slot->next_CmdPushDescriptorSet2 =
                    (PFN_vkCmdPushDescriptorSet2)next_gdpa(*pDevice, "vkCmdPushDescriptorSet2KHR");
            slot->next_CreateDescriptorUpdateTemplate =
                (PFN_vkCreateDescriptorUpdateTemplate)next_gdpa(*pDevice, "vkCreateDescriptorUpdateTemplate");
            if (!slot->next_CreateDescriptorUpdateTemplate)
                slot->next_CreateDescriptorUpdateTemplate =
                    (PFN_vkCreateDescriptorUpdateTemplate)next_gdpa(*pDevice, "vkCreateDescriptorUpdateTemplateKHR");
            slot->next_DestroyDescriptorUpdateTemplate =
                (PFN_vkDestroyDescriptorUpdateTemplate)next_gdpa(*pDevice, "vkDestroyDescriptorUpdateTemplate");
            if (!slot->next_DestroyDescriptorUpdateTemplate)
                slot->next_DestroyDescriptorUpdateTemplate =
                    (PFN_vkDestroyDescriptorUpdateTemplate)next_gdpa(*pDevice, "vkDestroyDescriptorUpdateTemplateKHR");
            slot->next_UpdateDescriptorSetWithTemplate =
                (PFN_vkUpdateDescriptorSetWithTemplate)next_gdpa(*pDevice, "vkUpdateDescriptorSetWithTemplate");
            if (!slot->next_UpdateDescriptorSetWithTemplate)
                slot->next_UpdateDescriptorSetWithTemplate =
                    (PFN_vkUpdateDescriptorSetWithTemplate)next_gdpa(*pDevice, "vkUpdateDescriptorSetWithTemplateKHR");
            slot->next_CmdPushDescriptorSetWithTemplateKHR =
                (PFN_vkCmdPushDescriptorSetWithTemplateKHR)next_gdpa(*pDevice, "vkCmdPushDescriptorSetWithTemplateKHR");
            slot->next_CmdPushDescriptorSetWithTemplate2 =
                (PFN_vkCmdPushDescriptorSetWithTemplate2)next_gdpa(*pDevice, "vkCmdPushDescriptorSetWithTemplate2");
            if (!slot->next_CmdPushDescriptorSetWithTemplate2)
                slot->next_CmdPushDescriptorSetWithTemplate2 =
                    (PFN_vkCmdPushDescriptorSetWithTemplate2)next_gdpa(*pDevice, "vkCmdPushDescriptorSetWithTemplate2KHR");
            slot->next_CmdBindVertexBuffers =
                (PFN_vkCmdBindVertexBuffers)next_gdpa(*pDevice, "vkCmdBindVertexBuffers");
            slot->next_CmdBindVertexBuffers2 =
                (PFN_vkCmdBindVertexBuffers2)next_gdpa(*pDevice, "vkCmdBindVertexBuffers2");
            if (!slot->next_CmdBindVertexBuffers2)
                slot->next_CmdBindVertexBuffers2 =
                    (PFN_vkCmdBindVertexBuffers2)next_gdpa(*pDevice, "vkCmdBindVertexBuffers2EXT");
            slot->next_CmdBindIndexBuffer =
                (PFN_vkCmdBindIndexBuffer)next_gdpa(*pDevice, "vkCmdBindIndexBuffer");
            slot->next_CmdBindIndexBuffer2 =
                (PFN_vkCmdBindIndexBuffer2)next_gdpa(*pDevice, "vkCmdBindIndexBuffer2");
            if (!slot->next_CmdBindIndexBuffer2)
                slot->next_CmdBindIndexBuffer2 =
                    (PFN_vkCmdBindIndexBuffer2)next_gdpa(*pDevice, "vkCmdBindIndexBuffer2KHR");
            slot->next_CmdSetViewport =
                (PFN_vkCmdSetViewport)next_gdpa(*pDevice, "vkCmdSetViewport");
            slot->next_CmdSetScissor =
                (PFN_vkCmdSetScissor)next_gdpa(*pDevice, "vkCmdSetScissor");
            slot->next_CmdSetViewportWithCount =
                (PFN_vkCmdSetViewportWithCount)next_gdpa(*pDevice, "vkCmdSetViewportWithCount");
            if (!slot->next_CmdSetViewportWithCount)
                slot->next_CmdSetViewportWithCount =
                    (PFN_vkCmdSetViewportWithCount)next_gdpa(*pDevice, "vkCmdSetViewportWithCountEXT");
            slot->next_CmdSetScissorWithCount =
                (PFN_vkCmdSetScissorWithCount)next_gdpa(*pDevice, "vkCmdSetScissorWithCount");
            if (!slot->next_CmdSetScissorWithCount)
                slot->next_CmdSetScissorWithCount =
                    (PFN_vkCmdSetScissorWithCount)next_gdpa(*pDevice, "vkCmdSetScissorWithCountEXT");
            slot->next_CreateGraphicsPipelines =
                (PFN_vkCreateGraphicsPipelines)next_gdpa(*pDevice, "vkCreateGraphicsPipelines");
            slot->next_CreateSwapchainKHR =
                (PFN_vkCreateSwapchainKHR)next_gdpa(*pDevice, "vkCreateSwapchainKHR");
            slot->next_CmdSetVertexInputEXT =
                (PFN_vkCmdSetVertexInputEXT)next_gdpa(*pDevice, "vkCmdSetVertexInputEXT");
            slot->next_CreateBufferView =
                (PFN_vkCreateBufferView)next_gdpa(*pDevice, "vkCreateBufferView");
            slot->real_storage_texel_align = 64;
            slot->next_QueueSubmit =
                (PFN_vkQueueSubmit)next_gdpa(*pDevice, "vkQueueSubmit");
            slot->next_QueueSubmit2 =
                (PFN_vkQueueSubmit2)next_gdpa(*pDevice, "vkQueueSubmit2");
            if (!slot->next_QueueSubmit2)
                slot->next_QueueSubmit2 =
                    (PFN_vkQueueSubmit2)next_gdpa(*pDevice, "vkQueueSubmit2KHR");
            slot->next_CreateFence =
                (PFN_vkCreateFence)next_gdpa(*pDevice, "vkCreateFence");
            slot->next_DestroyFence =
                (PFN_vkDestroyFence)next_gdpa(*pDevice, "vkDestroyFence");
            slot->next_WaitForFences =
                (PFN_vkWaitForFences)next_gdpa(*pDevice, "vkWaitForFences");
            slot->next_ResetFences =
                (PFN_vkResetFences)next_gdpa(*pDevice, "vkResetFences");
            slot->next_WaitSemaphores =
                (PFN_vkWaitSemaphores)next_gdpa(*pDevice, "vkWaitSemaphores");
            if (!slot->next_WaitSemaphores)
                slot->next_WaitSemaphores =
                    (PFN_vkWaitSemaphores)next_gdpa(*pDevice, "vkWaitSemaphoresKHR");
            slot->next_GetFenceStatus =
                (PFN_vkGetFenceStatus)next_gdpa(*pDevice, "vkGetFenceStatus");
            slot->next_QueueWaitIdle =
                (PFN_vkQueueWaitIdle)next_gdpa(*pDevice, "vkQueueWaitIdle");
            slot->next_DeviceWaitIdle =
                (PFN_vkDeviceWaitIdle)next_gdpa(*pDevice, "vkDeviceWaitIdle");
            pthread_mutex_init(&slot->throttle_lock, NULL);
            slot->throttle_lock_init = 1;
            slot->next_DestroyDevice =
                (PFN_vkDestroyDevice)next_gdpa(*pDevice, "vkDestroyDevice");
            slot->next_CreateShaderModule =
                (PFN_vkCreateShaderModule)next_gdpa(*pDevice, "vkCreateShaderModule");
            slot->next_DestroyShaderModule =
                (PFN_vkDestroyShaderModule)next_gdpa(*pDevice, "vkDestroyShaderModule");
            slot->next_CreateComputePipelines =
                (PFN_vkCreateComputePipelines)next_gdpa(*pDevice, "vkCreateComputePipelines");
            slot->next_CreatePipelineCache =
                (PFN_vkCreatePipelineCache)next_gdpa(*pDevice, "vkCreatePipelineCache");
            slot->next_DestroyPipelineCache =
                (PFN_vkDestroyPipelineCache)next_gdpa(*pDevice, "vkDestroyPipelineCache");
            slot->next_GetPipelineCacheData =
                (PFN_vkGetPipelineCacheData)next_gdpa(*pDevice, "vkGetPipelineCacheData");
            slot->next_CreateDescriptorSetLayout =
                (PFN_vkCreateDescriptorSetLayout)next_gdpa(*pDevice, "vkCreateDescriptorSetLayout");
            slot->next_DestroyDescriptorSetLayout =
                (PFN_vkDestroyDescriptorSetLayout)next_gdpa(*pDevice, "vkDestroyDescriptorSetLayout");
            slot->next_AllocateDescriptorSets =
                (PFN_vkAllocateDescriptorSets)next_gdpa(*pDevice, "vkAllocateDescriptorSets");
            slot->next_CmdBindPipeline = (PFN_vkCmdBindPipeline)next_gdpa(*pDevice, "vkCmdBindPipeline");
            slot->next_CmdDispatch = (PFN_vkCmdDispatch)next_gdpa(*pDevice, "vkCmdDispatch");
            slot->next_CmdDispatchIndirect = (PFN_vkCmdDispatchIndirect)next_gdpa(*pDevice, "vkCmdDispatchIndirect");
            slot->next_GetDeviceFaultInfoEXT =
                (PFN_vkGetDeviceFaultInfoEXT)next_gdpa(*pDevice, "vkGetDeviceFaultInfoEXT");
            slot->next_GetBufferDeviceAddress =
                (PFN_vkGetBufferDeviceAddress)next_gdpa(*pDevice, "vkGetBufferDeviceAddress");
            if (!slot->next_GetBufferDeviceAddress)
                slot->next_GetBufferDeviceAddress =
                    (PFN_vkGetBufferDeviceAddress)next_gdpa(*pDevice, "vkGetBufferDeviceAddressKHR");
            slot->fault_enabled = want_fault && slot->next_GetDeviceFaultInfoEXT;
            crashlog_install();
            bc_emu_init_device(slot, next_gdpa, *pDevice, physicalDevice, ie);
            defer_init_device(slot, next_gdpa, *pDevice);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (slot)
        pcache_init(slot);

    uint32_t qfam = (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos)
                    ? pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex : 0;
    if (slot && ie)
        init_dummy_resources(slot, ie, qfam);

    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator)
{
    DeviceEntry copy = {0};
    int found = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i].device == device) {
            copy = g_devices[i];
            memset(&g_devices[i], 0, sizeof(g_devices[i]));
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        defer_destroy_device(&copy);
        destroy_dummy_resources(&copy);
        if (copy.pcache) {
            if (copy.pcache_new)
                pcache_save(&copy, "device destroy");
            copy.next_DestroyPipelineCache(device, copy.pcache, NULL);
        }
        if (copy.next_CreateBuffer)
            bc_emu_destroy_device(&copy);
        if (copy.next_DestroyDevice)
            copy.next_DestroyDevice(device, pAllocator);
    }
}

/* ---- MALI_COMPAT_INIT_DESCRIPTORS=1: fill freshly allocated descriptor sets ----
 * On AMD/NVIDIA a never-written descriptor is all zeros, which behaves like a
 * null descriptor; D3D12 games occasionally read such slots and get away with it.
 * On Mali a zeroed descriptor points at GPU VA 0 -> TRANSLATION_FAULT (seen in
 * MH Rise: reads at VA 0x0 .. 0x9171f60). We write the dummy null resources into
 * every slot right after vkAllocateDescriptorSets. */
typedef struct { uint32_t binding, count; VkDescriptorType type; int immut; int variable; } DslBind;
typedef struct { uint32_t n; DslBind b[]; } DslInfo;
static U64Map g_dsl;
static pthread_mutex_t g_dsl_lock = PTHREAD_MUTEX_INITIALIZER;
static int init_desc_enabled(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_COMPAT_INIT_DESCRIPTORS"); v = (e && e[0] == '1');
        if (v) fprintf(stderr, "mali-compat: descriptor sets are pre-filled with null-resource descriptors\n"); }
    return v;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDescriptorSetLayout *out)
{
    DeviceEntry *de = get_device_entry(device);
    VkResult r = de->next_CreateDescriptorSetLayout(device, ci, alloc, out);
    if (r != VK_SUCCESS || !ci->bindingCount)
        return r;
    const VkDescriptorSetLayoutBindingFlagsCreateInfo *bf = NULL;
    for (const VkBaseInStructure *c = (const VkBaseInStructure *)ci->pNext; c; c = c->pNext)
        if (c->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO)
            bf = (const VkDescriptorSetLayoutBindingFlagsCreateInfo *)c;
    DslInfo *info = (DslInfo *)malloc(sizeof(DslInfo) + ci->bindingCount * sizeof(DslBind));
    if (!info) return r;
    info->n = ci->bindingCount;
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
        info->b[i].binding = b->binding;
        info->b[i].count = b->descriptorCount;
        info->b[i].type = b->descriptorType;
        info->b[i].immut = b->pImmutableSamplers != NULL;
        info->b[i].variable = bf && i < bf->bindingCount &&
            (bf->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT);
    }
    pthread_mutex_lock(&g_dsl_lock);
    u64map_put(&g_dsl, HKEY(*out), info);
    pthread_mutex_unlock(&g_dsl_lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyDescriptorSetLayout(
    VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (l) {
        pthread_mutex_lock(&g_dsl_lock);
        free(u64map_del(&g_dsl, HKEY(l)));
        pthread_mutex_unlock(&g_dsl_lock);
    }
    de->next_DestroyDescriptorSetLayout(device, l, alloc);
}

static uint64_t g_desc_init_total = 0;

static void desc_init_set(DeviceEntry *de, VkDescriptorSet set, const DslInfo *info, uint32_t varcount, int has_var)
{
    enum { CH = 4096 };
    static VkDescriptorBufferInfo bufs[CH];
    static VkBufferView views[CH];
    static VkDescriptorImageInfo imgs_ro[CH], imgs_st[CH], imgs_cis[CH], samps[CH];
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static DeviceEntry *filled_for = NULL;
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    (void)once;
    pthread_mutex_lock(&lk);
    if (filled_for != de) {
        for (int i = 0; i < CH; i++) {
            bufs[i] = (VkDescriptorBufferInfo){de->dummy_buf, 0, VK_WHOLE_SIZE};
            views[i] = de->dummy_buf_view;
            imgs_ro[i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, de->dummy_img_view, VK_IMAGE_LAYOUT_GENERAL};
            imgs_st[i] = imgs_ro[i];
            imgs_cis[i] = (VkDescriptorImageInfo){de->dummy_sampler, de->dummy_img_view, VK_IMAGE_LAYOUT_GENERAL};
            samps[i] = (VkDescriptorImageInfo){de->dummy_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        }
        filled_for = de;
    }
    for (uint32_t bi = 0; bi < info->n; bi++) {
        const DslBind *b = &info->b[bi];
        uint32_t count = (b->variable && has_var) ? varcount : b->count;
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                  .dstBinding = b->binding, .descriptorType = b->type};
        switch (b->type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            if (!de->dummy_buf) continue;
            w.pBufferInfo = bufs; break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            if (!de->dummy_buf_view) continue;
            w.pTexelBufferView = views; break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            if (!de->dummy_img_view) continue;
            w.pImageInfo = imgs_ro; break;
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            if (!de->dummy_img_view) continue;
            w.pImageInfo = imgs_st; break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            if (!de->dummy_img_view || !de->dummy_sampler) continue;
            w.pImageInfo = imgs_cis; break;
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            if (b->immut || !de->dummy_sampler) continue;
            w.pImageInfo = samps; break;
        default:
            continue;   /* dynamic buffers, input attachments, inline uniforms, AS: leave as-is */
        }
        for (uint32_t off = 0; off < count; off += CH) {
            w.dstArrayElement = off;
            w.descriptorCount = (count - off) < CH ? (count - off) : CH;
            de->next_UpdateDescriptorSets(de->device, 1, &w, 0, NULL);
        }
        g_desc_init_total += count;
    }
    pthread_mutex_unlock(&lk);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets)
{
    DeviceEntry *de = get_device_entry(device);
    VkResult r = de->next_AllocateDescriptorSets(device, ai, sets);
    if (r != VK_SUCCESS || !de->dummy_ready)
        return r;
    const VkDescriptorSetVariableDescriptorCountAllocateInfo *vc = NULL;
    for (const VkBaseInStructure *c = (const VkBaseInStructure *)ai->pNext; c; c = c->pNext)
        if (c->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO)
            vc = (const VkDescriptorSetVariableDescriptorCountAllocateInfo *)c;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t before = g_desc_init_total;
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
        pthread_mutex_lock(&g_dsl_lock);
        DslInfo *info = (DslInfo *)u64map_get(&g_dsl, HKEY(ai->pSetLayouts[i]));
        pthread_mutex_unlock(&g_dsl_lock);
        if (!info) continue;
        int has_var = vc && i < vc->descriptorSetCount;
        desc_init_set(de, sets[i], info, has_var ? vc->pDescriptorCounts[i] : 0, has_var);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint64_t n = g_desc_init_total - before;
    if (n >= 100000)
        fprintf(stderr, "mali-compat: pre-filled %llu descriptors in %.0f ms\n", (unsigned long long)n,
                (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
    return r;
}

/* ---- nullDescriptor device intercepts ---- */

static VKAPI_ATTR void VKAPI_CALL compat_vkUpdateDescriptorSets(
    VkDevice device,
    uint32_t descriptorWriteCount,
    const VkWriteDescriptorSet *pDescriptorWrites,
    uint32_t descriptorCopyCount,
    const VkCopyDescriptorSet *pDescriptorCopies)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_UpdateDescriptorSets)
        return;

    if (!de->dummy_ready || descriptorWriteCount == 0 ||
        !writes_need_patch(descriptorWriteCount, pDescriptorWrites)) {
        de->next_UpdateDescriptorSets(device, descriptorWriteCount, pDescriptorWrites,
                                      descriptorCopyCount, pDescriptorCopies);
        return;
    }

    void *aux_stack[64];
    void **aux = descriptorWriteCount <= 64 ? aux_stack :
                 (void **)malloc(descriptorWriteCount * sizeof(void *));
    uint32_t aux_cnt = 0;
    VkWriteDescriptorSet *patched = patch_writes(de, descriptorWriteCount, pDescriptorWrites,
                                                 aux, &aux_cnt);
    de->next_UpdateDescriptorSets(device, descriptorWriteCount,
                                  patched ? patched : pDescriptorWrites,
                                  descriptorCopyCount, pDescriptorCopies);
    for (uint32_t i = 0; i < aux_cnt; i++)
        free(aux[i]);
    if (aux != aux_stack)
        free(aux);
    free(patched);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushDescriptorSetKHR(
    VkCommandBuffer commandBuffer,
    VkPipelineBindPoint pipelineBindPoint,
    VkPipelineLayout layout,
    uint32_t set,
    uint32_t descriptorWriteCount,
    const VkWriteDescriptorSet *pDescriptorWrites)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdPushDescriptorSetKHR)
        return;

    if (!de->dummy_ready || descriptorWriteCount == 0 ||
        !writes_need_patch(descriptorWriteCount, pDescriptorWrites)) {
        de->next_CmdPushDescriptorSetKHR(commandBuffer, pipelineBindPoint, layout, set,
                                         descriptorWriteCount, pDescriptorWrites);
        return;
    }

    void *aux_stack[64];
    void **aux = descriptorWriteCount <= 64 ? aux_stack :
                 (void **)malloc(descriptorWriteCount * sizeof(void *));
    uint32_t aux_cnt = 0;
    VkWriteDescriptorSet *patched = patch_writes(de, descriptorWriteCount, pDescriptorWrites,
                                                 aux, &aux_cnt);
    de->next_CmdPushDescriptorSetKHR(commandBuffer, pipelineBindPoint, layout, set,
                                     descriptorWriteCount,
                                     patched ? patched : pDescriptorWrites);
    for (uint32_t i = 0; i < aux_cnt; i++)
        free(aux[i]);
    if (aux != aux_stack)
        free(aux);
    free(patched);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateDescriptorUpdateTemplate(
    VkDevice device,
    const VkDescriptorUpdateTemplateCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDescriptorUpdateTemplate *pDescriptorUpdateTemplate)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateDescriptorUpdateTemplate)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = de->next_CreateDescriptorUpdateTemplate(
        device, pCreateInfo, pAllocator, pDescriptorUpdateTemplate);
    if (res != VK_SUCCESS)
        return res;

    TemplateEntry *te = (TemplateEntry *)calloc(1, sizeof(TemplateEntry));
    if (te) {
        te->handle = *pDescriptorUpdateTemplate;
        te->entry_count = pCreateInfo->descriptorUpdateEntryCount;
        te->entries = (VkDescriptorUpdateTemplateEntry *)malloc(
            te->entry_count * sizeof(VkDescriptorUpdateTemplateEntry));
        if (te->entries) {
            memcpy(te->entries, pCreateInfo->pDescriptorUpdateEntries,
                   te->entry_count * sizeof(VkDescriptorUpdateTemplateEntry));
            size_t max_end = 0;
            for (uint32_t i = 0; i < te->entry_count; i++) {
                const VkDescriptorUpdateTemplateEntry *e = &te->entries[i];
                size_t esz = template_elem_size(e->descriptorType);
                if (esz > 0 && e->descriptorCount > 0) {
                    size_t stride = e->stride ? e->stride : esz;
                    size_t end = e->offset + (e->descriptorCount - 1) * stride + esz;
                    if (end > max_end) max_end = end;
                }
            }
            te->max_data_size = max_end;
            pthread_rwlock_wrlock(&de->templates_lock);
            te->next = de->templates;
            de->templates = te;
            pthread_rwlock_unlock(&de->templates_lock);
        } else {
            free(te);
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyDescriptorUpdateTemplate(
    VkDevice device,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    const VkAllocationCallbacks *pAllocator)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de)
        return;

    pthread_rwlock_wrlock(&de->templates_lock);
    TemplateEntry **pp = &de->templates;
    while (*pp) {
        if ((*pp)->handle == descriptorUpdateTemplate) {
            TemplateEntry *victim = *pp;
            *pp = victim->next;
            free(victim->entries);
            free(victim);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_rwlock_unlock(&de->templates_lock);

    if (de->next_DestroyDescriptorUpdateTemplate)
        de->next_DestroyDescriptorUpdateTemplate(device, descriptorUpdateTemplate, pAllocator);
}

static TemplateEntry *find_template_locked(DeviceEntry *de, VkDescriptorUpdateTemplate handle)
{
    TemplateEntry *cur = de->templates;
    while (cur && cur->handle != handle)
        cur = cur->next;
    return cur;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkUpdateDescriptorSetWithTemplate(
    VkDevice device,
    VkDescriptorSet descriptorSet,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    const void *pData)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_UpdateDescriptorSetWithTemplate)
        return;

    if (!de->dummy_ready) {
        de->next_UpdateDescriptorSetWithTemplate(device, descriptorSet,
                                                 descriptorUpdateTemplate, pData);
        return;
    }

    uint8_t stack_buf[4096];
    uint8_t *buf = NULL;
    int patched = 0;

    pthread_rwlock_rdlock(&de->templates_lock);
    TemplateEntry *te = find_template_locked(de, descriptorUpdateTemplate);
    if (te && te->max_data_size > 0 && template_data_needs_patch(te, pData)) {
        buf = te->max_data_size <= sizeof(stack_buf) ?
              stack_buf : (uint8_t *)malloc(te->max_data_size);
        if (buf) {
            memcpy(buf, pData, te->max_data_size);
            patch_template_data(de, te, buf);
            patched = 1;
        }
    }
    pthread_rwlock_unlock(&de->templates_lock);

    de->next_UpdateDescriptorSetWithTemplate(device, descriptorSet,
                                             descriptorUpdateTemplate,
                                             patched ? buf : pData);
    if (buf && buf != stack_buf)
        free(buf);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushDescriptorSetWithTemplateKHR(
    VkCommandBuffer commandBuffer,
    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
    VkPipelineLayout layout,
    uint32_t set,
    const void *pData)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdPushDescriptorSetWithTemplateKHR)
        return;

    if (!de->dummy_ready) {
        de->next_CmdPushDescriptorSetWithTemplateKHR(commandBuffer, descriptorUpdateTemplate,
                                                     layout, set, pData);
        return;
    }

    uint8_t stack_buf[4096];
    uint8_t *buf = NULL;
    int patched = 0;

    pthread_rwlock_rdlock(&de->templates_lock);
    TemplateEntry *te = find_template_locked(de, descriptorUpdateTemplate);
    if (te && te->max_data_size > 0 && template_data_needs_patch(te, pData)) {
        buf = te->max_data_size <= sizeof(stack_buf) ?
              stack_buf : (uint8_t *)malloc(te->max_data_size);
        if (buf) {
            memcpy(buf, pData, te->max_data_size);
            patch_template_data(de, te, buf);
            patched = 1;
        }
    }
    pthread_rwlock_unlock(&de->templates_lock);

    de->next_CmdPushDescriptorSetWithTemplateKHR(commandBuffer, descriptorUpdateTemplate,
                                                 layout, set, patched ? buf : pData);
    if (buf && buf != stack_buf)
        free(buf);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindVertexBuffers(
    VkCommandBuffer commandBuffer,
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer *pBuffers,
    const VkDeviceSize *pOffsets)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdBindVertexBuffers)
        return;

    int need = 0;
    if (de->dummy_ready && pBuffers) {
        for (uint32_t i = 0; i < bindingCount; i++) {
            if (pBuffers[i] == VK_NULL_HANDLE) { need = 1; break; }
        }
    }
    if (!need) {
        de->next_CmdBindVertexBuffers(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets);
        return;
    }

    VkBuffer b_stack[32];
    VkDeviceSize o_stack[32];
    VkBuffer *bufs = bindingCount <= 32 ? b_stack : (VkBuffer *)malloc(bindingCount * sizeof(VkBuffer));
    VkDeviceSize *offs = bindingCount <= 32 ? o_stack : (VkDeviceSize *)malloc(bindingCount * sizeof(VkDeviceSize));
    for (uint32_t i = 0; i < bindingCount; i++) {
        if (pBuffers[i] == VK_NULL_HANDLE) {
            bufs[i] = de->dummy_buf;
            offs[i] = 0;
        } else {
            bufs[i] = pBuffers[i];
            offs[i] = pOffsets ? pOffsets[i] : 0;
        }
    }
    de->next_CmdBindVertexBuffers(commandBuffer, firstBinding, bindingCount, bufs, offs);
    if (bufs != b_stack) free(bufs);
    if (offs != o_stack) free(offs);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindVertexBuffers2(
    VkCommandBuffer commandBuffer,
    uint32_t firstBinding,
    uint32_t bindingCount,
    const VkBuffer *pBuffers,
    const VkDeviceSize *pOffsets,
    const VkDeviceSize *pSizes,
    const VkDeviceSize *pStrides)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdBindVertexBuffers2)
        return;

    int need = 0;
    if (de->dummy_ready && pBuffers) {
        for (uint32_t i = 0; i < bindingCount; i++) {
            if (pBuffers[i] == VK_NULL_HANDLE) { need = 1; break; }
        }
    }
    if (!need) {
        de->next_CmdBindVertexBuffers2(commandBuffer, firstBinding, bindingCount,
                                       pBuffers, pOffsets, pSizes, pStrides);
        return;
    }

    VkBuffer b_stack[32];
    VkDeviceSize o_stack[32];
    VkDeviceSize s_stack[32];
    VkBuffer *bufs = bindingCount <= 32 ? b_stack : (VkBuffer *)malloc(bindingCount * sizeof(VkBuffer));
    VkDeviceSize *offs = bindingCount <= 32 ? o_stack : (VkDeviceSize *)malloc(bindingCount * sizeof(VkDeviceSize));
    VkDeviceSize *szs = NULL;
    if (pSizes)
        szs = bindingCount <= 32 ? s_stack : (VkDeviceSize *)malloc(bindingCount * sizeof(VkDeviceSize));

    for (uint32_t i = 0; i < bindingCount; i++) {
        if (pBuffers[i] == VK_NULL_HANDLE) {
            bufs[i] = de->dummy_buf;
            offs[i] = 0;
            if (szs) szs[i] = de->dummy_buf_size;
        } else {
            bufs[i] = pBuffers[i];
            offs[i] = pOffsets ? pOffsets[i] : 0;
            if (szs) szs[i] = pSizes[i];
        }
    }
    de->next_CmdBindVertexBuffers2(commandBuffer, firstBinding, bindingCount,
                                   bufs, offs, szs, pStrides);
    if (bufs != b_stack) free(bufs);
    if (offs != o_stack) free(offs);
    if (szs && szs != s_stack) free(szs);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushDescriptorSet2(
    VkCommandBuffer commandBuffer,
    const VkPushDescriptorSetInfo *pPushDescriptorSetInfo)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdPushDescriptorSet2)
        return;

    if (!de->dummy_ready || !pPushDescriptorSetInfo ||
        pPushDescriptorSetInfo->descriptorWriteCount == 0 ||
        !writes_need_patch(pPushDescriptorSetInfo->descriptorWriteCount,
                           pPushDescriptorSetInfo->pDescriptorWrites)) {
        de->next_CmdPushDescriptorSet2(commandBuffer, pPushDescriptorSetInfo);
        return;
    }

    uint32_t cnt = pPushDescriptorSetInfo->descriptorWriteCount;
    void *aux_stack[64];
    void **aux = cnt <= 64 ? aux_stack : (void **)malloc(cnt * sizeof(void *));
    uint32_t aux_cnt = 0;
    VkWriteDescriptorSet *patched = patch_writes(de, cnt, pPushDescriptorSetInfo->pDescriptorWrites,
                                                 aux, &aux_cnt);
    VkPushDescriptorSetInfo info = *pPushDescriptorSetInfo;
    if (patched)
        info.pDescriptorWrites = patched;
    de->next_CmdPushDescriptorSet2(commandBuffer, &info);
    for (uint32_t i = 0; i < aux_cnt; i++)
        free(aux[i]);
    if (aux != aux_stack)
        free(aux);
    free(patched);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdPushDescriptorSetWithTemplate2(
    VkCommandBuffer commandBuffer,
    const VkPushDescriptorSetWithTemplateInfo *pPushDescriptorSetWithTemplateInfo)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdPushDescriptorSetWithTemplate2)
        return;

    if (!de->dummy_ready || !pPushDescriptorSetWithTemplateInfo) {
        de->next_CmdPushDescriptorSetWithTemplate2(commandBuffer, pPushDescriptorSetWithTemplateInfo);
        return;
    }

    uint8_t stack_buf[4096];
    uint8_t *buf = NULL;
    int patched = 0;

    pthread_rwlock_rdlock(&de->templates_lock);
    TemplateEntry *te = find_template_locked(de, pPushDescriptorSetWithTemplateInfo->descriptorUpdateTemplate);
    if (te && te->max_data_size > 0 &&
        template_data_needs_patch(te, pPushDescriptorSetWithTemplateInfo->pData)) {
        buf = te->max_data_size <= sizeof(stack_buf) ?
              stack_buf : (uint8_t *)malloc(te->max_data_size);
        if (buf) {
            memcpy(buf, pPushDescriptorSetWithTemplateInfo->pData, te->max_data_size);
            patch_template_data(de, te, buf);
            patched = 1;
        }
    }
    pthread_rwlock_unlock(&de->templates_lock);

    if (patched) {
        VkPushDescriptorSetWithTemplateInfo info = *pPushDescriptorSetWithTemplateInfo;
        info.pData = buf;
        de->next_CmdPushDescriptorSetWithTemplate2(commandBuffer, &info);
    } else {
        de->next_CmdPushDescriptorSetWithTemplate2(commandBuffer, pPushDescriptorSetWithTemplateInfo);
    }
    if (buf && buf != stack_buf)
        free(buf);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindIndexBuffer(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    VkIndexType indexType)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdBindIndexBuffer)
        return;

    if (de->dummy_ready && buffer == VK_NULL_HANDLE) {
        buffer = de->dummy_buf;
        offset = 0;
    }
    de->next_CmdBindIndexBuffer(commandBuffer, buffer, offset, indexType);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBindIndexBuffer2(
    VkCommandBuffer commandBuffer,
    VkBuffer buffer,
    VkDeviceSize offset,
    VkDeviceSize size,
    VkIndexType indexType)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdBindIndexBuffer2)
        return;

    if (de->dummy_ready && buffer == VK_NULL_HANDLE) {
        buffer = de->dummy_buf;
        offset = 0;
        size = de->dummy_buf_size;
    }
    de->next_CmdBindIndexBuffer2(commandBuffer, buffer, offset, size, indexType);
}

/* ---- Viewport/scissor & graphics pipeline intercepts (clamp polygonMode & multiViewport) ---- */

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdSetViewport(
    VkCommandBuffer commandBuffer, uint32_t firstViewport,
    uint32_t viewportCount, const VkViewport *pViewports)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdSetViewport)
        return;
    if (firstViewport >= 1 || viewportCount == 0)
        return;
    noatt_on_viewports(commandBuffer, 1, pViewports);
    de->next_CmdSetViewport(commandBuffer, 0, 1, pViewports);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdSetScissor(
    VkCommandBuffer commandBuffer, uint32_t firstScissor,
    uint32_t scissorCount, const VkRect2D *pScissors)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdSetScissor)
        return;
    if (firstScissor >= 1 || scissorCount == 0)
        return;
    de->next_CmdSetScissor(commandBuffer, 0, 1, pScissors);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdSetViewportWithCount(
    VkCommandBuffer commandBuffer, uint32_t viewportCount, const VkViewport *pViewports)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdSetViewportWithCount)
        return;
    noatt_on_viewports(commandBuffer, viewportCount > 1 ? 1 : viewportCount, pViewports);
    de->next_CmdSetViewportWithCount(commandBuffer, viewportCount > 1 ? 1 : viewportCount, pViewports);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdSetScissorWithCount(
    VkCommandBuffer commandBuffer, uint32_t scissorCount, const VkRect2D *pScissors)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdSetScissorWithCount)
        return;
    de->next_CmdSetScissorWithCount(commandBuffer, scissorCount > 1 ? 1 : scissorCount, pScissors);
}

/* ---- shader module store (only with MALI_COMPAT_CRASHLOG=1) ---- */
typedef struct { size_t size; uint32_t *code; int has_clip; } SpvBlob;
static U64Map g_spv;
static pthread_mutex_t g_spv_lock = PTHREAD_MUTEX_INITIALIZER;
static int crashlog_enabled(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_COMPAT_CRASHLOG"); v = (e && e[0] == '1'); }
    return v;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "clip_emu.inc.c"
#pragma GCC diagnostic pop

static int spv_words_have_clip(const uint32_t *w, size_t n)
{
    for (size_t i = 5; i + 3 < n;) {
        uint32_t op = w[i] & 0xFFFF, wc = w[i] >> 16;
        if (!wc) break;
        if (op == SpvOpDecorate && wc >= 4 && w[i + 2] == SPV_DEC_BUILTIN &&
            (w[i + 3] == SPV_BI_CLIP || w[i + 3] == SPV_BI_CULL))
            return 1;
        if (op == SpvOpFunction) break;
        i += wc;
    }
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *alloc, VkShaderModule *mod)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateShaderModule)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_CreateShaderModule(device, ci, alloc, mod);
    if (r == VK_SUCCESS && ci->codeSize) {
        SpvBlob *b = (SpvBlob *)malloc(sizeof(*b));
        if (b && (b->code = (uint32_t *)malloc(ci->codeSize))) {
            memcpy(b->code, ci->pCode, ci->codeSize);
            b->size = ci->codeSize;
            b->has_clip = spv_words_have_clip(b->code, b->size / 4);
            pthread_mutex_lock(&g_spv_lock);
            u64map_put(&g_spv, HKEY(*mod), b);
            pthread_mutex_unlock(&g_spv_lock);
        } else {
            free(b);
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyShaderModule(
    VkDevice device, VkShaderModule mod, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (mod) {
        pthread_mutex_lock(&g_spv_lock);
        SpvBlob *b = (SpvBlob *)u64map_del(&g_spv, HKEY(mod));
        pthread_mutex_unlock(&g_spv_lock);
        if (b) { free(b->code); free(b); }
    }
    if (de && de->next_DestroyShaderModule)
        de->next_DestroyShaderModule(device, mod, alloc);
}

/* ---- crash logger (MALI_COMPAT_CRASHLOG=1): SIGSEGV/SIGBUS inside vkCreate*Pipelines ---- */

static __thread int t_in_pipe;
static __thread const VkGraphicsPipelineCreateInfo *t_pipe_ci;
static __thread uint32_t t_pipe_count;
static struct sigaction g_old_segv, g_old_bus;
static int g_crashlog_installed;

static void crash_write(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void crash_write(int fd, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)!write(fd, buf, n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

static void crash_sym(int fd, const char *what, void *addr)
{
    Dl_info di;
    if (addr && dladdr(addr, &di) && di.dli_fname) {
        crash_write(fd, "  %s=%p  %s+0x%lx  (%s+0x%lx)\n", what, addr, di.dli_fname,
                    (unsigned long)((uintptr_t)addr - (uintptr_t)di.dli_fbase),
                    di.dli_sname ? di.dli_sname : "?",
                    di.dli_saddr ? (unsigned long)((uintptr_t)addr - (uintptr_t)di.dli_saddr) : 0ul);
    } else {
        crash_write(fd, "  %s=%p  (unknown module)\n", what, addr);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ucv)
{
    if (t_in_pipe) {
        int where = t_in_pipe;
        t_in_pipe = 0;
        int fd = open("/tmp/mali-compat-crash.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            ucontext_t *uc = (ucontext_t *)ucv;
            crash_write(fd, "=== %s in vkCreateGraphicsPipelines [%s] (tid %ld) fault addr=%p count=%u\n",
                        sig == SIGSEGV ? "SIGSEGV" : "SIGBUS",
                        where == 2 ? "LAYER mali_compat pre-scan/patch" : where == 3 ? "vkCreateSwapchainKHR (next layers: WSI layer / libmali)" : where == 4 ? "OTHER (pc inside a Vulkan layer / libmali)" : "DRIVER call (next layers / libmali)",
                        (long)gettid(), si->si_addr, t_pipe_count);
#if defined(__aarch64__)
            crash_sym(fd, "pc", (void *)uc->uc_mcontext.pc);
            crash_sym(fd, "lr", (void *)uc->uc_mcontext.regs[30]);
            /* walk frame pointers a few levels */
            uintptr_t fp = uc->uc_mcontext.regs[29];
            for (int i = 0; i < 12 && fp && (fp & 7) == 0; i++) {
                uintptr_t *f = (uintptr_t *)fp;
                char nm[16];
                snprintf(nm, sizeof(nm), "fp%d", i);
                crash_sym(fd, nm, (void *)f[1]);
                if (f[0] <= fp)
                    break;
                fp = f[0];
            }
#endif
            for (uint32_t i = 0; t_pipe_ci && i < t_pipe_count && i < 4; i++) {
                const VkGraphicsPipelineCreateInfo *c = &t_pipe_ci[i];
                crash_write(fd, "  ci[%u] flags=0x%x stages=%u vi=%p ia=%p ts=%p vp=%p rs=%p ms=%p ds=%p cb=%p dyn=%p layout=%p lib=%s\n",
                            i, c->flags, c->stageCount, (void *)c->pVertexInputState, (void *)c->pInputAssemblyState,
                            (void *)c->pTessellationState, (void *)c->pViewportState, (void *)c->pRasterizationState,
                            (void *)c->pMultisampleState, (void *)c->pDepthStencilState, (void *)c->pColorBlendState,
                            (void *)c->pDynamicState, (void *)c->layout,
                            (c->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ? "yes" : "no");
                const VkBaseInStructure *n = (const VkBaseInStructure *)c->pNext;
                while (n) { crash_write(fd, "    pNext sType=%d\n", (int)n->sType); n = n->pNext; }
                for (uint32_t st = 0; c->pStages && st < c->stageCount; st++) {
                    const VkPipelineShaderStageCreateInfo *ss = &c->pStages[st];
                    crash_write(fd, "    stage[%u] 0x%x module=%p entry=%s spec=%p\n", st, ss->stage,
                                (void *)ss->module, ss->pName ? ss->pName : "?", (void *)ss->pSpecializationInfo);
                    const uint32_t *code = NULL; size_t csz = 0;
                    SpvBlob *b = (SpvBlob *)u64map_get(&g_spv, HKEY(ss->module)); /* no lock: crashing */
                    if (b) { code = b->code; csz = b->size; }
                    for (const VkBaseInStructure *sn = (const VkBaseInStructure *)ss->pNext; sn && !code; sn = sn->pNext)
                        if (sn->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                            code = ((const VkShaderModuleCreateInfo *)sn)->pCode;
                            csz = ((const VkShaderModuleCreateInfo *)sn)->codeSize;
                        }
                    if (code) {
                        char path[128];
                        snprintf(path, sizeof(path), "/tmp/mali-crash-%ld-ci%u-stage%x.spv", (long)gettid(), i, ss->stage);
                        int sf = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (sf >= 0) { (void)!write(sf, code, csz); close(sf); }
                        crash_write(fd, "      spirv %zu bytes -> %s\n", csz, path);
                    }
                }
                for (const VkBaseInStructure *pn = (const VkBaseInStructure *)c->pNext; pn; pn = pn->pNext) {
                    if (pn->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                        const VkPipelineRenderingCreateInfo *ri = (const VkPipelineRenderingCreateInfo *)pn;
                        crash_write(fd, "    rendering: viewMask=0x%x colors=%u depth=%d stencil=%d fmts:", ri->viewMask,
                                    ri->colorAttachmentCount, (int)ri->depthAttachmentFormat, (int)ri->stencilAttachmentFormat);
                        for (uint32_t k = 0; k < ri->colorAttachmentCount; k++)
                            crash_write(fd, " %d", (int)ri->pColorAttachmentFormats[k]);
                        crash_write(fd, "\n");
                    } else if (pn->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
                        crash_write(fd, "    flags2=0x%llx\n",
                                    (unsigned long long)((const VkPipelineCreateFlags2CreateInfo *)pn)->flags);
                    }
                }
                if (c->pRasterizationState) {
                    const VkPipelineRasterizationStateCreateInfo *r = c->pRasterizationState;
                    crash_write(fd, "    raster: depthClamp=%u discard=%u poly=%d cull=0x%x front=%d bias=%u lw=%.1f pNext:",
                                r->depthClampEnable, r->rasterizerDiscardEnable, r->polygonMode, r->cullMode,
                                r->frontFace, r->depthBiasEnable, r->lineWidth);
                    for (const VkBaseInStructure *q = (const VkBaseInStructure *)r->pNext; q; q = q->pNext)
                        crash_write(fd, " %d", (int)q->sType);
                    crash_write(fd, "\n");
                }
                if (c->pMultisampleState)
                    crash_write(fd, "    msaa: samples=%d sampleShading=%u a2c=%u\n", c->pMultisampleState->rasterizationSamples,
                                c->pMultisampleState->sampleShadingEnable, c->pMultisampleState->alphaToCoverageEnable);
                if (c->pDynamicState) {
                    crash_write(fd, "    dynamic:");
                    for (uint32_t k = 0; k < c->pDynamicState->dynamicStateCount; k++)
                        crash_write(fd, " %d", (int)c->pDynamicState->pDynamicStates[k]);
                    crash_write(fd, "\n");
                }
                if (c->pColorBlendState)
                    crash_write(fd, "    blend: attachments=%u logicOp=%u\n", c->pColorBlendState->attachmentCount,
                                c->pColorBlendState->logicOpEnable);
            }
            close(fd);
        }
    }
    struct sigaction *old = (sig == SIGSEGV) ? &g_old_segv : &g_old_bus;
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction)
            old->sa_sigaction(sig, si, ucv);
    } else if (old->sa_handler == SIG_DFL || old->sa_handler == SIG_IGN) {
        signal(sig, SIG_DFL);
        raise(sig);
    } else {
        old->sa_handler(sig);
    }
}

static void crashlog_install(void)
{
    const char *env = getenv("MALI_COMPAT_CRASHLOG");
    if (!env || env[0] != '1' || g_crashlog_installed)
        return;
    g_crashlog_installed = 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
    fprintf(stderr, "mali-compat: crash logger installed -> /tmp/mali-compat-crash.log\n");
}

/* ---- vertexAttributeInstanceRateZeroDivisor emulation ---- */

static VkPipelineVertexInputDivisorStateCreateInfoKHR *find_zero_divisor(
    const VkPipelineVertexInputStateCreateInfo *vi)
{
    if (!vi)
        return NULL;
    const VkBaseInStructure *cur = (const VkBaseInStructure *)vi->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR) {
            const VkPipelineVertexInputDivisorStateCreateInfoKHR *d =
                (const VkPipelineVertexInputDivisorStateCreateInfoKHR *)cur;
            for (uint32_t i = 0; i < d->vertexBindingDivisorCount; i++)
                if (d->pVertexBindingDivisors && d->pVertexBindingDivisors[i].divisor == 0)
                    return (VkPipelineVertexInputDivisorStateCreateInfoKHR *)d;
            return NULL;
        }
        cur = cur->pNext;
    }
    return NULL;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdSetVertexInputEXT(
    VkCommandBuffer commandBuffer,
    uint32_t vertexBindingDescriptionCount,
    const VkVertexInputBindingDescription2EXT *pVertexBindingDescriptions,
    uint32_t vertexAttributeDescriptionCount,
    const VkVertexInputAttributeDescription2EXT *pVertexAttributeDescriptions)
{
    DeviceEntry *de = get_device_entry(commandBuffer);
    if (!de || !de->next_CmdSetVertexInputEXT)
        return;

    int need = 0;
    for (uint32_t i = 0; i < vertexBindingDescriptionCount; i++) {
        if (pVertexBindingDescriptions[i].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE &&
            pVertexBindingDescriptions[i].divisor == 0) {
            need = 1;
            break;
        }
    }
    if (!need || vertexBindingDescriptionCount > 64) {
        de->next_CmdSetVertexInputEXT(commandBuffer, vertexBindingDescriptionCount,
                                      pVertexBindingDescriptions,
                                      vertexAttributeDescriptionCount,
                                      pVertexAttributeDescriptions);
        return;
    }
    VkVertexInputBindingDescription2EXT tmp[64];
    memcpy(tmp, pVertexBindingDescriptions,
           vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription2EXT));
    for (uint32_t i = 0; i < vertexBindingDescriptionCount; i++)
        if (tmp[i].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE && tmp[i].divisor == 0)
            tmp[i].divisor = UINT32_MAX;
    de->next_CmdSetVertexInputEXT(commandBuffer, vertexBindingDescriptionCount, tmp,
                                  vertexAttributeDescriptionCount,
                                  pVertexAttributeDescriptions);
}

static volatile uint64_t g_misaligned_views = 0;
static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateBufferView(
    VkDevice device,
    const VkBufferViewCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkBufferView *pView)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateBufferView)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (fake_texel_align_enabled() && de->real_storage_texel_align &&
        (pCreateInfo->offset % de->real_storage_texel_align) != 0) {
        uint64_t n = __atomic_add_fetch(&g_misaligned_views, 1, __ATOMIC_RELAXED);
        if ((n & (n - 1)) == 0)
            fprintf(stderr, "mali-compat: WARNING %llu buffer view(s) with offset not multiple of %u "
                    "(last offset=%llu range=%llu fmt=%d) -> possible rendering glitches\n",
                    (unsigned long long)n, de->real_storage_texel_align,
                    (unsigned long long)pCreateInfo->offset,
                    (unsigned long long)pCreateInfo->range, (int)pCreateInfo->format);
    }
    return de->next_CreateBufferView(device, pCreateInfo, pAllocator, pView);
}

static VkResult compat_CreateGraphicsPipelines_inner(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator,
    VkPipeline *pPipelines)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateGraphicsPipelines)
        return VK_ERROR_INITIALIZATION_FAILED;

    int need_patch = 0;
    t_pipe_ci = pCreateInfos; t_pipe_count = createInfoCount; t_in_pipe = 2; /* 2 = layer pre-scan */
    for (uint32_t i = 0; i < createInfoCount; i++) {
        if (find_zero_divisor(pCreateInfos[i].pVertexInputState)) {
            need_patch = 1;
            break;
        }
        if (pCreateInfos[i].pRasterizationState &&
            pCreateInfos[i].pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL) {
            need_patch = 1;
            break;
        }
        if (pCreateInfos[i].pViewportState &&
            (pCreateInfos[i].pViewportState->viewportCount > 1 ||
             pCreateInfos[i].pViewportState->scissorCount > 1)) {
            need_patch = 1;
            break;
        }
    }
    if (!need_patch) {
        t_pipe_ci = pCreateInfos; t_pipe_count = createInfoCount; t_in_pipe = 1;
        VkResult r0 = de->next_CreateGraphicsPipelines(device, pipelineCache, createInfoCount,
                                                       pCreateInfos, pAllocator, pPipelines);
        t_in_pipe = 0;
        return r0;
    }

    VkGraphicsPipelineCreateInfo *infos = (VkGraphicsPipelineCreateInfo *)malloc(
        createInfoCount * sizeof(VkGraphicsPipelineCreateInfo));
    VkPipelineRasterizationStateCreateInfo *rasters = (VkPipelineRasterizationStateCreateInfo *)malloc(
        createInfoCount * sizeof(VkPipelineRasterizationStateCreateInfo));
    VkPipelineViewportStateCreateInfo *vports = (VkPipelineViewportStateCreateInfo *)malloc(
        createInfoCount * sizeof(VkPipelineViewportStateCreateInfo));
    VkPipelineVertexInputStateCreateInfo *vis = (VkPipelineVertexInputStateCreateInfo *)malloc(
        createInfoCount * sizeof(VkPipelineVertexInputStateCreateInfo));
    VkPipelineVertexInputDivisorStateCreateInfoKHR *divs = (VkPipelineVertexInputDivisorStateCreateInfoKHR *)malloc(
        createInfoCount * sizeof(VkPipelineVertexInputDivisorStateCreateInfoKHR));
    VkVertexInputBindingDivisorDescriptionKHR **div_arrays = (VkVertexInputBindingDivisorDescriptionKHR **)calloc(
        createInfoCount, sizeof(VkVertexInputBindingDivisorDescriptionKHR *));
    if (!infos || !rasters || !vports || !vis || !divs || !div_arrays) {
        free(infos);
        free(rasters);
        free(vports);
        free(vis);
        free(divs);
        free(div_arrays);
        return de->next_CreateGraphicsPipelines(device, pipelineCache, createInfoCount,
                                                pCreateInfos, pAllocator, pPipelines);
    }

    memcpy(infos, pCreateInfos, createInfoCount * sizeof(VkGraphicsPipelineCreateInfo));
    for (uint32_t i = 0; i < createInfoCount; i++) {
        VkPipelineVertexInputDivisorStateCreateInfoKHR *zd =
            find_zero_divisor(infos[i].pVertexInputState);
        if (zd) {
            vis[i] = *infos[i].pVertexInputState;
            if ((const void *)vis[i].pNext == (const void *)zd) {
                /* Common case (vkd3d-proton): divisor struct is first in chain -> deep copy. */
                divs[i] = *zd;
                div_arrays[i] = (VkVertexInputBindingDivisorDescriptionKHR *)malloc(
                    zd->vertexBindingDivisorCount * sizeof(VkVertexInputBindingDivisorDescriptionKHR));
                if (div_arrays[i]) {
                    memcpy(div_arrays[i], zd->pVertexBindingDivisors,
                           zd->vertexBindingDivisorCount * sizeof(VkVertexInputBindingDivisorDescriptionKHR));
                    for (uint32_t d = 0; d < divs[i].vertexBindingDivisorCount; d++)
                        if (div_arrays[i][d].divisor == 0)
                            div_arrays[i][d].divisor = UINT32_MAX;
                    divs[i].pVertexBindingDivisors = div_arrays[i];
                    vis[i].pNext = &divs[i];
                    infos[i].pVertexInputState = &vis[i];
                }
            } else {
                /* Divisor struct deeper in chain: idempotent in-place rewrite. */
                VkVertexInputBindingDivisorDescriptionKHR *arr =
                    (VkVertexInputBindingDivisorDescriptionKHR *)zd->pVertexBindingDivisors;
                for (uint32_t d = 0; d < zd->vertexBindingDivisorCount; d++)
                    if (arr[d].divisor == 0)
                        arr[d].divisor = UINT32_MAX;
            }
        }
        if (infos[i].pRasterizationState &&
            infos[i].pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL) {
            rasters[i] = *infos[i].pRasterizationState;
            rasters[i].polygonMode = VK_POLYGON_MODE_FILL;
            infos[i].pRasterizationState = &rasters[i];
        }
        if (infos[i].pViewportState &&
            (infos[i].pViewportState->viewportCount > 1 ||
             infos[i].pViewportState->scissorCount > 1)) {
            vports[i] = *infos[i].pViewportState;
            if (vports[i].viewportCount > 1) vports[i].viewportCount = 1;
            if (vports[i].scissorCount > 1) vports[i].scissorCount = 1;
            infos[i].pViewportState = &vports[i];
        }
    }

    t_pipe_ci = infos; t_pipe_count = createInfoCount; t_in_pipe = 1;
    VkResult res = de->next_CreateGraphicsPipelines(device, pipelineCache, createInfoCount,
                                                    infos, pAllocator, pPipelines);
    t_in_pipe = 0;
    for (uint32_t i = 0; i < createInfoCount; i++)
        free(div_arrays[i]);
    free(div_arrays);
    free(divs);
    free(vis);
    free(vports);
    free(rasters);
    free(infos);
    return res;
}

/* ---- Persistent driver pipeline cache (MALI_COMPAT_PIPELINE_CACHE=<file>) ----
 * libmali compiles every pipeline from scratch on each launch unless the app
 * keeps a VkPipelineCache on disk (Windows drivers have their own disk cache).
 * Mali's cache works (3.4 ms -> 0.08 ms per pipeline). We load one at device
 * creation, use it for every vkCreate*Pipelines call, and save it periodically. */

static double mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void pcache_save(DeviceEntry *de, const char *why)
{
    const char *path = getenv("MALI_COMPAT_PIPELINE_CACHE");
    if (!path || !*path || !de->pcache || !de->next_GetPipelineCacheData)
        return;
    size_t sz = 0;
    if (de->next_GetPipelineCacheData(de->device, de->pcache, &sz, NULL) != VK_SUCCESS || !sz)
        return;
    void *buf = malloc(sz);
    if (!buf)
        return;
    if (de->next_GetPipelineCacheData(de->device, de->pcache, &sz, buf) == VK_SUCCESS) {
        char tmp[4096];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
        FILE *f = fopen(tmp, "wb");
        if (f) {
            size_t w = fwrite(buf, 1, sz, f);
            int ok = (w == sz) && fflush(f) == 0;
            fclose(f);
            if (ok && rename(tmp, path) == 0)
                COMPAT_LOG("pipeline cache saved (%s): %zu bytes -> %s\n", why, sz, path);
            else
                unlink(tmp);
        }
    }
    free(buf);
}

static void pcache_atexit(void)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (g_devices[i].device && g_devices[i].pcache && g_devices[i].pcache_new)
            pcache_save(&g_devices[i], "process exit");
}

static void pcache_init(DeviceEntry *de)
{
    static int atexit_done = 0;
    const char *path = getenv("MALI_COMPAT_PIPELINE_CACHE");
    pthread_mutex_init(&de->pcache_lock, NULL);
    if (path && *path && !atexit_done) {
        atexit_done = 1;
        atexit(pcache_atexit);
    }
    if (!path || !*path || !de->next_CreatePipelineCache)
        return;
    void *data = NULL;
    size_t sz = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long l = ftell(f);
        rewind(f);
        if (l > 0 && (data = malloc((size_t)l)) && fread(data, 1, (size_t)l, f) == (size_t)l)
            sz = (size_t)l;
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = sz;
    ci.pInitialData = sz ? data : NULL;
    if (de->next_CreatePipelineCache(de->device, &ci, NULL, &de->pcache) != VK_SUCCESS) {
        ci.initialDataSize = 0;       /* corrupt / incompatible: start empty */
        ci.pInitialData = NULL;
        if (de->next_CreatePipelineCache(de->device, &ci, NULL, &de->pcache) != VK_SUCCESS)
            de->pcache = VK_NULL_HANDLE;
    }
    free(data);
    de->pcache_last_save = mono_now();
    fprintf(stderr, "mali-compat: persistent pipeline cache %s (%zu bytes loaded) -> %s\n",
            de->pcache ? "ON" : "FAILED", sz, path);
}

static VkPipelineCache pcache_use(DeviceEntry *de, VkPipelineCache app_cache)
{
    return de->pcache ? de->pcache : app_cache;
}

static void pcache_after_create(DeviceEntry *de, uint32_t count)
{
    if (!de->pcache)
        return;
    double now = mono_now();
    pthread_mutex_lock(&de->pcache_lock);
    de->pcache_new += count;
    int save = de->pcache_new > 0 && (now - de->pcache_last_save) >= 20.0;
    if (save) {
        de->pcache_new = 0;
        de->pcache_last_save = now;
        pcache_save(de, "periodic");
    }
    pthread_mutex_unlock(&de->pcache_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateComputePipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkComputePipelineCreateInfo *cis, const VkAllocationCallbacks *alloc, VkPipeline *pipes)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateComputePipelines)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_CreateComputePipelines(device, pcache_use(de, cache), count, cis, alloc, pipes);
    pcache_after_create(de, count);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++)
            trace_note_pipeline(pipes[i], VK_PIPELINE_BIND_POINT_COMPUTE, 1, &cis[i].stage);
    return r;
}

/* ---- ClipDistance emulation: pipeline-level patch ---- */

typedef struct {
    VkGraphicsPipelineCreateInfo *infos;
    VkPipelineShaderStageCreateInfo *stages;
    VkShaderModule *mods;
    uint32_t nmods;
} ClipPatch;

static int clip_stage_code(const VkPipelineShaderStageCreateInfo *st, const uint32_t **code, size_t *words, int *has_clip)
{
    for (const VkBaseInStructure *n = (const VkBaseInStructure *)st->pNext; n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *mi = (const VkShaderModuleCreateInfo *)n;
            *code = mi->pCode; *words = mi->codeSize / 4;
            *has_clip = spv_words_have_clip(*code, *words);
            return 1;
        }
    pthread_mutex_lock(&g_spv_lock);
    SpvBlob *b = (SpvBlob *)u64map_get(&g_spv, HKEY(st->module));
    if (b) { *code = b->code; *words = b->size / 4; *has_clip = b->has_clip; }
    pthread_mutex_unlock(&g_spv_lock);
    return b != NULL;
}

#include "trace.inc.c"

static VkShaderModule clip_make_module(DeviceEntry *de, const uint32_t *w, size_t n)
{
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = n * 4;
    ci.pCode = w;
    VkShaderModule m = VK_NULL_HANDLE;
    if (de->next_CreateShaderModule(de->device, &ci, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

/* Returns patched create infos (or the input if nothing to do). */
static const VkGraphicsPipelineCreateInfo *clip_patch_pipelines(
    DeviceEntry *de, uint32_t count, const VkGraphicsPipelineCreateInfo *cis, ClipPatch *cp)
{
    memset(cp, 0, sizeof(*cp));
    if (!emu_clip_enabled() || !de->next_CreateShaderModule)
        return cis;
    uint32_t total_stages = 0;
    int any = 0;
    for (uint32_t i = 0; i < count; i++) {
        total_stages += cis[i].stageCount + 1;
        for (uint32_t s = 0; s < cis[i].stageCount && !any; s++) {
            const uint32_t *c; size_t n; int hc = 0;
            if (clip_stage_code(&cis[i].pStages[s], &c, &n, &hc) && hc)
                any = 1;
        }
    }
    if (!any)
        return cis;
    cp->infos = (VkGraphicsPipelineCreateInfo *)malloc(count * sizeof(*cp->infos));
    cp->stages = (VkPipelineShaderStageCreateInfo *)malloc(total_stages * sizeof(*cp->stages));
    cp->mods = (VkShaderModule *)calloc(total_stages, sizeof(VkShaderModule));
    if (!cp->infos || !cp->stages || !cp->mods) {
        free(cp->infos); free(cp->stages); free(cp->mods);
        memset(cp, 0, sizeof(*cp));
        return cis;
    }
    memcpy(cp->infos, cis, count * sizeof(*cp->infos));
    VkPipelineShaderStageCreateInfo *st_out = cp->stages;

    for (uint32_t i = 0; i < count; i++) {
        const VkGraphicsPipelineCreateInfo *ci = &cis[i];
        uint32_t ns = ci->stageCount;
        SpvInfo info[8];
        int parsed[8] = {0}, has_clip_any = 0, missing = 0, fs_idx = -1;
        if (ns > 7) continue;
        for (uint32_t s = 0; s < ns; s++) {
            const uint32_t *c; size_t n; int hc = 0;
            if (!clip_stage_code(&ci->pStages[s], &c, &n, &hc)) { missing = 1; continue; }
            if (hc) has_clip_any = 1;
            parsed[s] = spv_parse(&info[s], c, n);
            if (ci->pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs_idx = (int)s;
        }
        if (!has_clip_any)
            goto next;
        if (missing) {
            BC_LOG_ONCE(l_cmiss, "clip emu: shader code unavailable for a clip pipeline (left as-is)\n");
            goto next;
        }
        uint32_t nclip = 0, ncull = 0, maxe = 0, member = 0;
        for (uint32_t s = 0; s < ns; s++) {
            if (!parsed[s]) continue;
            member |= info[s].member_builtin;
            if (info[s].max_loc_end > maxe) maxe = info[s].max_loc_end;
            if ((int)s != fs_idx) {
                if (info[s].clip_len > nclip) nclip = info[s].clip_len;
                if (info[s].cull_len > ncull) ncull = info[s].cull_len;
            }
        }
        if (member) {
            BC_LOG_ONCE(l_cmem, "clip emu: ClipDistance inside a block is not supported\n");
            goto next;
        }
        uint32_t base = (maxe <= 24 && 24 + nclip + ncull <= 32) ? 24 : maxe;
        if (base + nclip + ncull > 32) {
            BC_LOG_ONCE(l_cfull, "clip emu: no free varying Location for clip distances\n");
            goto next;
        }
        memcpy(st_out, ci->pStages, ns * sizeof(*st_out));
        int ok = 1;
        for (uint32_t s = 0; s < ns && ok; s++) {
            int is_fs = ((int)s == fs_idx);
            if (!is_fs && !info[s].clip_var && !info[s].cull_var)
                continue;
            size_t on = 0;
            uint32_t *nw = spv_clip_rewrite(&info[s], base, nclip, ncull, is_fs, &on);
            VkShaderModule m = nw ? clip_make_module(de, nw, on) : VK_NULL_HANDLE;
            free(nw);
            if (!m) { ok = 0; break; }
            cp->mods[cp->nmods++] = m;
            st_out[s].module = m;
            st_out[s].pNext = NULL;
        }
        uint32_t new_ns = ns;
        if (ok && fs_idx < 0 && nclip > 0) {
            if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) {
                BC_LOG_ONCE(l_clib, "clip emu: pre-raster library without fragment stage: clipping lost\n");
            } else {
                SpvInfo mf;
                spv_parse(&mf, g_min_fs, sizeof(g_min_fs) / 4);
                size_t on = 0;
                uint32_t *nw = spv_clip_rewrite(&mf, base, nclip, ncull, 1, &on);
                spv_info_free(&mf);
                VkShaderModule m = nw ? clip_make_module(de, nw, on) : VK_NULL_HANDLE;
                free(nw);
                if (m) {
                    cp->mods[cp->nmods++] = m;
                    VkPipelineShaderStageCreateInfo fs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    fs.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                    fs.module = m;
                    fs.pName = "main";
                    st_out[new_ns++] = fs;
                } else {
                    ok = 0;
                }
            }
        }
        if (ok) {
            cp->infos[i].pStages = st_out;
            cp->infos[i].stageCount = new_ns;
            st_out += new_ns;
            COMPAT_LOG("clip emu: pipeline patched (clip=%u cull=%u base=%u fs=%s)\n", nclip, ncull, base,
                       fs_idx >= 0 ? "patched" : "added");
        } else {
            BC_LOG_ONCE(l_cfail, "clip emu: SPIR-V rewrite failed for a pipeline (left as-is)\n");
        }
    next:
        for (uint32_t s = 0; s < ns; s++)
            if (parsed[s]) spv_info_free(&info[s]);
    }
    return cp->infos;
}

static void clip_patch_free(DeviceEntry *de, ClipPatch *cp)
{
    for (uint32_t i = 0; i < cp->nmods; i++)
        if (cp->mods[i] && de->next_DestroyShaderModule)
            de->next_DestroyShaderModule(de->device, cp->mods[i], NULL);
    free(cp->infos); free(cp->stages); free(cp->mods);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkGraphicsPipelineCreateInfo *cis, const VkAllocationCallbacks *alloc, VkPipeline *pipes)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateGraphicsPipelines)
        return VK_ERROR_INITIALIZATION_FAILED;
    ClipPatch cp;
    const VkGraphicsPipelineCreateInfo *use = clip_patch_pipelines(de, count, cis, &cp);
    VkResult r = compat_CreateGraphicsPipelines_inner(device, pcache_use(de, cache), count, use, alloc, pipes);
    clip_patch_free(de, &cp);
    pcache_after_create(de, count);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++)
            trace_note_pipeline(pipes[i], VK_PIPELINE_BIND_POINT_GRAPHICS, cis[i].stageCount, cis[i].pStages);
    return r;
}

/* ---- Swapchain creation intercept ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateSwapchainKHR)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkSwapchainCreateInfoKHR patched = *pCreateInfo;
    int modified = 0;

    if (getenv("MALI_FORCE_PREMULT") &&
        patched.compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        patched.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        modified = 1;
    }

    if (getenv("MALI_FORCE_FIFO") && patched.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
        patched.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        modified = 1;
    }

    t_pipe_ci = NULL; t_pipe_count = 0; t_in_pipe = 3;
    VkResult res = de->next_CreateSwapchainKHR(device, modified ? &patched : pCreateInfo,
                                               pAllocator, pSwapchain);
    t_in_pipe = 0;
    COMPAT_LOG("vkCreateSwapchainKHR(%ux%u fmt=%d minImg=%u usage=0x%x flags=0x%x pmode=%d alpha=0x%x) -> %d\n",
               pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
               (int)pCreateInfo->imageFormat, pCreateInfo->minImageCount,
               (unsigned)pCreateInfo->imageUsage, (unsigned)pCreateInfo->flags,
               (int)pCreateInfo->presentMode, (unsigned)pCreateInfo->compositeAlpha,
               (int)res);
    return res;
}

static int find_or_init_qthrottle(DeviceEntry *de, VkQueue queue, int limit)
{
    if (!de->throttle_lock_init || !de->next_CreateFence ||
        !de->next_WaitForFences || !de->next_ResetFences || !de->next_QueueSubmit)
        return -1;

    pthread_mutex_lock(&de->throttle_lock);
    int idx = -1;
    for (int i = 0; i < MAX_INFLIGHT_QUEUES; i++) {
        if (de->qthrottle[i].queue == queue) {
            idx = i;
            break;
        }
        if (idx < 0 && de->qthrottle[i].queue == VK_NULL_HANDLE)
            idx = i;
    }
    if (idx >= 0 && de->qthrottle[idx].queue == VK_NULL_HANDLE) {
        de->qthrottle[idx].queue = queue;
        de->qthrottle[idx].next_slot = 0;
        de->qthrottle[idx].ring_size = 0;
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        for (int f = 0; f < limit; f++) {
            if (de->next_CreateFence(de->device, &fci, NULL, &de->qthrottle[idx].fences[f]) == VK_SUCCESS) {
                de->qthrottle[idx].pending[f] = 0;
                de->qthrottle[idx].ring_size = f + 1;
            } else {
                break;
            }
        }
        COMPAT_LOG("queue throttle initialized: queue=%p max_inflight=%d\n",
                   (void *)queue, de->qthrottle[idx].ring_size);
    }
    pthread_mutex_unlock(&de->throttle_lock);
    return (idx >= 0 && de->qthrottle[idx].ring_size > 0) ? idx : -1;
}

static VkResult throttle_queue_before_submit(DeviceEntry *de, VkQueue queue, int *out_qidx, uint32_t *out_slot)
{
    *out_qidx = -1;
    int limit = max_inflight_limit();
    if (limit <= 0)
        return VK_SUCCESS;
    int qidx = find_or_init_qthrottle(de, queue, limit);
    if (qidx < 0)
        return VK_SUCCESS;
    uint32_t slot = de->qthrottle[qidx].next_slot;
    if (de->qthrottle[qidx].pending[slot]) {
        VkFence f = de->qthrottle[qidx].fences[slot];
        VkResult wr = de->next_WaitForFences(de->device, 1, &f, VK_TRUE, 5000000000ULL);
        if (wr == VK_SUCCESS) {
            if (de->qthrottle[qidx].dbg[slot]) {
                draws_check_snapshot(de, de->qthrottle[qidx].dbg[slot]);
                de->qthrottle[qidx].dbg[slot] = NULL;
            }
            de->next_ResetFences(de->device, 1, &f);
            de->qthrottle[qidx].pending[slot] = 0;
        } else if (wr == VK_ERROR_DEVICE_LOST) {
            device_lost_hit(de, "queue throttle wait");
            return VK_ERROR_DEVICE_LOST;
        } else {
            fprintf(stderr, "mali-compat: queue throttle wait returned %d (timeout/busy), skipping fence reuse\n",
                    (int)wr);
            return VK_SUCCESS;
        }
    }
    *out_qidx = qidx;
    *out_slot = slot;
    return VK_SUCCESS;
}

static void throttle_queue_after_submit(DeviceEntry *de, VkQueue queue, int qidx, uint32_t slot, void *snap)
{
    if (qidx < 0) {
        free(snap);
        return;
    }
    VkFence f = de->qthrottle[qidx].fences[slot];
    if (de->next_QueueSubmit(queue, 0, NULL, f) == VK_SUCCESS) {
        de->qthrottle[qidx].pending[slot] = 1;
        free(de->qthrottle[qidx].dbg[slot]);
        de->qthrottle[qidx].dbg[slot] = snap;
        snap = NULL;
        de->qthrottle[qidx].next_slot = (slot + 1) % (uint32_t)de->qthrottle[qidx].ring_size;
    }
    free(snap);
}

/* ---- DEVICE_LOST handling ----
 * After a GPU fault the game usually keeps running on a dead device: allocations
 * pile up, nothing completes, RAM fills up (2026-11-25: whole Chromebook went down).
 * device_lost_hit() runs once per device: libmali fault report (fsync'ed), log, and
 * with MALI_COMPAT_EXIT_ON_DEVICE_LOST=1 the process is killed after
 * MALI_COMPAT_EXIT_DELAY_MS (default 3000) so logs can be flushed. */
static void *device_lost_killer(void *arg)
{
    long ms = (long)(intptr_t)arg;
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    fprintf(stderr, "mali-compat: EXIT_ON_DEVICE_LOST -> killing process %d\n", (int)getpid());
    fflush(stderr);
    fsync(2);
    kill(getpid(), SIGKILL);
    return NULL;
}

static void device_lost_hit(DeviceEntry *de, const char *where)
{
    if (!de || __atomic_exchange_n(&de->device_lost_logged, 1, __ATOMIC_ACQ_REL))
        return;
    fault_report(de);
    trace_dump();
    defer_on_device_lost(de);
    fprintf(stderr, "mali-compat: VK_ERROR_DEVICE_LOST in %s\n", where);
    fflush(stderr);
    fsync(2);
    const char *e = getenv("MALI_COMPAT_EXIT_ON_DEVICE_LOST");
    if (e && e[0] == '1') {
        const char *d = getenv("MALI_COMPAT_EXIT_DELAY_MS");
        long ms = d ? atol(d) : 3000;
        if (ms < 0) ms = 0;
        fprintf(stderr, "mali-compat: process will be killed in %ld ms (MALI_COMPAT_EXIT_ON_DEVICE_LOST=1)\n", ms);
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, device_lost_killer, (void *)(intptr_t)ms) != 0)
            kill(getpid(), SIGKILL);
        pthread_attr_destroy(&at);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkWaitForFences(VkDevice device, uint32_t n, const VkFence *f,
                                                             VkBool32 all, uint64_t timeout)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_WaitForFences)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    VkResult r = de->next_WaitForFences(device, n, f, all, timeout);
    if (st0) st_wait_done("fences", st0);
    if (r == VK_ERROR_DEVICE_LOST)
        device_lost_hit(de, "vkWaitForFences");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *wi,
                                                              uint64_t timeout)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_WaitSemaphores)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    VkResult r = defer_wait_semaphores(de, device, wi, timeout, de->next_WaitSemaphores);
    if (st0) st_wait_done("semaphores", st0);
    if (r == VK_ERROR_DEVICE_LOST)
        device_lost_hit(de, "vkWaitSemaphores");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkGetFenceStatus(VkDevice device, VkFence f)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_GetFenceStatus)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_GetFenceStatus(device, f);
    if (r == VK_ERROR_DEVICE_LOST)
        device_lost_hit(de, "vkGetFenceStatus");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkQueueWaitIdle(VkQueue q)
{
    DeviceEntry *de = get_device_entry(q);
    if (!de || !de->next_QueueWaitIdle)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    VkResult r = de->next_QueueWaitIdle(q);
    if (st0) st_wait_done("queue-idle", st0);
    if (r == VK_ERROR_DEVICE_LOST)
        device_lost_hit(de, "vkQueueWaitIdle");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkDeviceWaitIdle(VkDevice device)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_DeviceWaitIdle)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    VkResult r = de->next_DeviceWaitIdle(device);
    if (st0) st_wait_done("device-idle", st0);
    if (r == VK_ERROR_DEVICE_LOST)
        device_lost_hit(de, "vkDeviceWaitIdle");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence)
{
    DeviceEntry *de = get_device_entry(queue);
    if (!de || !de->next_QueueSubmit)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    bc_process_submit(de, submitCount, pSubmits);
    double st_bc = st0 ? st_now_ms() : 0;
    trace_submit1(queue, submitCount, pSubmits);

    int has_cbs = 0;
    if (pSubmits) {
        for (uint32_t i = 0; i < submitCount; i++) {
            if (pSubmits[i].commandBufferCount > 0) { has_cbs = 1; break; }
        }
    }

    int qidx = -1;
    uint32_t slot = 0;
    if (has_cbs) {
        VkResult tr = throttle_queue_before_submit(de, queue, &qidx, &slot);
        if (tr == VK_ERROR_DEVICE_LOST)
            return VK_ERROR_DEVICE_LOST;
    }
    double st_thr = st0 ? st_now_ms() : 0;

    void *snap = has_cbs ? draws_snapshot1(submitCount, pSubmits) : NULL;
    VkResult res = defer_submit1(de, queue, submitCount, pSubmits, fence, de->next_QueueSubmit);
    if (st0) st_submit_done(has_cbs, st0, st_bc, st_thr);

    if (res == VK_SUCCESS && has_cbs) {
        throttle_queue_after_submit(de, queue, qidx, slot, snap);
        snap = NULL;
    } else if (res == VK_ERROR_DEVICE_LOST) {
        device_lost_hit(de, "vkQueueSubmit");
    }
    free(snap);
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkQueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence)
{
    DeviceEntry *de = get_device_entry(queue);
    if (!de || !de->next_QueueSubmit2)
        return VK_ERROR_INITIALIZATION_FAILED;
    double st0 = stall_threshold() > 0 ? st_now_ms() : 0;
    bc_process_submit2(de, submitCount, pSubmits);
    double st_bc = st0 ? st_now_ms() : 0;
    trace_submit2(queue, submitCount, pSubmits);

    int has_cbs = 0;
    if (pSubmits) {
        for (uint32_t i = 0; i < submitCount; i++) {
            if (pSubmits[i].commandBufferInfoCount > 0) { has_cbs = 1; break; }
        }
    }

    int qidx = -1;
    uint32_t slot = 0;
    if (has_cbs) {
        VkResult tr = throttle_queue_before_submit(de, queue, &qidx, &slot);
        if (tr == VK_ERROR_DEVICE_LOST)
            return VK_ERROR_DEVICE_LOST;
    }
    double st_thr = st0 ? st_now_ms() : 0;

    void *snap = has_cbs ? draws_snapshot2(submitCount, pSubmits) : NULL;
    VkResult res = defer_submit2(de, queue, submitCount, pSubmits, fence, de->next_QueueSubmit2);
    if (st0) st_submit_done(has_cbs, st0, st_bc, st_thr);

    if (res == VK_SUCCESS && has_cbs) {
        throttle_queue_after_submit(de, queue, qidx, slot, snap);
        snap = NULL;
    } else if (res == VK_ERROR_DEVICE_LOST) {
        device_lost_hit(de, "vkQueueSubmit2");
    }
    free(snap);
    return res;
}

/* ---- MALI_COMPAT_KEEP_BUFFER_VIEWS=1: never destroy VkBufferViews ----
 * On Mali (Valhall) a texel-buffer descriptor in a descriptor set refers to memory owned
 * by the VkBufferView. D3D12 descriptors are plain copies: vkd3d-proton may destroy a view
 * while some descriptor heap slot still names it, and a shader reading that slot (even
 * out of bounds, relying on robustness) makes the Attribute Descriptor Cache fetch freed
 * memory (MH Rise: compute 99f068acdb903b6e, ADC TRANSLATION_FAULT at a low VA).
 * Diagnostic / workaround: leak the views (counted in the log). */
static int keep_bviews_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_KEEP_BUFFER_VIEWS");
        v = e && e[0] == '1';
        if (v) fprintf(stderr, "mali-compat: VkBufferViews are never destroyed (MALI_COMPAT_KEEP_BUFFER_VIEWS=1)\n");
    }
    return v;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyBufferView_keep(VkDevice device, VkBufferView view,
                                                                  const VkAllocationCallbacks *alloc)
{
    (void)device; (void)alloc;
    static uint64_t kept;
    if (!view) return;
    uint64_t n = __atomic_add_fetch(&kept, 1, __ATOMIC_RELAXED);
    if ((n & (n - 1)) == 0)       /* log at 1, 2, 4, 8, ... */
        fprintf(stderr, "mali-compat: KEEP_BUFFER_VIEWS: %llu vkDestroyBufferView calls skipped\n",
                (unsigned long long)n);
}

/* ---- GetProcAddr intercepts ---- */

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL compat_GetDeviceProcAddr(
    VkDevice device, const char *pName);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL compat_GetInstanceProcAddr(
    VkInstance instance, const char *pName);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL compat_GetDeviceProcAddr(
    VkDevice device, const char *pName)
{
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)compat_GetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return (PFN_vkVoidFunction)compat_vkDestroyDevice;
    if (strcmp(pName, "vkCmdSetPolygonModeEXT") == 0)
        return (PFN_vkVoidFunction)stub_vkCmdSetPolygonModeEXT;
    if (strcmp(pName, "vkUpdateDescriptorSets") == 0)
        return (PFN_vkVoidFunction)compat_vkUpdateDescriptorSets;
    if (strcmp(pName, "vkCmdBindVertexBuffers") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdBindVertexBuffers;

    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_gdpa)
        return NULL;

    if (strcmp(pName, "vkCmdSetViewport") == 0)
        return de->next_CmdSetViewport ? (PFN_vkVoidFunction)compat_vkCmdSetViewport : NULL;
    if (strcmp(pName, "vkCmdSetScissor") == 0)
        return de->next_CmdSetScissor ? (PFN_vkVoidFunction)compat_vkCmdSetScissor : NULL;
    if (strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0)
        return de->next_CmdSetViewportWithCount ? (PFN_vkVoidFunction)compat_vkCmdSetViewportWithCount : NULL;
    if (strcmp(pName, "vkCmdSetScissorWithCount") == 0 ||
        strcmp(pName, "vkCmdSetScissorWithCountEXT") == 0)
        return de->next_CmdSetScissorWithCount ? (PFN_vkVoidFunction)compat_vkCmdSetScissorWithCount : NULL;
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0)
        return de->next_CreateGraphicsPipelines ? (PFN_vkVoidFunction)compat_vkCreateGraphicsPipelines : NULL;
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return de->next_CreateSwapchainKHR ? (PFN_vkVoidFunction)compat_vkCreateSwapchainKHR : NULL;
    if (strcmp(pName, "vkCreateComputePipelines") == 0 && (getenv("MALI_COMPAT_PIPELINE_CACHE") || trace_enabled()))
        return de->next_CreateComputePipelines ? (PFN_vkVoidFunction)compat_vkCreateComputePipelines : NULL;
    if (strcmp(pName, "vkCreateBufferView") == 0)
        return de->next_CreateBufferView ? (PFN_vkVoidFunction)compat_vkCreateBufferView : NULL;
    if (strcmp(pName, "vkCmdSetVertexInputEXT") == 0)
        return de->next_CmdSetVertexInputEXT ? (PFN_vkVoidFunction)compat_vkCmdSetVertexInputEXT : NULL;
    if (strcmp(pName, "vkWaitForFences") == 0)
        return de->next_WaitForFences ? (PFN_vkVoidFunction)compat_vkWaitForFences : NULL;
    if (strcmp(pName, "vkWaitSemaphores") == 0 || strcmp(pName, "vkWaitSemaphoresKHR") == 0)
        return de->next_WaitSemaphores ? (PFN_vkVoidFunction)compat_vkWaitSemaphores : NULL;
    if (strcmp(pName, "vkGetFenceStatus") == 0)
        return de->next_GetFenceStatus ? (PFN_vkVoidFunction)compat_vkGetFenceStatus : NULL;
    if (strcmp(pName, "vkQueueWaitIdle") == 0)
        return de->next_QueueWaitIdle ? (PFN_vkVoidFunction)compat_vkQueueWaitIdle : NULL;
    if (strcmp(pName, "vkDeviceWaitIdle") == 0)
        return de->next_DeviceWaitIdle ? (PFN_vkVoidFunction)compat_vkDeviceWaitIdle : NULL;
    if (strcmp(pName, "vkQueueSubmit") == 0)
        return de->next_QueueSubmit ? (PFN_vkVoidFunction)compat_vkQueueSubmit : NULL;
    if (strcmp(pName, "vkQueueSubmit2") == 0 ||
        strcmp(pName, "vkQueueSubmit2KHR") == 0)
        return de->next_QueueSubmit2 ? (PFN_vkVoidFunction)compat_vkQueueSubmit2 : NULL;
    if (strcmp(pName, "vkCmdPushDescriptorSetKHR") == 0)
        return de->next_CmdPushDescriptorSetKHR ? (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetKHR : NULL;
    if (strcmp(pName, "vkCmdPushDescriptorSet2") == 0 ||
        strcmp(pName, "vkCmdPushDescriptorSet2KHR") == 0)
        return de->next_CmdPushDescriptorSet2 ? (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSet2 : NULL;
    if (strcmp(pName, "vkCreateDescriptorUpdateTemplate") == 0 ||
        strcmp(pName, "vkCreateDescriptorUpdateTemplateKHR") == 0)
        return de->next_CreateDescriptorUpdateTemplate ? (PFN_vkVoidFunction)compat_vkCreateDescriptorUpdateTemplate : NULL;
    if (strcmp(pName, "vkDestroyDescriptorUpdateTemplate") == 0 ||
        strcmp(pName, "vkDestroyDescriptorUpdateTemplateKHR") == 0)
        return de->next_DestroyDescriptorUpdateTemplate ? (PFN_vkVoidFunction)compat_vkDestroyDescriptorUpdateTemplate : NULL;
    if (strcmp(pName, "vkUpdateDescriptorSetWithTemplate") == 0 ||
        strcmp(pName, "vkUpdateDescriptorSetWithTemplateKHR") == 0)
        return de->next_UpdateDescriptorSetWithTemplate ? (PFN_vkVoidFunction)compat_vkUpdateDescriptorSetWithTemplate : NULL;
    if (strcmp(pName, "vkCmdPushDescriptorSetWithTemplateKHR") == 0)
        return de->next_CmdPushDescriptorSetWithTemplateKHR ? (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetWithTemplateKHR : NULL;
    if (strcmp(pName, "vkCmdPushDescriptorSetWithTemplate2") == 0 ||
        strcmp(pName, "vkCmdPushDescriptorSetWithTemplate2KHR") == 0)
        return de->next_CmdPushDescriptorSetWithTemplate2 ? (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetWithTemplate2 : NULL;
    if (strcmp(pName, "vkCmdBindVertexBuffers2") == 0 ||
        strcmp(pName, "vkCmdBindVertexBuffers2EXT") == 0)
        return de->next_CmdBindVertexBuffers2 ? (PFN_vkVoidFunction)compat_vkCmdBindVertexBuffers2 : NULL;
    if (strcmp(pName, "vkCmdBindIndexBuffer") == 0)
        return de->next_CmdBindIndexBuffer ? (PFN_vkVoidFunction)compat_vkCmdBindIndexBuffer : NULL;
    if (strcmp(pName, "vkCmdBindIndexBuffer2") == 0 ||
        strcmp(pName, "vkCmdBindIndexBuffer2KHR") == 0)
        return de->next_CmdBindIndexBuffer2 ? (PFN_vkVoidFunction)compat_vkCmdBindIndexBuffer2 : NULL;

    if (init_desc_enabled()) {
        if (strcmp(pName, "vkCreateDescriptorSetLayout") == 0)
            return de->next_CreateDescriptorSetLayout ? (PFN_vkVoidFunction)compat_vkCreateDescriptorSetLayout : NULL;
        if (strcmp(pName, "vkDestroyDescriptorSetLayout") == 0)
            return de->next_DestroyDescriptorSetLayout ? (PFN_vkVoidFunction)compat_vkDestroyDescriptorSetLayout : NULL;
        if (strcmp(pName, "vkAllocateDescriptorSets") == 0)
            return de->next_AllocateDescriptorSets ? (PFN_vkVoidFunction)compat_vkAllocateDescriptorSets : NULL;
    }
    if (crashlog_enabled() || emu_clip_enabled() || trace_enabled()) {
        if (strcmp(pName, "vkCreateShaderModule") == 0)
            return de->next_CreateShaderModule ? (PFN_vkVoidFunction)compat_vkCreateShaderModule : NULL;
        if (strcmp(pName, "vkDestroyShaderModule") == 0)
            return de->next_DestroyShaderModule ? (PFN_vkVoidFunction)compat_vkDestroyShaderModule : NULL;
    }
    {
        PFN_vkVoidFunction rb = rebind_device_proc(de, pName);
        if (rb)
            return rb;
    }
    {
        PFN_vkVoidFunction m6 = m6_device_proc(de, pName);
        if (m6)
            return m6;
    }
    if (keep_bviews_enabled() && strcmp(pName, "vkDestroyBufferView") == 0)
        return (PFN_vkVoidFunction)compat_vkDestroyBufferView_keep;
    {
        PFN_vkVoidFunction trf = trace_device_proc(de, pName);
        if (trf)
            return trf;
    }
    {
        PFN_vkVoidFunction dff = defer_device_proc(de, pName);
        if (dff)
            return dff;
    }
    {
        PFN_vkVoidFunction bcf = bc_emu_device_proc(de, pName);
        if (bcf)
            return bcf;
    }

    return de->next_gdpa(device, pName);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL compat_GetPhysicalDeviceProcAddr(
    VkInstance instance, const char *pName)
{
    (void)instance;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkEnumerateDeviceExtensionProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFeatures;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFeatures2;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceProperties2;
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilities2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceSurfaceCapabilities2KHR;
    return bc_emu_physdev_proc(pName);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL compat_GetInstanceProcAddr(
    VkInstance instance, const char *pName)
{
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return (PFN_vkVoidFunction)compat_GetInstanceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0)
        return (PFN_vkVoidFunction)compat_vkCreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0)
        return (PFN_vkVoidFunction)compat_vkDestroyInstance;
    if (strcmp(pName, "vkCreateDevice") == 0)
        return (PFN_vkVoidFunction)compat_vkCreateDevice;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)compat_GetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return (PFN_vkVoidFunction)compat_vkDestroyDevice;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkEnumerateDeviceExtensionProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFeatures;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFeatures2;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceProperties2;
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilities2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceSurfaceCapabilities2KHR;
    {
        PFN_vkVoidFunction bcf = bc_emu_physdev_proc(pName);
        if (bcf)
            return bcf;
    }
    if (strcmp(pName, "vkCmdSetPolygonModeEXT") == 0)
        return (PFN_vkVoidFunction)stub_vkCmdSetPolygonModeEXT;
    if (strcmp(pName, "vkCmdSetViewport") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdSetViewport;
    if (strcmp(pName, "vkCmdSetScissor") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdSetScissor;
    if (strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdSetViewportWithCount;
    if (strcmp(pName, "vkCmdSetScissorWithCount") == 0 ||
        strcmp(pName, "vkCmdSetScissorWithCountEXT") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdSetScissorWithCount;
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0)
        return (PFN_vkVoidFunction)compat_vkCreateGraphicsPipelines;
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCreateSwapchainKHR;
    if (strcmp(pName, "vkWaitForFences") == 0)
        return (PFN_vkVoidFunction)compat_vkWaitForFences;
    if (strcmp(pName, "vkWaitSemaphores") == 0 || strcmp(pName, "vkWaitSemaphoresKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkWaitSemaphores;
    if (strcmp(pName, "vkGetFenceStatus") == 0)
        return (PFN_vkVoidFunction)compat_vkGetFenceStatus;
    if (strcmp(pName, "vkQueueWaitIdle") == 0)
        return (PFN_vkVoidFunction)compat_vkQueueWaitIdle;
    if (strcmp(pName, "vkDeviceWaitIdle") == 0)
        return (PFN_vkVoidFunction)compat_vkDeviceWaitIdle;
    if (strcmp(pName, "vkQueueSubmit") == 0)
        return (PFN_vkVoidFunction)compat_vkQueueSubmit;
    if (strcmp(pName, "vkQueueSubmit2") == 0 ||
        strcmp(pName, "vkQueueSubmit2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkQueueSubmit2;
    if (strcmp(pName, "vkUpdateDescriptorSets") == 0)
        return (PFN_vkVoidFunction)compat_vkUpdateDescriptorSets;
    if (strcmp(pName, "vkCmdPushDescriptorSetKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetKHR;
    if (strcmp(pName, "vkCmdPushDescriptorSet2") == 0 ||
        strcmp(pName, "vkCmdPushDescriptorSet2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSet2;
    if (strcmp(pName, "vkCreateDescriptorUpdateTemplate") == 0 ||
        strcmp(pName, "vkCreateDescriptorUpdateTemplateKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCreateDescriptorUpdateTemplate;
    if (strcmp(pName, "vkDestroyDescriptorUpdateTemplate") == 0 ||
        strcmp(pName, "vkDestroyDescriptorUpdateTemplateKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkDestroyDescriptorUpdateTemplate;
    if (strcmp(pName, "vkUpdateDescriptorSetWithTemplate") == 0 ||
        strcmp(pName, "vkUpdateDescriptorSetWithTemplateKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkUpdateDescriptorSetWithTemplate;
    if (strcmp(pName, "vkCmdPushDescriptorSetWithTemplateKHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetWithTemplateKHR;
    if (strcmp(pName, "vkCmdPushDescriptorSetWithTemplate2") == 0 ||
        strcmp(pName, "vkCmdPushDescriptorSetWithTemplate2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdPushDescriptorSetWithTemplate2;
    if (strcmp(pName, "vkCmdBindVertexBuffers") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdBindVertexBuffers;
    if (strcmp(pName, "vkCmdBindVertexBuffers2") == 0 ||
        strcmp(pName, "vkCmdBindVertexBuffers2EXT") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdBindVertexBuffers2;
    if (strcmp(pName, "vkCmdBindIndexBuffer") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdBindIndexBuffer;
    if (strcmp(pName, "vkCmdBindIndexBuffer2") == 0 ||
        strcmp(pName, "vkCmdBindIndexBuffer2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkCmdBindIndexBuffer2;

    InstanceEntry *ie = get_instance_entry(instance);
    if (ie && ie->next_gipa)
        return ie->next_gipa(instance, pName);
    return NULL;
}

/* ---- Layer negotiation ---- */

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(
    VkNegotiateLayerInterface *pVersionStruct)
{
    if (pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT ||
        pVersionStruct->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;

    pVersionStruct->pfnGetInstanceProcAddr = compat_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = compat_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = compat_GetPhysicalDeviceProcAddr;
    pVersionStruct->loaderLayerInterfaceVersion = 2;
    return VK_SUCCESS;
}
