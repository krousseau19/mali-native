/* u64map: uint64 -> pointer hash map shared by the BC, memory and fault report code
 * (included by bc_emu.inc.c). */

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

