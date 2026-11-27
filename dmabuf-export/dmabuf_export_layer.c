// VK_LAYER_MALI_dmabuf_export -- emulate DMA-BUF *export* on top of libmali (ChromeOS r51p0).
//
// libmali can import a dma-buf into a VkDeviceMemory but never exports one
// (externalMemoryFeatures = IMPORTABLE only). Mesa's GBM on Zink (gbm_bo_create, needed by
// Xwayland glamor -> DRI3) requires exportable images. This layer:
//   * reports DMA_BUF as EXPORTABLE wherever libmali reports it IMPORTABLE (images + buffers);
//   * vkAllocateMemory with VkExportMemoryAllocateInfo(DMA_BUF): allocates the dma-buf itself
//     from /dev/dma_heap/system and imports it (VkImportMemoryFdInfoKHR) instead;
//   * vkGetMemoryFdKHR(DMA_BUF) on such memory returns a dup of that dma-buf.
// Opt-in implicit layer: enabled only when MALI_DMABUF_EXPORT=1 (see the JSON manifest).
// Debug: MALI_DMABUF_EXPORT_DEBUG=1.
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define MAXE 16

static int dbg(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_DMABUF_EXPORT_DEBUG"); v = e && e[0] == '1'; }
    return v;
}
#define LOG(...) do { if (dbg()) fprintf(stderr, "mali-dmabuf-export: " __VA_ARGS__); } while (0)

static void *key(const void *h) { return *(void **)h; }   /* loader dispatch key */

typedef struct {
    void *k;
    VkInstance inst;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 img2;
    PFN_vkGetPhysicalDeviceExternalBufferProperties extbuf;
    PFN_vkGetPhysicalDeviceFormatProperties2 fmt2;
} Inst;

typedef struct {
    void *k;
    VkDevice dev;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkAllocateMemory alloc;
    PFN_vkFreeMemory free_;
    PFN_vkGetMemoryFdKHR getfd;
    PFN_vkGetMemoryFdPropertiesKHR fdprops;
    PFN_vkCreateImage create_image;
} Dev;

typedef struct { VkDeviceMemory mem; int fd; } MemFd;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Inst g_inst[MAXE];
static Dev g_dev[MAXE];
static MemFd *g_mem;
static size_t g_nmem, g_capmem;

static Inst *inst_of(const void *h)
{
    void *k = key(h);
    for (int i = 0; i < MAXE; i++) if (g_inst[i].k == k) return &g_inst[i];
    return NULL;
}
static Dev *dev_of(const void *h)
{
    void *k = key(h);
    for (int i = 0; i < MAXE; i++) if (g_dev[i].k == k) return &g_dev[i];
    return NULL;
}

static int heap_alloc(VkDeviceSize size)
{
    static int heap = -2;
    if (heap == -2) {
        heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
        if (heap < 0) fprintf(stderr, "mali-dmabuf-export: cannot open /dev/dma_heap/system\n");
    }
    if (heap < 0) return -1;
    struct dma_heap_allocation_data a = { .len = (size + 4095) & ~(VkDeviceSize)4095,
                                          .fd_flags = O_RDWR | O_CLOEXEC };
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) < 0) return -1;
    return (int)a.fd;
}

/* ---------------- physical device queries ---------------- */

static VKAPI_ATTR VkResult VKAPI_CALL de_GetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props)
{
    Inst *ie = inst_of(pd);
    VkResult r = ie->img2(pd, info, props);
    if (r != VK_SUCCESS) return r;
    const VkPhysicalDeviceExternalImageFormatInfo *ei = NULL;
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO)
            ei = (const VkPhysicalDeviceExternalImageFormatInfo *)s;
    if (!ei || ei->handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) return r;
    for (VkBaseOutStructure *s = props->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES) {
            VkExternalMemoryProperties *m = &((VkExternalImageFormatProperties *)s)->externalMemoryProperties;
            if (m->externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) {
                m->externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
                m->exportFromImportedHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                m->compatibleHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            }
        }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL de_GetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice pd, const VkPhysicalDeviceExternalBufferInfo *info, VkExternalBufferProperties *props)
{
    Inst *ie = inst_of(pd);
    ie->extbuf(pd, info, props);
    VkExternalMemoryProperties *m = &props->externalMemoryProperties;
    if (info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
        (m->externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        m->externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
        m->exportFromImportedHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        m->compatibleHandleTypes |= VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    }
}

/* Only DRM_FORMAT_MOD_LINEAR is advertised and used for shared images: libmali re-imports
 * AFBC dma-bufs only for some formats (never B8G8R8A8), and given a modifier *list* it picks
 * a layout whose exported buffer glamor then re-imports as LINEAR -> too small -> GPU fault.
 * MALI_DMABUF_EXPORT_ALL_MODIFIERS=1 keeps libmali's full list (debug only). */
static int linear_only(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_DMABUF_EXPORT_ALL_MODIFIERS"); v = !(e && e[0] == '1'); }
    return v;
}

/* Rewrite a modifier list struct so it only contains LINEAR. The driver is queried again on
 * its own with a full-size array, so a count-only query (NULL array) gets the right answer and
 * a short caller array still receives the LINEAR entry. */
#define FILTER_LINEAR(LT, PT, STYPE, list) do {                                              \
        LT q_ = { STYPE, NULL, 0, NULL };                                                     \
        VkFormatProperties2 fp_ = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &q_, { 0, 0, 0 } }; \
        ie->fmt2(pd, f, &fp_);                                                                \
        PT *all_ = q_.drmFormatModifierCount ? calloc(q_.drmFormatModifierCount, sizeof(PT)) : NULL; \
        q_.pDrmFormatModifierProperties = all_;                                               \
        if (all_) ie->fmt2(pd, f, &fp_);                                                      \
        uint32_t nlin_ = 0;                                                                   \
        for (uint32_t i_ = 0; all_ && i_ < q_.drmFormatModifierCount; i_++)                   \
            if (all_[i_].drmFormatModifier == 0) {                                            \
                if ((list)->pDrmFormatModifierProperties && (list)->drmFormatModifierCount)   \
                    (list)->pDrmFormatModifierProperties[0] = all_[i_];                       \
                nlin_ = 1;                                                                    \
                break;                                                                        \
            }                                                                                 \
        (list)->drmFormatModifierCount = nlin_;                                               \
        free(all_);                                                                           \
    } while (0)

static VKAPI_ATTR void VKAPI_CALL de_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice pd, VkFormat f,
                                                                        VkFormatProperties2 *props)
{
    Inst *ie = inst_of(pd);
    ie->fmt2(pd, f, props);
    if (!linear_only()) return;
    for (VkBaseOutStructure *s = props->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT)
            FILTER_LINEAR(VkDrmFormatModifierPropertiesListEXT, VkDrmFormatModifierPropertiesEXT,
                          VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
                          (VkDrmFormatModifierPropertiesListEXT *)s);
        else if (s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT)
            FILTER_LINEAR(VkDrmFormatModifierPropertiesList2EXT, VkDrmFormatModifierProperties2EXT,
                          VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT,
                          (VkDrmFormatModifierPropertiesList2EXT *)s);
    }
}

/* ---------------- memory ---------------- */

static void track(VkDeviceMemory mem, int fd)
{
    pthread_mutex_lock(&g_lock);
    if (g_nmem == g_capmem) {
        g_capmem = g_capmem ? g_capmem * 2 : 64;
        g_mem = realloc(g_mem, g_capmem * sizeof(*g_mem));
    }
    g_mem[g_nmem++] = (MemFd){ mem, fd };
    pthread_mutex_unlock(&g_lock);
}

/* libmali imports dma-bufs only into the memory types vkGetMemoryFdPropertiesKHR reports
 * (type 1, HOST_CACHED, here); Zink picks the image's first type (0) -> import fails.
 * Also keep our own dup of the fd: libmali's vkGetMemoryFdKHR cannot give it back. */
static VkResult import_dmabuf(Dev *d, VkDevice dev, const VkMemoryAllocateInfo *ai,
                              const VkImportMemoryFdInfoKHR *im, const VkAllocationCallbacks *cb,
                              VkDeviceMemory *mem)
{
    int keep = fcntl(im->fd, F_DUPFD_CLOEXEC, 0);
    VkMemoryAllocateInfo a2 = *ai;
    VkMemoryFdPropertiesKHR fp = { VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, NULL, 0 };
    if (d->fdprops && d->fdprops(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, im->fd, &fp) == VK_SUCCESS &&
        fp.memoryTypeBits && !(fp.memoryTypeBits & (1u << a2.memoryTypeIndex))) {
        LOG("import: memory type %u -> %u (importable bits 0x%x)\n", a2.memoryTypeIndex,
            (unsigned)__builtin_ctz(fp.memoryTypeBits), fp.memoryTypeBits);
        a2.memoryTypeIndex = (uint32_t)__builtin_ctz(fp.memoryTypeBits);
    }
    off_t fsz = lseek(im->fd, 0, SEEK_END);
    lseek(im->fd, 0, SEEK_SET);
    const VkMemoryDedicatedAllocateInfo *ded = NULL;
    for (const VkBaseInStructure *x = ai->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) ded = (const void *)x;
    LOG("import: size %llu, dma-buf %lld bytes, dedicated image %p buffer %p\n",
        (unsigned long long)a2.allocationSize, (long long)fsz,
        ded ? (void *)ded->image : NULL, ded ? (void *)ded->buffer : NULL);
    VkResult r = d->alloc(dev, &a2, cb, mem);
    if (r != VK_SUCCESS) {
        LOG("import of %llu bytes failed: %d\n", (unsigned long long)a2.allocationSize, r);
        if (keep >= 0) close(keep);
        return r;
    }
    if (keep >= 0) track(*mem, keep);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL de_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *ai,
                                                        const VkAllocationCallbacks *cb, VkDeviceMemory *mem)
{
    Dev *d = dev_of(dev);
    const VkExportMemoryAllocateInfo *ex = NULL;
    const VkImportMemoryFdInfoKHR *im = NULL;
    for (const VkBaseInStructure *s = ai->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO) ex = (const VkExportMemoryAllocateInfo *)s;
        if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR) im = (const VkImportMemoryFdInfoKHR *)s;
    }
    if (im && im->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT && im->fd >= 0)
        return import_dmabuf(d, dev, ai, im, cb, mem);
    if (!ex || im || !(ex->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT))
        return d->alloc(dev, ai, cb, mem);

    int fd = heap_alloc(ai->allocationSize);
    if (fd < 0) {
        LOG("dma-heap alloc of %llu bytes failed\n", (unsigned long long)ai->allocationSize);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    uint32_t type = ai->memoryTypeIndex;
    VkMemoryFdPropertiesKHR fp = { VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, NULL, 0 };
    if (d->fdprops && d->fdprops(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) == VK_SUCCESS &&
        fp.memoryTypeBits && !(fp.memoryTypeBits & (1u << type))) {
        LOG("memory type %u not importable (bits 0x%x)\n", type, fp.memoryTypeBits);
        type = (uint32_t)__builtin_ctz(fp.memoryTypeBits);
    }
    /* New chain: import info -> copies of the structs we keep (everything except the export
     * info). Only structs Mesa/Zink chain here are copied; unknown ones are dropped (logged). */
    VkImportMemoryFdInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL,
                                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dup(fd) };
    int n = 0;
    const void *chain[16];
    for (const VkBaseInStructure *s = ai->pNext; s && n < 16; s = s->pNext)
        if (s->sType != VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO) chain[n++] = s;
    VkMemoryDedicatedAllocateInfo ded;
    VkMemoryAllocateFlagsInfo flg;
    VkMemoryPriorityAllocateInfoEXT pri;
    const void *next = NULL;
    for (int i = n - 1; i >= 0; i--) {
        const VkBaseInStructure *s = chain[i];
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO:
            ded = *(const VkMemoryDedicatedAllocateInfo *)s; ded.pNext = next; next = &ded; break;
        case VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO:
            flg = *(const VkMemoryAllocateFlagsInfo *)s; flg.pNext = next; next = &flg; break;
        case VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT:
            pri = *(const VkMemoryPriorityAllocateInfoEXT *)s; pri.pNext = next; next = &pri; break;
        default:
            LOG("dropping unknown struct %d from export allocation\n", s->sType); break;
        }
    }
    imp.pNext = next;
    VkMemoryAllocateInfo a2 = *ai;
    a2.pNext = &imp;
    a2.memoryTypeIndex = type;
    VkResult r = d->alloc(dev, &a2, cb, mem);
    if (r != VK_SUCCESS) {
        close(imp.fd);   /* import failed: fd ownership not transferred */
        close(fd);
        LOG("import of exported dma-buf failed: %d\n", r);
        return r;
    }
    track(*mem, fd);
    LOG("export alloc %llu bytes type %u -> fd %d (dedicated image %p buffer %p)\n", (unsigned long long)ai->allocationSize,
        type, fd, next == &ded ? (void *)ded.image : NULL, next == &ded ? (void *)ded.buffer : NULL);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL de_FreeMemory(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *cb)
{
    Dev *d = dev_of(dev);
    if (mem) {
        pthread_mutex_lock(&g_lock);
        for (size_t i = 0; i < g_nmem; i++)
            if (g_mem[i].mem == mem) { close(g_mem[i].fd); g_mem[i] = g_mem[--g_nmem]; break; }
        pthread_mutex_unlock(&g_lock);
    }
    d->free_(dev, mem, cb);
}

static VKAPI_ATTR VkResult VKAPI_CALL de_GetMemoryFdKHR(VkDevice dev, const VkMemoryGetFdInfoKHR *gi, int *pfd)
{
    Dev *d = dev_of(dev);
    if (gi->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        int fd = -1;
        pthread_mutex_lock(&g_lock);
        for (size_t i = 0; i < g_nmem; i++)
            if (g_mem[i].mem == gi->memory) { fd = fcntl(g_mem[i].fd, F_DUPFD_CLOEXEC, 0); break; }
        pthread_mutex_unlock(&g_lock);
        if (fd >= 0) { *pfd = fd; return VK_SUCCESS; }
    }
    return d->getfd ? d->getfd(dev, gi, pfd) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

/* ---------------- images ---------------- */

static VKAPI_ATTR VkResult VKAPI_CALL de_CreateImage(VkDevice dev, const VkImageCreateInfo *ci,
                                                     const VkAllocationCallbacks *cb, VkImage *img)
{
    Dev *d = dev_of(dev);
    /* Modifier list -> {LINEAR} for the duration of the call (caller's struct restored after). */
    VkImageDrmFormatModifierListCreateInfoEXT *ml = NULL;
    const uint64_t *saved_mods = NULL;
    uint32_t saved_count = 0;
    static const uint64_t linear_mod = 0;
    if (linear_only() && ci->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
        for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT) {
                ml = (VkImageDrmFormatModifierListCreateInfoEXT *)s;
                int has_linear = 0;
                for (uint32_t i = 0; i < ml->drmFormatModifierCount; i++)
                    if (ml->pDrmFormatModifiers[i] == 0) has_linear = 1;
                if (!has_linear) { ml = NULL; break; }   /* caller excludes LINEAR: leave it */
                saved_mods = ml->pDrmFormatModifiers; saved_count = ml->drmFormatModifierCount;
                ml->pDrmFormatModifiers = &linear_mod; ml->drmFormatModifierCount = 1;
                break;
            }
    VkResult r = d->create_image(dev, ci, cb, img);
    if (ml) { ml->pDrmFormatModifiers = saved_mods; ml->drmFormatModifierCount = saved_count; }
    if (dbg()) {
        VkExternalMemoryHandleTypeFlags ht = 0;
        int nmods = -1; uint64_t mod0 = 0, explicit_mod = ~0ull;
        for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO)
                ht = ((const VkExternalMemoryImageCreateInfo *)s)->handleTypes;
            if (s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT) {
                const VkImageDrmFormatModifierListCreateInfoEXT *l = (const void *)s;
                nmods = (int)l->drmFormatModifierCount; mod0 = nmods ? l->pDrmFormatModifiers[0] : 0;
            }
            if (s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT)
                explicit_mod = ((const VkImageDrmFormatModifierExplicitCreateInfoEXT *)s)->drmFormatModifier;
        }
        if (ht || r != VK_SUCCESS)
            LOG("vkCreateImage %p fmt=%d %ux%u tiling=%d usage=0x%x flags=0x%x ext=0x%x mods=%d(0x%llx) explicit=0x%llx -> %d\n",
                r == VK_SUCCESS ? (void *)*img : NULL, ci->format, ci->extent.width, ci->extent.height, ci->tiling, ci->usage, ci->flags, ht, nmods,
                (unsigned long long)mod0, (unsigned long long)explicit_mod, r);
    }
    return r;
}

/* ---------------- instance / device creation ---------------- */

static VKAPI_ATTR VkResult VKAPI_CALL de_CreateInstance(const VkInstanceCreateInfo *ci,
                                                        const VkAllocationCallbacks *cb, VkInstance *inst)
{
    VkLayerInstanceCreateInfo *li = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerInstanceCreateInfo *)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkResult r = create(ci, cb, inst);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXE; i++)
        if (!g_inst[i].k) {
            Inst *e = &g_inst[i];
            e->k = key(*inst); e->inst = *inst; e->gipa = gipa;
            e->img2 = (PFN_vkGetPhysicalDeviceImageFormatProperties2)gipa(*inst, "vkGetPhysicalDeviceImageFormatProperties2");
            if (!e->img2) e->img2 = (PFN_vkGetPhysicalDeviceImageFormatProperties2)gipa(*inst, "vkGetPhysicalDeviceImageFormatProperties2KHR");
            e->extbuf = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(*inst, "vkGetPhysicalDeviceExternalBufferProperties");
            if (!e->extbuf) e->extbuf = (PFN_vkGetPhysicalDeviceExternalBufferProperties)gipa(*inst, "vkGetPhysicalDeviceExternalBufferPropertiesKHR");
            e->fmt2 = (PFN_vkGetPhysicalDeviceFormatProperties2)gipa(*inst, "vkGetPhysicalDeviceFormatProperties2");
            if (!e->fmt2) e->fmt2 = (PFN_vkGetPhysicalDeviceFormatProperties2)gipa(*inst, "vkGetPhysicalDeviceFormatProperties2KHR");
            break;
        }
    pthread_mutex_unlock(&g_lock);
    LOG("instance created\n");
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL de_DestroyInstance(VkInstance inst, const VkAllocationCallbacks *cb)
{
    Inst *e = inst_of(inst);
    PFN_vkDestroyInstance d = (PFN_vkDestroyInstance)e->gipa(inst, "vkDestroyInstance");
    pthread_mutex_lock(&g_lock); e->k = NULL; pthread_mutex_unlock(&g_lock);
    d(inst, cb);
}

static VKAPI_ATTR VkResult VKAPI_CALL de_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                                      const VkAllocationCallbacks *cb, VkDevice *dev)
{
    VkLayerDeviceCreateInfo *li = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerDeviceCreateInfo *)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    Inst *ie = inst_of(pd);
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(ie->inst, "vkCreateDevice");
    VkResult r = create(pd, ci, cb, dev);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXE; i++)
        if (!g_dev[i].k) {
            Dev *d = &g_dev[i];
            d->k = key(*dev); d->dev = *dev; d->gdpa = gdpa;
            d->alloc = (PFN_vkAllocateMemory)gdpa(*dev, "vkAllocateMemory");
            d->free_ = (PFN_vkFreeMemory)gdpa(*dev, "vkFreeMemory");
            d->getfd = (PFN_vkGetMemoryFdKHR)gdpa(*dev, "vkGetMemoryFdKHR");
            d->fdprops = (PFN_vkGetMemoryFdPropertiesKHR)gdpa(*dev, "vkGetMemoryFdPropertiesKHR");
            d->create_image = (PFN_vkCreateImage)gdpa(*dev, "vkCreateImage");
            break;
        }
    pthread_mutex_unlock(&g_lock);
    LOG("device created\n");
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL de_DestroyDevice(VkDevice dev, const VkAllocationCallbacks *cb)
{
    Dev *d = dev_of(dev);
    PFN_vkDestroyDevice f = (PFN_vkDestroyDevice)d->gdpa(dev, "vkDestroyDevice");
    pthread_mutex_lock(&g_lock); d->k = NULL; pthread_mutex_unlock(&g_lock);
    f(dev, cb);
}

/* ---------------- proc addr ---------------- */

static PFN_vkVoidFunction dev_proc(const char *n)
{
    if (!strcmp(n, "vkAllocateMemory")) return (PFN_vkVoidFunction)de_AllocateMemory;
    if (!strcmp(n, "vkFreeMemory")) return (PFN_vkVoidFunction)de_FreeMemory;
    if (!strcmp(n, "vkGetMemoryFdKHR")) return (PFN_vkVoidFunction)de_GetMemoryFdKHR;
    if (!strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)de_DestroyDevice;
    if (!strcmp(n, "vkCreateImage")) return (PFN_vkVoidFunction)de_CreateImage;
    return NULL;
}

static PFN_vkVoidFunction pd_proc(const char *n)
{
    if (!strcmp(n, "vkGetPhysicalDeviceImageFormatProperties2") || !strcmp(n, "vkGetPhysicalDeviceImageFormatProperties2KHR"))
        return (PFN_vkVoidFunction)de_GetPhysicalDeviceImageFormatProperties2;
    if (!strcmp(n, "vkGetPhysicalDeviceExternalBufferProperties") || !strcmp(n, "vkGetPhysicalDeviceExternalBufferPropertiesKHR"))
        return (PFN_vkVoidFunction)de_GetPhysicalDeviceExternalBufferProperties;
    if (!strcmp(n, "vkGetPhysicalDeviceFormatProperties2") || !strcmp(n, "vkGetPhysicalDeviceFormatProperties2KHR"))
        return (PFN_vkVoidFunction)de_GetPhysicalDeviceFormatProperties2;
    return NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL de_GetDeviceProcAddr(VkDevice dev, const char *n)
{
    PFN_vkVoidFunction f = dev_proc(n);
    if (f) return f;
    if (!strcmp(n, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)de_GetDeviceProcAddr;
    Dev *d = dev_of(dev);
    return d ? d->gdpa(dev, n) : NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL de_GetInstanceProcAddr(VkInstance inst, const char *n)
{
    if (!strcmp(n, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)de_GetInstanceProcAddr;
    if (!strcmp(n, "vkCreateInstance")) return (PFN_vkVoidFunction)de_CreateInstance;
    if (!strcmp(n, "vkDestroyInstance")) return (PFN_vkVoidFunction)de_DestroyInstance;
    if (!strcmp(n, "vkCreateDevice")) return (PFN_vkVoidFunction)de_CreateDevice;
    if (!strcmp(n, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)de_GetDeviceProcAddr;
    PFN_vkVoidFunction f = pd_proc(n);
    if (f) return f;
    f = dev_proc(n);
    if (f) return f;
    if (!inst) return NULL;
    Inst *e = inst_of(inst);
    return e ? e->gipa(inst, n) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL de_GetPhysicalDeviceProcAddr(VkInstance inst, const char *n)
{
    (void)inst;
    return pd_proc(n);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
    if (v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || v->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    v->pfnGetInstanceProcAddr = de_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = de_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = de_GetPhysicalDeviceProcAddr;
    v->loaderLayerInterfaceVersion = 2;
    return VK_SUCCESS;
}
