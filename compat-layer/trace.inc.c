/* ---- MALI_COMPAT_TRACE=1: which pipelines were on the GPU when it faulted ----
 *
 * Every pipeline gets the FNV-64 hash of each stage's SPIR-V. vkCmdBindPipeline
 * records, per command buffer, the pipelines it uses; every submit snapshots the
 * pipelines of its command buffers into a ring. On VK_ERROR_DEVICE_LOST the ring
 * (most recent submits first) goes to /tmp/mali-compat-trace.log and the SPIR-V of
 * those pipelines to /tmp/mali-trace-spv/<hash>.spv.
 *
 * MALI_COMPAT_SKIP_PIPE=<hash>[,<hash>...]: draws/dispatches issued while a
 * pipeline with a matching stage hash is bound are dropped (bisect the culprit).
 * MALI_COMPAT_SKIP_ARM_FILE=<path>: skipping only while that file exists
 * (checked every 0.5 s), so the game can be played normally up to the point
 * where the fault happens, e.g. `touch /tmp/mali-skip-on` before a quest.
 */

typedef struct {
    uint64_t h[5];
    uint32_t st[5];
    uint8_t n, bp, skip;
    uint32_t id;
} TPipe;

typedef struct {
    uint32_t *p;       /* pipeline ids, in bind order (consecutive duplicates folded) */
    uint32_t n, cap;
    uint8_t skip_g, skip_c;
    /* MALI_COMPAT_TRACE_WATCH: compute bind-point state */
    TPipe *cpipe;
    VkDescriptorSet cset[8];
    VkPipelineLayout clay[8];
    uint32_t pc[16];
    uint64_t pcmask;   /* bytes of pc[] ever written (bit per 4-byte word) */
} TCb;

/* MALI_COMPAT_TRACE_WATCH=<stage hash>: every dispatch of that compute pipeline records
 * the descriptor sets bound at the compute bind point and its push constants; the last
 * 64 records are dumped with the trace on DEVICE_LOST. */
typedef struct {
    double t; VkCommandBuffer cb; uint32_t pid, gx, gy, gz; int indirect;
    VkDescriptorSet set[8]; VkPipelineLayout lay[8]; uint32_t pc[16]; uint64_t pcmask;
} TWatch;
#define TW_RING 64
static TWatch g_wring[TW_RING];
static uint64_t g_wn, g_wmissing;
static uint64_t g_watch_hash;
static int watch_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_TRACE_WATCH");
        g_watch_hash = e ? strtoull(e, NULL, 16) : 0;
        v = g_watch_hash != 0;
        if (v) fprintf(stderr, "mali-compat: TRACE watching dispatches of compute stage %016llx\n",
                       (unsigned long long)g_watch_hash);
    }
    return v;
}

#define TR_RING 24
#define TR_MAXP 512
typedef struct {
    uint64_t seq;
    VkQueue queue;
    double t;
    uint32_t ncb, binds, np;
    uint64_t empty_after;          /* submits without any pipeline bind that came after this one */
    uint32_t p[TR_MAXP];
} TSubmit;

static U64Map g_tpipes;            /* VkPipeline -> TPipe */
static U64Map g_tcbs;              /* VkCommandBuffer -> TCb */
static U64Map g_tspv;              /* stage hash -> SpvBlob (copy kept for the dump) */
static TPipe **g_tbyid;            /* id -> TPipe */
static uint32_t g_tnext = 1, g_tcap;
static TSubmit g_tring[TR_RING];
static uint64_t g_tseq;            /* submits kept in the ring (those with pipeline binds) */
static uint64_t g_tall;            /* every submit seen */
static double g_tlast_any;         /* time of the latest submit, kept or not */
static pthread_mutex_t g_tlock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_skip[16];
static int g_nskip = -1;

static int trace_skip_count(void)
{
    if (g_nskip < 0) {
        g_nskip = 0;
        const char *e = getenv("MALI_COMPAT_SKIP_PIPE");
        while (e && *e && g_nskip < 16) {
            char *end;
            uint64_t v = strtoull(e, &end, 16);
            if (end == e) break;
            g_skip[g_nskip++] = v;
            fprintf(stderr, "mali-compat: TRACE skipping draws of pipelines with stage %016llx\n", (unsigned long long)v);
            e = (*end == ',') ? end + 1 : end;
        }
    }
    return g_nskip;
}

/* 1 if skipping is currently armed (no arm file configured = always armed). */
static int trace_skip_armed(void)
{
    static const char *file = (const char *)-1;
    static double last = -1;
    static int armed = 1;
    if (file == (const char *)-1) file = getenv("MALI_COMPAT_SKIP_ARM_FILE");
    if (!file || !*file) return 1;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    double now = ts.tv_sec + ts.tv_nsec / 1e9;
    if (last < 0 || now - last >= 0.5) {
        last = now;
        int a = access(file, F_OK) == 0;
        static int first = 1;
        if (a != armed || first) {
            first = 0;
            time_t tt = time(NULL); struct tm tm; localtime_r(&tt, &tm);
            fprintf(stderr, "mali-compat: TRACE %02d:%02d:%02d pipeline skipping %s (%s)\n",
                    tm.tm_hour, tm.tm_min, tm.tm_sec, a ? "ARMED" : "off", file);
        }
        armed = a;
    }
    return armed;
}

static int trace_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_TRACE");
        v = (e && e[0] == '1') || trace_skip_count() > 0;
        if (v) fprintf(stderr, "mali-compat: TRACE enabled (pipelines in flight dumped on DEVICE_LOST)\n");
    }
    return v;
}

static uint64_t fnv64(const uint32_t *w, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)w;
    for (size_t i = 0; i < n * 4; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

static void trace_note_pipeline(VkPipeline pipe, int bp, uint32_t nst, const VkPipelineShaderStageCreateInfo *st)
{
    if (!trace_enabled() || !pipe) return;
    TPipe *tp = (TPipe *)calloc(1, sizeof(*tp));
    if (!tp) return;
    tp->bp = (uint8_t)bp;
    for (uint32_t i = 0; i < nst && tp->n < 5; i++) {
        const uint32_t *code = NULL; size_t words = 0; int hc = 0;
        if (!clip_stage_code(&st[i], &code, &words, &hc) || !code) continue;
        uint64_t h = fnv64(code, words);
        tp->h[tp->n] = h;
        tp->st[tp->n] = st[i].stage;
        tp->n++;
        for (int k = 0; k < trace_skip_count(); k++)
            if (g_skip[k] == h) tp->skip = 1;
        pthread_mutex_lock(&g_tlock);
        if (!u64map_get(&g_tspv, h)) {
            SpvBlob *b = (SpvBlob *)malloc(sizeof(*b));
            if (b && (b->code = (uint32_t *)malloc(words * 4))) {
                memcpy(b->code, code, words * 4);
                b->size = words * 4;
                b->has_clip = hc;
                u64map_put(&g_tspv, h, b);
            } else free(b);
        }
        pthread_mutex_unlock(&g_tlock);
    }
    pthread_mutex_lock(&g_tlock);
    if (g_tnext >= g_tcap) {
        uint32_t nc = g_tcap ? g_tcap * 2 : 4096;
        TPipe **nb = (TPipe **)realloc(g_tbyid, nc * sizeof(*nb));
        if (!nb) { pthread_mutex_unlock(&g_tlock); free(tp); return; }
        memset(nb + g_tcap, 0, (nc - g_tcap) * sizeof(*nb));
        g_tbyid = nb; g_tcap = nc;
    }
    tp->id = g_tnext++;
    g_tbyid[tp->id] = tp;
    u64map_put(&g_tpipes, HKEY(pipe), tp);
    pthread_mutex_unlock(&g_tlock);
}

static TCb *trace_cb(VkCommandBuffer cb, int create)
{
    TCb *t = (TCb *)u64map_get(&g_tcbs, HKEY(cb));
    if (!t && create) {
        t = (TCb *)calloc(1, sizeof(*t));
        if (t) u64map_put(&g_tcbs, HKEY(cb), t);
    }
    return t;
}

static void trace_cb_begin(VkCommandBuffer cb)
{
    if (!trace_enabled()) return;
    pthread_mutex_lock(&g_tlock);
    TCb *t = trace_cb(cb, 0);
    if (t) { t->n = 0; t->skip_g = t->skip_c = 0; t->cpipe = NULL; memset(t->cset, 0, sizeof t->cset);
             memset(t->clay, 0, sizeof t->clay); memset(t->pc, 0, sizeof t->pc); t->pcmask = 0; }
    pthread_mutex_unlock(&g_tlock);
}

static void trace_cb_free(VkCommandBuffer cb)
{
    if (!trace_enabled()) return;
    pthread_mutex_lock(&g_tlock);
    TCb *t = (TCb *)u64map_del(&g_tcbs, HKEY(cb));
    pthread_mutex_unlock(&g_tlock);
    if (t) { free(t->p); free(t); }
}

static VKAPI_ATTR void VKAPI_CALL trace_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de || !de->next_CmdBindPipeline) return;
    pthread_mutex_lock(&g_tlock);
    TPipe *tp = (TPipe *)u64map_get(&g_tpipes, HKEY(pipe));
    TCb *t = trace_cb(cb, 1);
    if (t) {
        uint32_t id = tp ? tp->id : 0;
        if (!t->n || t->p[t->n - 1] != id) {
            if (t->n == t->cap) {
                uint32_t nc = t->cap ? t->cap * 2 : 64;
                uint32_t *np = nc <= 65536 ? (uint32_t *)realloc(t->p, nc * sizeof(*np)) : NULL;
                if (np) { t->p = np; t->cap = nc; }
            }
            if (t->n < t->cap) t->p[t->n++] = id;
        }
        uint8_t s = tp && tp->skip && trace_skip_armed();
        if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) { t->skip_c = s; t->cpipe = tp; } else t->skip_g = s;
        if (s) {
            static uint32_t told[64]; static int nt;
            int seen = 0;
            for (int i = 0; i < nt; i++) if (told[i] == tp->id) seen = 1;
            if (!seen && nt < 64) {
                told[nt++] = tp->id;
                fprintf(stderr, "mali-compat: TRACE skipping draws of pipeline #%u\n", tp->id);
            }
        }
    }
    pthread_mutex_unlock(&g_tlock);
    de->next_CmdBindPipeline(cb, bp, pipe);
}

static int trace_skipping(VkCommandBuffer cb, int compute)
{
    pthread_mutex_lock(&g_tlock);
    TCb *t = trace_cb(cb, 0);
    int s = t && (compute ? t->skip_c : t->skip_g);
    pthread_mutex_unlock(&g_tlock);
    return s;
}

static void watch_dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z, int indirect)
{
    if (!watch_enabled()) return;
    pthread_mutex_lock(&g_tlock);
    TCb *t = trace_cb(cb, 0);
    TPipe *tp = t ? t->cpipe : NULL;
    int match = 0;
    for (int i = 0; tp && i < tp->n; i++) if (tp->h[i] == g_watch_hash) match = 1;
    if (match) {
        TWatch *w = &g_wring[g_wn++ % TW_RING];
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        w->t = ts.tv_sec + ts.tv_nsec / 1e9; w->cb = cb; w->pid = tp->id;
        w->gx = x; w->gy = y; w->gz = z; w->indirect = indirect;
        memcpy(w->set, t->cset, sizeof w->set); memcpy(w->lay, t->clay, sizeof w->lay);
        memcpy(w->pc, t->pc, sizeof w->pc); w->pcmask = t->pcmask;
        if (!t->cset[1] || !t->cset[2] || !t->cset[4]) {
            if ((g_wmissing++ & 255) == 0)
                fprintf(stderr, "mali-compat: TRACE WATCH dispatch with a missing set: set1=%p set2=%p set4=%p (%llu so far)\n",
                        (void *)t->cset[1], (void *)t->cset[2], (void *)t->cset[4], (unsigned long long)g_wmissing);
        }
    }
    pthread_mutex_unlock(&g_tlock);
}

static VKAPI_ATTR void VKAPI_CALL trace_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout lay,
                                                                 uint32_t first, uint32_t n, const VkDescriptorSet *sets,
                                                                 uint32_t ndyn, const uint32_t *dyn)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        pthread_mutex_lock(&g_tlock);
        TCb *t = trace_cb(cb, 1);
        for (uint32_t i = 0; t && i < n && first + i < 8; i++) { t->cset[first + i] = sets[i]; t->clay[first + i] = lay; }
        pthread_mutex_unlock(&g_tlock);
    }
    de->next_CmdBindDescriptorSets(cb, bp, lay, first, n, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL trace_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout lay, VkShaderStageFlags st,
                                                            uint32_t off, uint32_t size, const void *v)
{
    DeviceEntry *de = get_device_entry(cb);
    if (!de) return;
    if (st & VK_SHADER_STAGE_COMPUTE_BIT) {
        pthread_mutex_lock(&g_tlock);
        TCb *t = trace_cb(cb, 1);
        if (t && off < sizeof t->pc) {
            uint32_t sz = size < sizeof t->pc - off ? size : (uint32_t)(sizeof t->pc - off);
            memcpy((uint8_t *)t->pc + off, v, sz);
            for (uint32_t w = off / 4; w < (off + sz + 3) / 4 && w < 16; w++) t->pcmask |= 1ull << w;
        }
        pthread_mutex_unlock(&g_tlock);
    }
    de->next_CmdPushConstants(cb, lay, st, off, size, v);
}

static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDraw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDraw(cb, a, b, c, d);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDrawIndexed(cb, a, b, c, d, e);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDrawIndirect(cb, b, o, n, s);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDrawIndexedIndirect(cb, b, o, n, s);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                VkDeviceSize co, uint32_t m, uint32_t s)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDrawIndirectCount(cb, b, o, cbuf, co, m, s);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                       VkDeviceSize co, uint32_t m, uint32_t s)
{
    DeviceEntry *de = get_device_entry(cb);
    if (de && !trace_skipping(cb, 0)) de->next_CmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, m, s);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    DeviceEntry *de = get_device_entry(cb);
    watch_dispatch(cb, x, y, z, 0);
    if (de && !trace_skipping(cb, 1)) de->next_CmdDispatch(cb, x, y, z);
}
static VKAPI_ATTR void VKAPI_CALL trace_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    DeviceEntry *de = get_device_entry(cb);
    watch_dispatch(cb, 0, 0, 0, 1);
    if (de && !trace_skipping(cb, 1)) de->next_CmdDispatchIndirect(cb, b, o);
}

static void trace_submit_cbs(VkQueue queue, uint32_t ncb, const VkCommandBuffer *cbs)
{
    if (!trace_enabled() || !ncb) return;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&g_tlock);
    /* Build the record; it is only kept in the ring when the submit binds a
     * pipeline: vkd3d sends many empty/copy-only submits that would push the real
     * work out of the ring before the fault is noticed. */
    static TSubmit scratch;        /* under g_tlock; the oldest kept slot is not overwritten by an empty submit */
    TSubmit *s = &scratch;
    s->seq = ++g_tall;
    s->queue = queue;
    s->t = g_tlast_any = ts.tv_sec + ts.tv_nsec / 1e9;
    s->ncb = ncb; s->binds = 0; s->np = 0; s->empty_after = 0;
    for (uint32_t i = 0; i < ncb; i++) {
        TCb *t = trace_cb(cbs[i], 0);
        if (!t) continue;
        s->binds += t->n;
        for (uint32_t j = 0; j < t->n && s->np < TR_MAXP; j++) {
            int dup = 0;
            for (uint32_t k = 0; k < s->np; k++) if (s->p[k] == t->p[j]) { dup = 1; break; }
            if (!dup) s->p[s->np++] = t->p[j];
        }
    }
    if (s->binds) g_tring[g_tseq++ % TR_RING] = *s;
    else if (g_tseq) g_tring[(g_tseq - 1) % TR_RING].empty_after++;
    pthread_mutex_unlock(&g_tlock);
}

static void trace_submit1(VkQueue q, uint32_t n, const VkSubmitInfo *s)
{
    if (!trace_enabled()) return;
    for (uint32_t i = 0; s && i < n; i++)
        trace_submit_cbs(q, s[i].commandBufferCount, s[i].pCommandBuffers);
}

static void trace_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s)
{
    if (!trace_enabled()) return;
    for (uint32_t i = 0; s && i < n; i++) {
        VkCommandBuffer cbs[64];
        uint32_t m = s[i].commandBufferInfoCount < 64 ? s[i].commandBufferInfoCount : 64;
        for (uint32_t j = 0; j < m; j++) cbs[j] = s[i].pCommandBufferInfos[j].commandBuffer;
        trace_submit_cbs(q, m, cbs);
    }
}

static const char *trace_stage_name(uint32_t st)
{
    switch (st) {
    case VK_SHADER_STAGE_VERTEX_BIT: return "vs";
    case VK_SHADER_STAGE_FRAGMENT_BIT: return "fs";
    case VK_SHADER_STAGE_COMPUTE_BIT: return "cs";
    case VK_SHADER_STAGE_GEOMETRY_BIT: return "gs";
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return "tcs";
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return "tes";
    default: return "?";
    }
}

/* Called once from device_lost_hit(). No lock: the device is dead, other
 * threads may be stuck holding nothing of ours; take it with trylock. */
static void trace_dump(void)
{
    if (!trace_enabled()) return;
    int locked = pthread_mutex_trylock(&g_tlock) == 0;
    FILE *f = fopen("/tmp/mali-compat-trace.log", "w");
    if (!f) { if (locked) pthread_mutex_unlock(&g_tlock); return; }
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
    fprintf(f, "=== %02d:%02d:%02d DEVICE_LOST: last %d submits WITH pipeline binds (of %llu submits in all), most recent first ===\n",
            tm.tm_hour, tm.tm_min, tm.tm_sec, TR_RING, (unsigned long long)g_tall);
    mkdir("/tmp/mali-trace-spv", 0755);
    double tlast = g_tlast_any;
    for (uint64_t k = 0; k < TR_RING && k < g_tseq; k++) {
        TSubmit *s = &g_tring[(g_tseq - 1 - k) % TR_RING];
        fprintf(f, "submit #%llu queue %p  t-%.3f s  cbs %u  binds %u  pipelines %u  (then %llu submits without binds):\n",
                (unsigned long long)s->seq, (void *)s->queue, tlast - s->t, s->ncb, s->binds, s->np,
                (unsigned long long)s->empty_after);
        for (uint32_t i = 0; i < s->np; i++) {
            TPipe *tp = s->p[i] < g_tcap ? g_tbyid[s->p[i]] : NULL;
            if (!tp) { fprintf(f, "   #0 (unknown pipeline)\n"); continue; }
            fprintf(f, "   #%u %s", tp->id, tp->bp == VK_PIPELINE_BIND_POINT_COMPUTE ? "compute " : "graphics");
            for (int j = 0; j < tp->n; j++) {
                fprintf(f, " %s=%016llx", trace_stage_name(tp->st[j]), (unsigned long long)tp->h[j]);
                if (k < 4) {   /* SPIR-V of the submits most likely in flight */
                    char path[96];
                    snprintf(path, sizeof(path), "/tmp/mali-trace-spv/%016llx.spv", (unsigned long long)tp->h[j]);
                    if (access(path, F_OK) != 0) {
                        SpvBlob *b = (SpvBlob *)u64map_get(&g_tspv, tp->h[j]);
                        FILE *o = b ? fopen(path, "wb") : NULL;
                        if (o) { fwrite(b->code, 1, b->size, o); fclose(o); }
                    }
                }
            }
            fprintf(f, "\n");
        }
    }
    if (watch_enabled()) {
        fprintf(f, "=== WATCH %016llx: %llu dispatches recorded, %llu with set 1/2/4 missing; last %d, most recent first ===\n",
                (unsigned long long)g_watch_hash, (unsigned long long)g_wn, (unsigned long long)g_wmissing, TW_RING);
        for (uint64_t k = 0; k < TW_RING && k < g_wn; k++) {
            TWatch *w = &g_wring[(g_wn - 1 - k) % TW_RING];
            fprintf(f, "t-%.3f cb=%p pipe#%u %s %u,%u,%u sets:", tlast - w->t, (void *)w->cb, w->pid,
                    w->indirect ? "indirect" : "dispatch", w->gx, w->gy, w->gz);
            for (int i = 0; i < 8; i++) if (w->set[i]) fprintf(f, " %d=%p(lay %p)", i, (void *)w->set[i], (void *)w->lay[i]);
            fprintf(f, " | pc(mask %llx):", (unsigned long long)w->pcmask);
            for (int i = 0; i < 4; i++) fprintf(f, " %08x", w->pc[i]);
            fprintf(f, "\n");
        }
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (locked) pthread_mutex_unlock(&g_tlock);
    fprintf(stderr, "mali-compat: TRACE of in-flight pipelines written to /tmp/mali-compat-trace.log\n");
}

#define TR_PROC(fname, field, fn) \
    if (strcmp(pName, fname) == 0) return de->field ? (PFN_vkVoidFunction)fn : NULL
static PFN_vkVoidFunction trace_device_proc(DeviceEntry *de, const char *pName)
{
    if (!trace_enabled() || strncmp(pName, "vkCmd", 5) != 0)
        return NULL;
    TR_PROC("vkCmdBindPipeline", next_CmdBindPipeline, trace_vkCmdBindPipeline);
    if (watch_enabled()) {
        TR_PROC("vkCmdBindDescriptorSets", next_CmdBindDescriptorSets, trace_vkCmdBindDescriptorSets);
        TR_PROC("vkCmdPushConstants", next_CmdPushConstants, trace_vkCmdPushConstants);
    }
    if (trace_skip_count() > 0 || watch_enabled()) {
        TR_PROC("vkCmdDraw", next_CmdDraw, trace_vkCmdDraw);
        TR_PROC("vkCmdDrawIndexed", next_CmdDrawIndexed, trace_vkCmdDrawIndexed);
        TR_PROC("vkCmdDrawIndirect", next_CmdDrawIndirect, trace_vkCmdDrawIndirect);
        TR_PROC("vkCmdDrawIndexedIndirect", next_CmdDrawIndexedIndirect, trace_vkCmdDrawIndexedIndirect);
        TR_PROC("vkCmdDrawIndirectCount", next_CmdDrawIndirectCount, trace_vkCmdDrawIndirectCount);
        TR_PROC("vkCmdDrawIndirectCountKHR", next_CmdDrawIndirectCount, trace_vkCmdDrawIndirectCount);
        TR_PROC("vkCmdDrawIndexedIndirectCount", next_CmdDrawIndexedIndirectCount, trace_vkCmdDrawIndexedIndirectCount);
        TR_PROC("vkCmdDrawIndexedIndirectCountKHR", next_CmdDrawIndexedIndirectCount, trace_vkCmdDrawIndexedIndirectCount);
        TR_PROC("vkCmdDispatch", next_CmdDispatch, trace_vkCmdDispatch);
        TR_PROC("vkCmdDispatchIndirect", next_CmdDispatchIndirect, trace_vkCmdDispatchIndirect);
    }
    return NULL;
}
#undef TR_PROC
