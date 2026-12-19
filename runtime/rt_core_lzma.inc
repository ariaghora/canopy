/* canopy runtime: native core `_lzma` (CPython 3.15.3 Modules/_lzmamodule.c).
 * Included by rt_core_lzma.c (and rt.c when CANOPY_WITH_LZMA is defined).
 * Plain ISO C11 + liblzma: zero compiler extensions, warning-free under
 * -std=c11 -pedantic-errors -Wall -Wextra -Werror. */

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---------- constants matching CPython Modules/_lzmamodule.c ---------- */

enum {
    LZMA_FMT_AUTO  = 0,
    LZMA_FMT_XZ    = 1,
    LZMA_FMT_ALONE = 2,
    LZMA_FMT_RAW   = 3
};

#define LZMA_MOD_CHECK_UNKNOWN ((int)LZMA_CHECK_ID_MAX + 1)
#define LZMA_MOD_BUF_BLOCK     ((size_t)32768)

/* ---------- exception: _lzma.LZMAError ---------- */

static rt_class *lzma_error_bases[1] = { &rt_exc_Exception };
static rt_class lzma_error_class = {
    .name = "LZMAError",
    .size = sizeof(struct rt_exc),
    .bases = lzma_error_bases,
    .nbases = 1,
};

static rt_class lzma_comp_class;
static rt_class lzma_decomp_class;
static int lzma_classes_ready;
static void lzma_init_classes(void);

static _Noreturn void lzma_error(const char *msg)
{
    lzma_init_classes();
    rt_val arg = sys_cstr(msg);
    rt_raise_val(exc_new_instance(&lzma_error_class, &arg, 1));
}

static _Noreturn void lzma_error_fmt(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) buf[0] = '\0';
    lzma_error(buf);
}

static void lzma_catch_error(lzma_ret lzret)
{
    switch (lzret) {
    case LZMA_OK:
    case LZMA_GET_CHECK:
    case LZMA_NO_CHECK:
    case LZMA_STREAM_END:
        return;
    case LZMA_UNSUPPORTED_CHECK:
        lzma_error("Unsupported integrity check");
    case LZMA_MEM_ERROR:
        rt_fail("MemoryError", "");
    case LZMA_MEMLIMIT_ERROR:
        lzma_error("Memory usage limit exceeded");
    case LZMA_FORMAT_ERROR:
        lzma_error("Input format not supported by decoder");
    case LZMA_OPTIONS_ERROR:
        lzma_error("Invalid or unsupported options");
    case LZMA_DATA_ERROR:
        lzma_error("Corrupt input data");
    case LZMA_BUF_ERROR:
        lzma_error("Insufficient buffer space");
    case LZMA_PROG_ERROR:
        lzma_error("Internal error");
    default:
        lzma_error_fmt("Unrecognized error from liblzma: %d", (int)lzret);
    }
}

/* ---------- GC-safe byte output buffer ---------- */

typedef struct {
    unsigned char *p;
    int64_t len;
    int64_t cap;
} lzma_buf;

static void lzma_buf_init(lzma_buf *b, int64_t cap)
{
    if (cap < 16) cap = 16;
    b->p = (unsigned char *)rt_alloc_atomic((size_t)cap);
    b->len = 0;
    b->cap = cap;
}

static void lzma_buf_grow(lzma_buf *b, int64_t need)
{
    if (b->cap - b->len >= need) return;
    int64_t ncap = b->cap;
    while (ncap - b->len < need) {
        if (ncap > INT64_MAX / 2) rt_fail("MemoryError", "");
        ncap *= 2;
    }
    unsigned char *np = (unsigned char *)rt_alloc_atomic((size_t)ncap);
    if (b->len > 0) memcpy(np, b->p, (size_t)b->len);
    b->p = np;
    b->cap = ncap;
}

static rt_val lzma_buf_finish(const lzma_buf *b)
{
    return rt_bytes_from(b->p, b->len);
}

/* ---------- integer & buffer conversion helpers ---------- */

static rt_val lzma_u64_to_val(uint64_t u)
{
    if (u <= (uint64_t)INT64_MAX) return rt_val_int((rt_int)u);
    return rt_big_from_u64(u, 0);
}

static int lzma_unwrap_index(rt_val v, rt_val *out)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v)) {
        *out = v;
        return 1;
    }
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            if (rt_val_is_int(idx) || rt_val_is_bool(idx) || rt_val_is_big(idx)) {
                *out = idx;
                return 1;
            }
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(idx));
        }
    }
    return 0;
}

static int64_t lzma_val_to_i64(rt_val v)
{
    rt_val iv;
    if (!lzma_unwrap_index(v, &iv)) {
        rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    }
    if (rt_val_is_int(iv)) return rt_val_i48(iv);
    if (rt_val_is_bool(iv)) return rt_val_bval(iv) ? 1 : 0;
    {
        rt_int i = 0;
        if (rt_big_to_i64(iv, &i)) return i;
    }
    rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
}

static int lzma_val_to_i32(rt_val v)
{
    rt_val iv;
    if (!lzma_unwrap_index(v, &iv)) {
        rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    }
    int64_t x = 0;
    if (rt_val_is_int(iv)) {
        x = rt_val_i48(iv);
    } else if (rt_val_is_bool(iv)) {
        x = rt_val_bval(iv) ? 1 : 0;
    } else {
        rt_int i = 0;
        if (!rt_big_to_i64(iv, &i)) {
            rt_fail("OverflowError", "Python int too large to convert to C int");
        }
        x = i;
    }
    if (x < (int64_t)INT_MIN || x > (int64_t)INT_MAX) {
        rt_fail("OverflowError", "Python int too large to convert to C int");
    }
    return (int)x;
}

/* Status codes for non-raising unsigned extraction:
 *   1 = ok, 0 = not int, -1 = negative, -2 = overflow */
static int lzma_try_u64(rt_val v, uint64_t *out)
{
    rt_val iv;
    if (!lzma_unwrap_index(v, &iv)) return 0;
    if (rt_val_is_int(iv)) {
        int64_t x = rt_val_i48(iv);
        if (x < 0) return -1;
        *out = (uint64_t)x;
        return 1;
    }
    if (rt_val_is_bool(iv)) {
        *out = rt_val_bval(iv) ? 1u : 0u;
        return 1;
    }
    const rt_big *b = rt_val_big_ptr(iv);
    if (b->neg) return -1;
    if (b->n > 2) return -2;
    uint64_t mag = (uint64_t)b->d[0];
    if (b->n == 2) mag |= ((uint64_t)b->d[1]) << 32;
    *out = mag;
    return 1;
}

static uint64_t lzma_val_to_u64_strict(rt_val v)
{
    uint64_t out = 0;
    int st = lzma_try_u64(v, &out);
    if (st == 1) return out;
    if (st == -1) rt_fail("ValueError", "Cannot convert negative int");
    if (st == -2) rt_fail("OverflowError", "Python int too large to convert to C unsigned long long");
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static uint32_t lzma_val_to_u32_strict(rt_val v)
{
    uint64_t out = lzma_val_to_u64_strict(v);
    if (out > (uint64_t)UINT32_MAX) {
        rt_fail("OverflowError", "Python int too large to convert to C unsigned int");
    }
    return (uint32_t)out;
}

static int lzma_try_u32(rt_val v, uint32_t *out)
{
    uint64_t u = 0;
    if (lzma_try_u64(v, &u) != 1) return 0;
    if (u > (uint64_t)UINT32_MAX) return 0;
    *out = (uint32_t)u;
    return 1;
}

static void lzma_need_bytes(rt_val v, const unsigned char **p, int64_t *n)
{
    if (by_flat(v, p, n)) return;
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
            *p = cp;
            *n = clen;
            return;
        }
    }
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

/* ---------- filter specifier parsing & building ---------- */

typedef union {
    lzma_options_lzma lzma;
    lzma_options_delta delta;
    lzma_options_bcj bcj;
} lzma_opt_storage;

static int lzma_key_eq(const rt_str *s, const char *lit)
{
    size_t n = strlen(lit);
    return (size_t)s->len == n && memcmp(s->p, lit, n) == 0;
}

/* Convert a dict or dict-like mapping object into an rt_dict *. */
static rt_dict *lzma_mapping_to_dict(rt_val f)
{
    if (rt_val_is_dict(f)) return rt_val_dict_ptr(f);
    if (!rt_val_is_obj(f)) {
        rt_fail("TypeError", "Filter specifier must be a dict or dict-like object");
    }
    rt_val keys_val = rt_val_none();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        keys_val = rt_val_call_method(f, "keys", NULL, 0);
        rt_try_pop(&t);
    } else {
        rt_val exc = rt_try_caught(&t);
        if (rt_exc_match(exc, &rt_exc_AttributeError)) {
            rt_fail("TypeError", "Filter specifier must be a dict or dict-like object");
        }
        rt_raise_again(exc);
    }
    rt_dict *d = rt_dict_new();
    rt_iter it = rt_val_iter(keys_val);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        rt_val v = rt_val_getitem(f, k);
        rt_dict_set(d, k, v);
    }
    return d;
}

static void lzma_parse_filter_spec_lzma(rt_dict *d, lzma_options_lzma *opt)
{
    /* First validate all keys are allowed strings. */
    for (int64_t i = 0; i < d->nent; i++) {
        rt_val k = d->ent[i].key;
        if (rt_val_is_dummy(k)) continue;
        if (!rt_val_is_str(k)) {
            rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        }
        const rt_str *s = rt_val_str_ptr(k);
        if (!lzma_key_eq(s, "id") && !lzma_key_eq(s, "preset") &&
            !lzma_key_eq(s, "dict_size") && !lzma_key_eq(s, "lc") &&
            !lzma_key_eq(s, "lp") && !lzma_key_eq(s, "pb") &&
            !lzma_key_eq(s, "mode") && !lzma_key_eq(s, "nice_len") &&
            !lzma_key_eq(s, "mf") && !lzma_key_eq(s, "depth")) {
            rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        }
    }

    memset(opt, 0, sizeof *opt);
    uint32_t preset = LZMA_PRESET_DEFAULT;
    rt_val pv;
    if (rt_dict_lookup(d, sys_cstr("preset"), &pv)) {
        preset = lzma_val_to_u32_strict(pv);
    }
    if (lzma_lzma_preset(opt, preset)) {
        lzma_error_fmt("Invalid compression preset: %u", (unsigned)preset);
    }

    rt_val v;
    uint32_t u = 0;
    if (rt_dict_lookup(d, sys_cstr("dict_size"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->dict_size = u;
    }
    if (rt_dict_lookup(d, sys_cstr("lc"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->lc = u;
    }
    if (rt_dict_lookup(d, sys_cstr("lp"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->lp = u;
    }
    if (rt_dict_lookup(d, sys_cstr("pb"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->pb = u;
    }
    if (rt_dict_lookup(d, sys_cstr("mode"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->mode = (lzma_mode)u;
    }
    if (rt_dict_lookup(d, sys_cstr("nice_len"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->nice_len = u;
    }
    if (rt_dict_lookup(d, sys_cstr("mf"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->mf = (lzma_match_finder)u;
    }
    if (rt_dict_lookup(d, sys_cstr("depth"), &v)) {
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for LZMA filter");
        opt->depth = u;
    }
}

static void lzma_parse_filter_spec_delta(rt_dict *d, lzma_options_delta *opt)
{
    for (int64_t i = 0; i < d->nent; i++) {
        rt_val k = d->ent[i].key;
        if (rt_val_is_dummy(k)) continue;
        if (!rt_val_is_str(k)) {
            rt_fail("ValueError", "Invalid filter specifier for delta filter");
        }
        const rt_str *s = rt_val_str_ptr(k);
        if (!lzma_key_eq(s, "id") && !lzma_key_eq(s, "dist")) {
            rt_fail("ValueError", "Invalid filter specifier for delta filter");
        }
    }

    memset(opt, 0, sizeof *opt);
    opt->type = LZMA_DELTA_TYPE_BYTE;
    opt->dist = LZMA_DELTA_DIST_MIN;
    rt_val v;
    if (rt_dict_lookup(d, sys_cstr("dist"), &v)) {
        uint32_t u = 0;
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for delta filter");
        opt->dist = u;
    }
}

static void lzma_parse_filter_spec_bcj(rt_dict *d, lzma_options_bcj *opt)
{
    for (int64_t i = 0; i < d->nent; i++) {
        rt_val k = d->ent[i].key;
        if (rt_val_is_dummy(k)) continue;
        if (!rt_val_is_str(k)) {
            rt_fail("ValueError", "Invalid filter specifier for BCJ filter");
        }
        const rt_str *s = rt_val_str_ptr(k);
        if (!lzma_key_eq(s, "id") && !lzma_key_eq(s, "start_offset")) {
            rt_fail("ValueError", "Invalid filter specifier for BCJ filter");
        }
    }

    memset(opt, 0, sizeof *opt);
    opt->start_offset = 0;
    rt_val v;
    if (rt_dict_lookup(d, sys_cstr("start_offset"), &v)) {
        uint32_t u = 0;
        if (!lzma_try_u32(v, &u)) rt_fail("ValueError", "Invalid filter specifier for BCJ filter");
        opt->start_offset = u;
    }
}

static void lzma_parse_filter_spec(rt_val spec, lzma_filter *f, lzma_opt_storage *store)
{
    rt_dict *d = lzma_mapping_to_dict(spec);
    rt_val id_val;
    if (!rt_dict_lookup(d, sys_cstr("id"), &id_val)) {
        rt_fail("ValueError", "Filter specifier must have an \"id\" entry");
    }
    uint64_t fid = lzma_val_to_u64_strict(id_val);
    f->id = fid;
    f->options = NULL;

    switch (fid) {
    case LZMA_FILTER_LZMA1:
    case LZMA_FILTER_LZMA2:
        lzma_parse_filter_spec_lzma(d, &store->lzma);
        f->options = &store->lzma;
        return;
    case LZMA_FILTER_DELTA:
        lzma_parse_filter_spec_delta(d, &store->delta);
        f->options = &store->delta;
        return;
    case LZMA_FILTER_X86:
    case LZMA_FILTER_POWERPC:
    case LZMA_FILTER_IA64:
    case LZMA_FILTER_ARM:
    case LZMA_FILTER_ARMTHUMB:
    case LZMA_FILTER_SPARC:
        lzma_parse_filter_spec_bcj(d, &store->bcj);
        f->options = &store->bcj;
        return;
    default:
        rt_fail_fmt("ValueError", "Invalid filter ID: %llu", (unsigned long long)fid);
    }
}

static int lzma_parse_filter_chain(
    rt_val filters_val,
    lzma_filter chain[LZMA_FILTERS_MAX + 1],
    lzma_opt_storage storage[LZMA_FILTERS_MAX])
{
    rt_int n = rt_val_len(filters_val);
    if (n > (rt_int)LZMA_FILTERS_MAX) {
        rt_fail_fmt("ValueError", "Too many filters - liblzma supports a maximum of %d", (int)LZMA_FILTERS_MAX);
    }
    rt_iter it = rt_val_iter(filters_val);
    rt_val item;
    int idx = 0;
    while (rt_iter_next(&it, &item)) {
        if (idx >= (int)LZMA_FILTERS_MAX) {
            rt_fail_fmt("ValueError", "Too many filters - liblzma supports a maximum of %d", (int)LZMA_FILTERS_MAX);
        }
        lzma_parse_filter_spec(item, &chain[idx], &storage[idx]);
        idx++;
    }
    chain[idx].id = LZMA_VLI_UNKNOWN;
    chain[idx].options = NULL;
    return idx;
}

/* ---------- module-level functions ---------- */

static rt_val lzma_fn_is_check_supported(rt_val *a, int64_t n)
{
    (void)n;
    int cid = lzma_val_to_i32(a[0]);
    if (cid < 0 || cid > (int)LZMA_CHECK_ID_MAX) return rt_val_bool(0);
    return rt_val_bool(lzma_check_is_supported((lzma_check)cid) != 0);
}

static rt_val lzma_fn_encode_filter_properties(rt_val *a, int64_t n)
{
    (void)n;
    lzma_filter f;
    lzma_opt_storage store;
    lzma_parse_filter_spec(a[0], &f, &store);

    uint32_t encoded_size = 0;
    lzma_ret lzret = lzma_properties_size(&encoded_size, &f);
    lzma_catch_error(lzret);

    if (encoded_size == 0) {
        return rt_bytes_from("", 0);
    }
    unsigned char small_buf[64];
    unsigned char *buf = (encoded_size <= sizeof small_buf)
        ? small_buf
        : (unsigned char *)rt_alloc_atomic((size_t)encoded_size);
    lzret = lzma_properties_encode(&f, buf);
    lzma_catch_error(lzret);
    return rt_bytes_from(buf, (int64_t)encoded_size);
}

static rt_val lzma_fn_decode_filter_properties(rt_val *a, int64_t n)
{
    (void)n;
    uint64_t fid = lzma_val_to_u64_strict(a[0]);
    const unsigned char *props = NULL;
    int64_t props_len = 0;
    lzma_need_bytes(a[1], &props, &props_len);

    lzma_filter f;
    f.id = fid;
    f.options = NULL;
    lzma_ret lzret = lzma_properties_decode(&f, NULL, props, (size_t)props_len);
    lzma_catch_error(lzret);

    /* Extract decoded fields and free liblzma's malloc'd options before any
     * Python allocation that could raise. */
    lzma_opt_storage copy;
    int has_opts = (f.options != NULL);
    memset(&copy, 0, sizeof copy);
    if (has_opts) {
        switch (fid) {
        case LZMA_FILTER_LZMA1:
        case LZMA_FILTER_LZMA2:
            copy.lzma = *(const lzma_options_lzma *)f.options;
            break;
        case LZMA_FILTER_DELTA:
            copy.delta = *(const lzma_options_delta *)f.options;
            break;
        case LZMA_FILTER_X86:
        case LZMA_FILTER_POWERPC:
        case LZMA_FILTER_IA64:
        case LZMA_FILTER_ARM:
        case LZMA_FILTER_ARMTHUMB:
        case LZMA_FILTER_SPARC:
            copy.bcj = *(const lzma_options_bcj *)f.options;
            break;
        default:
            break;
        }
        free(f.options);
        f.options = NULL;
    }

    rt_dict *d = rt_dict_new();
    rt_dict_set(d, sys_cstr("id"), lzma_u64_to_val(fid));
    switch (fid) {
    case LZMA_FILTER_LZMA1:
        rt_dict_set(d, sys_cstr("lc"), lzma_u64_to_val(copy.lzma.lc));
        rt_dict_set(d, sys_cstr("lp"), lzma_u64_to_val(copy.lzma.lp));
        rt_dict_set(d, sys_cstr("pb"), lzma_u64_to_val(copy.lzma.pb));
        rt_dict_set(d, sys_cstr("dict_size"), lzma_u64_to_val(copy.lzma.dict_size));
        break;
    case LZMA_FILTER_LZMA2:
        rt_dict_set(d, sys_cstr("dict_size"), lzma_u64_to_val(copy.lzma.dict_size));
        break;
    case LZMA_FILTER_DELTA:
        rt_dict_set(d, sys_cstr("dist"), lzma_u64_to_val(copy.delta.dist));
        break;
    case LZMA_FILTER_X86:
    case LZMA_FILTER_POWERPC:
    case LZMA_FILTER_IA64:
    case LZMA_FILTER_ARM:
    case LZMA_FILTER_ARMTHUMB:
    case LZMA_FILTER_SPARC:
        if (has_opts && copy.bcj.start_offset != 0) {
            rt_dict_set(d, sys_cstr("start_offset"), lzma_u64_to_val(copy.bcj.start_offset));
        }
        break;
    default:
        rt_fail_fmt("ValueError", "Invalid filter ID: %llu", (unsigned long long)fid);
    }
    return rt_val_dict(d);
}

/* ---------- LZMACompressor ---------- */

typedef struct {
    rt_obj hdr;
    lzma_stream lzs;
    int initialized;
    int flushed;
} lzma_comp_obj;

static lzma_comp_obj *lzma_comp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &lzma_comp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_lzma.LZMACompressor' object", meth);
    }
    return (lzma_comp_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val lzma_comp_init(rt_val *a, int64_t n)
{
    lzma_comp_obj *self = lzma_comp_self(a, n, "__init__");
    if (self->initialized) {
        lzma_end(&self->lzs);
        self->initialized = 0;
        self->flushed = 0;
    }
    lzma_stream init_strm = LZMA_STREAM_INIT;
    self->lzs = init_strm;

    int format = lzma_val_to_i32(a[1]);
    int check = lzma_val_to_i32(a[2]);
    rt_val preset_obj = a[3];
    rt_val filters_obj = a[4];

    if (!rt_val_is_none(preset_obj) && !rt_val_is_none(filters_obj)) {
        rt_fail("ValueError", "Cannot specify both preset and filter chain");
    }

    uint32_t preset = LZMA_PRESET_DEFAULT;
    if (!rt_val_is_none(preset_obj)) {
        preset = lzma_val_to_u32_strict(preset_obj);
    }

    lzma_ret lzret = LZMA_OK;
    switch (format) {
    case LZMA_FMT_XZ:
        if (check == -1) check = (int)LZMA_CHECK_CRC64;
        if (rt_val_is_none(filters_obj)) {
            lzret = lzma_easy_encoder(&self->lzs, preset, (lzma_check)check);
        } else {
            lzma_filter chain[LZMA_FILTERS_MAX + 1];
            lzma_opt_storage storage[LZMA_FILTERS_MAX];
            (void)lzma_parse_filter_chain(filters_obj, chain, storage);
            lzret = lzma_stream_encoder(&self->lzs, chain, (lzma_check)check);
        }
        lzma_catch_error(lzret);
        break;

    case LZMA_FMT_ALONE:
        if (check != -1 && check != (int)LZMA_CHECK_NONE) {
            rt_fail("ValueError", "Integrity checks are only supported by FORMAT_XZ");
        }
        if (rt_val_is_none(filters_obj)) {
            lzma_options_lzma opt;
            memset(&opt, 0, sizeof opt);
            if (lzma_lzma_preset(&opt, preset)) {
                lzma_error_fmt("Invalid compression preset: %u", (unsigned)preset);
            }
            lzret = lzma_alone_encoder(&self->lzs, &opt);
        } else {
            lzma_filter chain[LZMA_FILTERS_MAX + 1];
            lzma_opt_storage storage[LZMA_FILTERS_MAX];
            int nfilters = lzma_parse_filter_chain(filters_obj, chain, storage);
            if (nfilters != 1 || chain[0].id != LZMA_FILTER_LZMA1) {
                rt_fail("ValueError",
                        "Invalid filter chain for FORMAT_ALONE - must be a single LZMA1 filter");
            }
            lzret = lzma_alone_encoder(&self->lzs, (const lzma_options_lzma *)chain[0].options);
        }
        lzma_catch_error(lzret);
        break;

    case LZMA_FMT_RAW:
        if (check != -1 && check != (int)LZMA_CHECK_NONE) {
            rt_fail("ValueError", "Integrity checks are only supported by FORMAT_XZ");
        }
        if (rt_val_is_none(filters_obj)) {
            rt_fail("ValueError", "Must specify filters for FORMAT_RAW");
        }
        {
            lzma_filter chain[LZMA_FILTERS_MAX + 1];
            lzma_opt_storage storage[LZMA_FILTERS_MAX];
            (void)lzma_parse_filter_chain(filters_obj, chain, storage);
            lzret = lzma_raw_encoder(&self->lzs, chain);
            lzma_catch_error(lzret);
        }
        break;

    default:
        rt_fail_fmt("ValueError", "Invalid container format: %d", format);
    }

    self->initialized = 1;
    self->flushed = 0;
    return rt_val_none();
}

static rt_val lzma_comp_run(lzma_comp_obj *self, const unsigned char *data, size_t len, lzma_action action)
{
    lzma_buf out;
    lzma_buf_init(&out, (int64_t)LZMA_MOD_BUF_BLOCK);

    self->lzs.next_in = data;
    self->lzs.avail_in = len;

    for (;;) {
        if ((size_t)(out.cap - out.len) < LZMA_MOD_BUF_BLOCK) {
            lzma_buf_grow(&out, (int64_t)LZMA_MOD_BUF_BLOCK);
        }
        size_t chunk = (size_t)(out.cap - out.len);
        self->lzs.next_out = out.p + out.len;
        self->lzs.avail_out = chunk;

        lzma_ret lzret = lzma_code(&self->lzs, action);
        out.len += (int64_t)(chunk - self->lzs.avail_out);

        if (lzret != LZMA_OK && lzret != LZMA_STREAM_END) {
            lzma_catch_error(lzret);
        }
        if (action == LZMA_RUN) {
            if (self->lzs.avail_in == 0 && self->lzs.avail_out > 0) break;
        } else {
            if (lzret == LZMA_STREAM_END) break;
        }
    }
    return lzma_buf_finish(&out);
}

static rt_val lzma_comp_compress(rt_val *a, int64_t n)
{
    lzma_comp_obj *self = lzma_comp_self(a, n, "compress");
    if (self->flushed) rt_fail("ValueError", "Compressor has been flushed");
    if (!self->initialized) rt_fail("ValueError", "LZMACompressor object is not initialized");
    const unsigned char *p = NULL;
    int64_t slen = 0;
    lzma_need_bytes(a[1], &p, &slen);
    return lzma_comp_run(self, p, (size_t)slen, LZMA_RUN);
}

static rt_val lzma_comp_flush(rt_val *a, int64_t n)
{
    lzma_comp_obj *self = lzma_comp_self(a, n, "flush");
    if (self->flushed) rt_fail("ValueError", "Repeated call to flush()");
    if (!self->initialized) rt_fail("ValueError", "LZMACompressor object is not initialized");
    self->flushed = 1;
    rt_val res = lzma_comp_run(self, NULL, 0, LZMA_FINISH);
    lzma_end(&self->lzs);
    self->initialized = 0;
    return res;
}

static rt_val lzma_comp_del(rt_val *a, int64_t n)
{
    lzma_comp_obj *self = lzma_comp_self(a, n, "__del__");
    if (self->initialized) {
        lzma_end(&self->lzs);
        self->initialized = 0;
    }
    return rt_val_none();
}

/* ---------- LZMADecompressor ---------- */

typedef struct {
    rt_obj hdr;
    lzma_stream lzs;
    int initialized;
    int check;
    int eof;
    int needs_input;
    rt_val unused_data;
    uint8_t *input_buffer;
    size_t input_buffer_size;
    size_t input_pos;
    size_t input_end;
} lzma_decomp_obj;

static lzma_decomp_obj *lzma_decomp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) ||
        !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &lzma_decomp_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_lzma.LZMADecompressor' object", meth);
    }
    return (lzma_decomp_obj *)rt_val_obj_ptr(a[0]);
}

static void lzma_decomp_free_buf(lzma_decomp_obj *self)
{
    if (self->input_buffer) {
        free(self->input_buffer);
        self->input_buffer = NULL;
    }
    self->input_buffer_size = 0;
    self->input_pos = 0;
    self->input_end = 0;
}

static rt_val lzma_decomp_init(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "__init__");
    if (self->initialized) {
        lzma_end(&self->lzs);
        self->initialized = 0;
    }
    lzma_decomp_free_buf(self);

    lzma_stream init_strm = LZMA_STREAM_INIT;
    self->lzs = init_strm;

    int format = lzma_val_to_i32(a[1]);
    rt_val memlimit_obj = a[2];
    rt_val filters_obj = a[3];

    uint64_t memlimit = UINT64_MAX;
    if (!rt_val_is_none(memlimit_obj)) {
        if (format == LZMA_FMT_RAW) {
            rt_fail("ValueError", "Cannot specify memory limit with FORMAT_RAW");
        }
        memlimit = lzma_val_to_u64_strict(memlimit_obj);
    }

    if (format == LZMA_FMT_RAW) {
        if (rt_val_is_none(filters_obj)) {
            rt_fail("ValueError", "Must specify filters for FORMAT_RAW");
        }
    } else {
        if (!rt_val_is_none(filters_obj)) {
            rt_fail("ValueError", "Cannot specify filters except with FORMAT_RAW");
        }
    }

    const uint32_t flags = LZMA_TELL_ANY_CHECK | LZMA_TELL_NO_CHECK;
    lzma_ret lzret = LZMA_OK;
    switch (format) {
    case LZMA_FMT_AUTO:
        self->check = LZMA_MOD_CHECK_UNKNOWN;
        lzret = lzma_auto_decoder(&self->lzs, memlimit, flags);
        break;
    case LZMA_FMT_XZ:
        self->check = LZMA_MOD_CHECK_UNKNOWN;
        lzret = lzma_stream_decoder(&self->lzs, memlimit, flags);
        break;
    case LZMA_FMT_ALONE:
        self->check = (int)LZMA_CHECK_NONE;
        lzret = lzma_alone_decoder(&self->lzs, memlimit);
        break;
    case LZMA_FMT_RAW:
        self->check = (int)LZMA_CHECK_NONE;
        {
            lzma_filter chain[LZMA_FILTERS_MAX + 1];
            lzma_opt_storage storage[LZMA_FILTERS_MAX];
            (void)lzma_parse_filter_chain(filters_obj, chain, storage);
            lzret = lzma_raw_decoder(&self->lzs, chain);
        }
        break;
    default:
        rt_fail_fmt("ValueError", "Invalid container format: %d", format);
    }
    lzma_catch_error(lzret);

    self->initialized = 1;
    self->eof = 0;
    self->needs_input = 1;
    self->unused_data = rt_bytes_from("", 0);
    rt_gc_wb_val(&self->unused_data, self->unused_data);
    return rt_val_none();
}

static rt_val lzma_decomp_decompress(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "decompress");
    if (self->eof) rt_fail("EOFError", "Already at end of stream");
    if (!self->initialized) rt_fail("ValueError", "LZMADecompressor object is not initialized");

    const unsigned char *in_p = NULL;
    int64_t in_len = 0;
    lzma_need_bytes(a[1], &in_p, &in_len);
    int64_t max_length = lzma_val_to_i64(a[2]);

    /* Set up input stream, combining any buffered unconsumed input with new data. */
    size_t rem = self->input_end - self->input_pos;
    int using_input_buf = 0;
    if (rem > 0) {
        if (in_len > 0) {
            size_t add = (size_t)in_len;
            if (rem > SIZE_MAX - add) rt_fail("MemoryError", "");
            size_t need = rem + add;
            if (self->input_pos > 0 && self->input_end + add > self->input_buffer_size) {
                memmove(self->input_buffer, self->input_buffer + self->input_pos, rem);
                self->input_pos = 0;
                self->input_end = rem;
            }
            if (self->input_end + add > self->input_buffer_size) {
                size_t new_cap = self->input_buffer_size ? self->input_buffer_size : LZMA_MOD_BUF_BLOCK;
                while (new_cap < need) {
                    if (new_cap > SIZE_MAX / 2) {
                        new_cap = need;
                        break;
                    }
                    new_cap *= 2;
                }
                uint8_t *nb = (uint8_t *)realloc(self->input_buffer, new_cap);
                if (!nb) rt_fail("MemoryError", "");
                self->input_buffer = nb;
                self->input_buffer_size = new_cap;
            }
            memcpy(self->input_buffer + self->input_end, in_p, add);
            self->input_end += add;
        }
        self->lzs.next_in = self->input_buffer + self->input_pos;
        self->lzs.avail_in = self->input_end - self->input_pos;
        using_input_buf = 1;
    } else {
        self->lzs.next_in = in_p;
        self->lzs.avail_in = (size_t)in_len;
        using_input_buf = 0;
    }

    int64_t init_cap = (int64_t)LZMA_MOD_BUF_BLOCK;
    if (max_length >= 0 && max_length < init_cap) {
        init_cap = max_length > 16 ? max_length : 16;
    }
    lzma_buf out;
    lzma_buf_init(&out, init_cap);

    unsigned char dummy_out[1];
    dummy_out[0] = 0;

    for (;;) {
        size_t chunk = 0;
        if (max_length >= 0) {
            size_t limit = (size_t)max_length;
            size_t remain = limit - (size_t)out.len;
            if (remain == 0) {
                self->lzs.next_out = dummy_out;
                self->lzs.avail_out = 0;
                chunk = 0;
            } else {
                size_t want = remain < LZMA_MOD_BUF_BLOCK ? remain : LZMA_MOD_BUF_BLOCK;
                if ((size_t)(out.cap - out.len) < want) {
                    lzma_buf_grow(&out, (int64_t)want);
                }
                chunk = (size_t)(out.cap - out.len);
                if (chunk > remain) chunk = remain;
                self->lzs.next_out = out.p + out.len;
                self->lzs.avail_out = chunk;
            }
        } else {
            if ((size_t)(out.cap - out.len) < LZMA_MOD_BUF_BLOCK) {
                lzma_buf_grow(&out, (int64_t)LZMA_MOD_BUF_BLOCK);
            }
            chunk = (size_t)(out.cap - out.len);
            self->lzs.next_out = out.p + out.len;
            self->lzs.avail_out = chunk;
        }

        lzma_ret lzret = lzma_code(&self->lzs, LZMA_RUN);
        out.len += (int64_t)(chunk - self->lzs.avail_out);

        if (lzret == LZMA_GET_CHECK || lzret == LZMA_NO_CHECK) {
            self->check = (int)lzma_get_check(&self->lzs);
        } else if (lzret == LZMA_STREAM_END) {
            if (self->check == LZMA_MOD_CHECK_UNKNOWN) {
                self->check = (int)lzma_get_check(&self->lzs);
            }
            self->eof = 1;
            self->needs_input = 0;
            if (self->lzs.avail_in > 0) {
                self->unused_data = rt_bytes_from(self->lzs.next_in, (int64_t)self->lzs.avail_in);
                rt_gc_wb_val(&self->unused_data, self->unused_data);
            }
            lzma_decomp_free_buf(self);
            lzma_end(&self->lzs);
            self->initialized = 0;
            break;
        } else if (lzret == LZMA_BUF_ERROR) {
            break;
        } else if (lzret != LZMA_OK) {
            if (using_input_buf) {
                self->input_pos = (size_t)(self->lzs.next_in - self->input_buffer);
            }
            lzma_catch_error(lzret);
        }

        if (max_length >= 0 && (size_t)out.len >= (size_t)max_length) {
            break;
        }
        if (self->lzs.avail_in == 0 && self->lzs.avail_out > 0) {
            break;
        }
    }

    if (!self->eof) {
        if (self->lzs.avail_in > 0) {
            self->needs_input = 0;
            if (using_input_buf) {
                self->input_pos = (size_t)(self->lzs.next_in - self->input_buffer);
            } else {
                size_t leftover = self->lzs.avail_in;
                if (leftover > self->input_buffer_size) {
                    uint8_t *nb = (uint8_t *)realloc(self->input_buffer, leftover);
                    if (!nb) rt_fail("MemoryError", "");
                    self->input_buffer = nb;
                    self->input_buffer_size = leftover;
                }
                memcpy(self->input_buffer, self->lzs.next_in, leftover);
                self->input_pos = 0;
                self->input_end = leftover;
            }
        } else {
            self->input_pos = 0;
            self->input_end = 0;
            if (self->input_buffer_size > 65536) {
                lzma_decomp_free_buf(self);
            }
            self->needs_input = (self->lzs.avail_out > 0) ? 1 : 0;
        }
    }

    return lzma_buf_finish(&out);
}

static rt_val lzma_decomp_del(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "__del__");
    if (self->initialized) {
        lzma_end(&self->lzs);
        self->initialized = 0;
    }
    lzma_decomp_free_buf(self);
    return rt_val_none();
}

static rt_val lzma_decomp_get_check(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "check");
    return rt_val_int((rt_int)self->check);
}

static rt_val lzma_decomp_get_eof(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "eof");
    return rt_val_bool(self->eof != 0);
}

static rt_val lzma_decomp_get_needs_input(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "needs_input");
    return rt_val_bool(self->needs_input != 0);
}

static rt_val lzma_decomp_get_unused_data(rt_val *a, int64_t n)
{
    lzma_decomp_obj *self = lzma_decomp_self(a, n, "unused_data");
    if (rt_val_is_bytes(self->unused_data)) return self->unused_data;
    return rt_bytes_from("", 0);
}

/* ---------- function descriptors, class tables, module init ---------- */

static const rt_sig lzma_sig_self_posonly = { .nposonly = 1, .nkwonly = 0, .varargs = 0, .varkw = 0 };

static const char *const lzma_comp_init_pnames[] = { "self", "format", "check", "preset", "filters" };
static rt_val lzma_comp_init_defaults[4];
static rt_func lzmaf_comp_init = {
    .fn = lzma_comp_init,
    .name = "LZMACompressor.__init__",
    .nparams = 5,
    .ndefaults = 4,
    .defaults = lzma_comp_init_defaults,
    .pnames = lzma_comp_init_pnames,
    .sig = &lzma_sig_self_posonly,
};
static rt_func lzmaf_comp_compress = {
    .fn = lzma_comp_compress,
    .name = "LZMACompressor.compress",
    .nparams = 2,
};
static rt_func lzmaf_comp_flush = {
    .fn = lzma_comp_flush,
    .name = "LZMACompressor.flush",
    .nparams = 1,
};
static rt_func lzmaf_comp_del = {
    .fn = lzma_comp_del,
    .name = "LZMACompressor.__del__",
    .nparams = -1,
};

static rt_slot lzma_comp_slots[] = {
    RT_SLOT_FN("__init__", lzmaf_comp_init),
    RT_SLOT_FN("compress", lzmaf_comp_compress),
    RT_SLOT_FN("flush", lzmaf_comp_flush),
    RT_SLOT_FN("__del__", lzmaf_comp_del),
};

static rt_class lzma_comp_class = {
    .name = "LZMACompressor",
    .slots = lzma_comp_slots,
    .nslots = (int32_t)(sizeof lzma_comp_slots / sizeof lzma_comp_slots[0]),
    .size = sizeof(lzma_comp_obj),
};

static const char *const lzma_decomp_init_pnames[] = { "self", "format", "memlimit", "filters" };
static rt_val lzma_decomp_init_defaults[3];
static rt_func lzmaf_decomp_init = {
    .fn = lzma_decomp_init,
    .name = "LZMADecompressor.__init__",
    .nparams = 4,
    .ndefaults = 3,
    .defaults = lzma_decomp_init_defaults,
    .pnames = lzma_decomp_init_pnames,
    .sig = &lzma_sig_self_posonly,
};

static const char *const lzma_decomp_dec_pnames[] = { "self", "data", "max_length" };
static rt_val lzma_decomp_dec_defaults[1];
static rt_func lzmaf_decomp_dec = {
    .fn = lzma_decomp_decompress,
    .name = "LZMADecompressor.decompress",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = lzma_decomp_dec_defaults,
    .pnames = lzma_decomp_dec_pnames,
    .sig = &lzma_sig_self_posonly,
};

static rt_func lzmaf_decomp_del = {
    .fn = lzma_decomp_del,
    .name = "LZMADecompressor.__del__",
    .nparams = -1,
};
static rt_func lzmaf_decomp_check = {
    .fn = lzma_decomp_get_check,
    .name = "LZMADecompressor.check",
    .nparams = -1,
};
static rt_func lzmaf_decomp_eof = {
    .fn = lzma_decomp_get_eof,
    .name = "LZMADecompressor.eof",
    .nparams = -1,
};
static rt_func lzmaf_decomp_needs_input = {
    .fn = lzma_decomp_get_needs_input,
    .name = "LZMADecompressor.needs_input",
    .nparams = -1,
};
static rt_func lzmaf_decomp_unused_data = {
    .fn = lzma_decomp_get_unused_data,
    .name = "LZMADecompressor.unused_data",
    .nparams = -1,
};

static rt_slot lzma_decomp_slots[] = {
    RT_SLOT_FN("__init__", lzmaf_decomp_init),
    RT_SLOT_FN("decompress", lzmaf_decomp_dec),
    RT_SLOT_FN("__del__", lzmaf_decomp_del),
};

static rt_class lzma_decomp_class = {
    .name = "LZMADecompressor",
    .slots = lzma_decomp_slots,
    .nslots = (int32_t)(sizeof lzma_decomp_slots / sizeof lzma_decomp_slots[0]),
    .size = sizeof(lzma_decomp_obj),
};

static rt_func lzmaf_is_check_supported = {
    .fn = lzma_fn_is_check_supported,
    .name = "is_check_supported",
    .nparams = 1,
};
static rt_func lzmaf_encode_filter_properties = {
    .fn = lzma_fn_encode_filter_properties,
    .name = "_encode_filter_properties",
    .nparams = 1,
};
static rt_func lzmaf_decode_filter_properties = {
    .fn = lzma_fn_decode_filter_properties,
    .name = "_decode_filter_properties",
    .nparams = 2,
};

static void lzma_set_ro_prop(rt_class *c, const char *name, rt_func *getter)
{
    ntab_put((ntab **)&c->extra, rt_name_c(name),
             rt_property_new(sys_func_val(getter), rt_val_none(), rt_val_none(), rt_val_none()));
}

static void lzma_init_classes(void)
{
    if (lzma_classes_ready) return;
    lzma_classes_ready = 1;

    rt_cls_enable();

    lzma_comp_init_defaults[0] = rt_val_int(LZMA_FMT_XZ);
    lzma_comp_init_defaults[1] = rt_val_int(-1);
    lzma_comp_init_defaults[2] = rt_val_none();
    lzma_comp_init_defaults[3] = rt_val_none();

    lzma_decomp_init_defaults[0] = rt_val_int(LZMA_FMT_AUTO);
    lzma_decomp_init_defaults[1] = rt_val_none();
    lzma_decomp_init_defaults[2] = rt_val_none();

    lzma_decomp_dec_defaults[0] = rt_val_int(-1);

    rt_gc_add_root(lzma_comp_init_defaults, sizeof lzma_comp_init_defaults);
    rt_gc_add_root(lzma_decomp_init_defaults, sizeof lzma_decomp_init_defaults);
    rt_gc_add_root(lzma_decomp_dec_defaults, sizeof lzma_decomp_dec_defaults);

    rt_class_init(&lzma_error_class);
    rt_class_init(&lzma_comp_class);
    rt_class_init(&lzma_decomp_class);

    ntab_put((ntab **)&lzma_error_class.extra, rt_name_c("__module__"), sys_cstr("_lzma"));
    ntab_put((ntab **)&lzma_comp_class.extra, rt_name_c("__module__"), sys_cstr("_lzma"));
    ntab_put((ntab **)&lzma_decomp_class.extra, rt_name_c("__module__"), sys_cstr("_lzma"));

    lzma_set_ro_prop(&lzma_decomp_class, "check", &lzmaf_decomp_check);
    lzma_set_ro_prop(&lzma_decomp_class, "eof", &lzmaf_decomp_eof);
    lzma_set_ro_prop(&lzma_decomp_class, "needs_input", &lzmaf_decomp_needs_input);
    lzma_set_ro_prop(&lzma_decomp_class, "unused_data", &lzmaf_decomp_unused_data);
}

static void nm_build__lzma(rt_obj *m)
{
    lzma_init_classes();

    /* Container formats */
    nm_set(m, "FORMAT_AUTO", rt_val_int(LZMA_FMT_AUTO));
    nm_set(m, "FORMAT_XZ", rt_val_int(LZMA_FMT_XZ));
    nm_set(m, "FORMAT_ALONE", rt_val_int(LZMA_FMT_ALONE));
    nm_set(m, "FORMAT_RAW", rt_val_int(LZMA_FMT_RAW));

    /* Integrity checks */
    nm_set(m, "CHECK_NONE", rt_val_int((rt_int)LZMA_CHECK_NONE));
    nm_set(m, "CHECK_CRC32", rt_val_int((rt_int)LZMA_CHECK_CRC32));
    nm_set(m, "CHECK_CRC64", rt_val_int((rt_int)LZMA_CHECK_CRC64));
    nm_set(m, "CHECK_SHA256", rt_val_int((rt_int)LZMA_CHECK_SHA256));
    nm_set(m, "CHECK_ID_MAX", rt_val_int((rt_int)LZMA_CHECK_ID_MAX));
    nm_set(m, "CHECK_UNKNOWN", rt_val_int((rt_int)LZMA_MOD_CHECK_UNKNOWN));

    /* Filter IDs */
    nm_set(m, "FILTER_LZMA1", lzma_u64_to_val(LZMA_FILTER_LZMA1));
    nm_set(m, "FILTER_LZMA2", lzma_u64_to_val(LZMA_FILTER_LZMA2));
    nm_set(m, "FILTER_DELTA", lzma_u64_to_val(LZMA_FILTER_DELTA));
    nm_set(m, "FILTER_X86", lzma_u64_to_val(LZMA_FILTER_X86));
    nm_set(m, "FILTER_IA64", lzma_u64_to_val(LZMA_FILTER_IA64));
    nm_set(m, "FILTER_ARM", lzma_u64_to_val(LZMA_FILTER_ARM));
    nm_set(m, "FILTER_ARMTHUMB", lzma_u64_to_val(LZMA_FILTER_ARMTHUMB));
    nm_set(m, "FILTER_POWERPC", lzma_u64_to_val(LZMA_FILTER_POWERPC));
    nm_set(m, "FILTER_SPARC", lzma_u64_to_val(LZMA_FILTER_SPARC));

    /* Match finders */
    nm_set(m, "MF_HC3", rt_val_int((rt_int)LZMA_MF_HC3));
    nm_set(m, "MF_HC4", rt_val_int((rt_int)LZMA_MF_HC4));
    nm_set(m, "MF_BT2", rt_val_int((rt_int)LZMA_MF_BT2));
    nm_set(m, "MF_BT3", rt_val_int((rt_int)LZMA_MF_BT3));
    nm_set(m, "MF_BT4", rt_val_int((rt_int)LZMA_MF_BT4));

    /* Compression modes */
    nm_set(m, "MODE_FAST", rt_val_int((rt_int)LZMA_MODE_FAST));
    nm_set(m, "MODE_NORMAL", rt_val_int((rt_int)LZMA_MODE_NORMAL));

    /* Presets */
    nm_set(m, "PRESET_DEFAULT", lzma_u64_to_val((uint64_t)LZMA_PRESET_DEFAULT));
    nm_set(m, "PRESET_EXTREME", lzma_u64_to_val((uint64_t)LZMA_PRESET_EXTREME));

    /* Types */
    nm_set(m, "LZMAError", rt_val_class(&lzma_error_class));
    nm_set(m, "LZMACompressor", rt_val_class(&lzma_comp_class));
    nm_set(m, "LZMADecompressor", rt_val_class(&lzma_decomp_class));

    /* Functions */
    nm_set(m, "is_check_supported", sys_func_val(&lzmaf_is_check_supported));
    nm_set(m, "_encode_filter_properties", sys_func_val(&lzmaf_encode_filter_properties));
    nm_set(m, "_decode_filter_properties", sys_func_val(&lzmaf_decode_filter_properties));
    nm_set(m, "__doc__", rt_val_none());
}

void rt_reg_mod__lzma(void) { rt_native_register("_lzma", nm_build__lzma); }
