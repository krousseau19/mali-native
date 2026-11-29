/* ---- Frame-pacing / stall diagnostics (MALI_COMPAT_STALL_MS=N, opt-in) ----
 * Logs to stderr every blocking call that lasts >= N ms, and every frame gap that
 * is abnormally long, with the time spent in this layer during that gap:
 *   STALL submit  : vkQueueSubmit[2] split into BC work / in-flight throttle / libmali submit
 *   STALL wait    : vkWaitForFences / vkWaitSemaphores / *WaitIdle (= waiting for the GPU)
 *   FRAME gap     : interval between two presents. The loader's order between this layer
 *                   and the WSI layer is not fixed (directory order; inside Steam's
 *                   pressure-vessel container the WSI is above this layer, with mali-vk it
 *                   is below):
 *                   - WSI above: presents never reach this layer; the WSI turns each
 *                     vkQueuePresentKHR into a submit WITHOUT command buffers, which is timed;
 *                   - WSI below: vkQueuePresentKHR itself is intercepted (st_present) and the
 *                     command-buffer-less heuristic is turned off.
 * A long FRAME gap whose time is NOT accounted for by submit/wait/BC was lost above this
 * layer: game / DXVK / Wine / FEX CPU work, or the WSI present path itself. */

static double g_stall_ms = -1;
static double stall_threshold(void)
{
    if (g_stall_ms < 0) {
        const char *e = getenv("MALI_COMPAT_STALL_MS");
        g_stall_ms = (e && atof(e) > 0) ? atof(e) : 0;
        if (g_stall_ms > 0)
            fprintf(stderr, "mali-compat: stall diagnostics ON (>= %.0f ms)\n", g_stall_ms);
    }
    return g_stall_ms;
}

static double st_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static pthread_mutex_t g_st_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    double last_present, avg_gap;      /* avg = EMA of frame gaps */
    double submit_ms, bc_ms, throttle_ms, driver_ms, wait_ms;   /* accumulated since last present */
    unsigned submits, frames;
} g_st;

static void st_stamp(char *buf, size_t n)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    struct tm tmv;
    localtime_r(&t.tv_sec, &tmv);
    snprintf(buf, n, "%02d:%02d:%02d.%03ld", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, t.tv_nsec / 1000000);
}

static void st_wait_done(const char *what, double t0)
{
    double thr = stall_threshold();
    if (thr <= 0) return;
    double d = st_now_ms() - t0;
    pthread_mutex_lock(&g_st_lock);
    g_st.wait_ms += d;
    pthread_mutex_unlock(&g_st_lock);
    if (d >= thr) {
        char ts[32]; st_stamp(ts, sizeof ts);
        fprintf(stderr, "mali-compat: STALL %s wait %s %.1f ms (tid %ld)\n", ts, what, d, (long)syscall(SYS_gettid));
    }
}

/* Set once vkQueuePresentKHR reaches this layer (WSI layer below): real presents then
 * delimit frames and command-buffer-less submits no longer do. */
static int g_st_real_present;

typedef struct { double gap, avg, sub, bc, th, drv, wait; unsigned n, frames; } StFrame;

/* g_st_lock held. Frame boundary at `end`; fills f->gap (> 0) when there was a previous one. */
static void st_frame_locked(double end, StFrame *f)
{
    f->gap = -1;
    if (g_st.last_present > 0) {
        f->gap = end - g_st.last_present;
        f->avg = g_st.avg_gap > 0 ? g_st.avg_gap : f->gap;
        f->sub = g_st.submit_ms; f->bc = g_st.bc_ms; f->th = g_st.throttle_ms;
        f->drv = g_st.driver_ms; f->wait = g_st.wait_ms; f->n = g_st.submits;
        /* EMA over ~30 frames, ignoring the spike itself */
        if (f->gap < 3 * f->avg || g_st.frames < 30)
            g_st.avg_gap = g_st.avg_gap > 0 ? g_st.avg_gap * 0.97 + f->gap * 0.03 : f->gap;
    }
    g_st.last_present = end;
    g_st.frames++;
    g_st.submit_ms = g_st.bc_ms = g_st.throttle_ms = g_st.driver_ms = g_st.wait_ms = 0;
    g_st.submits = 0;
}

static void st_frame_log(const StFrame *f, double thr)
{
    if (!(f->gap > 0 && f->frames > 30 && f->gap >= f->avg + thr && f->gap >= 1.5 * f->avg))
        return;
    char ts[32];
    st_stamp(ts, sizeof ts);
    double inlayer = f->sub + f->wait;
    fprintf(stderr, "mali-compat: FRAME %s gap %.1f ms (avg %.1f) | in layer: submits %.1f ms x%u "
            "(BC %.1f, throttle %.1f, libmali %.1f), GPU waits %.1f ms | outside layer ~%.1f ms\n",
            ts, f->gap, f->avg, f->sub, f->n, f->bc, f->th, f->drv, f->wait,
            f->gap - inlayer > 0 ? f->gap - inlayer : 0);
}

/* vkQueuePresentKHR entry (only intercepted with MALI_COMPAT_STALL_MS). */
static void st_present(void)
{
    double thr = stall_threshold();
    if (thr <= 0) return;
    double now = st_now_ms();
    StFrame f = { .gap = -1 };
    pthread_mutex_lock(&g_st_lock);
    g_st_real_present = 1;
    st_frame_locked(now, &f);
    f.frames = g_st.frames;
    pthread_mutex_unlock(&g_st_lock);
    st_frame_log(&f, thr);
}

/* t0 = entry, t_bc = after BC work, t_thr = after throttle, end = after libmali submit */
static void st_submit_done(int has_cbs, double t0, double t_bc, double t_thr)
{
    double thr = stall_threshold();
    if (thr <= 0) return;
    double end = st_now_ms();
    double bc = t_bc - t0, th = t_thr - t_bc, drv = end - t_thr, tot = end - t0;
    char ts[32];
    StFrame f = { .gap = -1 };
    pthread_mutex_lock(&g_st_lock);
    g_st.submit_ms += tot; g_st.bc_ms += bc; g_st.throttle_ms += th; g_st.driver_ms += drv;
    g_st.submits++;
    /* WSI present payload = one frame. Apps (DXVK) also make command-buffer-less
     * submits: several within 2 ms are merged into one frame. */
    if (!has_cbs && !g_st_real_present && !(g_st.last_present > 0 && end - g_st.last_present < 2.0))
        st_frame_locked(end, &f);
    f.frames = g_st.frames;
    pthread_mutex_unlock(&g_st_lock);

    if (tot >= thr) {
        st_stamp(ts, sizeof ts);
        fprintf(stderr, "mali-compat: STALL %s submit %.1f ms (BC %.1f, throttle %.1f, libmali %.1f)%s\n",
                ts, tot, bc, th, drv, has_cbs ? "" : (g_st_real_present ? " [no command buffers]" : " [present]"));
    }
    st_frame_log(&f, thr);
}
