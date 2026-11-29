/* Disk cache of BCn -> ETC2/EAC transcoded textures (included by bc_emu.inc.c).
 *
 * Transcoding runs on the CPU inside vkQueueSubmit: 50-800 ms hitches when a game streams
 * big textures. Games upload the same textures every time they load an area, so the
 * result is kept on disk, keyed by a 128-bit hash of the BC source bytes + layout:
 * the next time, the submit reads the file instead of transcoding.
 *
 * - Shared by every game: $XDG_CACHE_HOME/mali-compat/etc2 (default ~/.cache/...).
 * - Bounded: MALI_COMPAT_BC_CACHE_MB (default 1024) for all games together; the least
 *   recently used entries go first (a hit refreshes the file's mtime).
 * - Only textures whose BC source is >= MALI_COMPAT_BC_CACHE_MIN_KB (default 256): small
 *   ones transcode in < 1 ms and would only add files.
 * - New entries are written by one low-priority background thread, at most 64 MiB pending
 *   (beyond that they are simply not cached): the submit never waits for the disk.
 * - Files are written to a temporary name then renamed: a killed game leaves no half
 *   entry. Header (magic, version, key, size) and a hash of the data are checked on
 *   every read; a bad file is a miss and is deleted.
 * - Synchronisation, submit order and GPU work are untouched: a hit only replaces the
 *   CPU transcode with a file copy into the same staging memory.
 * MALI_COMPAT_BC_CACHE_DIR=<absolute dir>: own folder (and own budget) for one game, so the
 * shared folder's trimming by other games never evicts it.
 * MALI_COMPAT_BC_CACHE=0 disables it.
 */
#define XXH_INLINE_ALL
#include <xxhash.h>   /* Arch package xxhash */
#include <errno.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>

static const cpu_set_t *bc_helper_cpus(void);

#define BCC_MAGIC   0x3245434du      /* "MCE2" */
#define BCC_VERSION 1u               /* bump when the transcoder output changes */
#define BCC_PENDING_MAX (64ull << 20)

typedef struct {
    uint32_t magic, version;
    uint64_t key_lo, key_hi;
    uint64_t size;
    uint64_t data_hash;              /* XXH3-64 of the data: a damaged file is a miss */
} BccHeader;

typedef struct BccWrite {
    struct BccWrite *next;
    uint64_t key_lo, key_hi;
    uint8_t *data;
    size_t size;
} BccWrite;

static int g_bcc_on = -1;
static char g_bcc_dir[512];
static uint64_t g_bcc_budget, g_bcc_min;
static pthread_mutex_t g_bcc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bcc_cond = PTHREAD_COND_INITIALIZER;
static BccWrite *g_bcc_head, *g_bcc_tail;
static uint64_t g_bcc_pending;
static int g_bcc_thread;
static uint64_t g_bcc_hits, g_bcc_misses, g_bcc_dropped;

static int bcc_mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static int bcc_enabled(void)
{
    if (g_bcc_on >= 0)
        return g_bcc_on;
    pthread_mutex_lock(&g_bcc_lock);
    if (g_bcc_on < 0) {
        int on = env_flag("MALI_COMPAT_BC_CACHE", 1);
        const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
        const char *dir = getenv("MALI_COMPAT_BC_CACHE_DIR");
        if (dir && dir[0] == '/')
            snprintf(g_bcc_dir, sizeof g_bcc_dir, "%s", dir);
        else if (xdg && xdg[0] == '/')
            snprintf(g_bcc_dir, sizeof g_bcc_dir, "%s/mali-compat/etc2", xdg);
        else if (home && home[0] == '/')
            snprintf(g_bcc_dir, sizeof g_bcc_dir, "%s/.cache/mali-compat/etc2", home);
        else
            on = 0;
        const char *mb = getenv("MALI_COMPAT_BC_CACHE_MB"), *kb = getenv("MALI_COMPAT_BC_CACHE_MIN_KB");
        g_bcc_budget = (uint64_t)(mb && atoll(mb) > 0 ? atoll(mb) : 1024) << 20;
        g_bcc_min = (uint64_t)(kb && atoll(kb) >= 0 ? atoll(kb) : 256) << 10;
        if (on && !bcc_mkdirs(g_bcc_dir))
            on = 0;
        if (on)
            fprintf(stderr, "mali-compat: BC cache ON -> %s (budget %llu MiB, textures >= %llu KiB)\n",
                    g_bcc_dir, (unsigned long long)(g_bcc_budget >> 20), (unsigned long long)(g_bcc_min >> 10));
        __atomic_store_n(&g_bcc_on, on, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_bcc_lock);
    return g_bcc_on;
}

static void bcc_path(char *out, size_t n, uint64_t lo, uint64_t hi)
{
    snprintf(out, n, "%s/%016llx%016llx.etc", g_bcc_dir, (unsigned long long)hi, (unsigned long long)lo);
}

/* Key = 128-bit hash of the source bytes, seeded with everything that changes the output. */
static void bcc_key(const BcJob *j, const uint8_t *src, size_t len, uint64_t *lo, uint64_t *hi)
{
    struct {
        uint32_t version, kind, etc, block_bytes, etc_bytes;
        uint32_t w, h, d, layers, row_len, img_height;
    } meta = { BCC_VERSION, j->info.kind, j->info.etc, j->info.block_bytes, j->info.etc_bytes,
               j->extent.width, j->extent.height, j->extent.depth, j->layers, j->row_len, j->img_height };
    XXH128_hash_t h = XXH3_128bits_withSeed(src, len, XXH3_64bits(&meta, sizeof meta));
    *lo = h.low64; *hi = h.high64;
}

/* Hit: copies the cached output to dst (size bytes) and returns 1. */
static int bcc_lookup(uint64_t lo, uint64_t hi, uint8_t *dst, size_t size)
{
    char path[600];
    bcc_path(path, sizeof path, lo, hi);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int ok = 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && (uint64_t)st.st_size == sizeof(BccHeader) + size) {
        void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            const BccHeader *h = (const BccHeader *)m;
            const uint8_t *data = (const uint8_t *)m + sizeof(BccHeader);
            if (h->magic == BCC_MAGIC && h->version == BCC_VERSION && h->key_lo == lo &&
                h->key_hi == hi && h->size == size && XXH3_64bits(data, size) == h->data_hash) {
                memcpy(dst, data, size);
                ok = 1;
            }
            munmap(m, (size_t)st.st_size);
        }
    }
    if (ok)
        futimens(fd, NULL);            /* LRU: refresh mtime */
    close(fd);
    if (!ok)
        unlink(path);                  /* wrong size / header: never trust it again */
    return ok;
}

typedef struct { time_t t; off_t size; char name[40]; } BccEnt;
static int bcc_ent_cmp(const void *a, const void *b)
{
    const BccEnt *x = (const BccEnt *)a, *y = (const BccEnt *)b;
    return x->t < y->t ? -1 : x->t > y->t;
}

/* Sum of the cache; evicts oldest entries down to 90 % of the budget when over it. */
static uint64_t bcc_trim(void)
{
    DIR *d = opendir(g_bcc_dir);
    if (!d)
        return 0;
    BccEnt *v = NULL;
    size_t n = 0, cap = 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t l = strlen(de->d_name);
        if (l < 5 || l >= sizeof(v->name)) continue;
        int is_tmp = strstr(de->d_name, ".tmp") != NULL;
        if (!is_tmp && strcmp(de->d_name + l - 4, ".etc")) continue;
        struct stat st;
        if (fstatat(dirfd(d), de->d_name, &st, 0) != 0) continue;
        if (is_tmp) {                  /* left by a killed process */
            if (time(NULL) - st.st_mtime > 600) unlinkat(dirfd(d), de->d_name, 0);
            continue;
        }
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 1024;
            BccEnt *p = (BccEnt *)realloc(v, nc * sizeof *v);
            if (!p) break;
            v = p; cap = nc;
        }
        v[n].t = st.st_mtime;
        v[n].size = st.st_size;
        memcpy(v[n].name, de->d_name, l + 1);
        total += (uint64_t)st.st_size;
        n++;
    }
    if (total > g_bcc_budget && n) {
        qsort(v, n, sizeof *v, bcc_ent_cmp);
        uint64_t target = g_bcc_budget / 10 * 9;
        for (size_t i = 0; i < n && total > target; i++)
            if (unlinkat(dirfd(d), v[i].name, 0) == 0)
                total -= (uint64_t)v[i].size;
    }
    closedir(d);
    free(v);
    return total;
}

static void bcc_write_file(const BccWrite *w)
{
    char path[600], tmp[640];
    bcc_path(path, sizeof path, w->key_lo, w->key_hi);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    BccHeader h = { BCC_MAGIC, BCC_VERSION, w->key_lo, w->key_hi, w->size, XXH3_64bits(w->data, w->size) };
    int ok = write(fd, &h, sizeof h) == (ssize_t)sizeof h;
    for (size_t off = 0; ok && off < w->size; ) {
        ssize_t r = write(fd, w->data + off, w->size - off);
        if (r <= 0) ok = 0; else off += (size_t)r;
    }
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0)
        unlink(tmp);                   /* disk full etc.: just not cached */
}

static void *bcc_writer(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 15);   /* this thread only */
    const cpu_set_t *cpus = bc_helper_cpus();
    if (cpus)
        pthread_setaffinity_np(pthread_self(), sizeof *cpus, cpus);
    uint64_t total = bcc_trim(), since_trim = 0;
    for (;;) {
        pthread_mutex_lock(&g_bcc_lock);
        while (!g_bcc_head)
            pthread_cond_wait(&g_bcc_cond, &g_bcc_lock);
        BccWrite *w = g_bcc_head;
        g_bcc_head = w->next;
        if (!g_bcc_head) g_bcc_tail = NULL;
        pthread_mutex_unlock(&g_bcc_lock);

        bcc_write_file(w);
        total += sizeof(BccHeader) + w->size;
        since_trim += w->size;
        pthread_mutex_lock(&g_bcc_lock);
        g_bcc_pending -= w->size;
        pthread_mutex_unlock(&g_bcc_lock);
        free(w->data);
        free(w);
        /* re-scan when over budget, and every 64 MiB written (other games share the dir) */
        if (total > g_bcc_budget || since_trim > (64ull << 20)) {
            total = bcc_trim();
            since_trim = 0;
        }
    }
    return NULL;
}

/* Takes ownership of data (malloc'd). Dropped if the queue is full. */
static void bcc_store(uint64_t lo, uint64_t hi, uint8_t *data, size_t size)
{
    BccWrite *w = (BccWrite *)malloc(sizeof *w);
    pthread_mutex_lock(&g_bcc_lock);
    if (!w || g_bcc_pending + size > BCC_PENDING_MAX) {
        g_bcc_dropped++;
        pthread_mutex_unlock(&g_bcc_lock);
        free(w);
        free(data);
        return;
    }
    if (!g_bcc_thread) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        g_bcc_thread = pthread_create(&t, &a, bcc_writer, NULL) == 0 ? 1 : -1;
        pthread_attr_destroy(&a);
    }
    if (g_bcc_thread < 0) {
        pthread_mutex_unlock(&g_bcc_lock);
        free(w);
        free(data);
        return;
    }
    w->next = NULL; w->key_lo = lo; w->key_hi = hi; w->data = data; w->size = size;
    if (g_bcc_tail) g_bcc_tail->next = w; else g_bcc_head = w;
    g_bcc_tail = w;
    g_bcc_pending += size;
    pthread_cond_signal(&g_bcc_cond);
    pthread_mutex_unlock(&g_bcc_lock);
}

/* Log line in the game log: at most once a minute while textures are looked up, and when
 * the device is destroyed (force). */
static void bcc_report(int force)
{
    static double last;
    /* never initialises the cache: nothing to report if no BC texture was transcoded */
    if (__atomic_load_n(&g_bcc_on, __ATOMIC_ACQUIRE) <= 0) return;
    uint64_t h = __atomic_load_n(&g_bcc_hits, __ATOMIC_RELAXED), m = __atomic_load_n(&g_bcc_misses, __ATOMIC_RELAXED);
    if (!h && !m) return;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (!force && now - last < 60.0) return;
    last = now;
    time_t t = time(NULL); struct tm tmv; localtime_r(&t, &tmv);
    fprintf(stderr, "mali-compat: BC CACHE %02d:%02d:%02d %llu hits, %llu misses (%.0f%% hits), %llu not stored (writer busy)\n",
            tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (unsigned long long)h, (unsigned long long)m,
            100.0 * h / (double)(h + m), (unsigned long long)g_bcc_dropped);
}
