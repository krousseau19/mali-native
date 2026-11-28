/*
 * BCn texture emulation for VK_LAYER_mali_compat (MALI_COMPAT_EMULATE_BC=1)
 * ------------------------------------------------------------------------
 * ChromeOS libmali r51p0 (Mali-G925) has textureCompressionBC = false.
 * D3D12/D3D11 games (vkd3d-proton / DXVK) need BC1..BC7.
 *
 * Strategy (CPU decode at submit time, UMA friendly, no GPU state clobbering):
 *  - BC formats are advertised (format/image-format properties, feature bit).
 *  - vkCreateImage(BCn) creates an uncompressed image instead:
 *        BC1/2/3/7 -> R8G8B8A8_UNORM/SRGB, BC4 -> R8_UNORM/SNORM,
 *        BC5 -> R8G8_UNORM/SNORM, BC6H -> R16G16B16A16_SFLOAT.
 *  - vkCmdCopyBufferToImage(2) into such an image is replaced at record time
 *    by a copy from a layer-owned host-visible staging buffer. The staging
 *    buffer is filled at vkQueueSubmit time by decoding (bcdec) the source
 *    buffer through its CPU mapping (upload heaps are host visible on UMA).
 *  - Staging memory is recycled when the command buffer is reset/freed.
 * Limitations (logged once): readback of BC images (image->buffer), copies
 * between BC and non-BC images, non-BC views of BC images, source buffers
 * that are not host visible.
 */

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "bcdec.h"
#pragma GCC diagnostic pop

static int g_emu_bc = -1;
static int emu_bc_enabled(void)
{
    if (g_emu_bc < 0) {
        const char *env = getenv("MALI_COMPAT_EMULATE_BC");
        g_emu_bc = (env && env[0] == '1') ? 1 : 0;
        if (g_emu_bc)
            fprintf(stderr, "mali-compat: BCn texture emulation ENABLED (CPU decode at submit)\n");
    }
    return g_emu_bc;
}

#define BC_LOG_ONCE(flag, ...) do { static int flag = 0; if (!flag) { flag = 1; fprintf(stderr, "mali-compat: " __VA_ARGS__); } } while (0)

typedef enum { BCK_BC1, BCK_BC2, BCK_BC3, BCK_BC4, BCK_BC5, BCK_BC6H, BCK_BC7 } BcKind;

typedef enum { ETC_NONE = 0, ETC_RGB, ETC_RGBA, ETC_R, ETC_RG } EtcKind;

typedef struct {
    BcKind kind;
    VkFormat real;
    uint32_t block_bytes;
    uint32_t texel_bytes;
    int is_signed;
    EtcKind etc;          /* != ETC_NONE: transcode to ETC2/EAC (MALI_COMPAT_BC_TRANSCODE=1) */
    uint32_t etc_bytes;   /* bytes per 4x4 output block */
} BcInfo;

/* etcpak (BSD-3) C wrappers, see etc_wrap.cpp */
void etcw_etc2_rgb(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width);
void etcw_etc2_rgba(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width);
void etcw_eac_r(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width);
void etcw_eac_rg(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width);

static int bc_transcode_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_BC_TRANSCODE");
        v = (e && e[0] == '1');
        if (v)
            fprintf(stderr, "mali-compat: BCn -> ETC2/EAC transcoding ENABLED (BC6H / SNORM stay uncompressed)\n");
    }
    return v;
}

static int bc_info(VkFormat f, BcInfo *o)
{
    BcInfo i;
    switch (f) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: i = (BcInfo){BCK_BC1, VK_FORMAT_R8G8B8A8_UNORM, 8, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:  i = (BcInfo){BCK_BC1, VK_FORMAT_R8G8B8A8_SRGB, 8, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC2_UNORM_BLOCK:      i = (BcInfo){BCK_BC2, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC2_SRGB_BLOCK:       i = (BcInfo){BCK_BC2, VK_FORMAT_R8G8B8A8_SRGB, 16, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC3_UNORM_BLOCK:      i = (BcInfo){BCK_BC3, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC3_SRGB_BLOCK:       i = (BcInfo){BCK_BC3, VK_FORMAT_R8G8B8A8_SRGB, 16, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC4_UNORM_BLOCK:      i = (BcInfo){BCK_BC4, VK_FORMAT_R8_UNORM, 8, 1, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC4_SNORM_BLOCK:      i = (BcInfo){BCK_BC4, VK_FORMAT_R8_SNORM, 8, 1, 1, ETC_NONE, 0}; break;
    case VK_FORMAT_BC5_UNORM_BLOCK:      i = (BcInfo){BCK_BC5, VK_FORMAT_R8G8_UNORM, 16, 2, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC5_SNORM_BLOCK:      i = (BcInfo){BCK_BC5, VK_FORMAT_R8G8_SNORM, 16, 2, 1, ETC_NONE, 0}; break;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK:    i = (BcInfo){BCK_BC6H, VK_FORMAT_R16G16B16A16_SFLOAT, 16, 8, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC6H_SFLOAT_BLOCK:    i = (BcInfo){BCK_BC6H, VK_FORMAT_R16G16B16A16_SFLOAT, 16, 8, 1, ETC_NONE, 0}; break;
    case VK_FORMAT_BC7_UNORM_BLOCK:      i = (BcInfo){BCK_BC7, VK_FORMAT_R8G8B8A8_UNORM, 16, 4, 0, ETC_NONE, 0}; break;
    case VK_FORMAT_BC7_SRGB_BLOCK:       i = (BcInfo){BCK_BC7, VK_FORMAT_R8G8B8A8_SRGB, 16, 4, 0, ETC_NONE, 0}; break;
    default: return 0;
    }
    if (bc_transcode_enabled()) {
        int srgb = (i.real == VK_FORMAT_R8G8B8A8_SRGB);
        switch (f) {
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            i.real = srgb ? VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK : VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
            i.etc = ETC_RGB; i.etc_bytes = 8; break;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK:
        case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK:
            i.real = srgb ? VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK : VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
            i.etc = ETC_RGBA; i.etc_bytes = 16; break;
        case VK_FORMAT_BC4_UNORM_BLOCK:
            i.real = VK_FORMAT_EAC_R11_UNORM_BLOCK; i.etc = ETC_R; i.etc_bytes = 8; break;
        case VK_FORMAT_BC5_UNORM_BLOCK:
            i.real = VK_FORMAT_EAC_R11G11_UNORM_BLOCK; i.etc = ETC_RG; i.etc_bytes = 16; break;
        default: break;   /* BC4/BC5 SNORM, BC6H: keep uncompressed */
        }
    }
    if (o)
        *o = i;
    return 1;
}

static int is_bc_format(VkFormat f) { return bc_info(f, NULL); }

/* ---- tiny uint64 -> pointer hash map (linear probing, backward-shift delete) ---- */

typedef struct {
    uint64_t *keys;
    void **vals;
    size_t cap;
    size_t count;
} U64Map;

static size_t u64_hash(uint64_t k)
{
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33;
    return (size_t)k;
}

static void *u64map_get(U64Map *m, uint64_t k)
{
    if (!m->cap || !k)
        return NULL;
    size_t mask = m->cap - 1, i = u64_hash(k) & mask;
    while (m->keys[i]) {
        if (m->keys[i] == k)
            return m->vals[i];
        i = (i + 1) & mask;
    }
    return NULL;
}

static void u64map_put(U64Map *m, uint64_t k, void *v);

static void u64map_grow(U64Map *m)
{
    size_t ncap = m->cap ? m->cap * 2 : 1024;
    uint64_t *ok = m->keys;
    void **ov = m->vals;
    size_t ocap = m->cap;
    m->keys = (uint64_t *)calloc(ncap, sizeof(uint64_t));
    m->vals = (void **)calloc(ncap, sizeof(void *));
    m->cap = ncap;
    m->count = 0;
    for (size_t i = 0; i < ocap; i++)
        if (ok[i])
            u64map_put(m, ok[i], ov[i]);
    free(ok);
    free(ov);
}

static void u64map_put(U64Map *m, uint64_t k, void *v)
{
    if (!k)
        return;
    if ((m->count + 1) * 10 >= m->cap * 7)
        u64map_grow(m);
    size_t mask = m->cap - 1, i = u64_hash(k) & mask;
    while (m->keys[i]) {
        if (m->keys[i] == k) {
            m->vals[i] = v;
            return;
        }
        i = (i + 1) & mask;
    }
    m->keys[i] = k;
    m->vals[i] = v;
    m->count++;
}

static void *u64map_del(U64Map *m, uint64_t k)
{
    if (!m->cap || !k)
        return NULL;
    size_t mask = m->cap - 1, i = u64_hash(k) & mask;
    while (m->keys[i] && m->keys[i] != k)
        i = (i + 1) & mask;
    if (!m->keys[i])
        return NULL;
    void *ret = m->vals[i];
    m->keys[i] = 0;
    m->vals[i] = NULL;
    m->count--;
    size_t j = i;
    for (;;) {
        j = (j + 1) & mask;
        if (!m->keys[j])
            break;
        size_t h = u64_hash(m->keys[j]) & mask;
        /* can entry j move to i ? (h not cyclically in (i, j]) */
        int move = (i <= j) ? (h <= i || h > j) : (h <= i && h > j);
        if (move) {
            m->keys[i] = m->keys[j];
            m->vals[i] = m->vals[j];
            m->keys[j] = 0;
            m->vals[j] = NULL;
            i = j;
        }
    }
    return ret;
}

#define HKEY(h) ((uint64_t)(uintptr_t)(h))

/* ---- tracked objects ---- */

typedef struct {
    VkFormat bc_format;
    BcInfo info;
    VkDeviceSize mem_size;
} EmuImage;

typedef struct {
    VkDeviceSize size;
    int dedicated;
    int host_visible;
    void *mapped;           /* app mapping (or imported host pointer) */
    VkDeviceSize map_offset;
    VkDeviceAddress va;     /* GPU base address, deduced from a bound buffer's address (0 = unknown) */
    double t_alloc;         /* CLOCK_MONOTONIC seconds */
} MemInfo;

/* Freed-object history for the fault report: was the faulting address memory the app
 * had already freed (use after free) or that was freed and handed out again? */
typedef struct { VkDeviceAddress lo; VkDeviceSize size; double t_free, t_alloc; uint8_t kind; } FreedRange;
#define FREED_RING 16384
static FreedRange g_freed[FREED_RING];
static uint64_t g_freed_n;              /* total recorded; ring index = n % FREED_RING */
static double fr_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void freed_note(uint8_t kind, VkDeviceAddress lo, VkDeviceSize size, double t_alloc)   /* g_bc_lock held */
{
    if (!lo || !size) return;
    FreedRange *e = &g_freed[g_freed_n++ % FREED_RING];
    e->lo = lo; e->size = size; e->t_free = fr_now(); e->t_alloc = t_alloc; e->kind = kind;
}

typedef struct {
    VkDeviceMemory mem;
    VkDeviceSize offset;
    VkDeviceAddress va;     /* 0 = unknown (vkGetBufferDeviceAddress never called) */
    VkDeviceSize size;      /* from vkGetBufferMemoryRequirements-less tracking: memory size bound */
} BufInfo;

typedef struct StageChunk {
    struct StageChunk *next;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;
    VkDeviceSize size;
    VkDeviceSize used;
} StageChunk;

typedef struct {
    VkBuffer src;
    VkDeviceSize src_offset;
    uint32_t row_len, img_height;   /* texels, already resolved (non-zero) */
    VkExtent3D extent;
    uint32_t layers;
    BcInfo info;
    uint8_t *dst;
} BcJob;

typedef struct {
    VkCommandBuffer cb;
    VkCommandPool pool;
    DeviceEntry *de;
    BcJob *jobs;
    uint32_t njobs, cap_jobs;
    StageChunk *chunks;
    VkCommandBuffer *children;
    uint32_t nchildren, cap_children;
    struct IndRec *ind;
    uint32_t nind, cap_ind;
    /* attachment-less render pass clamp (MALI_COMPAT_CLAMP_NOATT) */
    int in_noatt;
    uint32_t noatt_w, noatt_h;
} CmdRec;

/* MALI_COMPAT_DEBUG_DRAWS=1: record indirect draws, read their GPU-written args after
 * the submission completes, log absurd values (diagnose tiler-heap OoM). */
typedef struct IndRec {
    VkBuffer buf; VkDeviceSize off; uint32_t stride, max_count;
    VkBuffer cbuf; VkDeviceSize coff; int indexed;
} IndRec;

static pthread_mutex_t g_bc_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- GPU memory accounting (always logged in 256 MiB steps) ---- */
static int64_t g_mem_app = 0, g_mem_app_peak = 0, g_mem_stage = 0, g_mem_bcimg = 0;
static int64_t g_mem_app_count = 0, g_bcimg_count = 0, g_mem_dedicated = 0;
static int64_t g_mem_last_report = 0;

static void mem_report(const char *why)
{
    int64_t total = __atomic_load_n(&g_mem_app, __ATOMIC_RELAXED);
    int64_t step = total >> 28;                       /* 256 MiB */
    int64_t last = __atomic_load_n(&g_mem_last_report, __ATOMIC_RELAXED);
    if (step == last)
        return;
    if (!__atomic_compare_exchange_n(&g_mem_last_report, &last, step, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    fprintf(stderr, "mali-compat: MEM %02d:%02d:%02d %s: app VkDeviceMemory=%lld MiB (%lld allocs, dedicated %lld MiB, peak %lld MiB) | BC images=%lld MiB (%lld) | BC staging=%lld MiB\n",
            tmv.tm_hour, tmv.tm_min, tmv.tm_sec, why,
            (long long)(total >> 20), (long long)g_mem_app_count, (long long)(g_mem_dedicated >> 20),
            (long long)(g_mem_app_peak >> 20), (long long)(g_mem_bcimg >> 20), (long long)g_bcimg_count,
            (long long)(g_mem_stage >> 20));
}
static U64Map g_emu_images, g_mems, g_bufs, g_cmds;

static int emu_image_lookup(VkImage img, EmuImage *out)
{
    pthread_mutex_lock(&g_bc_lock);
    EmuImage *e = (EmuImage *)u64map_get(&g_emu_images, HKEY(img));
    if (e && out)
        *out = *e;
    pthread_mutex_unlock(&g_bc_lock);
    return e != NULL;
}

/* ---- staging allocation ---- */

#define STAGE_CHUNK_MIN   (1ull << 20)
#define STAGE_POOL_MAX    (64ull << 20)

static void stage_chunk_destroy(DeviceEntry *de, StageChunk *c)
{
    if (c->size)
        __atomic_sub_fetch(&g_mem_stage, (int64_t)c->size, __ATOMIC_RELAXED);
    if (c->ptr && de->next_UnmapMemory)
        de->next_UnmapMemory(de->device, c->mem);
    if (c->buf && de->next_DestroyBuffer)
        de->next_DestroyBuffer(de->device, c->buf, NULL);
    if (c->mem && de->next_FreeMemory)
        de->next_FreeMemory(de->device, c->mem, NULL);
    free(c);
}

static StageChunk *stage_chunk_create(DeviceEntry *de, VkDeviceSize need)
{
    VkDeviceSize size = need < STAGE_CHUNK_MIN ? STAGE_CHUNK_MIN : ((need + 0xFFFF) & ~(VkDeviceSize)0xFFFF);

    /* Reuse a pooled chunk if big enough */
    pthread_mutex_lock(&de->stage_lock);
    StageChunk **pp = &de->free_chunks;
    while (*pp) {
        if ((*pp)->size >= need && (*pp)->size <= size * 4) {
            StageChunk *c = *pp;
            *pp = c->next;
            de->free_bytes -= c->size;
            pthread_mutex_unlock(&de->stage_lock);
            c->next = NULL;
            c->used = 0;
            return c;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&de->stage_lock);

    StageChunk *c = (StageChunk *)calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (de->next_CreateBuffer(de->device, &bci, NULL, &c->buf) != VK_SUCCESS)
        goto fail;
    VkMemoryRequirements req;
    de->next_GetBufferMemoryRequirements(de->device, c->buf, &req);
    uint32_t mt = find_memory_type(&de->memprops, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX ||
        !(de->memprops.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        goto fail;
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (de->next_AllocateMemory(de->device, &mai, NULL, &c->mem) != VK_SUCCESS)
        goto fail;
    if (de->next_BindBufferMemory(de->device, c->buf, c->mem, 0) != VK_SUCCESS)
        goto fail;
    void *p = NULL;
    if (de->next_MapMemory(de->device, c->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)
        goto fail;
    c->ptr = (uint8_t *)p;
    c->size = size;
    __atomic_add_fetch(&g_mem_stage, (int64_t)size, __ATOMIC_RELAXED);
    return c;
fail:
    fprintf(stderr, "mali-compat: BC emu: failed to create %llu-byte staging buffer\n",
            (unsigned long long)size);
    stage_chunk_destroy(de, c);
    return NULL;
}

static void stage_chunk_release(DeviceEntry *de, StageChunk *c)
{
    pthread_mutex_lock(&de->stage_lock);
    if (de->free_bytes + c->size <= STAGE_POOL_MAX) {
        c->next = de->free_chunks;
        de->free_chunks = c;
        de->free_bytes += c->size;
        pthread_mutex_unlock(&de->stage_lock);
        return;
    }
    pthread_mutex_unlock(&de->stage_lock);
    stage_chunk_destroy(de, c);
}

static int stage_alloc(CmdRec *r, VkDeviceSize size, VkBuffer *buf, VkDeviceSize *off, uint8_t **ptr)
{
    size = (size + 15) & ~(VkDeviceSize)15;
    StageChunk *c = r->chunks;
    if (!c || c->size - c->used < size) {
        c = stage_chunk_create(r->de, size);
        if (!c)
            return 0;
        c->next = r->chunks;
        r->chunks = c;
    }
    *buf = c->buf;
    *off = c->used;
    *ptr = c->ptr + c->used;
    c->used += size;
    return 1;
}

/* ---- command buffer records ---- */

static CmdRec *cmdrec_get(VkCommandBuffer cb, int create, DeviceEntry *de)
{
    pthread_mutex_lock(&g_bc_lock);
    CmdRec *r = (CmdRec *)u64map_get(&g_cmds, HKEY(cb));
    if (!r && create) {
        r = (CmdRec *)calloc(1, sizeof(*r));
        if (r) {
            r->cb = cb;
            r->de = de;
            u64map_put(&g_cmds, HKEY(cb), r);
        }
    }
    pthread_mutex_unlock(&g_bc_lock);
    return r;
}

static void cmdrec_reset(CmdRec *r)
{
    StageChunk *c = r->chunks;
    while (c) {
        StageChunk *n = c->next;
        c->next = NULL;
        stage_chunk_release(r->de, c);
        c = n;
    }
    r->chunks = NULL;
    r->njobs = 0;
    r->nchildren = 0;
    r->nind = 0;
}

static void cmdrec_destroy(VkCommandBuffer cb)
{
    pthread_mutex_lock(&g_bc_lock);
    CmdRec *r = (CmdRec *)u64map_del(&g_cmds, HKEY(cb));
    pthread_mutex_unlock(&g_bc_lock);
    if (r) {
        cmdrec_reset(r);
        free(r->jobs);
        free(r->children);
        free(r->ind);
        free(r);
    }
}

/* Collect records of a pool (caller frees array). */
static CmdRec **cmdrecs_of_pool(VkCommandPool pool, uint32_t *count)
{
    pthread_mutex_lock(&g_bc_lock);
    CmdRec **arr = NULL;
    uint32_t n = 0, cap = 0;
    for (size_t i = 0; i < g_cmds.cap; i++) {
        if (!g_cmds.keys[i])
            continue;
        CmdRec *r = (CmdRec *)g_cmds.vals[i];
        if (r && r->pool == pool) {
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                arr = (CmdRec **)realloc(arr, cap * sizeof(*arr));
            }
            arr[n++] = r;
        }
    }
    pthread_mutex_unlock(&g_bc_lock);
    *count = n;
    return arr;
}

/* ---- format list remapping (temporary, restored after the call) ---- */

typedef struct {
    VkImageFormatListCreateInfo *node;
    const VkFormat *saved_formats;
    uint32_t saved_count;
    VkFormat *tmp;
} FmtListPatch;

static void fmtlist_patch(const void *pnext, int image_is_bc, FmtListPatch *p)
{
    memset(p, 0, sizeof(*p));
    const VkBaseInStructure *cur = (const VkBaseInStructure *)pnext;
    while (cur && cur->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
        cur = cur->pNext;
    if (!cur)
        return;
    VkImageFormatListCreateInfo *fl = (VkImageFormatListCreateInfo *)cur;
    int any_bc = 0;
    for (uint32_t i = 0; i < fl->viewFormatCount; i++)
        if (is_bc_format(fl->pViewFormats[i]))
            any_bc = 1;
    if (!any_bc)
        return;
    VkFormat *tmp = (VkFormat *)malloc((fl->viewFormatCount + 1) * sizeof(VkFormat));
    if (!tmp)
        return;
    uint32_t n = 0;
    for (uint32_t i = 0; i < fl->viewFormatCount; i++) {
        VkFormat f = fl->pViewFormats[i];
        BcInfo bi;
        if (bc_info(f, &bi)) {
            if (!image_is_bc)
                continue;           /* BC cast of an uncompressed image: drop */
            f = bi.real;
        } else if (image_is_bc) {
            BC_LOG_ONCE(l_fl, "BC emu: dropping non-BC view format %d from BC image format list\n", (int)f);
            continue;
        }
        int dup = 0;
        for (uint32_t j = 0; j < n; j++)
            if (tmp[j] == f)
                dup = 1;
        if (!dup)
            tmp[n++] = f;
    }
    p->node = fl;
    p->saved_formats = fl->pViewFormats;
    p->saved_count = fl->viewFormatCount;
    p->tmp = tmp;
    fl->pViewFormats = tmp;
    fl->viewFormatCount = n;
}

static void fmtlist_restore(FmtListPatch *p)
{
    if (p->node) {
        p->node->pViewFormats = p->saved_formats;
        p->node->viewFormatCount = p->saved_count;
    }
    free(p->tmp);
}

#define BC_STRIP_USAGE (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | \
                        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | \
                        VK_IMAGE_USAGE_HOST_TRANSFER_BIT)
#define BC_FEATURES (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | \
                     VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | \
                     VK_FORMAT_FEATURE_BLIT_SRC_BIT)

/* Translate an image create info in place into *out (shallow copy) */
static int bc_translate_image_ci(const VkImageCreateInfo *in, VkImageCreateInfo *out, BcInfo *bi, FmtListPatch *fp)
{
    int is_bc = bc_info(in->format, bi);
    *out = *in;
    if (is_bc) {
        out->format = bi->real;
        out->flags &= ~(VkImageCreateFlags)(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
        out->usage &= ~(VkImageUsageFlags)BC_STRIP_USAGE;
        if (!out->usage)
            out->usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        out->tiling = VK_IMAGE_TILING_OPTIMAL;
    }
    fmtlist_patch(in->pNext, is_bc, fp);
    return is_bc;
}

/* ---- physical device queries ---- */

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice pd, VkFormat format, VkFormatProperties *props)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return;
    PFN_vkGetPhysicalDeviceFormatProperties next =
        (PFN_vkGetPhysicalDeviceFormatProperties)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceFormatProperties");
    BcInfo bi;
    if (!emu_bc_enabled() || !bc_info(format, &bi)) {
        next(pd, format, props);
        return;
    }
    next(pd, bi.real, props);
    props->optimalTilingFeatures &= BC_FEATURES;
    props->linearTilingFeatures = 0;
    props->bufferFeatures = 0;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice pd, VkFormat format, VkFormatProperties2 *props)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return;
    PFN_vkGetPhysicalDeviceFormatProperties2 next =
        (PFN_vkGetPhysicalDeviceFormatProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceFormatProperties2");
    if (!next)
        next = (PFN_vkGetPhysicalDeviceFormatProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceFormatProperties2KHR");
    BcInfo bi;
    if (!emu_bc_enabled() || !bc_info(format, &bi)) {
        next(pd, format, props);
        return;
    }
    next(pd, bi.real, props);
    props->formatProperties.optimalTilingFeatures &= BC_FEATURES;
    props->formatProperties.linearTilingFeatures = 0;
    props->formatProperties.bufferFeatures = 0;
    VkBaseOutStructure *cur = (VkBaseOutStructure *)props->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
            VkFormatProperties3 *p3 = (VkFormatProperties3 *)cur;
            p3->optimalTilingFeatures &= (VkFormatFeatureFlags2)BC_FEATURES;
            p3->linearTilingFeatures = 0;
            p3->bufferFeatures = 0;
        } else if (cur->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT) {
            ((VkDrmFormatModifierPropertiesListEXT *)cur)->drmFormatModifierCount = 0;
        } else if (cur->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT) {
            ((VkDrmFormatModifierPropertiesList2EXT *)cur)->drmFormatModifierCount = 0;
        }
        cur = cur->pNext;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice pd, VkFormat format, VkImageType type, VkImageTiling tiling,
    VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *props)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetPhysicalDeviceImageFormatProperties next =
        (PFN_vkGetPhysicalDeviceImageFormatProperties)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceImageFormatProperties");
    BcInfo bi;
    if (!emu_bc_enabled() || !bc_info(format, &bi))
        return next(pd, format, type, tiling, usage, flags, props);
    if (tiling != VK_IMAGE_TILING_OPTIMAL || (usage & BC_STRIP_USAGE))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
    return next(pd, bi.real, type, tiling, usage, flags, props);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 next =
        (PFN_vkGetPhysicalDeviceImageFormatProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceImageFormatProperties2");
    if (!next)
        next = (PFN_vkGetPhysicalDeviceImageFormatProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceImageFormatProperties2KHR");
    if (!emu_bc_enabled())
        return next(pd, info, props);
    BcInfo bi;
    int is_bc = bc_info(info->format, &bi);
    VkPhysicalDeviceImageFormatInfo2 mi = *info;
    if (is_bc) {
        if (info->tiling != VK_IMAGE_TILING_OPTIMAL || (info->usage & BC_STRIP_USAGE))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        mi.format = bi.real;
        mi.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
    }
    FmtListPatch fp;
    fmtlist_patch(info->pNext, is_bc, &fp);
    VkResult r = next(pd, &mi, props);
    fmtlist_restore(&fp);
    return r;
}

/* ---- device: images ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateImage(
    VkDevice device, const VkImageCreateInfo *ci, const VkAllocationCallbacks *alloc, VkImage *img)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateImage)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkImageCreateInfo mci;
    BcInfo bi;
    FmtListPatch fp;
    int is_bc = bc_translate_image_ci(ci, &mci, &bi, &fp);
    VkResult r = de->next_CreateImage(device, &mci, alloc, img);
    fmtlist_restore(&fp);
    if (r == VK_SUCCESS && is_bc) {
        EmuImage *e = (EmuImage *)malloc(sizeof(*e));
        if (e) {
            e->bc_format = ci->format;
            e->info = bi;
            e->mem_size = 0;
            if (de->next_GetImageMemoryRequirements) {
                VkMemoryRequirements rq;
                de->next_GetImageMemoryRequirements(device, *img, &rq);
                e->mem_size = rq.size;
                __atomic_add_fetch(&g_mem_bcimg, (int64_t)rq.size, __ATOMIC_RELAXED);
                __atomic_add_fetch(&g_bcimg_count, 1, __ATOMIC_RELAXED);
            }
            pthread_mutex_lock(&g_bc_lock);
            u64map_put(&g_emu_images, HKEY(*img), e);
            pthread_mutex_unlock(&g_bc_lock);
        }
        COMPAT_LOG("BC emu: image %dx%dx%d mips=%u layers=%u fmt %d -> %d\n",
                   ci->extent.width, ci->extent.height, ci->extent.depth, ci->mipLevels,
                   ci->arrayLayers, (int)ci->format, (int)bi.real);
    } else if (r != VK_SUCCESS && is_bc) {
        fprintf(stderr, "mali-compat: BC emu: vkCreateImage(fmt %d -> %d, %ux%u) failed: %d\n",
                (int)ci->format, (int)bi.real, ci->extent.width, ci->extent.height, (int)r);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyImage(
    VkDevice device, VkImage img, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (img) {
        pthread_mutex_lock(&g_bc_lock);
        EmuImage *e = (EmuImage *)u64map_del(&g_emu_images, HKEY(img));
        pthread_mutex_unlock(&g_bc_lock);
        if (e && e->mem_size) {
            __atomic_sub_fetch(&g_mem_bcimg, (int64_t)e->mem_size, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&g_bcimg_count, 1, __ATOMIC_RELAXED);
        }
        free(e);
    }
    if (de && de->next_DestroyImage)
        defer_or_destroy_image(de, device, img, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkCreateImageView(
    VkDevice device, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *alloc, VkImageView *view)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_CreateImageView)
        return VK_ERROR_INITIALIZATION_FAILED;
    EmuImage e;
    if (!emu_image_lookup(ci->image, &e))
        return de->next_CreateImageView(device, ci, alloc, view);
    VkImageViewCreateInfo m = *ci;
    BcInfo bi;
    if (bc_info(ci->format, &bi))
        m.format = bi.real;
    else
        BC_LOG_ONCE(l_view, "BC emu: non-BC view format %d of BC image (fmt %d) -> using real format\n",
                    (int)ci->format, (int)e.bc_format);
    if (!bc_info(ci->format, NULL))
        m.format = e.info.real;
    return de->next_CreateImageView(device, &m, alloc, view);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetDeviceImageMemoryRequirements(
    VkDevice device, const VkDeviceImageMemoryRequirements *info, VkMemoryRequirements2 *req)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_GetDeviceImageMemoryRequirements)
        return;
    VkImageCreateInfo mci;
    BcInfo bi;
    FmtListPatch fp;
    bc_translate_image_ci(info->pCreateInfo, &mci, &bi, &fp);
    VkDeviceImageMemoryRequirements mi = *info;
    mi.pCreateInfo = &mci;
    de->next_GetDeviceImageMemoryRequirements(device, &mi, req);
    fmtlist_restore(&fp);
}

/* ---- device: memory / buffer tracking ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *alloc, VkDeviceMemory *mem)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_AllocateMemory)
        return VK_ERROR_INITIALIZATION_FAILED;

    /* MALI_COMPAT_MEM_PAD_KB: hidden tail padding. On Windows, small GPU over-reads
     * past the end of a buffer hit neighbouring VRAM; on Mali every VkDeviceMemory
     * is mapped separately and the next page is unmapped -> GPU page fault ->
     * VK_ERROR_DEVICE_LOST. Not applied to dedicated / imported / exported memory
     * (their size must match exactly). */
    static long pad_kb = -1;
    if (pad_kb < 0) {
        const char *e = getenv("MALI_COMPAT_MEM_PAD_KB");
        pad_kb = (e && atol(e) > 0) ? atol(e) : 0;
        if (pad_kb)
            fprintf(stderr, "mali-compat: hidden %ld KiB tail padding on VkDeviceMemory allocations\n", pad_kb);
    }
    VkMemoryAllocateInfo pai = *ai;
    if (pad_kb) {
        int padok = 1;
        for (const VkBaseInStructure *c = (const VkBaseInStructure *)ai->pNext; c; c = c->pNext) {
            if (c->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO ||
                c->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR ||
                c->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT ||
                c->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO)
                padok = 0;
        }
        if (padok)
            pai.allocationSize += (VkDeviceSize)pad_kb << 10;
    }
    VkResult r = de->next_AllocateMemory(device, &pai, alloc, mem);
    if (r != VK_SUCCESS && pai.allocationSize != ai->allocationSize)
        r = de->next_AllocateMemory(device, ai, alloc, mem);   /* retry unpadded */
    if (r != VK_SUCCESS)
        return r;
    MemInfo *mi = (MemInfo *)calloc(1, sizeof(*mi));
    if (!mi)
        return r;
    mi->size = pai.allocationSize;
    mi->t_alloc = fr_now();
    for (const VkBaseInStructure *c = (const VkBaseInStructure *)ai->pNext; c; c = c->pNext)
        if (c->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO)
            mi->dedicated = 1;
    {
        int64_t t = __atomic_add_fetch(&g_mem_app, (int64_t)mi->size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_mem_app_count, 1, __ATOMIC_RELAXED);
        if (mi->dedicated)
            __atomic_add_fetch(&g_mem_dedicated, (int64_t)mi->size, __ATOMIC_RELAXED);
        if (t > g_mem_app_peak)
            g_mem_app_peak = t;
        mem_report("alloc");
    }
    if (ai->memoryTypeIndex < de->memprops.memoryTypeCount)
        mi->host_visible = (de->memprops.memoryTypes[ai->memoryTypeIndex].propertyFlags &
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const VkBaseInStructure *cur = (const VkBaseInStructure *)ai->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
            mi->mapped = ((const VkImportMemoryHostPointerInfoEXT *)cur)->pHostPointer;
            mi->map_offset = 0;
            mi->host_visible = 1;
        }
        cur = cur->pNext;
    }
    pthread_mutex_lock(&g_bc_lock);
    u64map_put(&g_mems, HKEY(*mem), mi);
    pthread_mutex_unlock(&g_bc_lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkFreeMemory(
    VkDevice device, VkDeviceMemory mem, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (mem) {
        pthread_mutex_lock(&g_bc_lock);
        MemInfo *mi = (MemInfo *)u64map_del(&g_mems, HKEY(mem));
        if (mi) freed_note(0, mi->va, mi->size, mi->t_alloc);
        pthread_mutex_unlock(&g_bc_lock);
        if (mi) {
            __atomic_sub_fetch(&g_mem_app, (int64_t)mi->size, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&g_mem_app_count, 1, __ATOMIC_RELAXED);
            if (mi->dedicated)
                __atomic_sub_fetch(&g_mem_dedicated, (int64_t)mi->size, __ATOMIC_RELAXED);
            mem_report("free");
        }
        free(mi);
    }
    if (de && de->next_FreeMemory)
        defer_or_free_memory(de, device, mem, alloc);
}

static void mem_set_mapping(VkDeviceMemory mem, void *ptr, VkDeviceSize offset)
{
    pthread_mutex_lock(&g_bc_lock);
    MemInfo *mi = (MemInfo *)u64map_get(&g_mems, HKEY(mem));
    if (mi) {
        mi->mapped = ptr;
        mi->map_offset = offset;
    }
    pthread_mutex_unlock(&g_bc_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkMapMemory(
    VkDevice device, VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size,
    VkMemoryMapFlags flags, void **pp)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_MapMemory)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_MapMemory(device, mem, offset, size, flags, pp);
    if (r == VK_SUCCESS)
        mem_set_mapping(mem, *pp, offset);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkUnmapMemory(VkDevice device, VkDeviceMemory mem)
{
    DeviceEntry *de = get_device_entry(device);
    mem_set_mapping(mem, NULL, 0);
    if (de && de->next_UnmapMemory)
        de->next_UnmapMemory(device, mem);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkMapMemory2(
    VkDevice device, const VkMemoryMapInfo *info, void **pp)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_MapMemory2)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_MapMemory2(device, info, pp);
    if (r == VK_SUCCESS)
        mem_set_mapping(info->memory, *pp, info->offset);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkUnmapMemory2(
    VkDevice device, const VkMemoryUnmapInfo *info)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_UnmapMemory2)
        return VK_ERROR_INITIALIZATION_FAILED;
    mem_set_mapping(info->memory, NULL, 0);
    return de->next_UnmapMemory2(device, info);
}

static void buf_set_binding(VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    BufInfo *bi = (BufInfo *)calloc(1, sizeof(*bi));   /* va/size must start at 0: fault report trusts them */
    if (!bi)
        return;
    bi->mem = mem;
    bi->offset = off;
    pthread_mutex_lock(&g_bc_lock);
    free(u64map_del(&g_bufs, HKEY(buf)));
    u64map_put(&g_bufs, HKEY(buf), bi);
    pthread_mutex_unlock(&g_bc_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkBindBufferMemory(
    VkDevice device, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_BindBufferMemory)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_BindBufferMemory(device, buf, mem, off);
    if (r == VK_SUCCESS)
        buf_set_binding(buf, mem, off);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkBindBufferMemory2(
    VkDevice device, uint32_t count, const VkBindBufferMemoryInfo *infos)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_BindBufferMemory2)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_BindBufferMemory2(device, count, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++)
            buf_set_binding(infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyBuffer(
    VkDevice device, VkBuffer buf, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (buf) {
        pthread_mutex_lock(&g_bc_lock);
        BufInfo *bi = (BufInfo *)u64map_del(&g_bufs, HKEY(buf));
        if (bi && bi->va) {
            MemInfo *m = (MemInfo *)u64map_get(&g_mems, HKEY(bi->mem));
            freed_note(1, bi->va, m && m->size > bi->offset ? m->size - bi->offset : 0, m ? m->t_alloc : 0);
        }
        pthread_mutex_unlock(&g_bc_lock);
        free(bi);
    }
    if (de && de->next_DestroyBuffer)
        defer_or_destroy_buffer(de, device, buf, alloc);
}

/* ---- device: command buffer lifetime ---- */

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cbs)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_AllocateCommandBuffers)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = de->next_AllocateCommandBuffers(device, ai, cbs);
    if (r == VK_SUCCESS) {
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
            CmdRec *rec = cmdrec_get(cbs[i], 1, de);
            if (rec) {
                cmdrec_reset(rec);
                rec->pool = ai->commandPool;
                rec->de = de;
            }
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cbs)
{
    DeviceEntry *de = get_device_entry(device);
    for (uint32_t i = 0; i < count; i++)
        if (cbs[i]) {
            cmdrec_destroy(cbs[i]);
            trace_cb_free(cbs[i]);
            rebind_cb_free(cbs[i]);
        }
    if (de && de->next_FreeCommandBuffers)
        de->next_FreeCommandBuffers(device, pool, count, cbs);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkBeginCommandBuffer(
    VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_BeginCommandBuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    CmdRec *r = cmdrec_get(cb, 0, de);
    if (r)
        cmdrec_reset(r);
    trace_cb_begin(cb);
    rebind_cb_begin(cb);
    return de->next_BeginCommandBuffer(cb, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkResetCommandBuffer(
    VkCommandBuffer cb, VkCommandBufferResetFlags flags)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_ResetCommandBuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    CmdRec *r = cmdrec_get(cb, 0, de);
    if (r)
        cmdrec_reset(r);
    return de->next_ResetCommandBuffer(cb, flags);
}

static VKAPI_ATTR VkResult VKAPI_CALL compat_vkResetCommandPool(
    VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->next_ResetCommandPool)
        return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t n = 0;
    CmdRec **arr = cmdrecs_of_pool(pool, &n);
    for (uint32_t i = 0; i < n; i++)
        cmdrec_reset(arr[i]);
    free(arr);
    return de->next_ResetCommandPool(device, pool, flags);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkDestroyCommandPool(
    VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (pool) {
        uint32_t n = 0;
        CmdRec **arr = cmdrecs_of_pool(pool, &n);
        for (uint32_t i = 0; i < n; i++)
            cmdrec_destroy(arr[i]->cb);
        free(arr);
    }
    if (de && de->next_DestroyCommandPool)
        de->next_DestroyCommandPool(device, pool, alloc);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdExecuteCommands(
    VkCommandBuffer cb, uint32_t count, const VkCommandBuffer *secondaries)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdExecuteCommands)
        return;
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (r) {
        for (uint32_t i = 0; i < count; i++) {
            if (r->nchildren == r->cap_children) {
                uint32_t nc = r->cap_children ? r->cap_children * 2 : 8;
                VkCommandBuffer *p = (VkCommandBuffer *)realloc(r->children, nc * sizeof(VkCommandBuffer));
                if (!p)
                    break;
                r->children = p;
                r->cap_children = nc;
            }
            r->children[r->nchildren++] = secondaries[i];
        }
    }
    de->next_CmdExecuteCommands(cb, count, secondaries);
}

/* ---- device: copies ---- */

static int bc_record_region(CmdRec *r, VkBuffer src, const EmuImage *e,
                            VkDeviceSize bufferOffset, uint32_t rowLength, uint32_t imageHeight,
                            VkExtent3D extent, uint32_t layerCount,
                            VkBuffer *out_buf, VkDeviceSize *out_off)
{
    if (r->njobs == r->cap_jobs) {
        uint32_t nc = r->cap_jobs ? r->cap_jobs * 2 : 16;
        BcJob *p = (BcJob *)realloc(r->jobs, nc * sizeof(BcJob));
        if (!p)
            return 0;
        r->jobs = p;
        r->cap_jobs = nc;
    }
    if (layerCount == VK_REMAINING_ARRAY_LAYERS)
        layerCount = 1;
    VkDeviceSize sz = e->info.etc
        ? (VkDeviceSize)((extent.width + 3) / 4) * ((extent.height + 3) / 4) * extent.depth * layerCount * e->info.etc_bytes
        : (VkDeviceSize)extent.width * extent.height * extent.depth * layerCount * e->info.texel_bytes;
    uint8_t *ptr;
    if (!stage_alloc(r, sz, out_buf, out_off, &ptr))
        return 0;
    BcJob *j = &r->jobs[r->njobs++];
    j->src = src;
    j->src_offset = bufferOffset;
    j->row_len = rowLength ? rowLength : extent.width;
    j->img_height = imageHeight ? imageHeight : extent.height;
    j->extent = extent;
    j->layers = layerCount;
    j->info = e->info;
    j->dst = ptr;
    return 1;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyBufferToImage(
    VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout,
    uint32_t count, const VkBufferImageCopy *regions)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyBufferToImage)
        return;
    EmuImage e;
    if (!emu_image_lookup(dst, &e)) {
        de->next_CmdCopyBufferToImage(cb, src, dst, layout, count, regions);
        return;
    }
    CmdRec *r = cmdrec_get(cb, 1, de);
    for (uint32_t i = 0; i < count; i++) {
        VkBufferImageCopy reg = regions[i];
        VkBuffer sb;
        VkDeviceSize so;
        if (!r || !bc_record_region(r, src, &e, reg.bufferOffset, reg.bufferRowLength,
                                    reg.bufferImageHeight, reg.imageExtent,
                                    reg.imageSubresource.layerCount, &sb, &so)) {
            BC_LOG_ONCE(l_rec, "BC emu: failed to record decode job (copy left as-is)\n");
            de->next_CmdCopyBufferToImage(cb, src, dst, layout, 1, &regions[i]);
            continue;
        }
        reg.bufferOffset = so;
        reg.bufferRowLength = 0;
        reg.bufferImageHeight = 0;
        de->next_CmdCopyBufferToImage(cb, sb, dst, layout, 1, &reg);
    }
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyBufferToImage2(
    VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyBufferToImage2)
        return;
    EmuImage e;
    if (!emu_image_lookup(info->dstImage, &e)) {
        de->next_CmdCopyBufferToImage2(cb, info);
        return;
    }
    CmdRec *r = cmdrec_get(cb, 1, de);
    for (uint32_t i = 0; i < info->regionCount; i++) {
        VkBufferImageCopy2 reg = info->pRegions[i];
        VkCopyBufferToImageInfo2 ni = *info;
        VkBuffer sb;
        VkDeviceSize so;
        ni.regionCount = 1;
        if (!r || !bc_record_region(r, info->srcBuffer, &e, reg.bufferOffset, reg.bufferRowLength,
                                    reg.bufferImageHeight, reg.imageExtent,
                                    reg.imageSubresource.layerCount, &sb, &so)) {
            BC_LOG_ONCE(l_rec2, "BC emu: failed to record decode job (copy2 left as-is)\n");
            ni.pRegions = &info->pRegions[i];
            de->next_CmdCopyBufferToImage2(cb, &ni);
            continue;
        }
        reg.bufferOffset = so;
        reg.bufferRowLength = 0;
        reg.bufferImageHeight = 0;
        ni.srcBuffer = sb;
        ni.pRegions = &reg;
        de->next_CmdCopyBufferToImage2(cb, &ni);
    }
}

static void bc_check_image_copy(VkImage src, VkImage dst)
{
    EmuImage a, b;
    int ea = emu_image_lookup(src, &a), eb = emu_image_lookup(dst, &b);
    if (ea != eb)
        BC_LOG_ONCE(l_cpy, "BC emu: copy between BC and non-BC image (unsupported, result wrong)\n");
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyImage(
    VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl,
    uint32_t count, const VkImageCopy *regions)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyImage)
        return;
    bc_check_image_copy(src, dst);
    de->next_CmdCopyImage(cb, src, sl, dst, dl, count, regions);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyImage2)
        return;
    bc_check_image_copy(info->srcImage, info->dstImage);
    de->next_CmdCopyImage2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyImageToBuffer(
    VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, uint32_t count,
    const VkBufferImageCopy *regions)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyImageToBuffer)
        return;
    if (emu_image_lookup(src, NULL))
        BC_LOG_ONCE(l_rb, "BC emu: readback of BC image returns decoded texels (unsupported)\n");
    de->next_CmdCopyImageToBuffer(cb, src, sl, dst, count, regions);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdCopyImageToBuffer2(
    VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *info)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdCopyImageToBuffer2)
        return;
    if (emu_image_lookup(info->srcImage, NULL))
        BC_LOG_ONCE(l_rb2, "BC emu: readback of BC image returns decoded texels (unsupported)\n");
    de->next_CmdCopyImageToBuffer2(cb, info);
}

/* ---- decode at submit ---- */

static uint64_t g_bc_decoded_bytes = 0, g_bc_jobs = 0;  /* decoded_bytes now counts texels */
static double g_bc_decode_secs = 0;

/* Byte offset of block row r (flattened over slices: r = slice * bh + by) in the BC source. */
static size_t bc_src_row_off(const BcJob *j, uint32_t r)
{
    uint32_t bpr = (j->row_len + 3) / 4, rows = (j->img_height + 3) / 4;
    uint32_t bh = (j->extent.height + 3) / 4;
    size_t row_pitch = (size_t)bpr * j->info.block_bytes;
    return (size_t)(r / bh) * rows * row_pitch + (size_t)(r % bh) * row_pitch;
}

static uint32_t bc_job_rows(const BcJob *j)
{
    return ((j->extent.height + 3) / 4) * j->extent.depth * j->layers;
}

/* Transcodes block rows [r0, r1) of job j. src points at block row r0 of the source. */
static void bc_transcode_job(const BcJob *j, const uint8_t *src, uint32_t r0, uint32_t r1)
{
    const BcInfo *bi = &j->info;
    uint32_t bpr = (j->row_len + 3) / 4;
    size_t row_pitch = (size_t)bpr * bi->block_bytes;
    uint32_t bw = (j->extent.width + 3) / 4, bh = (j->extent.height + 3) / 4;
    size_t sw = (size_t)bw * 4;                        /* strip width in pixels */
    uint32_t *strip = (uint32_t *)malloc(sw * 4 * sizeof(uint32_t));
    if (!strip)
        return;
    uint8_t tmp[4 * 4 * 4];
    const size_t base_off = bc_src_row_off(j, r0);
    (void)bh;
    {
        for (uint32_t r = r0; r < r1; r++) {
            const uint8_t *sl = src + (bc_src_row_off(j, r) - base_off);
            const uint32_t by = 0;   /* sl already points at the block row */
            uint8_t *out = j->dst + (size_t)r * bw * bi->etc_bytes;
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t *blk = sl + (size_t)by * row_pitch + (size_t)bx * bi->block_bytes;
                uint32_t *d = strip + (size_t)bx * 4;        /* top-left of this 4x4 in the strip */
                switch (bi->kind) {
                case BCK_BC1: bcdec_bc1(blk, d, (int)(sw * 4)); break;
                case BCK_BC2: bcdec_bc2(blk, d, (int)(sw * 4)); break;
                case BCK_BC3: bcdec_bc3(blk, d, (int)(sw * 4)); break;
                case BCK_BC7: bcdec_bc7(blk, d, (int)(sw * 4)); break;
                case BCK_BC4:
                    bcdec_bc4(blk, tmp, 4, 0);
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            uint32_t v = tmp[y * 4 + x];
                            d[(size_t)y * sw + x] = v | (v << 8) | (v << 16) | 0xFF000000u;
                        }
                    break;
                case BCK_BC5:
                    bcdec_bc5(blk, tmp, 8, 0);
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            uint32_t r = tmp[y * 8 + x * 2], g = tmp[y * 8 + x * 2 + 1];
                            d[(size_t)y * sw + x] = (r << 16) | (g << 8) | 0xFF000000u;   /* etcpak: BGRA */
                        }
                    break;
                default: break;
                }
            }
            uint64_t *o64 = (uint64_t *)out;
            if (bi->etc == ETC_RGB || bi->etc == ETC_RGBA) {
                /* bcdec writes RGBA bytes; etcpak expects BGRA */
                for (size_t k = 0; k < sw * 4; k++) {
                    uint32_t v = strip[k];
                    strip[k] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
                }
            }
            switch (bi->etc) {
            case ETC_RGB:  etcw_etc2_rgb(strip, o64, bw, sw); break;
            case ETC_RGBA: etcw_etc2_rgba(strip, o64, bw, sw); break;
            case ETC_R:    etcw_eac_r(strip, o64, bw, sw); break;
            case ETC_RG:   etcw_eac_rg(strip, o64, bw, sw); break;
            default: break;
            }
        }
    }
    free(strip);
}

/* Decodes (or transcodes) block rows [r0, r1) of job j; src points at block row r0. */
static void bc_decode_job(const BcJob *j, const uint8_t *src, uint32_t r0, uint32_t r1)
{
    if (j->info.etc) {
        bc_transcode_job(j, src, r0, r1);
        return;
    }
    const BcInfo *bi = &j->info;
    uint32_t w = j->extent.width, h = j->extent.height;
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    uint32_t tb = bi->texel_bytes;
    size_t dst_row = (size_t)w * tb, dst_slice = dst_row * h;
    uint8_t tmp[4 * 4 * 8];
    uint16_t tmp6[4 * 4 * 3];
    const size_t base_off = bc_src_row_off(j, r0);

    for (uint32_t r = r0; r < r1; r++) {
        const uint32_t s = r / bh, by = r % bh;
        const uint8_t *rowp = src + (bc_src_row_off(j, r) - base_off);
        uint8_t *dsl = j->dst + (size_t)s * dst_slice;
        {
            for (uint32_t bx = 0; bx < bw; bx++) {
                const uint8_t *blk = rowp + (size_t)bx * bi->block_bytes;
                int pitch = 4 * (int)tb;
                switch (bi->kind) {
                case BCK_BC1: bcdec_bc1(blk, tmp, pitch); break;
                case BCK_BC2: bcdec_bc2(blk, tmp, pitch); break;
                case BCK_BC3: bcdec_bc3(blk, tmp, pitch); break;
                case BCK_BC4: bcdec_bc4(blk, tmp, pitch, bi->is_signed); break;
                case BCK_BC5: bcdec_bc5(blk, tmp, pitch, bi->is_signed); break;
                case BCK_BC7: bcdec_bc7(blk, tmp, pitch); break;
                case BCK_BC6H: {
                    bcdec_bc6h_half(blk, tmp6, 4 * 3, bi->is_signed);
                    uint16_t *o = (uint16_t *)tmp;
                    for (int t = 0; t < 16; t++) {
                        o[t * 4 + 0] = tmp6[t * 3 + 0];
                        o[t * 4 + 1] = tmp6[t * 3 + 1];
                        o[t * 4 + 2] = tmp6[t * 3 + 2];
                        o[t * 4 + 3] = 0x3C00; /* 1.0 */
                    }
                } break;
                }
                uint32_t x0 = bx * 4, y0 = by * 4;
                uint32_t cw = (w - x0) < 4 ? (w - x0) : 4;
                uint32_t ch = (h - y0) < 4 ? (h - y0) : 4;
                for (uint32_t yy = 0; yy < ch; yy++)
                    memcpy(dsl + (size_t)(y0 + yy) * dst_row + (size_t)x0 * tb,
                           tmp + (size_t)yy * 4 * tb, (size_t)cw * tb);
            }
        }
    }
}

/* Work collected from all command buffers of one vkQueueSubmit, decoded in parallel. */
typedef struct { const BcJob *j; const uint8_t *src; uint32_t r0, r1; } BcWork;   /* src = block row r0 */
typedef struct { VkDeviceMemory mem; uint8_t *ptr; } BcTmpMap;
typedef struct {
    BcWork *w; uint32_t n, cap;
    BcTmpMap *tm; uint32_t ntm, captm;
    uint64_t texels;
    uint32_t next;            /* atomic work index */
} BcWorkList;

/* Big textures are split into bands of BC_BAND_ROWS block rows so all worker threads share
 * them: before, one 4096^2 texture was converted by a single thread while the others idled
 * (in-game stalls of 400 ms for 12 jobs). MALI_COMPAT_BC_BAND_ROWS=0 = one item per texture. */
static uint32_t bc_band_rows(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_BC_BAND_ROWS");
        v = e ? atoi(e) : 16;
        if (v < 0) v = 0;
    }
    return (uint32_t)v;
}

static int wl_push(BcWorkList *wl, const BcJob *j, const uint8_t *src)
{
    uint32_t rows = bc_job_rows(j), band = bc_band_rows();
    if (!band || band > rows)
        band = rows;
    for (uint32_t r0 = 0; r0 < rows; r0 += band) {
        if (wl->n == wl->cap) {
            uint32_t nc = wl->cap ? wl->cap * 2 : 64;
            BcWork *p = (BcWork *)realloc(wl->w, nc * sizeof(BcWork));
            if (!p) return 0;
            wl->w = p; wl->cap = nc;
        }
        uint32_t r1 = r0 + band < rows ? r0 + band : rows;
        wl->w[wl->n].j = j;
        wl->w[wl->n].src = src + bc_src_row_off(j, r0);
        wl->w[wl->n].r0 = r0;
        wl->w[wl->n].r1 = r1;
        wl->n++;
    }
    wl->texels += (uint64_t)j->extent.width * j->extent.height * j->extent.depth * j->layers;
    return 1;
}

static uint8_t *wl_tmp_map(BcWorkList *wl, DeviceEntry *de, VkDeviceMemory mem)
{
    for (uint32_t i = 0; i < wl->ntm; i++)
        if (wl->tm[i].mem == mem)
            return wl->tm[i].ptr;          /* never map the same memory twice */
    void *p = NULL;
    if (de->next_MapMemory(de->device, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)
        return NULL;
    if (wl->ntm == wl->captm) {
        uint32_t nc = wl->captm ? wl->captm * 2 : 8;
        BcTmpMap *q = (BcTmpMap *)realloc(wl->tm, nc * sizeof(BcTmpMap));
        if (!q) { de->next_UnmapMemory(de->device, mem); return NULL; }
        wl->tm = q; wl->captm = nc;
    }
    wl->tm[wl->ntm].mem = mem;
    wl->tm[wl->ntm].ptr = (uint8_t *)p;
    wl->ntm++;
    return (uint8_t *)p;
}

static void bc_collect_cb(DeviceEntry *de, VkCommandBuffer cb, int depth, BcWorkList *wl)
{
    if (depth > 4)
        return;
    pthread_mutex_lock(&g_bc_lock);
    CmdRec *r = (CmdRec *)u64map_get(&g_cmds, HKEY(cb));
    pthread_mutex_unlock(&g_bc_lock);
    if (!r)
        return;

    for (uint32_t i = 0; i < r->njobs; i++) {
        BcJob *j = &r->jobs[i];
        pthread_mutex_lock(&g_bc_lock);
        BufInfo *b = (BufInfo *)u64map_get(&g_bufs, HKEY(j->src));
        BufInfo bcopy = b ? *b : (BufInfo){0};
        MemInfo *m = b ? (MemInfo *)u64map_get(&g_mems, HKEY(bcopy.mem)) : NULL;
        MemInfo mcopy = m ? *m : (MemInfo){0};
        pthread_mutex_unlock(&g_bc_lock);
        if (!b || !m || !mcopy.host_visible) {
            BC_LOG_ONCE(l_nohv, "BC emu: source buffer not host visible / unknown -> texture left black\n");
            continue;
        }
        uint32_t bpr = (j->row_len + 3) / 4, rows = (j->img_height + 3) / 4;
        VkDeviceSize need = (VkDeviceSize)bpr * j->info.block_bytes * rows *
                            j->extent.depth * j->layers;
        VkDeviceSize abs_off = bcopy.offset + j->src_offset;
        if (abs_off + need > mcopy.size) {
            BC_LOG_ONCE(l_oob, "BC emu: source range out of memory bounds -> skipped\n");
            continue;
        }
        const uint8_t *base;
        if (mcopy.mapped && abs_off >= mcopy.map_offset) {
            base = (const uint8_t *)mcopy.mapped + (abs_off - mcopy.map_offset);
        } else {
            uint8_t *p = wl_tmp_map(wl, de, bcopy.mem);
            if (!p) {
                BC_LOG_ONCE(l_map, "BC emu: could not map source memory -> skipped\n");
                continue;
            }
            base = p + abs_off;
        }
        wl_push(wl, j, base);
    }
    for (uint32_t i = 0; i < r->nchildren; i++)
        bc_collect_cb(de, r->children[i], depth + 1, wl);
}

/* The BC source usually lives in the app's upload heap = libmali HOST_COHERENT memory, which
 * the CPU maps UNCACHED: decoding 8/16-byte blocks straight from it is ~25x slower than from
 * RAM (benchmarks: BC3 2048^2 decode 80 ms vs 3 ms, full ETC2 transcode 121 ms vs 43 ms).
 * One sequential memcpy of the job's source into a cached per-thread buffer first brings it
 * back to ~46 ms. MALI_COMPAT_BC_SRC_COPY=0 decodes in place (old behaviour). */
static int bc_src_copy_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_BC_SRC_COPY");
        v = !(e && e[0] == '0');
    }
    return v;
}

static void *bc_worker(void *arg)
{
    BcWorkList *wl = (BcWorkList *)arg;
    uint8_t *buf = NULL;
    size_t cap = 0;
    for (;;) {
        uint32_t k = __atomic_fetch_add(&wl->next, 1, __ATOMIC_RELAXED);
        if (k >= wl->n)
            break;
        const BcJob *j = wl->w[k].j;
        const uint8_t *src = wl->w[k].src;
        const uint32_t r0 = wl->w[k].r0, r1 = wl->w[k].r1;
        if (bc_src_copy_enabled()) {
            size_t need = bc_src_row_off(j, r1 - 1) - bc_src_row_off(j, r0) +
                          (size_t)((j->row_len + 3) / 4) * j->info.block_bytes;
            if (need > cap) {
                uint8_t *nb = (uint8_t *)realloc(buf, need);
                if (nb) { buf = nb; cap = need; }
            }
            if (need <= cap) {
                memcpy(buf, src, need);
                src = buf;
            }
        }
        bc_decode_job(j, src, r0, r1);
    }
    free(buf);   /* workers live for one submit only */
    return NULL;
}

static int bc_threads(void)
{
    static int v = 0;
    if (!v) {
        const char *e = getenv("MALI_COMPAT_BC_THREADS");
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        v = (e && atoi(e) > 0) ? atoi(e) : (ncpu > 2 ? (int)(ncpu - 2) : 1);
        if (v > 16) v = 16;
    }
    return v;
}

static void bc_run_worklist(DeviceEntry *de, BcWorkList *wl)
{
    if (!wl->n)
        goto done;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int nt = bc_threads();
    if (nt > (int)wl->n) nt = (int)wl->n;
    if (wl->texels < (256u * 1024u) || nt <= 1) {
        bc_worker(wl);
    } else {
        pthread_t th[16];
        int started = 0;
        for (int t = 1; t < nt; t++)
            if (pthread_create(&th[started], NULL, bc_worker, wl) == 0)
                started++;
        bc_worker(wl);                          /* submitting thread helps too */
        for (int t = 0; t < started; t++)
            pthread_join(th[t], NULL);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    {   /* always-on stall log: a submit blocked > 30 ms by BC work is a visible hitch */
        double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) * 1e-6;
        if (ms > 30.0) {
            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);
            fprintf(stderr, "mali-compat: BC STALL %02d:%02d:%02d %.0f ms, %u jobs, %.1f Mtexels, %d threads\n",
                    tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms, wl->n, wl->texels / 1e6, nt);
        }
    }
    g_bc_jobs += wl->n;
    g_bc_decoded_bytes += wl->texels;
    g_bc_decode_secs += (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (debug_enabled()) {
        static uint64_t last_report = 0;
        if (g_bc_jobs - last_report >= 256) {
            last_report = g_bc_jobs;
            fprintf(stderr, "mali-compat: BC emu: %llu jobs, %.1f Mtexels, %.2f s wall (%d threads)\n",
                    (unsigned long long)g_bc_jobs, g_bc_decoded_bytes / 1e6, g_bc_decode_secs, bc_threads());
        }
    }
done:
    for (uint32_t i = 0; i < wl->ntm; i++)
        de->next_UnmapMemory(de->device, wl->tm[i].mem);
    free(wl->w);
    free(wl->tm);
}

static void bc_process_submit(DeviceEntry *de, uint32_t n, const VkSubmitInfo *s)
{
    if (!emu_bc_enabled() || !s)
        return;
    BcWorkList wl;
    memset(&wl, 0, sizeof(wl));
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < s[i].commandBufferCount; c++)
            bc_collect_cb(de, s[i].pCommandBuffers[c], 0, &wl);
    bc_run_worklist(de, &wl);
}

static void bc_process_submit2(DeviceEntry *de, uint32_t n, const VkSubmitInfo2 *s)
{
    if (!emu_bc_enabled() || !s)
        return;
    BcWorkList wl;
    memset(&wl, 0, sizeof(wl));
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < s[i].commandBufferInfoCount; c++)
            bc_collect_cb(de, s[i].pCommandBufferInfos[c].commandBuffer, 0, &wl);
    bc_run_worklist(de, &wl);
}

/* ---- draw diagnostics ---- */
static int draws_debug(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_COMPAT_DEBUG_DRAWS"); v = (e && e[0] == '1');
        if (v) fprintf(stderr, "mali-compat: DRAW DIAGNOSTICS enabled -> /tmp/mali-compat-draws.log (slow)\n"); }
    return v;
}

static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char *fmt, ...)
{
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static int lines = 0;
    pthread_mutex_lock(&lk);
    if (lines < 4000) {
        FILE *f = fopen("/tmp/mali-compat-draws.log", "a");
        if (f) {
            time_t now = time(NULL); struct tm t; localtime_r(&now, &t);
            fprintf(f, "%02d:%02d:%02d ", t.tm_hour, t.tm_min, t.tm_sec);
            va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
            fclose(f);
            lines++;
        }
    }
    pthread_mutex_unlock(&lk);
}

static void ind_push(VkCommandBuffer cb, DeviceEntry *de, IndRec rec)
{
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (!r) return;
    if (r->nind == r->cap_ind) {
        uint32_t nc = r->cap_ind ? r->cap_ind * 2 : 32;
        IndRec *q = (IndRec *)realloc(r->ind, nc * sizeof(IndRec));
        if (!q) return;
        r->ind = q; r->cap_ind = nc;
    }
    r->ind[r->nind++] = rec;
}

static void direct_check(const char *what, uint64_t count, uint64_t inst)
{
    if (count * inst > 20000000ull)
        dlog("DIRECT %s count=%llu instances=%llu (= %llu verts)\n", what,
             (unsigned long long)count, (unsigned long long)inst, (unsigned long long)(count * inst));
}

static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{ DeviceEntry *de = get_device_entry(cb); direct_check("Draw", vc, ic); de->next_CmdDraw(cb, vc, ic, fv, fi); }
static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{ DeviceEntry *de = get_device_entry(cb); direct_check("DrawIndexed", xc, ic); de->next_CmdDrawIndexed(cb, xc, ic, fx, vo, fi); }
static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{ DeviceEntry *de = get_device_entry(cb); ind_push(cb, de, (IndRec){b, o, st ? st : 16, n, VK_NULL_HANDLE, 0, 0}); de->next_CmdDrawIndirect(cb, b, o, n, st); }
static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{ DeviceEntry *de = get_device_entry(cb); ind_push(cb, de, (IndRec){b, o, st ? st : 20, n, VK_NULL_HANDLE, 0, 1}); de->next_CmdDrawIndexedIndirect(cb, b, o, n, st); }
static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co, uint32_t mx, uint32_t st)
{ DeviceEntry *de = get_device_entry(cb); ind_push(cb, de, (IndRec){b, o, st ? st : 16, mx, c, co, 0}); de->next_CmdDrawIndirectCount(cb, b, o, c, co, mx, st); }
static VKAPI_ATTR void VKAPI_CALL dbg_vkCmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co, uint32_t mx, uint32_t st)
{ DeviceEntry *de = get_device_entry(cb); ind_push(cb, de, (IndRec){b, o, st ? st : 20, mx, c, co, 1}); de->next_CmdDrawIndexedIndirectCount(cb, b, o, c, co, mx, st); }
/* ---- Attachment-less render passes (MALI_COMPAT_CLAMP_NOATT=1) ----
 * D3D12 UAV-only rasterization has no render target; vkd3d-proton then uses
 * renderArea = maxFramebufferWidth x Height (65536x65536) and layerCount =
 * maxFramebufferLayers (256). libmali's tiler cannot handle that: measured
 * 65536^2 x 256 (or 8192^2 x 256, 65536^2 x 16) -> VK_ERROR_DEVICE_LOST / GPU OoM,
 * while 4096^2 x 256 and 65536^2 x 1 work. We clamp the area to the largest
 * viewport seen so far (>= 512, <= 16384) and the layers so area x layers <= 2^30. */
static int clamp_noatt_enabled(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("MALI_COMPAT_CLAMP_NOATT"); v = (e && e[0] == '1'); }
    return v;
}
static uint32_t g_vp_max_w = 0, g_vp_max_h = 0;

static void noatt_on_viewports(VkCommandBuffer cb, uint32_t n, const VkViewport *vps)
{
    if (!clamp_noatt_enabled() || !vps)
        return;
    for (uint32_t i = 0; i < n; i++) {
        float xr = vps[i].x + vps[i].width, yb = vps[i].y + (vps[i].height < 0 ? 0 : vps[i].height);
        float yt = vps[i].height < 0 ? vps[i].y : yb;   /* negative-height viewports */
        uint32_t w = xr > 0 ? (uint32_t)(xr + 0.999f) : 0, h = (uint32_t)((yt > yb ? yt : yb) + 0.999f);
        if (w > g_vp_max_w && w <= 16384) g_vp_max_w = w;
        if (h > g_vp_max_h && h <= 16384) g_vp_max_h = h;
        pthread_mutex_lock(&g_bc_lock);
        CmdRec *r = (CmdRec *)u64map_get(&g_cmds, HKEY(cb));
        int bad = r && r->in_noatt && (w > r->noatt_w || h > r->noatt_h);
        uint32_t cw = r ? r->noatt_w : 0, ch = r ? r->noatt_h : 0;
        pthread_mutex_unlock(&g_bc_lock);
        if (bad) {
            static int warned = 0;
            if (warned++ < 8)
                fprintf(stderr, "mali-compat: WARNING viewport %ux%u exceeds clamped attachment-less area %ux%u\n",
                        w, h, cw, ch);
        }
    }
}

static uint32_t pow2_ceil(uint32_t v) { uint32_t p = 1; while (p < v && p < (1u << 30)) p <<= 1; return p; }

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    DeviceEntry *de = get_device_entry(cb);
    int noatt = 1;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++)
        if (ri->pColorAttachments && ri->pColorAttachments[i].imageView) noatt = 0;
    if ((ri->pDepthAttachment && ri->pDepthAttachment->imageView) ||
        (ri->pStencilAttachment && ri->pStencilAttachment->imageView))
        noatt = 0;

    if (draws_debug() && (ri->layerCount > 1 || ri->viewMask || noatt))
        dlog("BeginRendering layers=%u viewMask=0x%x area=%ux%u colors=%u noatt=%d\n", ri->layerCount, ri->viewMask,
             ri->renderArea.extent.width, ri->renderArea.extent.height, ri->colorAttachmentCount, noatt);

    if (!clamp_noatt_enabled() || !noatt) {
        de->next_CmdBeginRendering(cb, ri);
        return;
    }
    VkRenderingInfo m = *ri;
    uint32_t bw = pow2_ceil(g_vp_max_w > 512 ? g_vp_max_w : 512), bh = pow2_ceil(g_vp_max_h > 512 ? g_vp_max_h : 512);
    if (bw > 16384) bw = 16384;
    if (bh > 16384) bh = 16384;
    if (m.renderArea.extent.width > bw) m.renderArea.extent.width = bw;
    if (m.renderArea.extent.height > bh) m.renderArea.extent.height = bh;
    uint64_t area = (uint64_t)(m.renderArea.offset.x + m.renderArea.extent.width) *
                    (uint64_t)(m.renderArea.offset.y + m.renderArea.extent.height);
    if (!m.viewMask && area) {
        uint64_t maxl = (1ull << 30) / area;
        if (maxl < 1) maxl = 1;
        if (m.layerCount > maxl) m.layerCount = (uint32_t)maxl;
    }
    if (m.renderArea.extent.width != ri->renderArea.extent.width || m.layerCount != ri->layerCount) {
        static int logged = 0;
        if (logged++ < 4)
            fprintf(stderr, "mali-compat: attachment-less render pass clamped: %ux%u x%u layers -> %ux%u x%u\n",
                    ri->renderArea.extent.width, ri->renderArea.extent.height, ri->layerCount,
                    m.renderArea.extent.width, m.renderArea.extent.height, m.layerCount);
    }
    CmdRec *r = cmdrec_get(cb, 1, de);
    if (r) { r->in_noatt = 1; r->noatt_w = m.renderArea.offset.x + m.renderArea.extent.width;
             r->noatt_h = m.renderArea.offset.y + m.renderArea.extent.height; }
    de->next_CmdBeginRendering(cb, &m);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkCmdEndRendering(VkCommandBuffer cb)
{
    DeviceEntry *de = get_device_entry(cb);
    if (clamp_noatt_enabled()) {
        pthread_mutex_lock(&g_bc_lock);
        CmdRec *r = (CmdRec *)u64map_get(&g_cmds, HKEY(cb));
        if (r) r->in_noatt = 0;
        pthread_mutex_unlock(&g_bc_lock);
    }
    de->next_CmdEndRendering(cb);
}

static const uint8_t *dbg_buf_ptr(DeviceEntry *de, VkBuffer b, VkDeviceSize off, VkDeviceSize len, BcWorkList *wl)
{
    pthread_mutex_lock(&g_bc_lock);
    BufInfo *bi = (BufInfo *)u64map_get(&g_bufs, HKEY(b));
    BufInfo bc = bi ? *bi : (BufInfo){0};
    MemInfo *m = bi ? (MemInfo *)u64map_get(&g_mems, HKEY(bc.mem)) : NULL;
    MemInfo mc = m ? *m : (MemInfo){0};
    pthread_mutex_unlock(&g_bc_lock);
    if (!bi || !m || !mc.host_visible || bc.offset + off + len > mc.size)
        return NULL;
    VkDeviceSize abs = bc.offset + off;
    if (mc.mapped && abs >= mc.map_offset)
        return (const uint8_t *)mc.mapped + (abs - mc.map_offset);
    uint8_t *p = wl_tmp_map(wl, de, bc.mem);
    return p ? p + abs : NULL;
}

/* Snapshot of indirect draws of one submission; checked when the queue throttle
 * fence of that submission is known signaled (no extra GPU wait). */
typedef struct { uint32_t n, cap; IndRec r[]; } IndSnap;

static void snap_add_cb(IndSnap **ps, VkCommandBuffer cb, int depth)
{
    if (depth > 4) return;
    pthread_mutex_lock(&g_bc_lock);
    CmdRec *r = (CmdRec *)u64map_get(&g_cmds, HKEY(cb));
    pthread_mutex_unlock(&g_bc_lock);
    if (!r) return;
    for (uint32_t i = 0; i < r->nind; i++) {
        IndSnap *sn = *ps;
        if (!sn || sn->n == sn->cap) {
            uint32_t nc = sn ? sn->cap * 2 : 64;
            IndSnap *q = (IndSnap *)realloc(sn, sizeof(IndSnap) + nc * sizeof(IndRec));
            if (!q) return;
            if (!sn) q->n = 0;
            q->cap = nc;
            *ps = sn = q;
        }
        sn->r[sn->n++] = r->ind[i];
    }
    for (uint32_t i = 0; i < r->nchildren; i++)
        snap_add_cb(ps, r->children[i], depth + 1);
}

static void *draws_snapshot1(uint32_t n, const VkSubmitInfo *s)
{
    if (!draws_debug() || !s) return NULL;
    IndSnap *sn = NULL;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < s[i].commandBufferCount; c++)
            snap_add_cb(&sn, s[i].pCommandBuffers[c], 0);
    return sn;
}

static void *draws_snapshot2(uint32_t n, const VkSubmitInfo2 *s)
{
    if (!draws_debug() || !s) return NULL;
    IndSnap *sn = NULL;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < s[i].commandBufferInfoCount; c++)
            snap_add_cb(&sn, s[i].pCommandBufferInfos[c].commandBuffer, 0);
    return sn;
}

static void draws_check_snapshot(DeviceEntry *de, void *p)
{
    IndSnap *sn = (IndSnap *)p;
    if (!sn) return;
    BcWorkList wl; memset(&wl, 0, sizeof(wl));
    uint64_t td = 0, tv = 0;
    for (uint32_t i = 0; i < sn->n; i++) {
        IndRec *x = &sn->r[i];
        uint32_t cnt = x->max_count;
        if (x->cbuf) {
            const uint8_t *cp = dbg_buf_ptr(de, x->cbuf, x->coff, 4, &wl);
            if (!cp) continue;
            uint32_t c; memcpy(&c, cp, 4);
            if (c > 100000) dlog("INDIRECT-COUNT drawCount=%u (max %u) indexed=%d\n", c, x->max_count, x->indexed);
            if (c < cnt) cnt = c;
        }
        if (cnt > 65536) cnt = 65536;
        if (!cnt) continue;
        const uint8_t *ap = dbg_buf_ptr(de, x->buf, x->off, (VkDeviceSize)(cnt - 1) * x->stride + (x->indexed ? 20 : 16), &wl);
        if (!ap) continue;
        for (uint32_t d = 0; d < cnt; d++) {
            const uint32_t *a = (const uint32_t *)(ap + (size_t)d * x->stride);
            uint64_t vc = a[0], inst = a[1];
            td++; tv += vc * inst;
            if (vc * inst > 20000000ull)
                dlog("INDIRECT draw %u/%u %s count=%llu instances=%llu first=%u\n", d, cnt, x->indexed ? "indexed" : "",
                     (unsigned long long)vc, (unsigned long long)inst, a[2]);
        }
    }
    static uint64_t max_tv = 0;
    if (tv > max_tv) {
        max_tv = tv;
        dlog("submission record: %llu indirect draws, %llu vertices*instances\n", (unsigned long long)td, (unsigned long long)tv);
    }
    for (uint32_t i = 0; i < wl.ntm; i++) de->next_UnmapMemory(de->device, wl.tm[i].mem);
    free(wl.w); free(wl.tm);
    free(sn);
}

/* ---- GPU fault report (MALI_COMPAT_FAULT_REPORT=1) ---- */
static VKAPI_ATTR VkDeviceAddress VKAPI_CALL compat_vkGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo *info)
{
    DeviceEntry *de = get_device_entry(device);
    VkDeviceAddress va = de->next_GetBufferDeviceAddress(device, info);
    pthread_mutex_lock(&g_bc_lock);
    BufInfo *b = (BufInfo *)u64map_get(&g_bufs, HKEY(info->buffer));
    if (b) {
        b->va = va;
        MemInfo *m = va ? (MemInfo *)u64map_get(&g_mems, HKEY(b->mem)) : NULL;
        if (m && !m->va && va >= b->offset) m->va = va - b->offset;
    }
    pthread_mutex_unlock(&g_bc_lock);
    return va;
}

/* kbase maps GPU memory at the same address on the CPU (SAME_VA): every GPU allocation
 * mapped in this process, libmali's internal ones too (descriptor pools, command streams),
 * shows up in /proc/self/maps as /dev/mali0 with offset == address. */
static void fault_check_maps(FILE *f, VkDeviceAddress va)
{
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) return;
    char line[512];
    unsigned nmaps = 0, hits = 0;
    while (fgets(line, sizeof line, m)) {
        if (!strstr(line, "/dev/mali0")) continue;
        unsigned long long lo, hi;
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
        nmaps++;
        if (va >= lo && va < hi && hits < 6) {
            fprintf(f, "    -> inside a mapped /dev/mali0 region [0x%llx, 0x%llx) offset 0x%llx\n", lo, hi, va - lo);
            hits++;
        }
        if (va < (1ull << 32) && hits < 6) {
            for (unsigned long long full = (lo & ~0xffffffffull) | va; full < hi; full += 1ull << 32)
                if (full >= lo) {
                    fprintf(f, "    -> TRUNCATED? low 32 bits match /dev/mali0 region [0x%llx, 0x%llx) (%llu KiB) at 0x%llx, offset 0x%llx\n",
                            lo, hi, (hi - lo) >> 10, full, full - lo);
                    hits++;
                    break;
                }
        }
    }
    fclose(m);
    if (!hits)
        fprintf(f, "    -> no /dev/mali0 mapping of this process contains it%s (%u mappings)\n",
                va < (1ull << 32) ? " nor its 64-bit extension" : "", nmaps);
}

static void fault_explain_va(FILE *f, VkDeviceAddress va)
{
    fault_check_maps(f, va);
    double now = fr_now();
    pthread_mutex_lock(&g_bc_lock);
    /* live VkDeviceMemory containing it (images included, once a buffer on it gave its address) */
    int live = 0;
    for (size_t k = 0; k < g_mems.cap; k++) {
        if (!g_mems.keys[k]) continue;
        MemInfo *m = (MemInfo *)g_mems.vals[k];
        if (m && m->va && va >= m->va && va < m->va + m->size) {
            fprintf(f, "    -> inside LIVE VkDeviceMemory [0x%llx, +0x%llx) allocated %.3f s ago, offset 0x%llx\n",
                    (unsigned long long)m->va, (unsigned long long)m->size, now - m->t_alloc,
                    (unsigned long long)(va - m->va));
            live++;
        }
    }
    if (!live)
        fprintf(f, "    -> not inside any live VkDeviceMemory with a known address\n");
    /* freed history, newest first */
    uint64_t n = g_freed_n, lim = n < FREED_RING ? n : FREED_RING;
    int hits = 0;
    unsigned recent1 = 0, recent5 = 0;
    for (uint64_t i = 0; i < lim; i++) {
        FreedRange *e = &g_freed[(n - 1 - i) % FREED_RING];
        double ago = now - e->t_free;
        if (ago < 1.0) recent1++;
        if (ago < 5.0) recent5++;
        if (va >= e->lo && va < e->lo + e->size && hits < 8) {
            fprintf(f, "    -> FREED %s [0x%llx, +0x%llx) %.3f s ago (it had lived %.3f s), offset 0x%llx\n",
                    e->kind ? "VkBuffer" : "VkDeviceMemory", (unsigned long long)e->lo, (unsigned long long)e->size,
                    ago, e->t_alloc > 0 ? e->t_free - e->t_alloc : -1.0, (unsigned long long)(va - e->lo));
            hits++;
        }
    }
    if (!hits)
        fprintf(f, "    -> not inside any of the last %llu freed buffers/memories\n", (unsigned long long)lim);
    /* Address truncated to 32 bits? (fault VA < 4 GiB while every GPU VA here is ~0x5f_xxxxxxxx):
     * look for live / freed memory whose LOW 32 bits contain it. */
    if (va < (1ull << 32)) {
        int th = 0;
        for (size_t k = 0; k < g_mems.cap && th < 8; k++) {
            if (!g_mems.keys[k]) continue;
            MemInfo *m = (MemInfo *)g_mems.vals[k];
            if (!m || !m->va) continue;
            VkDeviceAddress hi = m->va & ~0xffffffffull, full = hi | va;
            for (int w = 0; w < 2 && th < 8; w++, full += 1ull << 32)   /* range may cross a 4 GiB boundary */
                if (full >= m->va && full < m->va + m->size) {
                    fprintf(f, "    -> TRUNCATED? low 32 bits match LIVE VkDeviceMemory [0x%llx, +0x%llx) at 0x%llx (offset 0x%llx, allocated %.3f s ago)\n",
                            (unsigned long long)m->va, (unsigned long long)m->size, (unsigned long long)full,
                            (unsigned long long)(full - m->va), now - m->t_alloc);
                    th++;
                }
        }
        for (uint64_t i = 0; i < lim && th < 12; i++) {
            FreedRange *e = &g_freed[(n - 1 - i) % FREED_RING];
            VkDeviceAddress full = (e->lo & ~0xffffffffull) | va;
            for (int w = 0; w < 2 && th < 12; w++, full += 1ull << 32)
                if (full >= e->lo && full < e->lo + e->size) {
                    fprintf(f, "    -> TRUNCATED? low 32 bits match FREED %s [0x%llx, +0x%llx) freed %.3f s ago, at offset 0x%llx\n",
                            e->kind ? "VkBuffer" : "VkDeviceMemory", (unsigned long long)e->lo, (unsigned long long)e->size,
                            now - e->t_free, (unsigned long long)(full - e->lo));
                    th++;
                }
        }
        if (!th)
            fprintf(f, "    -> low 32 bits match no live or freed memory with a known address\n");
    }
    fprintf(f, "    (frees recorded: %llu total, %u in the last 1 s, %u in the last 5 s)\n",
            (unsigned long long)n, recent1, recent5);
    pthread_mutex_unlock(&g_bc_lock);
}

static void fault_report(DeviceEntry *de)
{
    if (!de || !de->fault_enabled || de->fault_reported)
        return;
    de->fault_reported = 1;
    FILE *f = fopen("/tmp/mali-compat-fault.log", "a");
    if (!f) f = stderr;
    time_t now = time(NULL); struct tm tmv; localtime_r(&now, &tmv);
    fprintf(f, "=== %02d:%02d:%02d DEVICE_LOST: libmali VK_EXT_device_fault report ===\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    VkDeviceFaultCountsEXT counts = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    VkResult r = VK_INCOMPLETE;
    for (int tries = 0; tries < 20; tries++) {          /* info may lag the device-lost a little */
        counts.addressInfoCount = counts.vendorInfoCount = 0; counts.vendorBinarySize = 0;
        r = de->next_GetDeviceFaultInfoEXT(de->device, &counts, NULL);
        if (r == VK_SUCCESS && (counts.addressInfoCount || counts.vendorInfoCount)) break;
        struct timespec ts = {0, 50000000}; nanosleep(&ts, NULL);
    }
    fprintf(f, "counts: result=%d addresses=%u vendor=%u binary=%llu\n", (int)r, counts.addressInfoCount,
            counts.vendorInfoCount, (unsigned long long)counts.vendorBinarySize);
    VkDeviceFaultAddressInfoEXT addr[32]; VkDeviceFaultVendorInfoEXT vend[32];
    if (counts.addressInfoCount > 32) counts.addressInfoCount = 32;
    if (counts.vendorInfoCount > 32) counts.vendorInfoCount = 32;
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    r = de->next_GetDeviceFaultInfoEXT(de->device, &counts, &info);
    static const char *tn[] = {"NONE","READ_INVALID","WRITE_INVALID","EXECUTE_INVALID","IP_UNKNOWN","IP_INVALID","IP_FAULT"};
    fprintf(f, "info: result=%d description=\"%s\"\n", (int)r, info.description);
    for (uint32_t i = 0; i < counts.addressInfoCount; i++) {
        VkDeviceAddress va = addr[i].reportedAddress;
        fprintf(f, "  address[%u] %s va=0x%llx precision=0x%llx\n", i, addr[i].addressType < 7 ? tn[addr[i].addressType] : "?",
                (unsigned long long)va, (unsigned long long)addr[i].addressPrecision);
        /* nearest known buffer by device address */
        pthread_mutex_lock(&g_bc_lock);
        VkDeviceAddress best_lo = 0; uint64_t best_hi_dist = ~0ull; VkDeviceSize best_sz = 0; int inside = 0;
        for (size_t k = 0; k < g_bufs.cap; k++) {
            if (!g_bufs.keys[k]) continue;
            BufInfo *b = (BufInfo *)g_bufs.vals[k];
            if (!b || !b->va) continue;
            MemInfo *m = (MemInfo *)u64map_get(&g_mems, HKEY(b->mem));
            VkDeviceSize sz = m ? m->size - b->offset : 0;
            if (va >= b->va && va < b->va + sz) { inside = 1; best_lo = b->va; best_sz = sz; break; }
            if (va >= b->va && va - b->va < best_hi_dist) { best_hi_dist = va - b->va; best_lo = b->va; best_sz = sz; }
        }
        pthread_mutex_unlock(&g_bc_lock);
        if (inside)
            fprintf(f, "    -> INSIDE known buffer range [0x%llx, +0x%llx)\n", (unsigned long long)best_lo, (unsigned long long)best_sz);
        else if (best_lo)
            fprintf(f, "    -> not in any known buffer; nearest below: 0x%llx (+0x%llx), fault is 0x%llx past its start\n",
                    (unsigned long long)best_lo, (unsigned long long)best_sz, (unsigned long long)best_hi_dist);
        else
            fprintf(f, "    -> below every known buffer address (null/garbage base?)\n");
        fault_explain_va(f, va);
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; i++)
        fprintf(f, "  vendor[%u] code=0x%llx data=0x%llx \"%s\"\n", i, (unsigned long long)vend[i].vendorFaultCode,
                (unsigned long long)vend[i].vendorFaultData, vend[i].description);
    if (f != stderr) {
        fflush(f);
        fsync(fileno(f));           /* 2026-11-25: report lost when the whole machine went down */
        fclose(f);
    }
    fprintf(stderr, "mali-compat: GPU fault report written to /tmp/mali-compat-fault.log\n");
}

/* ---- device setup / proc addr ---- */

static void bc_emu_init_device(DeviceEntry *slot, PFN_vkGetDeviceProcAddr gdpa, VkDevice dev,
                               VkPhysicalDevice pd, InstanceEntry *ie)
{
#define GDPA(field, type, name) slot->field = (type)gdpa(dev, name)
#define GDPA2(field, type, n1, n2) do { slot->field = (type)gdpa(dev, n1); if (!slot->field) slot->field = (type)gdpa(dev, n2); } while (0)
    pthread_mutex_init(&slot->stage_lock, NULL);
    slot->free_chunks = NULL;
    slot->free_bytes = 0;
    if (ie) {
        PFN_vkGetPhysicalDeviceMemoryProperties gmp =
            (PFN_vkGetPhysicalDeviceMemoryProperties)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceMemoryProperties");
        if (gmp)
            gmp(pd, &slot->memprops);
    }
    GDPA(next_CreateImage, PFN_vkCreateImage, "vkCreateImage");
    GDPA(next_GetImageMemoryRequirements, PFN_vkGetImageMemoryRequirements, "vkGetImageMemoryRequirements");
    GDPA(next_DestroyImage, PFN_vkDestroyImage, "vkDestroyImage");
    GDPA(next_CreateImageView, PFN_vkCreateImageView, "vkCreateImageView");
    GDPA2(next_GetDeviceImageMemoryRequirements, PFN_vkGetDeviceImageMemoryRequirements,
          "vkGetDeviceImageMemoryRequirements", "vkGetDeviceImageMemoryRequirementsKHR");
    GDPA(next_CmdCopyBufferToImage, PFN_vkCmdCopyBufferToImage, "vkCmdCopyBufferToImage");
    GDPA2(next_CmdCopyBufferToImage2, PFN_vkCmdCopyBufferToImage2, "vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR");
    GDPA(next_CmdCopyImage, PFN_vkCmdCopyImage, "vkCmdCopyImage");
    GDPA2(next_CmdCopyImage2, PFN_vkCmdCopyImage2, "vkCmdCopyImage2", "vkCmdCopyImage2KHR");
    GDPA(next_CmdCopyImageToBuffer, PFN_vkCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
    GDPA2(next_CmdCopyImageToBuffer2, PFN_vkCmdCopyImageToBuffer2, "vkCmdCopyImageToBuffer2", "vkCmdCopyImageToBuffer2KHR");
    GDPA(next_AllocateMemory, PFN_vkAllocateMemory, "vkAllocateMemory");
    GDPA(next_FreeMemory, PFN_vkFreeMemory, "vkFreeMemory");
    GDPA(next_MapMemory, PFN_vkMapMemory, "vkMapMemory");
    GDPA(next_UnmapMemory, PFN_vkUnmapMemory, "vkUnmapMemory");
    GDPA2(next_MapMemory2, PFN_vkMapMemory2, "vkMapMemory2", "vkMapMemory2KHR");
    GDPA2(next_UnmapMemory2, PFN_vkUnmapMemory2, "vkUnmapMemory2", "vkUnmapMemory2KHR");
    GDPA(next_CreateBuffer, PFN_vkCreateBuffer, "vkCreateBuffer");
    GDPA(next_DestroyBuffer, PFN_vkDestroyBuffer, "vkDestroyBuffer");
    GDPA(next_GetBufferMemoryRequirements, PFN_vkGetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    GDPA(next_BindBufferMemory, PFN_vkBindBufferMemory, "vkBindBufferMemory");
    GDPA2(next_BindBufferMemory2, PFN_vkBindBufferMemory2, "vkBindBufferMemory2", "vkBindBufferMemory2KHR");
    GDPA(next_AllocateCommandBuffers, PFN_vkAllocateCommandBuffers, "vkAllocateCommandBuffers");
    GDPA(next_FreeCommandBuffers, PFN_vkFreeCommandBuffers, "vkFreeCommandBuffers");
    GDPA(next_BeginCommandBuffer, PFN_vkBeginCommandBuffer, "vkBeginCommandBuffer");
    GDPA(next_ResetCommandBuffer, PFN_vkResetCommandBuffer, "vkResetCommandBuffer");
    GDPA(next_ResetCommandPool, PFN_vkResetCommandPool, "vkResetCommandPool");
    GDPA(next_DestroyCommandPool, PFN_vkDestroyCommandPool, "vkDestroyCommandPool");
    GDPA(next_CmdExecuteCommands, PFN_vkCmdExecuteCommands, "vkCmdExecuteCommands");
    GDPA(next_CmdDraw, PFN_vkCmdDraw, "vkCmdDraw");
    GDPA(next_CmdDrawIndexed, PFN_vkCmdDrawIndexed, "vkCmdDrawIndexed");
    GDPA(next_CmdDrawIndirect, PFN_vkCmdDrawIndirect, "vkCmdDrawIndirect");
    GDPA(next_CmdDrawIndexedIndirect, PFN_vkCmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect");
    GDPA2(next_CmdDrawIndirectCount, PFN_vkCmdDrawIndirectCount, "vkCmdDrawIndirectCount", "vkCmdDrawIndirectCountKHR");
    GDPA2(next_CmdDrawIndexedIndirectCount, PFN_vkCmdDrawIndexedIndirectCount, "vkCmdDrawIndexedIndirectCount", "vkCmdDrawIndexedIndirectCountKHR");
    GDPA2(next_CmdBeginRendering, PFN_vkCmdBeginRendering, "vkCmdBeginRendering", "vkCmdBeginRenderingKHR");
    GDPA2(next_CmdEndRendering, PFN_vkCmdEndRendering, "vkCmdEndRendering", "vkCmdEndRenderingKHR");
    GDPA(next_QueueWaitIdle, PFN_vkQueueWaitIdle, "vkQueueWaitIdle");
#undef GDPA
#undef GDPA2
}

static void bc_emu_destroy_device(DeviceEntry *de)
{
    pthread_mutex_lock(&de->stage_lock);
    StageChunk *c = de->free_chunks;
    de->free_chunks = NULL;
    de->free_bytes = 0;
    pthread_mutex_unlock(&de->stage_lock);
    while (c) {
        StageChunk *n = c->next;
        stage_chunk_destroy(de, c);
        c = n;
    }
}

#define BC_HOOK(fname, field, fn) \
    if (strcmp(pName, fname) == 0) return de->field ? (PFN_vkVoidFunction)fn : NULL

static PFN_vkVoidFunction bc_emu_device_proc(DeviceEntry *de, const char *pName)
{
    if (!emu_bc_enabled() || strncmp(pName, "vk", 2) != 0)
        return NULL;
    BC_HOOK("vkCreateImage", next_CreateImage, compat_vkCreateImage);
    BC_HOOK("vkDestroyImage", next_DestroyImage, compat_vkDestroyImage);
    BC_HOOK("vkCreateImageView", next_CreateImageView, compat_vkCreateImageView);
    BC_HOOK("vkGetDeviceImageMemoryRequirements", next_GetDeviceImageMemoryRequirements, compat_vkGetDeviceImageMemoryRequirements);
    BC_HOOK("vkGetDeviceImageMemoryRequirementsKHR", next_GetDeviceImageMemoryRequirements, compat_vkGetDeviceImageMemoryRequirements);
    BC_HOOK("vkCmdCopyBufferToImage", next_CmdCopyBufferToImage, compat_vkCmdCopyBufferToImage);
    BC_HOOK("vkCmdCopyBufferToImage2", next_CmdCopyBufferToImage2, compat_vkCmdCopyBufferToImage2);
    BC_HOOK("vkCmdCopyBufferToImage2KHR", next_CmdCopyBufferToImage2, compat_vkCmdCopyBufferToImage2);
    BC_HOOK("vkCmdCopyImage", next_CmdCopyImage, compat_vkCmdCopyImage);
    BC_HOOK("vkCmdCopyImage2", next_CmdCopyImage2, compat_vkCmdCopyImage2);
    BC_HOOK("vkCmdCopyImage2KHR", next_CmdCopyImage2, compat_vkCmdCopyImage2);
    BC_HOOK("vkCmdCopyImageToBuffer", next_CmdCopyImageToBuffer, compat_vkCmdCopyImageToBuffer);
    BC_HOOK("vkCmdCopyImageToBuffer2", next_CmdCopyImageToBuffer2, compat_vkCmdCopyImageToBuffer2);
    BC_HOOK("vkCmdCopyImageToBuffer2KHR", next_CmdCopyImageToBuffer2, compat_vkCmdCopyImageToBuffer2);
    BC_HOOK("vkAllocateMemory", next_AllocateMemory, compat_vkAllocateMemory);
    BC_HOOK("vkFreeMemory", next_FreeMemory, compat_vkFreeMemory);
    BC_HOOK("vkMapMemory", next_MapMemory, compat_vkMapMemory);
    BC_HOOK("vkUnmapMemory", next_UnmapMemory, compat_vkUnmapMemory);
    BC_HOOK("vkMapMemory2", next_MapMemory2, compat_vkMapMemory2);
    BC_HOOK("vkMapMemory2KHR", next_MapMemory2, compat_vkMapMemory2);
    BC_HOOK("vkUnmapMemory2", next_UnmapMemory2, compat_vkUnmapMemory2);
    BC_HOOK("vkUnmapMemory2KHR", next_UnmapMemory2, compat_vkUnmapMemory2);
    BC_HOOK("vkBindBufferMemory", next_BindBufferMemory, compat_vkBindBufferMemory);
    BC_HOOK("vkBindBufferMemory2", next_BindBufferMemory2, compat_vkBindBufferMemory2);
    BC_HOOK("vkBindBufferMemory2KHR", next_BindBufferMemory2, compat_vkBindBufferMemory2);
    BC_HOOK("vkDestroyBuffer", next_DestroyBuffer, compat_vkDestroyBuffer);
    if (de->fault_enabled) {
        BC_HOOK("vkGetBufferDeviceAddress", next_GetBufferDeviceAddress, compat_vkGetBufferDeviceAddress);
        BC_HOOK("vkGetBufferDeviceAddressKHR", next_GetBufferDeviceAddress, compat_vkGetBufferDeviceAddress);
        BC_HOOK("vkGetBufferDeviceAddressEXT", next_GetBufferDeviceAddress, compat_vkGetBufferDeviceAddress);
    }
    BC_HOOK("vkAllocateCommandBuffers", next_AllocateCommandBuffers, compat_vkAllocateCommandBuffers);
    BC_HOOK("vkFreeCommandBuffers", next_FreeCommandBuffers, compat_vkFreeCommandBuffers);
    BC_HOOK("vkBeginCommandBuffer", next_BeginCommandBuffer, compat_vkBeginCommandBuffer);
    BC_HOOK("vkResetCommandBuffer", next_ResetCommandBuffer, compat_vkResetCommandBuffer);
    BC_HOOK("vkResetCommandPool", next_ResetCommandPool, compat_vkResetCommandPool);
    BC_HOOK("vkDestroyCommandPool", next_DestroyCommandPool, compat_vkDestroyCommandPool);
    BC_HOOK("vkCmdExecuteCommands", next_CmdExecuteCommands, compat_vkCmdExecuteCommands);
    if (draws_debug()) {
        BC_HOOK("vkCmdDraw", next_CmdDraw, dbg_vkCmdDraw);
        BC_HOOK("vkCmdDrawIndexed", next_CmdDrawIndexed, dbg_vkCmdDrawIndexed);
        BC_HOOK("vkCmdDrawIndirect", next_CmdDrawIndirect, dbg_vkCmdDrawIndirect);
        BC_HOOK("vkCmdDrawIndexedIndirect", next_CmdDrawIndexedIndirect, dbg_vkCmdDrawIndexedIndirect);
        BC_HOOK("vkCmdDrawIndirectCount", next_CmdDrawIndirectCount, dbg_vkCmdDrawIndirectCount);
        BC_HOOK("vkCmdDrawIndirectCountKHR", next_CmdDrawIndirectCount, dbg_vkCmdDrawIndirectCount);
        BC_HOOK("vkCmdDrawIndexedIndirectCount", next_CmdDrawIndexedIndirectCount, dbg_vkCmdDrawIndexedIndirectCount);
        BC_HOOK("vkCmdDrawIndexedIndirectCountKHR", next_CmdDrawIndexedIndirectCount, dbg_vkCmdDrawIndexedIndirectCount);
    }
    if (draws_debug() || clamp_noatt_enabled()) {
        BC_HOOK("vkCmdBeginRendering", next_CmdBeginRendering, compat_vkCmdBeginRendering);
        BC_HOOK("vkCmdBeginRenderingKHR", next_CmdBeginRendering, compat_vkCmdBeginRendering);
        BC_HOOK("vkCmdEndRendering", next_CmdEndRendering, compat_vkCmdEndRendering);
        BC_HOOK("vkCmdEndRenderingKHR", next_CmdEndRendering, compat_vkCmdEndRendering);
    }
    return NULL;
}

/* ---- MALI_COMPAT_HEAP_SIZE_MB: cap advertised DEVICE_LOCAL heap size ----
 * libmali reports one 15 GiB DEVICE_LOCAL heap (= all system RAM) and no
 * VK_EXT_memory_budget, so DXVK/vkd3d tell games they have ~15 GB of VRAM.
 * With BCn emulation (x4..x8) this exhausts system RAM. */
static VkDeviceSize heap_cap_bytes(void)
{
    static VkDeviceSize v = (VkDeviceSize)-1;
    if (v == (VkDeviceSize)-1) {
        const char *e = getenv("MALI_COMPAT_HEAP_SIZE_MB");
        v = (e && atoi(e) > 0) ? (VkDeviceSize)atoi(e) << 20 : 0;
        if (v)
            fprintf(stderr, "mali-compat: DEVICE_LOCAL heaps capped to %llu MiB\n", (unsigned long long)(v >> 20));
    }
    return v;
}

static void heap_cap_apply(VkPhysicalDeviceMemoryProperties *p)
{
    VkDeviceSize cap = heap_cap_bytes();
    if (!cap)
        return;
    for (uint32_t i = 0; i < p->memoryHeapCount; i++)
        if ((p->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && p->memoryHeaps[i].size > cap)
            p->memoryHeaps[i].size = cap;
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *p)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return;
    PFN_vkGetPhysicalDeviceMemoryProperties next =
        (PFN_vkGetPhysicalDeviceMemoryProperties)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceMemoryProperties");
    next(pd, p);
    heap_cap_apply(p);
}

static VKAPI_ATTR void VKAPI_CALL compat_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2 *p)
{
    InstanceEntry *ie = get_instance_entry(pd);
    if (!ie)
        return;
    PFN_vkGetPhysicalDeviceMemoryProperties2 next =
        (PFN_vkGetPhysicalDeviceMemoryProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceMemoryProperties2");
    if (!next)
        next = (PFN_vkGetPhysicalDeviceMemoryProperties2)ie->next_gipa(ie->instance, "vkGetPhysicalDeviceMemoryProperties2KHR");
    next(pd, p);
    heap_cap_apply(&p->memoryProperties);
    /* NOTE: do NOT walk p->pNext: vulkan-wsi-layer passes an uninitialized
     * pNext here (libmali ignores it). libmali has no VK_EXT_memory_budget
     * anyway, so there is no budget struct to cap. */
}

static PFN_vkVoidFunction bc_emu_physdev_proc(const char *pName)
{
    if (heap_cap_bytes()) {
        if (strcmp(pName, "vkGetPhysicalDeviceMemoryProperties") == 0)
            return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceMemoryProperties;
        if (strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2") == 0 ||
            strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0)
            return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceMemoryProperties2;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFormatProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFormatProperties2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceFormatProperties2;
    if (strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceImageFormatProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2KHR") == 0)
        return (PFN_vkVoidFunction)compat_vkGetPhysicalDeviceImageFormatProperties2;
    return NULL;
}
