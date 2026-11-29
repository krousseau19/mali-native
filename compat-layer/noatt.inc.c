/* Attachment-less render pass clamp, MALI_COMPAT_CLAMP_NOATT=1 (included by bc_emu.inc.c). */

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
