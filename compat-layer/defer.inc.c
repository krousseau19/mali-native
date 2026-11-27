/* ---- MALI_COMPAT_DEFER_DESTROY=1: deferred destruction of GPU-visible objects ----
 *
 * On Windows (WDDM VidMm) and on Linux amdgpu/nouveau/i915, freeing memory that
 * in-flight GPU work still uses is harmless in practice: the kernel keeps the
 * pages alive until the job fences signal. D3D12 games and vkd3d-proton
 * routinely rely on that (resource released a frame "too early").
 *
 * Mali CSF submits command streams from user space: kbase has no idea what the
 * GPU still references, so vkFreeMemory / vkDestroyPipeline / ... unmap at once.
 * The VA range is then reused by the next allocation (e.g. textures streamed in
 * while a new area loads) and the GPU reads texture data as descriptors or CS
 * instructions: ADC TRANSLATION_FAULT at small garbage VAs + INSTR_INVALID_ENC /
 * DATA_INVALID_FAULT on sibling CS queues, or CSF firmware PERMISSION_FAULT when
 * it signals a sync object whose memory went away.
 *
 * After every application submit the layer issues an empty vkQueueSubmit with a
 * layer fence (a fence covers all prior work on the queue; the app's batches are
 * never modified - an earlier version appended a timeline signal to them, which
 * is only batch-scoped and coincided with load-time hangs). A destroy/free call
 * records the last submit ticket of every queue; the real destroy runs (reaper
 * thread) once all those fences have signalled. If nothing is in flight it runs
 * at once. MALI_COMPAT_DEFER_DESTROY=2 keeps only the tracking + HANG reports.
 * The number of objects that WERE still in flight at destroy time is logged:
 * that is the evidence for the bug, and each one is a fault this avoided.
 */

enum {
    DF_MEMORY, DF_BUFFER, DF_IMAGE, DF_BUFFER_VIEW, DF_IMAGE_VIEW, DF_SAMPLER,
    DF_PIPELINE, DF_DESCRIPTOR_POOL, DF_QUERY_POOL, DF_SEMAPHORE, DF_FENCE, DF_EVENT,
    DF_NTYPES
};
static const char *const df_names[DF_NTYPES] = {
    "mem", "buf", "img", "bview", "iview", "sampler", "pipe", "dpool", "qpool", "sem", "fence", "event"
};

#define DF_MAX_QUEUES 16

typedef struct DeferEntry {
    struct DeferEntry *next;
    int type;
    uint64_t handle;
    uint64_t target[DF_MAX_QUEUES];
    struct timespec t0;
} DeferEntry;

#define DF_FR 64
typedef struct {
    VkQueue queue;
    uint64_t submitted;     /* ticket of the last successful app submit */
    uint64_t completed;     /* highest ticket whose fence has signalled */
    /* After every app submit the layer does an EMPTY vkQueueSubmit with a fence:
     * a fence covers all work submitted before it on that queue (a semaphore
     * signal only covers its own batch), and the app's batches stay untouched. */
    VkFence fr[DF_FR];
    uint64_t ft[DF_FR];
    uint32_t fh, fn;
    struct {                /* waits of the last submits, for HANG reports */
        uint64_t val; uint32_t nw;
        uint64_t ws[8], wv[8];
    } ring[16];
} DeferQueue;

typedef struct DeferState {
    VkDevice device;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkDestroyBufferView DestroyBufferView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkDestroySampler DestroySampler;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
    PFN_vkDestroyQueryPool DestroyQueryPool;
    PFN_vkDestroySemaphore DestroySemaphore;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkDestroyEvent DestroyEvent;
    PFN_vkSignalSemaphore SignalSemaphore;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateFence CreateFence;
    PFN_vkGetFenceStatus GetFenceStatus;
    PFN_vkResetFences ResetFences;
    PFN_vkWaitForFences WaitForFences;
    int diag_only;          /* MALI_COMPAT_DEFER_DESTROY=2: HANG reports, no deferral */

    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    int thread_started, stop, shutdown, lost;
    DeferQueue q[DF_MAX_QUEUES];
    int nq;
    DeferEntry *head, *tail;
    uint32_t pending;
    /* stats */
    uint64_t in_flight[DF_NTYPES];  /* still referenced by in-flight work at destroy time */
    uint64_t immediate;
    uint64_t max_pending;
    double max_wait_ms;
    double last_log;
    uint64_t logged_total;
} DeferState;

static int defer_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MALI_COMPAT_DEFER_DESTROY");
        v = (e && (e[0] == '1' || e[0] == '2')) ? e[0] - '0' : 0;
    }
    return v;
}

static double df_now(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void df_real_destroy(DeferState *s, int type, uint64_t h)
{
    VkDevice d = s->device;
    switch (type) {
    case DF_MEMORY:          s->FreeMemory(d, (VkDeviceMemory)h, NULL); break;
    case DF_BUFFER:          s->DestroyBuffer(d, (VkBuffer)h, NULL); break;
    case DF_IMAGE:           s->DestroyImage(d, (VkImage)h, NULL); break;
    case DF_BUFFER_VIEW:     s->DestroyBufferView(d, (VkBufferView)h, NULL); break;
    case DF_IMAGE_VIEW:      s->DestroyImageView(d, (VkImageView)h, NULL); break;
    case DF_SAMPLER:         s->DestroySampler(d, (VkSampler)h, NULL); break;
    case DF_PIPELINE:        s->DestroyPipeline(d, (VkPipeline)h, NULL); break;
    case DF_DESCRIPTOR_POOL: s->DestroyDescriptorPool(d, (VkDescriptorPool)h, NULL); break;
    case DF_QUERY_POOL:      s->DestroyQueryPool(d, (VkQueryPool)h, NULL); break;
    case DF_SEMAPHORE:       s->DestroySemaphore(d, (VkSemaphore)h, NULL); break;
    case DF_FENCE:           s->DestroyFence(d, (VkFence)h, NULL); break;
    case DF_EVENT:           s->DestroyEvent(d, (VkEvent)h, NULL); break;
    }
}

/* Pops signalled fences of queue i (lock held); returns 0 on device lost. */
static int df_poll_queue(DeferState *s, int i)
{
    DeferQueue *q = &s->q[i];
    while (q->fn) {
        VkResult r = s->GetFenceStatus(s->device, q->fr[q->fh]);
        if (r == VK_NOT_READY) break;
        if (r != VK_SUCCESS) { s->lost = 1; return 0; }
        q->completed = q->ft[q->fh];
        s->ResetFences(s->device, 1, &q->fr[q->fh]);
        q->fh = (q->fh + 1) % DF_FR;
        q->fn--;
    }
    if (!q->fn) q->completed = q->submitted;   /* no fence outstanding: everything finished */
    return 1;
}

/* completed[i] for every registered queue; returns 0 on device lost. Lock held. */
static int df_completed(DeferState *s, uint64_t *done)
{
    for (int i = 0; i < s->nq; i++) {
        if (!df_poll_queue(s, i)) return 0;
        done[i] = s->q[i].completed;
    }
    return 1;
}

static void df_log_stats(DeferState *s, int force)
{
    uint64_t tot = 0;
    for (int t = 0; t < DF_NTYPES; t++) tot += s->in_flight[t];
    double now = df_now();
    if (!force && (tot == s->logged_total || now - s->last_log < 30.0))
        return;
    s->last_log = now;
    s->logged_total = tot;
    char buf[512]; int o = 0;
    for (int t = 0; t < DF_NTYPES; t++)
        if (s->in_flight[t])
            o += snprintf(buf + o, sizeof(buf) - o, " %s=%llu", df_names[t], (unsigned long long)s->in_flight[t]);
    time_t tt = time(NULL); struct tm tm; localtime_r(&tt, &tm);
    fprintf(stderr, "mali-compat: DEFER %02d:%02d:%02d destroyed while GPU still busy:%s (total %llu, pending %u, max pending %llu, max wait %.1f ms, immediate %llu)\n",
            tm.tm_hour, tm.tm_min, tm.tm_sec, o ? buf : " none", (unsigned long long)tot, s->pending,
            (unsigned long long)s->max_pending, s->max_wait_ms, (unsigned long long)s->immediate);
}

/* Destroy every entry whose targets are reached (all, if force). Lock held; the
 * real destroys run with the lock released. */
static void df_reap(DeferState *s, int force)
{
    uint64_t done[DF_MAX_QUEUES] = {0};
    if (!force && !s->lost && !df_completed(s, done))
        force = 1;
    if (s->lost) force = 1;
    DeferEntry *ready = NULL, **pp = &s->head, *prev = NULL;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    while (*pp) {
        DeferEntry *e = *pp;
        int ok = 1;
        if (!force)
            for (int i = 0; i < s->nq; i++)
                if (done[i] < e->target[i]) { ok = 0; break; }
        if (ok) {
            *pp = e->next;
            if (s->tail == e) s->tail = prev;
            s->pending--;
            double w = (now.tv_sec - e->t0.tv_sec) * 1e3 + (now.tv_nsec - e->t0.tv_nsec) / 1e6;
            if (w > s->max_wait_ms) s->max_wait_ms = w;
            e->next = ready;
            ready = e;
        } else {
            prev = e;
            pp = &e->next;
        }
    }
    if (!ready) return;
    pthread_mutex_unlock(&s->lock);
    /* ready is reversed; restore FIFO order (buffer before its memory, etc.) */
    DeferEntry *fifo = NULL;
    while (ready) { DeferEntry *n = ready->next; ready->next = fifo; fifo = ready; ready = n; }
    while (fifo) {
        DeferEntry *n = fifo->next;
        df_real_destroy(s, fifo->type, fifo->handle);
        free(fifo);
        fifo = n;
    }
    pthread_mutex_lock(&s->lock);
}

static void *df_thread(void *arg)
{
    DeferState *s = (DeferState *)arg;
    pthread_mutex_lock(&s->lock);
    while (!s->stop) {
        if (!s->head) {
            pthread_cond_wait(&s->cond, &s->lock);
            continue;
        }
        df_reap(s, 0);
        df_log_stats(s, 0);
        if (s->head) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 1000000;   /* 1 ms poll while something is pending */
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&s->cond, &s->lock, &ts);
        }
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

/* Returns 1 if the object was queued (caller must not destroy it). */
static int defer_destroy(DeviceEntry *de, int type, uint64_t h, const VkAllocationCallbacks *alloc)
{
    DeferState *s = de ? de->defer : NULL;
    if (!s || !h || alloc || s->shutdown || s->lost || s->diag_only)
        return 0;
    pthread_mutex_lock(&s->lock);
    if (s->nq == 0) { pthread_mutex_unlock(&s->lock); return 0; }
    uint64_t done[DF_MAX_QUEUES] = {0};
    int busy = 0;
    if (df_completed(s, done)) {
        for (int i = 0; i < s->nq; i++)
            if (done[i] < __atomic_load_n(&s->q[i].submitted, __ATOMIC_ACQUIRE)) { busy = 1; break; }
    }
    /* Keep the app's destroy ORDER: while anything is queued, queue this too
     * (else an image destroyed at once would die before its still-queued view). */
    if ((!busy && !s->head) || s->lost) {
        s->immediate++;
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    DeferEntry *e = (DeferEntry *)calloc(1, sizeof(*e));
    if (!e) { pthread_mutex_unlock(&s->lock); return 0; }
    e->type = type;
    e->handle = h;
    for (int i = 0; i < s->nq; i++)
        e->target[i] = __atomic_load_n(&s->q[i].submitted, __ATOMIC_ACQUIRE);
    clock_gettime(CLOCK_MONOTONIC, &e->t0);
    if (s->tail) s->tail->next = e; else s->head = e;
    s->tail = e;
    s->pending++;
    if (s->pending > s->max_pending) s->max_pending = s->pending;
    s->in_flight[type]++;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 1;
}

static int df_queue_index(DeferState *s, VkQueue queue)
{
    int n = __atomic_load_n(&s->nq, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (s->q[i].queue == queue) return i;
    pthread_mutex_lock(&s->lock);
    int idx = -1;
    for (int i = 0; i < s->nq; i++)
        if (s->q[i].queue == queue) { idx = i; break; }
    if (idx < 0 && s->nq < DF_MAX_QUEUES) {
        DeferQueue *q = &s->q[s->nq];
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        int ok = 1;
        for (int f = 0; f < DF_FR && ok; f++)
            ok = s->CreateFence(s->device, &fci, NULL, &q->fr[f]) == VK_SUCCESS;
        if (ok) {
            idx = s->nq;
            q->queue = queue;
            __atomic_store_n(&s->nq, idx + 1, __ATOMIC_RELEASE);
            fprintf(stderr, "mali-compat: deferred destroy: tracking queue %d (%p)\n", idx, (void *)queue);
        }
    }
    pthread_mutex_unlock(&s->lock);
    return idx;
}

/* ---- hang diagnosis: highest value ever submitted/CPU-signalled per semaphore ----
 * A vkWaitSemaphores that blocks > 5 s logs, for every semaphore it waits on, the
 * wanted value, the current value and the highest signal value ever handed to the
 * driver. max < wanted: nobody submitted the signal (app-side wait-before-signal);
 * max >= wanted but current < wanted: the driver/GPU lost or never ran it. */
#define SIGT_N 16384
static struct { uint64_t sem, maxv; int destroyed; } g_sigt[SIGT_N];
static pthread_mutex_t g_sigt_lock = PTHREAD_MUTEX_INITIALIZER;
static void sigt_note(uint64_t sem, uint64_t v)
{
    if (!sem) return;
    uint32_t h = (uint32_t)((sem * 0x9E3779B97F4A7C15ull) >> 50) & (SIGT_N - 1);
    pthread_mutex_lock(&g_sigt_lock);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (SIGT_N - 1)) {
        if (g_sigt[h].sem == sem || g_sigt[h].sem == 0) {
            g_sigt[h].sem = sem;
            if (v > g_sigt[h].maxv) g_sigt[h].maxv = v;
            break;
        }
    }
    pthread_mutex_unlock(&g_sigt_lock);
}
static void sigt_mark_destroyed(uint64_t sem)
{
    uint32_t h = (uint32_t)((sem * 0x9E3779B97F4A7C15ull) >> 50) & (SIGT_N - 1);
    pthread_mutex_lock(&g_sigt_lock);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (SIGT_N - 1)) {
        if (g_sigt[h].sem == sem || g_sigt[h].sem == 0) { g_sigt[h].sem = sem; g_sigt[h].destroyed = 1; break; }
    }
    pthread_mutex_unlock(&g_sigt_lock);
}
static int sigt_destroyed(uint64_t sem)
{
    uint32_t h = (uint32_t)((sem * 0x9E3779B97F4A7C15ull) >> 50) & (SIGT_N - 1);
    int d = 0;
    pthread_mutex_lock(&g_sigt_lock);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (SIGT_N - 1)) {
        if (g_sigt[h].sem == sem) { d = g_sigt[h].destroyed; break; }
        if (g_sigt[h].sem == 0) break;
    }
    pthread_mutex_unlock(&g_sigt_lock);
    return d;
}
static int sigt_get(uint64_t sem, uint64_t *v)
{
    uint32_t h = (uint32_t)((sem * 0x9E3779B97F4A7C15ull) >> 50) & (SIGT_N - 1);
    int found = 0;
    pthread_mutex_lock(&g_sigt_lock);
    for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (SIGT_N - 1)) {
        if (g_sigt[h].sem == sem) { *v = g_sigt[h].maxv; found = 1; break; }
        if (g_sigt[h].sem == 0) break;
    }
    pthread_mutex_unlock(&g_sigt_lock);
    return found;
}
static void sigt_note_submit2(uint32_t n, const VkSubmitInfo2 *subs)
{
    for (uint32_t i = 0; subs && i < n; i++)
        for (uint32_t j = 0; j < subs[i].signalSemaphoreInfoCount; j++)
            sigt_note((uint64_t)subs[i].pSignalSemaphoreInfos[j].semaphore, subs[i].pSignalSemaphoreInfos[j].value);
}
static void sigt_note_submit1(uint32_t n, const VkSubmitInfo *subs)
{
    for (uint32_t i = 0; subs && i < n; i++) {
        const VkTimelineSemaphoreSubmitInfo *t = NULL;
        for (const VkBaseInStructure *c = (const VkBaseInStructure *)subs[i].pNext; c; c = c->pNext)
            if (c->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
                t = (const VkTimelineSemaphoreSubmitInfo *)c;
        for (uint32_t j = 0; j < subs[i].signalSemaphoreCount; j++)
            sigt_note((uint64_t)subs[i].pSignalSemaphores[j],
                      (t && j < t->signalSemaphoreValueCount && t->pSignalSemaphoreValues) ? t->pSignalSemaphoreValues[j] : 1);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL defer_vkSignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo *si)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->defer) return VK_ERROR_INITIALIZATION_FAILED;
    if (si) sigt_note((uint64_t)si->semaphore, si->value);
    return de->defer->SignalSemaphore(device, si);
}

/* Chunked vkWaitSemaphores that reports waits stuck for more than 5 s. */
static VkResult defer_wait_semaphores(DeviceEntry *de, VkDevice device, const VkSemaphoreWaitInfo *wi,
                                      uint64_t timeout, PFN_vkWaitSemaphores next)
{
    DeferState *s = de->defer;
    const uint64_t CH = 5000000000ull;
    if (!s || !wi || timeout <= CH)
        return next(device, wi, timeout);
    uint64_t left = timeout;
    double t0 = df_now(), last = 0;
    for (;;) {
        uint64_t step = left < CH ? left : CH;
        VkResult r = next(device, wi, step);
        if (r != VK_TIMEOUT || left <= CH)
            return r;
        if (timeout != UINT64_MAX) left -= step;
        double now = df_now();
        if (now - last >= 30.0 || last == 0) {
            last = now;
            time_t tt = time(NULL); struct tm tm; localtime_r(&tt, &tm);
            fprintf(stderr, "mali-compat: HANG %02d:%02d:%02d vkWaitSemaphores blocked %.0f s (%s of %u):\n",
                    tm.tm_hour, tm.tm_min, tm.tm_sec, now - t0,
                    (wi->flags & VK_SEMAPHORE_WAIT_ANY_BIT) ? "any" : "all", wi->semaphoreCount);
            for (uint32_t i = 0; i < wi->semaphoreCount && i < 16; i++) {
                uint64_t cur = 0, mx = 0;
                VkResult cr = s->GetSemaphoreCounterValue(device, wi->pSemaphores[i], &cur);
                int known = sigt_get((uint64_t)wi->pSemaphores[i], &mx);
                fprintf(stderr, "mali-compat:   sem %p want %llu cur %llu%s max-signal-submitted %s%llu -> %s\n",
                        (void *)wi->pSemaphores[i], (unsigned long long)wi->pValues[i], (unsigned long long)cur,
                        cr ? " (query failed)" : "", known ? "" : "none/", (unsigned long long)mx,
                        cur >= wi->pValues[i] ? "already reached (driver missed wakeup?)"
                        : (known && mx >= wi->pValues[i]) ? "SUBMITTED BUT NOT SIGNALLED (driver/GPU)"
                        : "never submitted (app waits before signal)");
            }
            pthread_mutex_lock(&s->lock);
            for (int i = 0; i < s->nq; i++) {
                df_poll_queue(s, i);
                uint64_t c = s->q[i].completed;
                fprintf(stderr, "mali-compat:   layer queue %d (%p): submitted %llu completed %llu\n", i,
                        (void *)s->q[i].queue, (unsigned long long)s->q[i].submitted, (unsigned long long)c);
                for (int k = 0; k < 16; k++) {
                    __typeof__(s->q[i].ring[0]) *e = &s->q[i].ring[k];
                    if (!e->val || e->val <= c) continue;
                    fprintf(stderr, "mali-compat:     pending submit #%llu waits on %u semaphore(s):\n",
                            (unsigned long long)e->val, e->nw);
                    for (uint32_t w = 0; w < e->nw && w < 8; w++) {
                        uint64_t cur = 0, mx = 0;
                        VkResult cr = s->GetSemaphoreCounterValue(device, (VkSemaphore)e->ws[w], &cur);
                        int known = sigt_get(e->ws[w], &mx);
                        fprintf(stderr, "mali-compat:       sem %p value %llu cur %s%llu max-signal-submitted %s%llu%s\n",
                                (void *)e->ws[w], (unsigned long long)e->wv[w], cr ? "(binary/err) " : "",
                                (unsigned long long)cur, known ? "" : "none/", (unsigned long long)mx,
                                sigt_destroyed(e->ws[w]) ? " DESTROYED-BY-APP" : "");
                    }
                }
            }
            fprintf(stderr, "mali-compat:   deferred objects pending: %u\n", s->pending);
            pthread_mutex_unlock(&s->lock);
        }
    }
}

/* After a successful app submit: ticket + empty fenced submit (queue externally synchronized). */
static void df_after_submit(DeferState *s, int qi, uint32_t nw, const uint64_t *ws, const uint64_t *wv)
{
    DeferQueue *q = &s->q[qi];
    pthread_mutex_lock(&s->lock);
    if (q->fn == DF_FR) {                       /* ring full: wait for the oldest */
        pthread_mutex_unlock(&s->lock);
        s->WaitForFences(s->device, 1, &q->fr[q->fh], VK_TRUE, 2000000000ull);
        pthread_mutex_lock(&s->lock);
        df_poll_queue(s, qi);
    }
    uint64_t val = q->submitted + 1;
    __typeof__(q->ring[0]) *e = &q->ring[val % 16];
    e->val = val; e->nw = nw < 8 ? nw : 8;
    for (uint32_t w = 0; w < e->nw; w++) { e->ws[w] = ws[w]; e->wv[w] = wv[w]; }
    if (q->fn < DF_FR) {
        uint32_t slot = (q->fh + q->fn) % DF_FR;
        if (s->QueueSubmit(q->queue, 0, NULL, q->fr[slot]) == VK_SUCCESS) {
            q->ft[slot] = val;
            q->fn++;
        }
    }
    __atomic_store_n(&q->submitted, val, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->lock);
}

static VkResult defer_submit2(DeviceEntry *de, VkQueue queue, uint32_t n, const VkSubmitInfo2 *subs,
                              VkFence fence, PFN_vkQueueSubmit2 next)
{
    DeferState *s = de->defer;
    if (s) sigt_note_submit2(n, subs);
    int qi = (s && n && subs) ? df_queue_index(s, queue) : -1;
    VkResult r = next(queue, n, subs, fence);
    if (r == VK_SUCCESS && qi >= 0) {
        uint64_t ws[8], wv[8]; uint32_t nw = 0;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t j = 0; j < subs[i].waitSemaphoreInfoCount && nw < 8; j++, nw++) {
                ws[nw] = (uint64_t)subs[i].pWaitSemaphoreInfos[j].semaphore;
                wv[nw] = subs[i].pWaitSemaphoreInfos[j].value;
            }
        df_after_submit(s, qi, nw, ws, wv);
    }
    return r;
}

static VkResult defer_submit1(DeviceEntry *de, VkQueue queue, uint32_t n, const VkSubmitInfo *subs,
                              VkFence fence, PFN_vkQueueSubmit next)
{
    DeferState *s = de->defer;
    if (s) sigt_note_submit1(n, subs);
    int qi = (s && n && subs) ? df_queue_index(s, queue) : -1;
    VkResult r = next(queue, n, subs, fence);
    if (r == VK_SUCCESS && qi >= 0) {
        uint64_t ws[8], wv[8]; uint32_t nw = 0;
        for (uint32_t i = 0; i < n; i++) {
            const VkTimelineSemaphoreSubmitInfo *t = NULL;
            for (const VkBaseInStructure *c = (const VkBaseInStructure *)subs[i].pNext; c; c = c->pNext)
                if (c->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
                    t = (const VkTimelineSemaphoreSubmitInfo *)c;
            for (uint32_t j = 0; j < subs[i].waitSemaphoreCount && nw < 8; j++, nw++) {
                ws[nw] = (uint64_t)subs[i].pWaitSemaphores[j];
                wv[nw] = (t && j < t->waitSemaphoreValueCount && t->pWaitSemaphoreValues) ? t->pWaitSemaphoreValues[j] : 0;
            }
        }
        df_after_submit(s, qi, nw, ws, wv);
    }
    return r;
}

static void defer_init_device(DeviceEntry *de, PFN_vkGetDeviceProcAddr gdpa, VkDevice device)
{
    if (!defer_enabled())
        return;
    DeferState *s = (DeferState *)calloc(1, sizeof(*s));
    if (!s) return;
    s->device = device;
#define DFP(f, name) s->f = (PFN_vk##f)gdpa(device, name)
    DFP(CreateSemaphore, "vkCreateSemaphore");
    DFP(GetSemaphoreCounterValue, "vkGetSemaphoreCounterValue");
    if (!s->GetSemaphoreCounterValue) DFP(GetSemaphoreCounterValue, "vkGetSemaphoreCounterValueKHR");
    DFP(DeviceWaitIdle, "vkDeviceWaitIdle");
    DFP(FreeMemory, "vkFreeMemory");
    DFP(DestroyBuffer, "vkDestroyBuffer");
    DFP(DestroyImage, "vkDestroyImage");
    DFP(DestroyBufferView, "vkDestroyBufferView");
    DFP(DestroyImageView, "vkDestroyImageView");
    DFP(DestroySampler, "vkDestroySampler");
    DFP(DestroyPipeline, "vkDestroyPipeline");
    DFP(DestroyDescriptorPool, "vkDestroyDescriptorPool");
    DFP(DestroyQueryPool, "vkDestroyQueryPool");
    DFP(DestroySemaphore, "vkDestroySemaphore");
    DFP(DestroyFence, "vkDestroyFence");
    DFP(DestroyEvent, "vkDestroyEvent");
    DFP(QueueSubmit, "vkQueueSubmit");
    DFP(CreateFence, "vkCreateFence");
    DFP(GetFenceStatus, "vkGetFenceStatus");
    DFP(ResetFences, "vkResetFences");
    DFP(WaitForFences, "vkWaitForFences");
    DFP(DestroySwapchainKHR, "vkDestroySwapchainKHR");
    DFP(SignalSemaphore, "vkSignalSemaphore");
    if (!s->SignalSemaphore) DFP(SignalSemaphore, "vkSignalSemaphoreKHR");
#undef DFP
    if (!s->CreateSemaphore || !s->GetSemaphoreCounterValue || !s->DeviceWaitIdle || !s->FreeMemory ||
        !s->DestroyBuffer || !s->DestroyImage || !s->DestroyBufferView || !s->DestroyImageView ||
        !s->DestroySampler || !s->DestroyPipeline || !s->DestroyDescriptorPool || !s->DestroyQueryPool ||
        !s->DestroySemaphore || !s->DestroyFence || !s->DestroyEvent || !s->SignalSemaphore ||
        !s->QueueSubmit || !s->CreateFence || !s->GetFenceStatus || !s->ResetFences || !s->WaitForFences) {
        fprintf(stderr, "mali-compat: deferred destroy DISABLED (missing entry points)\n");
        free(s);
        return;
    }
    /* timelineSemaphore must be enabled on the device: probe once. */
    VkSemaphoreTypeCreateInfo tci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                     .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &tci};
    VkSemaphore probe;
    if (s->CreateSemaphore(device, &sci, NULL, &probe) != VK_SUCCESS) {
        fprintf(stderr, "mali-compat: deferred destroy DISABLED (no timeline semaphores on this device)\n");
        free(s);
        return;
    }
    s->DestroySemaphore(device, probe, NULL);
    s->diag_only = defer_enabled() == 2;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    if (pthread_create(&s->thread, NULL, df_thread, s) == 0)
        s->thread_started = 1;
    else {
        fprintf(stderr, "mali-compat: deferred destroy DISABLED (thread)\n");
        free(s);
        return;
    }
    de->defer = s;
    fprintf(stderr, s->diag_only ? "mali-compat: deferred destroy DIAGNOSTIC ONLY (HANG reports, nothing deferred)\n"
                                 : "mali-compat: deferred destroy ENABLED (objects freed only after the GPU is done with them)\n");
}

/* Called first thing in vkDestroyDevice (app has already waited idle by spec). */
static void defer_destroy_device(DeviceEntry *de)
{
    DeferState *s = de->defer;
    if (!s) return;
    s->DeviceWaitIdle(s->device);
    pthread_mutex_lock(&s->lock);
    s->stop = 1;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    if (s->thread_started) pthread_join(s->thread, NULL);
    pthread_mutex_lock(&s->lock);
    df_reap(s, 1);
    df_log_stats(s, 1);
    s->shutdown = 1;
    for (int i = 0; i < s->nq; i++)
        for (int f = 0; f < DF_FR; f++)
            s->DestroyFence(s->device, s->q[i].fr[f], NULL);
    pthread_mutex_unlock(&s->lock);
    de->defer = NULL;
    free(s);
}

static void defer_on_device_lost(DeviceEntry *de)
{
    DeferState *s = de ? de->defer : NULL;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->lost = 1;
    df_log_stats(s, 1);
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

/* Wait for every queued object's work and destroy them all now (lock not held). */
static void defer_flush(DeferState *s)
{
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < s->nq; i++) {
        DeferQueue *q = &s->q[i];
        if (q->fn) {
            VkFence last = q->fr[(q->fh + q->fn - 1) % DF_FR];
            pthread_mutex_unlock(&s->lock);
            s->WaitForFences(s->device, 1, &last, VK_TRUE, 3000000000ull);
            pthread_mutex_lock(&s->lock);
        }
    }
    df_reap(s, 1);
    pthread_mutex_unlock(&s->lock);
}

/* Swapchain images die with the swapchain: queued views of them must go first. */
static VKAPI_ATTR void VKAPI_CALL defer_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR sc,
                                                              const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->defer) return;
    if (de->defer->head) defer_flush(de->defer);
    de->defer->DestroySwapchainKHR(device, sc, alloc);
}

/* ---- hooks for objects the BC module does not already intercept ---- */
#define DF_HOOK(Fn, Type, Handle, TYPEID)                                                   \
    static VKAPI_ATTR void VKAPI_CALL defer_vk##Fn(VkDevice device, Type h,                \
                                                   const VkAllocationCallbacks *alloc)      \
    {                                                                                       \
        DeviceEntry *de = get_device_entry(device);                                         \
        if (!de || !de->defer) return;                                                      \
        if (!defer_destroy(de, TYPEID, (uint64_t)(Handle), alloc))                          \
            de->defer->Fn(device, h, alloc);                                                \
    }
DF_HOOK(FreeMemory, VkDeviceMemory, h, DF_MEMORY)
DF_HOOK(DestroyBuffer, VkBuffer, h, DF_BUFFER)
DF_HOOK(DestroyImage, VkImage, h, DF_IMAGE)
DF_HOOK(DestroyBufferView, VkBufferView, h, DF_BUFFER_VIEW)
DF_HOOK(DestroyImageView, VkImageView, h, DF_IMAGE_VIEW)
DF_HOOK(DestroySampler, VkSampler, h, DF_SAMPLER)
DF_HOOK(DestroyPipeline, VkPipeline, h, DF_PIPELINE)
DF_HOOK(DestroyDescriptorPool, VkDescriptorPool, h, DF_DESCRIPTOR_POOL)
DF_HOOK(DestroyQueryPool, VkQueryPool, h, DF_QUERY_POOL)
DF_HOOK(DestroyFence, VkFence, h, DF_FENCE)
DF_HOOK(DestroyEvent, VkEvent, h, DF_EVENT)
#undef DF_HOOK
static VKAPI_ATTR void VKAPI_CALL defer_vkDestroySemaphore(VkDevice device, VkSemaphore h,
                                                           const VkAllocationCallbacks *alloc)
{
    DeviceEntry *de = get_device_entry(device);
    if (!de || !de->defer) return;
    if (h) sigt_mark_destroyed((uint64_t)h);
    if (!defer_destroy(de, DF_SEMAPHORE, (uint64_t)h, alloc))
        de->defer->DestroySemaphore(device, h, alloc);
}

/* Used by the BC module's own FreeMemory/DestroyBuffer/DestroyImage hooks. */
static void defer_or_free_memory(DeviceEntry *de, VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a)
{
    if (!defer_destroy(de, DF_MEMORY, (uint64_t)m, a)) de->next_FreeMemory(d, m, a);
}
static void defer_or_destroy_buffer(DeviceEntry *de, VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    if (!defer_destroy(de, DF_BUFFER, (uint64_t)b, a)) de->next_DestroyBuffer(d, b, a);
}
static void defer_or_destroy_image(DeviceEntry *de, VkDevice d, VkImage i, const VkAllocationCallbacks *a)
{
    if (!defer_destroy(de, DF_IMAGE, (uint64_t)i, a)) de->next_DestroyImage(d, i, a);
}

#define DF_PROC(fname, fn) if (strcmp(pName, fname) == 0) return (PFN_vkVoidFunction)fn
static PFN_vkVoidFunction defer_device_proc(DeviceEntry *de, const char *pName)
{
    if (!de->defer || strncmp(pName, "vk", 2) != 0)
        return NULL;
    if (!emu_bc_enabled()) {   /* otherwise the BC hooks route these through defer_or_* */
        DF_PROC("vkFreeMemory", defer_vkFreeMemory);
        DF_PROC("vkDestroyBuffer", defer_vkDestroyBuffer);
        DF_PROC("vkDestroyImage", defer_vkDestroyImage);
    }
    DF_PROC("vkDestroyBufferView", defer_vkDestroyBufferView);
    DF_PROC("vkDestroyImageView", defer_vkDestroyImageView);
    DF_PROC("vkDestroySampler", defer_vkDestroySampler);
    DF_PROC("vkDestroyPipeline", defer_vkDestroyPipeline);
    DF_PROC("vkDestroyDescriptorPool", defer_vkDestroyDescriptorPool);
    DF_PROC("vkDestroyQueryPool", defer_vkDestroyQueryPool);
    DF_PROC("vkDestroySemaphore", defer_vkDestroySemaphore);
    DF_PROC("vkDestroyFence", defer_vkDestroyFence);
    DF_PROC("vkDestroyEvent", defer_vkDestroyEvent);
    DF_PROC("vkSignalSemaphore", defer_vkSignalSemaphore);
    if (de->defer->DestroySwapchainKHR) DF_PROC("vkDestroySwapchainKHR", defer_vkDestroySwapchainKHR);
    DF_PROC("vkSignalSemaphoreKHR", defer_vkSignalSemaphore);
    return NULL;
}
#undef DF_PROC
