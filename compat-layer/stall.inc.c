/* ---- Frame-pacing / stall diagnostics (MALI_COMPAT_STALL_MS=N, opt-in) ----
 * Logs to stderr every blocking call that lasts >= N ms, and every frame gap that
 * is abnormally long, with the time spent in this layer during that gap:
 *   STALL submit  : vkQueueSubmit[2] split into BC work / in-flight throttle / libmali submit
 *   STALL wait    : vkWaitForFences / vkWaitSemaphores / *WaitIdle (= waiting for the GPU)
 *   FRAME gap     : interval between two presents. Presents are not visible here (the WSI
 *                   layer sits above this one); the WSI turns each vkQueuePresentKHR into a
 *                   submit WITHOUT command buffers, which is what is timed.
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

/* t0 = entry, t_bc = after BC work, t_thr = after throttle, end = after libmali submit */
static void st_submit_done(int has_cbs, double t0, double t_bc, double t_thr)
{
    double thr = stall_threshold();
    if (thr <= 0) return;
    double end = st_now_ms();
    double bc = t_bc - t0, th = t_thr - t_bc, drv = end - t_thr, tot = end - t0;
    char ts[32];
    pthread_mutex_lock(&g_st_lock);
    g_st.submit_ms += tot; g_st.bc_ms += bc; g_st.throttle_ms += th; g_st.driver_ms += drv;
    g_st.submits++;
    double gap = -1, avg = 0;
    double acc_sub = 0, acc_bc = 0, acc_th = 0, acc_drv = 0, acc_wait = 0;
    unsigned acc_n = 0;
    /* WSI present payload = one frame. Apps (DXVK) also make command-buffer-less
     * submits: several within 2 ms are merged into one frame. */
    if (!has_cbs && g_st.last_present > 0 && end - g_st.last_present < 2.0) {
        /* same frame: nothing to do */
    } else if (!has_cbs) {
        if (g_st.last_present > 0) {
            gap = end - g_st.last_present;
            avg = g_st.avg_gap > 0 ? g_st.avg_gap : gap;
            acc_sub = g_st.submit_ms; acc_bc = g_st.bc_ms; acc_th = g_st.throttle_ms;
            acc_drv = g_st.driver_ms; acc_wait = g_st.wait_ms; acc_n = g_st.submits;
            /* EMA over ~30 frames, ignoring the spike itself */
            if (gap < 3 * avg || g_st.frames < 30)
                g_st.avg_gap = g_st.avg_gap > 0 ? g_st.avg_gap * 0.97 + gap * 0.03 : gap;
        }
        g_st.last_present = end;
        g_st.frames++;
        g_st.submit_ms = g_st.bc_ms = g_st.throttle_ms = g_st.driver_ms = g_st.wait_ms = 0;
        g_st.submits = 0;
    }
    unsigned frames = g_st.frames;
    pthread_mutex_unlock(&g_st_lock);

    if (tot >= thr) {
        st_stamp(ts, sizeof ts);
        fprintf(stderr, "mali-compat: STALL %s submit %.1f ms (BC %.1f, throttle %.1f, libmali %.1f)%s\n",
                ts, tot, bc, th, drv, has_cbs ? "" : " [present]");
    }
    if (gap > 0 && frames > 30 && gap >= avg + thr && gap >= 1.5 * avg) {
        st_stamp(ts, sizeof ts);
        double inlayer = acc_sub + acc_wait;
        fprintf(stderr, "mali-compat: FRAME %s gap %.1f ms (avg %.1f) | in layer: submits %.1f ms x%u "
                "(BC %.1f, throttle %.1f, libmali %.1f), GPU waits %.1f ms | outside layer ~%.1f ms\n",
                ts, gap, avg, acc_sub, acc_n, acc_bc, acc_th, acc_drv, acc_wait,
                gap - inlayer > 0 ? gap - inlayer : 0);
    }
}
