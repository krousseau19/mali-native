/*
 * ClipDistance / CullDistance emulation for VK_LAYER_mali_compat
 * (MALI_COMPAT_EMULATE_CLIP=1)
 * -------------------------------------------------------------
 * libmali r51p0 (Mali-G925): maxClipDistances = 0, shaderClipDistance = false,
 * and its compiler SEGFAULTs (NULL+0x50) on SPIR-V using BuiltIn ClipDistance.
 * vkd3d-proton emits gl_ClipDistance for D3D SV_ClipDistance regardless.
 *
 * Pipeline-level SPIR-V rewrite:
 *  - pre-raster stages: BuiltIn ClipDistance/CullDistance -> plain varyings
 *    at Location base (.. base+nclip-1) / base+nclip (.. +ncull-1);
 *    OpCapability ClipDistance/CullDistance removed.
 *  - fragment stage: same decoration rewrite for inputs, plus at the start of
 *    main(): if any(clip[i] < 0) -> OpTerminateInvocation (OpKill < SPIR-V 1.6).
 *    (per-pixel test on the interpolated distance == geometric clipping)
 *    A clip input variable is added when the FS does not read it.
 *  - no fragment stage (depth-only): a tiny FS doing only the test is added.
 *  - CullDistance is passed through but ignored (no culling).
 */

enum {
    SpvOpSource = 3, SpvOpName = 5, SpvOpExtInstImport = 11, SpvOpMemoryModel = 14, SpvOpEntryPoint = 15,
    SpvOpExecutionMode = 16, SpvOpCapability = 17, SpvOpTypeVoid = 19, SpvOpTypeBool = 20,
    SpvOpTypeInt = 21, SpvOpTypeFloat = 22, SpvOpTypeVector = 23, SpvOpTypeMatrix = 24,
    SpvOpTypeArray = 28, SpvOpTypeStruct = 30, SpvOpTypePointer = 32, SpvOpTypeFunction = 33,
    SpvOpConstant = 43, SpvOpFunction = 54, SpvOpFunctionEnd = 56, SpvOpVariable = 59, SpvOpLoad = 61,
    SpvOpAccessChain = 65, SpvOpDecorate = 71, SpvOpMemberDecorate = 72, SpvOpLogicalOr = 166,
    SpvOpFOrdLessThan = 184, SpvOpPhi = 245, SpvOpSelectionMerge = 247, SpvOpLabel = 248,
    SpvOpBranchConditional = 250, SpvOpKill = 252, SpvOpReturn = 253, SpvOpLine = 8, SpvOpNoLine = 317,
    SpvOpTerminateInvocation = 4416,
};
#define SPV_DEC_BUILTIN 11
#define SPV_DEC_LOCATION 30
#define SPV_BI_CLIP 3
#define SPV_BI_CULL 4
#define SPV_SC_INPUT 1
#define SPV_SC_OUTPUT 3
#define SPV_EM_FRAGMENT 4
#define SPV_INS(op, wc) (((uint32_t)(wc) << 16) | (uint32_t)(op))

static int g_emu_clip = -1;
static int emu_clip_enabled(void)
{
    if (g_emu_clip < 0) {
        const char *e = getenv("MALI_COMPAT_EMULATE_CLIP");
        g_emu_clip = (e && e[0] == '1');
        if (g_emu_clip)
            fprintf(stderr, "mali-compat: ClipDistance emulation ENABLED (varying + fragment discard)\n");
    }
    return g_emu_clip;
}

typedef struct {
    const uint32_t *w;
    size_t n;              /* words */
    uint32_t version, bound;
    uint32_t exec_model, entry_id;
    uint32_t *def;         /* id -> word index of defining instruction (0 = none) */
    uint32_t clip_var, cull_var;   /* interface vars with BuiltIn Clip/Cull */
    uint32_t clip_len, cull_len;
    uint32_t max_loc_end;  /* first free Location in this stage interface */
    int member_builtin;    /* ClipDistance inside a block (unsupported) */
    int ok;
} SpvInfo;

static uint32_t spv_const_value(const SpvInfo *s, uint32_t id)
{
    if (id >= s->bound || !s->def[id])
        return 0;
    const uint32_t *in = s->w + s->def[id];
    if ((in[0] & 0xFFFF) == SpvOpConstant)
        return in[3];
    return 0;
}

static uint32_t spv_type_locations(const SpvInfo *s, uint32_t t, int depth)
{
    if (depth > 8 || t >= s->bound || !s->def[t])
        return 1;
    const uint32_t *in = s->w + s->def[t];
    uint32_t op = in[0] & 0xFFFF, wc = in[0] >> 16;
    switch (op) {
    case SpvOpTypeArray: return spv_const_value(s, in[3]) * spv_type_locations(s, in[2], depth + 1);
    case SpvOpTypeMatrix: return in[3] * spv_type_locations(s, in[2], depth + 1);
    case SpvOpTypeVector: {
        const uint32_t *ct = s->def[in[2]] ? s->w + s->def[in[2]] : NULL;
        uint32_t width = ct ? ct[2] : 32;
        return (width == 64 && in[3] > 2) ? 2 : 1;
    }
    case SpvOpTypeStruct: {
        uint32_t sum = 0;
        for (uint32_t i = 2; i < wc; i++)
            sum += spv_type_locations(s, in[i], depth + 1);
        return sum;
    }
    default: return 1;
    }
}

static uint32_t spv_var_pointee(const SpvInfo *s, uint32_t var)
{
    if (var >= s->bound || !s->def[var])
        return 0;
    const uint32_t *v = s->w + s->def[var];
    uint32_t ptr = v[1];
    if (ptr >= s->bound || !s->def[ptr])
        return 0;
    return s->w[s->def[ptr] + 3];
}

static uint32_t spv_var_sc(const SpvInfo *s, uint32_t var)
{
    if (var >= s->bound || !s->def[var])
        return 0xFFFFFFFF;
    return s->w[s->def[var] + 3];
}

static void spv_info_free(SpvInfo *s) { free(s->def); s->def = NULL; }

static int spv_parse(SpvInfo *s, const uint32_t *w, size_t n)
{
    memset(s, 0, sizeof(*s));
    if (n < 5 || w[0] != 0x07230203)
        return 0;
    s->w = w;
    s->n = n;
    s->version = w[1];
    s->bound = w[3];
    s->def = (uint32_t *)calloc(s->bound + 1, sizeof(uint32_t));
    if (!s->def)
        return 0;
    /* pass 1: definitions + entry */
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xFFFF, wc = w[i] >> 16;
        if (!wc || i + wc > n)
            return 0;
        if (op == SpvOpEntryPoint && !s->entry_id) {
            s->exec_model = w[i + 1];
            s->entry_id = w[i + 2];
        } else if (op >= SpvOpTypeVoid && op <= 39 && wc >= 2) {          /* OpType* */
            if (w[i + 1] < s->bound) s->def[w[i + 1]] = (uint32_t)i;
        } else if ((op == SpvOpConstant || op == SpvOpVariable) && wc >= 3) {
            if (w[i + 2] < s->bound) s->def[w[i + 2]] = (uint32_t)i;
        }
        i += wc;
    }
    /* pass 2: decorations */
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xFFFF, wc = w[i] >> 16;
        if (op == SpvOpDecorate && wc >= 4 && w[i + 2] == SPV_DEC_BUILTIN &&
            (w[i + 3] == SPV_BI_CLIP || w[i + 3] == SPV_BI_CULL)) {
            uint32_t var = w[i + 1];
            uint32_t sc = spv_var_sc(s, var);
            if (sc == SPV_SC_INPUT || sc == SPV_SC_OUTPUT) {
                uint32_t pt = spv_var_pointee(s, var);
                uint32_t len = 1;
                if (pt && s->def[pt] && (w[s->def[pt]] & 0xFFFF) == SpvOpTypeArray)
                    len = spv_const_value(s, w[s->def[pt] + 3]);
                if (w[i + 3] == SPV_BI_CLIP) { s->clip_var = var; s->clip_len = len; }
                else { s->cull_var = var; s->cull_len = len; }
            }
        } else if (op == SpvOpMemberDecorate && wc >= 5 && w[i + 3] == SPV_DEC_BUILTIN &&
                   (w[i + 4] == SPV_BI_CLIP || w[i + 4] == SPV_BI_CULL)) {
            s->member_builtin = 1;
        } else if (op == SpvOpDecorate && wc >= 4 && w[i + 2] == SPV_DEC_LOCATION) {
            uint32_t var = w[i + 1];
            uint32_t sc = spv_var_sc(s, var);
            if (sc == SPV_SC_INPUT || sc == SPV_SC_OUTPUT) {
                uint32_t end = w[i + 3] + spv_type_locations(s, spv_var_pointee(s, var), 0);
                if (end > s->max_loc_end)
                    s->max_loc_end = end;
            }
        }
        i += wc;
    }
    s->ok = 1;
    return 1;
}

/* growable word buffer */
typedef struct { uint32_t *w; size_t n, cap; int oom; } SpvBuf;
static void sb_push(SpvBuf *b, uint32_t v)
{
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1024;
        uint32_t *p = (uint32_t *)realloc(b->w, nc * sizeof(uint32_t));
        if (!p) { b->oom = 1; return; }
        b->w = p; b->cap = nc;
    }
    b->w[b->n++] = v;
}
static void sb_append(SpvBuf *b, const uint32_t *w, size_t n) { for (size_t i = 0; i < n; i++) sb_push(b, w[i]); }

static uint32_t spv_find_type(const SpvInfo *s, uint32_t op, uint32_t a, uint32_t b, int nargs)
{
    for (size_t i = 5; i < s->n;) {
        uint32_t o = s->w[i] & 0xFFFF, wc = s->w[i] >> 16;
        if (o == SpvOpFunction)
            break;
        if (o == op && (int)wc == 2 + nargs &&
            (nargs < 1 || s->w[i + 2] == a) && (nargs < 2 || s->w[i + 3] == b))
            return s->w[i + 1];
        i += wc;
    }
    return 0;
}

static uint32_t spv_find_ptr(const SpvInfo *s, uint32_t sc, uint32_t type)
{
    for (size_t i = 5; i < s->n;) {
        uint32_t o = s->w[i] & 0xFFFF, wc = s->w[i] >> 16;
        if (o == SpvOpFunction)
            break;
        if (o == SpvOpTypePointer && wc == 4 && s->w[i + 2] == sc && s->w[i + 3] == type)
            return s->w[i + 1];
        i += wc;
    }
    return 0;
}

/*
 * Rewrite one stage.
 *  base:  first Location for clip (cull follows at base+nclip)
 *  nclip/ncull: counts written by the pre-raster stage
 *  add_discard: (fragment) insert the per-pixel clip test
 * Returns malloc'ed words or NULL.
 */
static uint32_t *spv_clip_rewrite(const SpvInfo *s, uint32_t base, uint32_t nclip, uint32_t ncull,
                                  int add_discard, size_t *out_n)
{
    SpvBuf o = {0};
    (void)ncull;
    uint32_t bound = s->bound;
    int is_fs = s->exec_model == SPV_EM_FRAGMENT;
    add_discard = add_discard && is_fs && nclip > 0;

    /* ids needed for the discard code */
    uint32_t t_float = 0, t_bool = 0, t_uint = 0, p_in_float = 0, clip_var = s->clip_var;
    uint32_t c_zero = 0, *c_idx = NULL, new_var = 0, t_arr = 0, p_arr = 0, c_len = 0;
    uint32_t loop_n = 0;
    SpvBuf pre = {0}, dec = {0};

    if (add_discard) {
        t_float = spv_find_type(s, SpvOpTypeFloat, 32, 0, 1);
        if (!t_float) { t_float = bound++; uint32_t x[] = {SPV_INS(SpvOpTypeFloat, 3), t_float, 32}; sb_append(&pre, x, 3); }
        t_bool = spv_find_type(s, SpvOpTypeBool, 0, 0, 0);
        if (!t_bool) { t_bool = bound++; uint32_t x[] = {SPV_INS(SpvOpTypeBool, 2), t_bool}; sb_append(&pre, x, 2); }
        t_uint = spv_find_type(s, SpvOpTypeInt, 32, 0, 2);
        if (!t_uint) t_uint = spv_find_type(s, SpvOpTypeInt, 32, 1, 2);
        if (!t_uint) { t_uint = bound++; uint32_t x[] = {SPV_INS(SpvOpTypeInt, 4), t_uint, 32, 0}; sb_append(&pre, x, 4); }
        c_zero = bound++;
        { uint32_t x[] = {SPV_INS(SpvOpConstant, 4), t_float, c_zero, 0}; sb_append(&pre, x, 4); }
        loop_n = nclip;
        if (clip_var && s->clip_len && s->clip_len < loop_n)
            loop_n = s->clip_len;
        c_idx = (uint32_t *)calloc(loop_n ? loop_n : 1, sizeof(uint32_t));
        for (uint32_t i = 0; i < loop_n; i++) {
            c_idx[i] = bound++;
            uint32_t x[] = {SPV_INS(SpvOpConstant, 4), t_uint, c_idx[i], i};
            sb_append(&pre, x, 4);
        }
        if (!clip_var) {
            c_len = bound++;
            { uint32_t x[] = {SPV_INS(SpvOpConstant, 4), t_uint, c_len, nclip}; sb_append(&pre, x, 4); }
            t_arr = bound++;
            { uint32_t x[] = {SPV_INS(SpvOpTypeArray, 4), t_arr, t_float, c_len}; sb_append(&pre, x, 4); }
            p_arr = bound++;
            { uint32_t x[] = {SPV_INS(SpvOpTypePointer, 4), p_arr, SPV_SC_INPUT, t_arr}; sb_append(&pre, x, 4); }
            new_var = bound++;
            { uint32_t x[] = {SPV_INS(SpvOpVariable, 4), p_arr, new_var, SPV_SC_INPUT}; sb_append(&pre, x, 4); }
            clip_var = new_var;
            uint32_t d[] = {SPV_INS(SpvOpDecorate, 4), new_var, SPV_DEC_LOCATION, base};
            sb_append(&dec, d, 4);
        }
        p_in_float = spv_find_ptr(s, SPV_SC_INPUT, t_float);
        if (!p_in_float) {
            p_in_float = bound++;
            uint32_t x[] = {SPV_INS(SpvOpTypePointer, 4), p_in_float, SPV_SC_INPUT, t_float};
            sb_append(&pre, x, 4);
        }
    }

    uint32_t merge_label = add_discard ? bound++ : 0;
    uint32_t kill_label = add_discard ? bound++ : 0;
    uint32_t entry_label = 0;

    /* header */
    sb_append(&o, s->w, 5);

    int dec_done = 0, pre_done = 0, in_main = 0, main_first_block = 0, code_done = 0;
    for (size_t i = 5; i < s->n;) {
        const uint32_t *in = s->w + i;
        uint32_t op = in[0] & 0xFFFF, wc = in[0] >> 16;
        i += wc;

        if (op == SpvOpCapability && (in[1] == 32 || in[1] == 33))
            continue;                                   /* ClipDistance / CullDistance */

        /* pending decorations go before the first type/const/var if no OpDecorate was seen */
        if (!dec_done && dec.n && ((op >= SpvOpTypeVoid && op <= 39) || op == SpvOpConstant ||
                                   op == SpvOpVariable || op == SpvOpFunction)) {
            sb_append(&o, dec.w, dec.n);
            dec_done = 1;
        }
        if (!pre_done && op == SpvOpFunction) {
            sb_append(&o, pre.w, pre.n);
            pre_done = 1;
        }

        if (op == SpvOpEntryPoint && new_var && in[2] == s->entry_id) {
            sb_push(&o, SPV_INS(SpvOpEntryPoint, wc + 1));
            sb_append(&o, in + 1, wc - 1);
            sb_push(&o, new_var);
            continue;
        }
        if (op == SpvOpDecorate && wc >= 4 && in[2] == SPV_DEC_BUILTIN &&
            ((in[3] == SPV_BI_CLIP && in[1] == s->clip_var) || (in[3] == SPV_BI_CULL && in[1] == s->cull_var))) {
            uint32_t loc = (in[3] == SPV_BI_CLIP) ? base : base + nclip;
            uint32_t x[] = {SPV_INS(SpvOpDecorate, 4), in[1], SPV_DEC_LOCATION, loc};
            sb_append(&o, x, 4);
            if (!dec_done && dec.n) { sb_append(&o, dec.w, dec.n); dec_done = 1; }
            continue;
        }
        if (op == SpvOpFunction) {
            in_main = (in[2] == s->entry_id);
            main_first_block = 0;
        }
        if (in_main && add_discard && !code_done) {
            if (op == SpvOpLabel && !entry_label) {
                entry_label = in[1];
                sb_append(&o, in, wc);
                main_first_block = 1;
                continue;
            }
            if (main_first_block && op != SpvOpVariable && op != SpvOpLine && op != SpvOpNoLine) {
                /* insert clip test */
                uint32_t any = 0;
                for (uint32_t k = 0; k < loop_n; k++) {
                    uint32_t pid = bound++, vid = bound++, bid = bound++;
                    uint32_t a[] = {SPV_INS(SpvOpAccessChain, 5), p_in_float, pid, clip_var, c_idx[k]};
                    uint32_t l[] = {SPV_INS(SpvOpLoad, 4), t_float, vid, pid};
                    uint32_t c[] = {SPV_INS(SpvOpFOrdLessThan, 5), t_bool, bid, vid, c_zero};
                    sb_append(&o, a, 5); sb_append(&o, l, 4); sb_append(&o, c, 5);
                    if (any) {
                        uint32_t nid = bound++;
                        uint32_t orr[] = {SPV_INS(SpvOpLogicalOr, 5), t_bool, nid, any, bid};
                        sb_append(&o, orr, 5);
                        any = nid;
                    } else {
                        any = bid;
                    }
                }
                uint32_t sm[] = {SPV_INS(SpvOpSelectionMerge, 3), merge_label, 0};
                uint32_t bc[] = {SPV_INS(SpvOpBranchConditional, 4), any, kill_label, merge_label};
                uint32_t kl[] = {SPV_INS(SpvOpLabel, 2), kill_label};
                uint32_t ml[] = {SPV_INS(SpvOpLabel, 2), merge_label};
                sb_append(&o, sm, 3); sb_append(&o, bc, 4); sb_append(&o, kl, 2);
                sb_push(&o, SPV_INS(s->version >= 0x00010600 ? SpvOpTerminateInvocation : SpvOpKill, 1));
                sb_append(&o, ml, 2);
                code_done = 1;
                main_first_block = 0;
            }
        }
        if (in_main && op == SpvOpPhi && entry_label && merge_label) {
            sb_push(&o, in[0]);
            for (uint32_t k = 1; k < wc; k++) {
                uint32_t v = in[k];
                if (k >= 4 && ((k - 4) % 2 == 0) && v == entry_label)   /* parent operand */
                    v = merge_label;
                sb_push(&o, v);
            }
            continue;
        }
        if (op == SpvOpFunctionEnd)
            in_main = 0;
        sb_append(&o, in, wc);
    }
    free(c_idx);
    free(pre.w);
    free(dec.w);
    if (o.oom || (add_discard && !code_done)) {
        free(o.w);
        return NULL;
    }
    o.w[3] = bound;
    *out_n = o.n;
    return o.w;
}

/* Minimal fragment shader (SPIR-V 1.0): void main() {} -- clip test added by rewrite */
static const uint32_t g_min_fs[] = {
    0x07230203, 0x00010000, 0, 5, 0,
    SPV_INS(SpvOpCapability, 2), 1,
    SPV_INS(SpvOpMemoryModel, 3), 0, 1,
    SPV_INS(SpvOpEntryPoint, 5), 4, 3, 0x6e69616d, 0x00000000,   /* "main" */
    SPV_INS(SpvOpExecutionMode, 3), 3, 7,                          /* OriginUpperLeft */
    SPV_INS(SpvOpTypeVoid, 2), 1,
    SPV_INS(SpvOpTypeFunction, 3), 2, 1,
    SPV_INS(SpvOpFunction, 5), 1, 3, 0, 2,
    SPV_INS(SpvOpLabel, 2), 4,
    SPV_INS(SpvOpReturn, 1),
    SPV_INS(SpvOpFunctionEnd, 1),
};
