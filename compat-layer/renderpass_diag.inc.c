/* Render-pass diagnostics and fixes (included by bc_emu.inc.c): MALI_COMPAT_DEBUG_DRAWS
 * and MALI_COMPAT_CLAMP_NOATT share the vkCmdBeginRendering hook and the submit snapshots. */

/* ---- draw diagnostics ---- */
static int draws_debug(void)
{
    static int v = -1;
    if (v < 0) { v = env_flag("MALI_COMPAT_DEBUG_DRAWS", 0);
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
    if (v < 0) v = env_flag("MALI_COMPAT_CLAMP_NOATT", 0);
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

