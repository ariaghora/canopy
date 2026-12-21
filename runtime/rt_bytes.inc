/* canopy runtime, part 4d: bytes, bytearray and memoryview. Included by rt.c after rt_set.inc.
 *
 * One struct (rt_bytes) serves the three types: a bytes is immutable, a bytearray grows in place (arena memory, never freed), a memoryview
 * shares the bytes of its source. p[len] is always 0. Every error text is CPython's. Codecs: utf-8, ascii, latin-1; error handlers strict,
 * ignore, replace, backslashreplace, xmlcharrefreplace, surrogateescape (encode and decode). Hashes: siphash13 with the zero key, as under
 * PYTHONHASHSEED=0 (the same function the str hash uses), so a set of bytes iterates in python3's order. */

#define BY_MAX ((int64_t)1 << 34)
#define BYM(s) (strcmp(name, (s)) == 0)

_Noreturn void by_not_contiguous(void) { rt_fail("BufferError", "memoryview: underlying buffer is not C-contiguous"); }

bool by_flat(rt_val v, const unsigned char **p, int64_t *n)
{
    if (rt_val_is_obj(v) && rt_cls_ops) {
        if (!rt_cls_ops->pl_unwrap_tag(&v, RT_T_BYTES)) rt_cls_ops->pl_unwrap_tag(&v, RT_T_BYTEARRAY);
    }
    if (!RT_BYTESLIKE_P(v)) {
        if (rt_ctypes_get_buf) {
            unsigned char *cp = NULL;
            int64_t clen = 0;
            int cro = 0;
            if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
                *p = cp;
                *n = clen;
                return true;
            }
        }
        return false;
    }
    const rt_bytes *b = rt_val_bytes_ptr(v);
    int isz = (rt_val_is_memview(v) && b->itemsize) ? b->itemsize : 1;
    int64_t nbytes = b->len * isz;
    if (!by_strided(v)) { *p = b->p; *n = nbytes; return true; }
    unsigned char *c = rt_alloc_atomic((size_t)nbytes + 1);
    for (int64_t i = 0; i < b->len; i++) memcpy(c + i * isz, b->p + i * b->stride, (size_t)isz);
    c[nbytes] = 0;
    *p = c;
    *n = nbytes;
    return true;
}

static int64_t rt_bytes_hash(rt_val v);
static rt_bool rt_bytes_eq(rt_val a, rt_val b);
static int rt_bytes_cmp(rt_val a, rt_val b);
static rt_val rt_bytes_mul(rt_val a, rt_int n);
static rt_val rt_bytes_getitem(rt_val x, rt_val i);
static void rt_bytes_setitem(rt_val x, rt_val i, rt_val v);
static void rt_bytes_delitem(rt_val x, rt_val i);
static rt_val rt_bytes_slice(rt_val x, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c);
static void rt_bytes_setslice(rt_val x, rt_val a, rt_val b, rt_val c, rt_val v, bool del);
static rt_bool rt_bytes_contains(rt_val c, rt_val item);
static void rt_bytes_repr_sb(rt_val v);
static rt_val rt_bytes_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs);

static const rt_bytes_ops_t by_ops_table = {
    .hash = rt_bytes_hash,
    .iter = rt_bytes_iter,
    .eq = rt_bytes_eq,
    .cmp = rt_bytes_cmp,
    .add = rt_bytes_add,
    .mul = rt_bytes_mul,
    .format = rt_bytes_format,
    .getitem = rt_bytes_getitem,
    .setitem = rt_bytes_setitem,
    .delitem = rt_bytes_delitem,
    .slice = rt_bytes_slice,
    .setslice = rt_bytes_setslice,
    .contains = rt_bytes_contains,
    .repr_sb = rt_bytes_repr_sb,
    .call_method = rt_bytes_call_method,
    .decode_val = rt_bytes_decode_val,
};

rt_bytes *by_alloc(int64_t len, int64_t cap)
{
    if (!rt_bytes_ops) rt_bytes_ops = &by_ops_table;
    if (len < 0 || cap < len || cap > BY_MAX) rt_fail("MemoryError", "");
    rt_bytes *b = rt_alloc_kind(sizeof *b, RT_GCK_BYTES);
    b->len = len;
    b->cap = cap;
    b->ro = 0;
    b->stride = 0;
    b->exports = 0;
    b->owner = NULL;
    b->fmt = 0;
    b->itemsize = 0;
    b->p = rt_alloc_atomic((size_t)cap + 1);
    b->p[len] = 0;
    rt_gc_wb(b);
    return b;
}

rt_val by_new(int tag, const unsigned char *p, int64_t n)
{
    rt_bytes *b = by_alloc(n, n);
    if (n > 0) memcpy(b->p, p, (size_t)n);
    return by_val(tag, b);
}

rt_val by_empty(int tag) { return by_new(tag, (const unsigned char *)"", 0); }

rt_val rt_bytes_from(const void *p, int64_t n) { return by_new(RT_T_BYTES, (const unsigned char *)p, n); }
rt_val rt_bytearray_from(const void *p, int64_t n) { return by_new(RT_T_BYTEARRAY, (const unsigned char *)p, n); }

/* A bytes literal: the object points at the literal's own memory (a bytes is never written). A direct-mapped cache on the literal's address
 * makes a literal evaluated in a loop one object, as in CPython. */
typedef struct { const char *p; int64_t n; rt_bytes *b; } by_lit_ent;
static by_lit_ent by_lit_cache[1024];
static bool by_lit_rooted;

rt_val rt_bytes_lit(const char *p, int64_t n)
{
    if (!rt_bytes_ops) rt_bytes_ops = &by_ops_table;
    if (!by_lit_rooted) { by_lit_rooted = true; rt_gc_add_root(by_lit_cache, sizeof by_lit_cache); }
    size_t h = (size_t)(((uintptr_t)p >> 3) ^ ((uintptr_t)p >> 13)) & 1023u;
    by_lit_ent *e = &by_lit_cache[h];
    if (e->b && e->p == p && e->n == n) return by_val(RT_T_BYTES, e->b);
    rt_bytes *b = rt_alloc_kind(sizeof *b, RT_GCK_BYTES);
    b->len = n;
    b->cap = n;
    b->ro = 1;
    b->p = (unsigned char *)p;
    e->p = p;
    e->n = n;
    e->b = b;
    return by_val(RT_T_BYTES, b);
}

/* ---------- argument helpers ---------- */

bool by_buf(rt_val v, const unsigned char **p, int64_t *n)
{
    if (rt_val_is_obj(v) && rt_cls_ops) {
        if (!rt_cls_ops->pl_unwrap_tag(&v, RT_T_BYTES)) rt_cls_ops->pl_unwrap_tag(&v, RT_T_BYTEARRAY);
    }
    if (!RT_BYTESLIKE_P(v)) {
        if (rt_ctypes_get_buf) {
            unsigned char *cp = NULL;
            int64_t clen = 0;
            int cro = 0;
            if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
                *p = cp;
                *n = clen;
                return true;
            }
        }
        return false;
    }
    if (by_strided(v)) return false;
    *p = rt_val_bytes_ptr(v)->p;
    *n = rt_val_bytes_ptr(v)->len;
    return true;
}
/* o.__bytes__() of a program-class instance (CPython's bytes(o) and the bytes % operator's %s / %b): true when the class has it; *out is
 * its result, which must be a bytes (a bytearray is refused too) */
bool by_dunder_bytes(rt_val o, rt_val *out)
{
    if (!rt_val_is_obj(o) || !rt_obj_special_nm(o, rt_wk(RT_WK_BYTES), NULL, 0, out)) return false;
    if (!rt_val_is_bytes(*out)) rt_fail_fmt("TypeError", "%s.__bytes__() must return a bytes, not %s", tag_name(o), tag_name(*out));
    return true;
}

static void by_need(rt_val v, const unsigned char **p, int64_t *n)
{
    if (by_buf(v, p, n)) return;
    if (by_strided(v)) by_not_contiguous();
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

static int64_t by_int(rt_val v)
{
    if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
    { rt_int _i; if (rt_big_to_i64(v, &_i)) return _i; }
    { rt_int _i; if (rt_big_to_i64(v, &_i)) return _i; }
    if (rt_val_is_big(v)) rt_fail("OverflowError", "cannot fit 'int' into an index-sized integer");
    if (!BY_ISINT(v)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    return rt_val_i48(v);
}

static unsigned char by_byte(rt_val v)
{
    int64_t k = by_int(v);
    if (k < 0 || k > 255) rt_fail("ValueError", "byte must be in range(0, 256)");
    return (unsigned char)k;
}

static void by_argc(const char *name, int64_t n, int64_t lo, int64_t hi)
{
    if (n >= lo && n <= hi) return;
    if (lo == hi) {
        if (lo == 0) rt_fail_fmt("TypeError", "%s() takes no arguments (%lld given)", name, (long long)n);
        if (lo == 1) rt_fail_fmt("TypeError", "%s() takes exactly one argument (%lld given)", name, (long long)n);
        rt_fail_fmt("TypeError", "%s() takes exactly %lld arguments (%lld given)", name, (long long)lo, (long long)n);
    }
    if (n < lo) rt_fail_fmt("TypeError", "%s() takes at least %lld argument%s (%lld given)", name, (long long)lo, lo == 1 ? "" : "s", (long long)n);
    rt_fail_fmt("TypeError", "%s() takes at most %lld argument%s (%lld given)", name, (long long)hi, hi == 1 ? "" : "s", (long long)n);
}

rt_val by_take(int tag, size_t mark)          /* the scratch buffer from mark on, as a new bytes-like */
{
    rt_val r = by_new(tag, (const unsigned char *)(g_sb.len > mark ? g_sb.p + mark : ""), (int64_t)(g_sb.len - mark));
    g_sb.len = mark;
    return r;
}

/* ---------- repr ---------- */

static void by_repr_raw(const unsigned char *p, int64_t n)
{
    bool sq = false, dq = false;
    for (int64_t i = 0; i < n; i++) { sq |= p[i] == '\''; dq |= p[i] == '"'; }
    char q = sq && !dq ? '"' : '\'';
    sb_putc('b');
    sb_putc(q);
    for (int64_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (c == (unsigned char)q || c == '\\') { sb_putc('\\'); sb_putc((char)c); }
        else if (c == '\t') sb_puts("\\t");
        else if (c == '\n') sb_puts("\\n");
        else if (c == '\r') sb_puts("\\r");
        else if (c < 0x20 || c >= 0x7F) { sb_puts("\\x"); sb_hex(c, 2); }
        else sb_putc((char)c);
    }
    sb_putc(q);
}

static void rt_bytes_repr_sb(rt_val v)
{
    if (rt_val_is_bytes(v)) by_repr_raw(rt_val_bytes_ptr(v)->p, rt_val_bytes_ptr(v)->len);
    else if (rt_val_is_bytearray(v)) { sb_puts("bytearray("); by_repr_raw(rt_val_bytes_ptr(v)->p, rt_val_bytes_ptr(v)->len); sb_putc(')'); }
    else {
        char tmp[40];
        snprintf(tmp, sizeof tmp, "<memory at 0x%llx>", (unsigned long long)(uintptr_t)rt_val_bytes_ptr(v));
        sb_puts(tmp);
    }
}

/* ---------- equality, order, hash ---------- */

static rt_bool rt_bytes_eq(rt_val a, rt_val b)
{
    const unsigned char *x, *y;
    int64_t nx, ny;
    if (!by_flat(a, &x, &nx) || !by_flat(b, &y, &ny)) return false;
    return nx == ny && (nx == 0 || memcmp(x, y, (size_t)nx) == 0);
}

static int rt_bytes_cmp(rt_val a, rt_val b)
{
    int64_t nx = rt_val_bytes_ptr(a)->len, ny = rt_val_bytes_ptr(b)->len, m = nx < ny ? nx : ny;
    int c = m ? memcmp(rt_val_bytes_ptr(a)->p, rt_val_bytes_ptr(b)->p, (size_t)m) : 0;
    if (c) return c < 0 ? -1 : 1;
    return nx < ny ? -1 : nx > ny ? 1 : 0;
}

static int64_t rt_bytes_hash(rt_val v)
{
    const unsigned char *p;
    int64_t n;
    by_flat(v, &p, &n);
    if (n == 0) return 0;
    int64_t r = (int64_t)siphash13(p, (size_t)n);
    return r == -1 ? -2 : r;
}

/* ---------- + * [] in contains iteration ---------- */

rt_val rt_bytes_add(rt_val a, rt_val b)
{
    const unsigned char *x, *y;
    int64_t nx, ny;
    if (!by_buf(b, &y, &ny)) rt_fail_fmt("TypeError", "can't concat %s to %s", tag_name(b), tag_name(a));
    by_buf(a, &x, &nx);
    if (nx > BY_MAX - ny) rt_fail("MemoryError", "");
    rt_bytes *r = by_alloc(nx + ny, nx + ny);
    if (nx) memcpy(r->p, x, (size_t)nx);
    if (ny) memcpy(r->p + nx, y, (size_t)ny);
    return by_val(by_rtag(a), r);
}

static rt_val rt_bytes_mul(rt_val a, rt_int n)
{
    int64_t len = rt_val_bytes_ptr(a)->len;
    if (n <= 0 || len == 0) return by_empty(by_rtag(a));
    if (n > BY_MAX / len) rt_fail("MemoryError", "");
    rt_bytes *r = by_alloc(len * n, len * n);
    for (int64_t k = 0; k < n; k++) memcpy(r->p + k * len, rt_val_bytes_ptr(a)->p, (size_t)len);
    return by_val(by_rtag(a), r);
}

static void ba_reserve(rt_bytes *b, int64_t need)
{
    if (need <= b->cap) return;
    if (need > BY_MAX) rt_fail("MemoryError", "");
    int64_t nc = b->cap + b->cap / 2 + 16;
    if (nc < need) nc = need;
    unsigned char *np = rt_alloc_atomic((size_t)nc + 1);
    if (b->len) memcpy(np, b->p, (size_t)b->len);
    b->p = np;
    b->cap = nc;
    rt_gc_wb(b);
}

static void ba_put(rt_bytes *b, const unsigned char *p, int64_t n)
{
    ba_reserve(b, b->len + n);
    if (n) memmove(b->p + b->len, p, (size_t)n);
    b->len += n;
    b->p[b->len] = 0;
}

rt_val rt_bytearray_iadd(rt_val a, rt_val b)
{
    const unsigned char *y;
    int64_t ny;
    if (!by_buf(b, &y, &ny)) rt_fail_fmt("TypeError", "can't concat %s to bytearray", tag_name(b));
    ba_put(rt_val_bytes_ptr(a), y, ny);
    return a;
}

static _Noreturn void by_index_fail(rt_val x, rt_val i)
{
    if (rt_val_is_big(i)) rt_fail("IndexError", "cannot fit 'int' into an index-sized integer");
    if (rt_val_is_memview(x)) rt_fail("TypeError", "memoryview: invalid slice key");
    rt_fail_fmt("TypeError", "%s indices must be integers or slices, not %s", rt_val_is_bytes(x) ? "byte" : "bytearray", tag_name(i));
}

static rt_val mv_read_elem(const rt_bytes *mv, int64_t idx)
{
    const unsigned char *p = mv->p + idx * mv->stride;
    char fc = mv->fmt ? mv->fmt : 'B';
    switch (fc) {
    case 'B': return rt_val_int(p[0]);
    case 'b': { signed char v; memcpy(&v, p, 1); return rt_val_int(v); }
    case 'c': return by_new(RT_T_BYTES, p, 1);
    case 'H': { unsigned short v; memcpy(&v, p, sizeof v); return rt_val_int((rt_int)v); }
    case 'h': { short v; memcpy(&v, p, sizeof v); return rt_val_int((rt_int)v); }
    case 'I': { unsigned int v; memcpy(&v, p, sizeof v); return rt_val_int((rt_int)v); }
    case 'i': { int v; memcpy(&v, p, sizeof v); return rt_val_int((rt_int)v); }
    case 'L': { unsigned long v; memcpy(&v, p, sizeof v); return (uint64_t)v <= (uint64_t)INT64_MAX ? rt_val_int((rt_int)v) : rt_big_from_u64((uint64_t)v, 0); }
    case 'l': { long v; memcpy(&v, p, sizeof v); return rt_val_int((rt_int)v); }
    case 'Q': { uint64_t v; memcpy(&v, p, sizeof v); return v <= (uint64_t)INT64_MAX ? rt_val_int((rt_int)v) : rt_big_from_u64(v, 0); }
    case 'q': { int64_t v; memcpy(&v, p, sizeof v); return rt_val_int(v); }
    default: return rt_val_int(p[0]);
    }
}

static int mv_fmt_itemsize(char fc)
{
    switch (fc) {
    case 'B': case 'b': case 'c': return 1;
    case 'H': case 'h': return (int)sizeof(short);
    case 'I': case 'i': return (int)sizeof(int);
    case 'L': case 'l': return (int)sizeof(long);
    case 'Q': case 'q': return 8;
    default: return 0;
    }
}

static rt_val rt_bytes_getitem(rt_val x, rt_val i)
{
    if (!BY_ISINT(i)) by_index_fail(x, i);
    int64_t k = rt_val_i48(i);
    if (!index_ok(&k, rt_val_bytes_ptr(x)->len)) {
        rt_fail("IndexError", rt_val_is_bytes(x) ? "index out of range" : rt_val_is_bytearray(x) ? "bytearray index out of range" : "index out of bounds on dimension 1");
    }
    if (rt_val_is_memview(x)) return mv_read_elem(rt_val_bytes_ptr(x), k);
    return rt_val_int(rt_val_bytes_ptr(x)->p[k]);
}

static void rt_bytes_setitem(rt_val x, rt_val i, rt_val v)
{
    if (rt_val_is_bytes(x)) rt_fail("TypeError", "'bytes' object does not support item assignment");
    if (rt_val_is_memview(x) && rt_val_bytes_ptr(x)->ro) rt_fail("TypeError", "cannot modify read-only memory");
    if (!BY_ISINT(i)) by_index_fail(x, i);
    int64_t k = rt_val_i48(i);
    rt_bytes *b = rt_val_bytes_ptr(x);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(b);
    if (!index_ok(&k, b->len)) rt_fail("IndexError", rt_val_is_bytearray(x) ? "bytearray index out of range" : "index out of bounds on dimension 1");
    if (rt_val_is_memview(x)) {
        if (!BY_ISINT(v) && !rt_val_is_big(v)) rt_fail("TypeError", "memoryview: invalid type for format 'B'");
        if (rt_val_is_big(v) || rt_val_i48(v) < 0 || rt_val_i48(v) > 255) rt_fail("ValueError", "memoryview: invalid value for format 'B'");
        b->p[k * b->stride] = (unsigned char)rt_val_i48(v);
        if (mt) rt_obj_unlock(b);
        return;
    }
    b->p[k] = by_byte(v);
    if (mt) rt_obj_unlock(b);
}

static void rt_bytes_delitem(rt_val x, rt_val i)
{
    if (!rt_val_is_bytearray(x)) rt_fail_fmt("TypeError", "'%s' object %s support item deletion", tag_name(x), BY_ISINT(i) ? "doesn't" : "does not");
    if (!BY_ISINT(i)) by_index_fail(x, i);
    rt_bytes *b = rt_val_bytes_ptr(x);
    int64_t k = rt_val_i48(i);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(b);
    if (!index_ok(&k, b->len)) rt_fail("IndexError", "bytearray index out of range");
    memmove(b->p + k, b->p + k + 1, (size_t)(b->len - k - 1));
    b->len--;
    b->p[b->len] = 0;
    if (mt) rt_obj_unlock(b);
}
/* x[a:b:c] = v and del x[a:b:c] on a bytearray or a memoryview (CPython's bytearray_ass_subscript and memory_ass_sub). v is copied first, so that
 * `b[1:3] = b` is safe. A bytearray grows or shrinks for a step of 1; an extended slice needs the same size (or an empty v, which deletes). */
static void rt_bytes_setslice(rt_val x, rt_val a, rt_val b, rt_val c, rt_val v, bool del)
{
    rt_bytes *s = rt_val_bytes_ptr(x);
    if (rt_val_is_memview(x)) {
        if (s->ro) rt_fail("TypeError", "cannot modify read-only memory");
        if (del) rt_fail("TypeError", "cannot delete memory");
    }
    bool ha, hb, hc;
    int64_t ia, ib, ic, start, step, stop;
    slice_bound(c, &hc, &ic, false);
    if (hc && ic == 0) rt_fail("ValueError", "slice step cannot be zero");
    slice_bound(a, &ha, &ia, false);
    slice_bound(b, &hb, &ib, false);
    int64_t cnt = slice_adjust3(s->len, ha, ia, hb, ib, hc, ic, &start, &step, &stop);
    unsigned char *src = NULL;
    int64_t ns = 0;
    if (!del) {
        const unsigned char *sp;
        if (rt_val_is_memview(x) ? by_flat(v, &sp, &ns) : by_buf(v, &sp, &ns)) {
            src = rt_alloc_atomic((size_t)ns + 1);
            if (ns) memcpy(src, sp, (size_t)ns);
        } else {
            if (rt_val_is_memview(x)) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));

            rt_val vs = v;
            if (IS_NUM(v) || rt_unwrap_str(&vs)) rt_fail("TypeError", "can assign only bytes, buffers, or iterables of ints in range(0, 256)");
            if (rt_val_is_none(v)) rt_fail("TypeError", "cannot convert 'NoneType' object to bytearray");
            rt_list *l = rt_list_new();
            rt_list_extend(l, v);
            ns = l->len;
            src = rt_alloc_atomic((size_t)ns + 1);
            for (int64_t k = 0; k < ns; k++) src[k] = by_byte(rt_list_item(l, k));
        }
    }
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(s);
    if (rt_val_is_memview(x)) {
        if (ns != cnt) rt_fail("ValueError", "memoryview assignment: lvalue and rvalue have different structures");
        for (int64_t k = 0; k < cnt; k++) s->p[(start + k * step) * s->stride] = src[k];
        if (mt) rt_obj_unlock(s);
        return;
    }
    if (step == 1) {
        if (stop < start) stop = start;
        int64_t growth = ns - (stop - start);
        if (growth > 0) ba_reserve(s, s->len + growth);
        if (growth != 0) memmove(s->p + stop + growth, s->p + stop, (size_t)(s->len - stop));
        s->len += growth;
        s->p[s->len] = 0;
        if (ns) memcpy(s->p + start, src, (size_t)ns);
        if (mt) rt_obj_unlock(s);
        return;
    }
    if (del || ns == 0) {
        if (cnt <= 0) { if (mt) rt_obj_unlock(s); return; }
        if (step < 0) { start += step * (cnt - 1); step = -step; }
        int64_t w = start, r = start;
        for (int64_t k = 0; k < cnt; k++) {
            int64_t pos = start + k * step;
            memmove(s->p + w, s->p + r, (size_t)(pos - r));
            w += pos - r;
            r = pos + 1;
        }
        memmove(s->p + w, s->p + r, (size_t)(s->len - r));
        s->len = w + (s->len - r);
        s->p[s->len] = 0;
        if (mt) rt_obj_unlock(s);
        return;
    }
    if (ns != cnt) rt_fail_fmt("ValueError", "attempt to assign bytes of size %lld to extended slice of size %lld", (long long)ns, (long long)cnt);
    for (int64_t k = 0; k < cnt; k++) s->p[start + k * step] = src[k];
    if (mt) rt_obj_unlock(s);
}

static rt_val rt_bytes_slice(rt_val x, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c)
{
    const rt_bytes *s = rt_val_bytes_ptr(x);
    int64_t start, step;
    int64_t cnt = slice_adjust(s->len, ha, a, hb, b, hc, c, &start, &step);
    if (cnt < 0) cnt = 0;
    if (rt_val_is_memview(x)) {

        rt_bytes *v = rt_alloc_kind(sizeof *v, RT_GCK_BYTES);
        v->len = cnt;
        v->cap = cnt;
        v->ro = s->ro;
        v->p = s->p + (cnt ? start * s->stride : 0);
        v->stride = s->stride * step;
        v->exports = 0;
        v->owner = s->owner;
        v->fmt = s->fmt;
        v->itemsize = s->itemsize;
        if (v->owner) v->owner->exports++;
        return by_val(RT_T_MEMVIEW, v);
    }
    rt_bytes *r = by_alloc(cnt, cnt);
    if (step == 1) { if (cnt) memcpy(r->p, s->p + start, (size_t)cnt); }
    else for (int64_t k = 0; k < cnt; k++) r->p[k] = s->p[start + k * step];
    return by_val(by_rtag(x), r);
}

/* the first match of s[0..sn) in h[start..end), or the last one when rev; -1 when there is none */
static int64_t by_search(const unsigned char *h, int64_t start, int64_t end, const unsigned char *s, int64_t sn, bool rev)
{
    if (end - start < sn) return -1;
    if (sn == 0) return rev ? end : start;
    if (!rev) {
        for (int64_t i = start; i + sn <= end; i++) if (h[i] == s[0] && memcmp(h + i, s, (size_t)sn) == 0) return i;
    } else {
        for (int64_t i = end - sn; i >= start; i--) if (h[i] == s[0] && memcmp(h + i, s, (size_t)sn) == 0) return i;
    }
    return -1;
}

static void by_needle(rt_val v, unsigned char *one, const unsigned char **p, int64_t *n)
{
    if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
    if (rt_val_is_big(v)) rt_fail("ValueError", "byte must be in range(0, 256)");
    if (BY_ISINT(v)) {
        if (rt_val_i48(v) < 0 || rt_val_i48(v) > 255) rt_fail("ValueError", "byte must be in range(0, 256)");
        *one = (unsigned char)rt_val_i48(v);
        *p = one;
        *n = 1;
        return;
    }
    by_need(v, p, n);
}

static rt_bool rt_bytes_contains(rt_val c, rt_val item)
{
    if (rt_val_is_memview(c)) {                    /* CPython compares the item with each element: no substring search and no range error */
        for (int64_t i = 0; i < rt_val_bytes_ptr(c)->len; i++) if (rt_val_eq(rt_val_int(rt_val_bytes_ptr(c)->p[i * rt_val_bytes_ptr(c)->stride]), item)) return true;
        return false;
    }
    unsigned char one;
    const unsigned char *s;
    int64_t sn;
    by_needle(item, &one, &s, &sn);
    return by_search(rt_val_bytes_ptr(c)->p, 0, rt_val_bytes_ptr(c)->len, s, sn, false) >= 0;
}

rt_iter rt_bytes_iter(rt_val x)
{
    rt_iter it = iter_blank(RT_IT_BYTES);
    it.u.by = rt_val_bytes_ptr(x);
    it.step = rt_val_is_memview(x) ? rt_val_bytes_ptr(x)->stride : 1;
    return it;
}

rt_bool rt_bytes_iter_next(rt_iter *it, rt_val *out)
{
    if (it->pos < it->u.by->len) { *out = rt_val_int(it->u.by->p[it->pos++ * it->step]); return true; }
    it->kind = RT_IT_DONE;
    return false;
}

/* ---------- codecs ---------- */


/* utf-16 and utf-32: the plain name starts with a byte order mark (order 0: the native order, and a BOM is read when decoding); -le and -be are 1 and 2 */
static int by_wide_order;

static int by_cm_arg;                  /* the charmap codec that by_codec chose: rt_codec_info.arg */

/* the character that byte b decodes to in the single-byte codec `arg` (0xFFFE: the byte is undefined) */
static uint32_t by_cm_char(int arg, unsigned char b)
{
    return rt_codec_cm_char(arg, b);
}

/* The encoder of a charmap codec, built on first use: its characters in order, each with its byte (the last byte of a character that
 * several bytes decode to, as CPython's codecs.charmap_build). */
typedef struct { int arg, n; uint16_t cp[256]; unsigned char by[256]; } by_cm_rev;
#define BY_CM_MAX_REVS 256
static by_cm_rev *by_cm_revs[BY_CM_MAX_REVS];
static size_t by_cm_nrev;
static const by_cm_rev *by_cm_cur;     /* the encoder of the charmap codec chosen by by_codec, set by str.encode */
static bool by_cm_rooted;

static void by_cm_gc_mark(void)
{
    if (by_cm_nrev > 0) rt_gc_scan_range(by_cm_revs, by_cm_nrev * sizeof by_cm_revs[0]);
    rt_gc_mark_ptr((uintptr_t)by_cm_cur);
}

static const by_cm_rev *by_cm_reverse(int arg)
{
    if (!by_cm_rooted) { by_cm_rooted = true; rt_gc_add_root_hook(by_cm_gc_mark); }
    for (size_t k = 0; k < by_cm_nrev; k++) if (by_cm_revs[k]->arg == arg) return by_cm_revs[k];
    by_cm_rev *r = rt_alloc_atomic(sizeof *r);
    r->arg = arg;
    r->n = 0;
    for (int b = 0; b < 256; b++) {
        uint32_t ch = by_cm_char(arg, (unsigned char)b);
        if (ch == 0xFFFE) continue;
        int lo = 0, hi = r->n;
        while (lo < hi) { int mid = (lo + hi) / 2; if (r->cp[mid] < ch) lo = mid + 1; else hi = mid; }
        if (lo < r->n && r->cp[lo] == ch) { r->by[lo] = (unsigned char)b; continue; }
        memmove(&r->cp[lo + 1], &r->cp[lo], (size_t)(r->n - lo) * sizeof r->cp[0]);
        memmove(&r->by[lo + 1], &r->by[lo], (size_t)(r->n - lo));
        r->cp[lo] = (uint16_t)ch;
        r->by[lo] = (unsigned char)b;
        r->n++;
    }
    by_cm_revs[by_cm_nrev++] = r;
    return r;
}

static int by_cm_byte(const by_cm_rev *r, uint32_t cp)       /* the byte of cp, or -1 */
{
    if (cp > 0xFFFF) return -1;
    int lo = 0, hi = r->n;
    while (lo < hi) { int mid = (lo + hi) / 2; if (r->cp[mid] < cp) lo = mid + 1; else hi = mid; }
    return lo < r->n && r->cp[lo] == cp ? r->by[lo] : -1;
}

/* encodings.normalize_encoding, after the registry's lower-casing: each run of characters that are not letters, digits or '.' becomes one '_'
 * (none at the start or the end), and non-ASCII letters are dropped. False when the name is too long to be a codec's. */
static bool by_norm(rt_str s, char *out, size_t cap)
{
    size_t k = 0;
    bool punct = false;
    for (int64_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.p[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c >= 0x80;
        if (!alnum) { punct = true; continue; }
        if (punct && k > 0) { if (k + 1 >= cap) return false; out[k++] = '_'; }
        punct = false;
        if (c >= 0x80) continue;
        if (k + 1 >= cap) return false;
        out[k++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    out[k] = 0;
    return true;
}

#define CK_IDNA 100

static uint32_t by_puny_adapt(uint32_t delta, uint32_t numpoints, int first)
{
    delta = first ? delta / 700u : delta >> 1;
    delta += delta / numpoints;
    uint32_t k = 0;
    while (delta > 455u) { delta /= 35u; k += 36u; }
    return k + (36u * delta) / (delta + 38u);
}

static char by_puny_digit(uint32_t d)
{
    return (char)(d < 26u ? ('a' + d) : ('0' + (d - 26u)));
}

static void by_idna_encode_label(const uint32_t *cps, size_t ncp)
{
    if (ncp == 0) rt_fail("UnicodeError", "encoding with 'idna' codec failed (UnicodeError: label empty or too long)");
    bool all_ascii = true;
    for (size_t i = 0; i < ncp; i++) {
        if (cps[i] >= 0x80u) { all_ascii = false; break; }
    }
    if (all_ascii) {
        if (ncp > 63u) rt_fail("UnicodeError", "encoding with 'idna' codec failed (UnicodeError: label empty or too long)");
        for (size_t i = 0; i < ncp; i++) sb_putc((char)cps[i]);
        return;
    }
    size_t start = g_sb.len;
    sb_puts("xn--");
    uint32_t b = 0;
    for (size_t i = 0; i < ncp; i++) {
        if (cps[i] < 0x80u) {
            uint32_t c = cps[i];
            if (c >= 'A' && c <= 'Z') c += 32u;
            sb_putc((char)c);
            b++;
        }
    }
    uint32_t h = b;
    if (b > 0) sb_putc('-');
    uint32_t n = 128u, delta = 0, bias = 72u;
    while (h < (uint32_t)ncp) {
        uint32_t m = 0x110000u;
        for (size_t i = 0; i < ncp; i++) {
            uint32_t c = cps[i];
            if (c >= n && c < m) m = c;
        }
        delta += (m - n) * (h + 1u);
        n = m;
        for (size_t i = 0; i < ncp; i++) {
            uint32_t c = cps[i];
            if (c < n) {
                delta++;
            } else if (c == n) {
                uint32_t q = delta;
                for (uint32_t k = 36u; ; k += 36u) {
                    uint32_t t = (k <= bias) ? 1u : (k >= bias + 26u ? 26u : k - bias);
                    if (q < t) break;
                    sb_putc(by_puny_digit(t + (q - t) % (36u - t)));
                    q = (q - t) / (36u - t);
                }
                sb_putc(by_puny_digit(q));
                bias = by_puny_adapt(delta, h + 1u, h == b);
                delta = 0;
                h++;
            }
        }
        delta++;
        n++;
    }
    if (g_sb.len - start > 63u) {
        rt_fail("UnicodeError", "encoding with 'idna' codec failed (UnicodeError: label empty or too long)");
    }
}

static rt_val by_encode_idna(rt_str s)
{
    if (s.len == 0) return by_new(RT_T_BYTES, NULL, 0);
    const unsigned char *p = (const unsigned char *)s.p;
    uint32_t *cps = rt_alloc((size_t)(s.len + 1) * sizeof *cps);
    size_t ncp = 0;
    for (int64_t i = 0; i < s.len;) {
        int step = 0;
        cps[ncp++] = u8_decode(p + i, &step);
        i += step;
    }
    size_t mark = g_sb.len;
    bool trailing_dot = false;
    if (ncp > 0 && (cps[ncp - 1] == '.' || cps[ncp - 1] == 0x3002u || cps[ncp - 1] == 0xFF0Eu || cps[ncp - 1] == 0xFF61u)) {
        trailing_dot = true;
        ncp--;
    }
    if (ncp == 0 && trailing_dot) {
        sb_putc('.');
        return by_take(RT_T_BYTES, mark);
    }
    size_t lstart = 0;
    for (size_t i = 0; i <= ncp; i++) {
        bool is_dot = (i == ncp) || cps[i] == '.' || cps[i] == 0x3002u || cps[i] == 0xFF0Eu || cps[i] == 0xFF61u;
        if (is_dot) {
            if (lstart > 0) sb_putc('.');
            by_idna_encode_label(cps + lstart, i - lstart);
            lstart = i + 1;
        }
    }
    if (trailing_dot) sb_putc('.');
    return by_take(RT_T_BYTES, mark);
}

int by_codec(rt_val enc, const char *who, const char **canon)
{
    if (rt_val_is_none(enc)) { *canon = "utf-8"; return CK_UTF8; }
    if (!rt_unwrap_str(&enc)) rt_fail_fmt("TypeError", "%s() argument 'encoding' must be str, not %s", who, tag_name(enc));
    rt_str s = *rt_val_str_ptr(enc);
    char norm[64];
    int ckind = 0, carg = 0;
    const char *cname = NULL;
    if (!by_norm(s, norm, sizeof norm) || !rt_codec_lookup(norm, &ckind, &carg, &cname))
        rt_fail_fmt("LookupError", "unknown encoding: %.*s", (int)s.len, s.p);
    switch (ckind) {
    case CK_UTF8: *canon = "utf-8"; return CK_UTF8;
    case CK_UTF8SIG: *canon = "utf-8"; return CK_UTF8SIG;
    case CK_ASCII: *canon = "ascii"; return CK_ASCII;
    case CK_LATIN1: *canon = "latin-1"; return CK_LATIN1;
    case CK_UTF16: case CK_UTF32: *canon = cname; by_wide_order = carg; return ckind;
    case CK_CHARMAP: *canon = "charmap"; by_cm_arg = carg; return CK_CHARMAP;
    case CK_UNICODE_ESCAPE: *canon = "unicode-escape"; return CK_UNICODE_ESCAPE;
    case CK_UNDEFINED: rt_fail("UnicodeError", "undefined encoding");
    case CK_NOTTEXT: rt_fail_fmt("LookupError", "'%.*s' is not a text encoding; use codecs.%s() to handle arbitrary codecs", (int)s.len, s.p, who);
    default:
        if (strcmp(norm, "idna") == 0) { *canon = "idna"; return CK_IDNA; }
        rt_fail_fmt("NotImplementedError", "the codec '%.*s' is not supported by canopy (it has utf-8, ascii, latin-1, utf-16, utf-32, utf-8-sig and the single-byte charmap codecs such as cp1252, iso8859-2 and koi8-r)", (int)s.len, s.p);
    }
}

int by_handler(rt_val e, const char *who)
{
    if (rt_val_is_none(e)) return EH_STRICT;
    if (!rt_unwrap_str(&e)) rt_fail_fmt("TypeError", "%s() argument 'errors' must be str, not %s", who, tag_name(e));
    rt_str s = *rt_val_str_ptr(e);
    static const struct { const char *name; int kind; } tab[] = {
        { "strict", EH_STRICT }, { "ignore", EH_IGNORE }, { "replace", EH_REPLACE }, { "backslashreplace", EH_BACKSLASH },
        { "xmlcharrefreplace", EH_XML }, { "surrogateescape", EH_SURROGATEESCAPE }, { "surrogatepass", EH_SURROGATEPASS },
        { "namereplace", EH_NAMEREPLACE } };
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++)
        if ((int64_t)strlen(tab[i].name) == s.len && memcmp(tab[i].name, s.p, (size_t)s.len) == 0) return tab[i].kind;
    return EH_UNKNOWN;
}

_Noreturn void by_unknown_handler(rt_val e)
{
    rt_unwrap_str(&e);
    rt_fail_fmt("LookupError", "unknown error handler name '%.*s'", (int)rt_val_str_ptr(e)->len, rt_val_str_ptr(e)->p);
}

static void by_cp_escape(char *buf, uint32_t cp)       /* buf: at least 16 bytes */
{
    if (cp < 0x100) snprintf(buf, 16, "\\x%02x", (unsigned)cp);
    else if (cp < 0x10000) snprintf(buf, 16, "\\u%04x", (unsigned)cp);
    else snprintf(buf, 16, "\\U%08x", (unsigned)cp);
}

static bool by_enc_ok(int ck, uint32_t cp)
{
    if (ck == CK_CHARMAP) return by_cm_byte(by_cm_cur, cp) >= 0;
    return ck == CK_UTF8 ? !(cp >= 0xD800 && cp <= 0xDFFF) : ck == CK_ASCII ? cp < 0x80 : cp < 0x100;
}

/* the replacement text of an error handler, in the codec: a charmap codec maps each character (an EBCDIC one has no ASCII '?') */
static bool by_put_repl(int ck, const char *text)
{
    if (ck != CK_CHARMAP) { sb_puts(text); return true; }
    for (; *text; text++) {
        int b = by_cm_byte(by_cm_cur, (unsigned char)*text);
        if (b < 0) return false;
        sb_putc((char)b);
    }
    return true;
}

static _Noreturn void by_enc_fail(const char *canon, int ck, uint32_t cp, int64_t cnt, int64_t pos)
{
    const char *reason = ck == CK_UTF8 ? "surrogates not allowed" : ck == CK_ASCII ? "ordinal not in range(128)" : ck == CK_CHARMAP ? "character maps to <undefined>" : "ordinal not in range(256)";
    if (cnt == 1) {
        char esc[16];
        by_cp_escape(esc, cp);
        rt_fail_fmt("UnicodeEncodeError", "'%s' codec can't encode character '%s' in position %lld: %s", canon, esc, (long long)pos, reason);
    }
    rt_fail_fmt("UnicodeEncodeError", "'%s' codec can't encode characters in position %lld-%lld: %s", canon, (long long)pos, (long long)(pos + cnt - 1), reason);
}
static bool by_little(void) { const uint16_t one = 1; return *(const unsigned char *)&one == 1; }

static void by_put_unit(bool u32, bool be, uint32_t v)
{
    int w = u32 ? 4 : 2;
    for (int k = 0; k < w; k++) sb_putc((char)(v >> (8 * (be ? w - 1 - k : k))));
}

static void by_put_cp(bool u32, bool be, uint32_t cp)
{
    if (u32 || cp < 0x10000) { by_put_unit(u32, be, cp); return; }
    cp -= 0x10000;
    by_put_unit(false, be, 0xD800u + (cp >> 10));
    by_put_unit(false, be, 0xDC00u + (cp & 0x3FF));
}

/* str.encode('utf-16' ...) and 'utf-32': only a lone surrogate cannot be encoded */
static rt_val by_encode_wide(rt_str s, int ck, const char *canon, int eh, rt_val errs)
{
    bool u32 = ck == CK_UTF32, be = by_wide_order == 2 || (by_wide_order == 0 && !by_little());
    size_t mark = g_sb.len;
    if (by_wide_order == 0) by_put_unit(u32, be, 0xFEFF);
    const unsigned char *p = (const unsigned char *)s.p;
    int64_t pos = 0;
    for (int64_t i = 0; i < s.len; pos++) {
        int n;
        uint32_t cp = u8_decode(p + i, &n);
        if (!(cp >= 0xD800 && cp <= 0xDFFF)) { by_put_cp(u32, be, cp); i += n; continue; }
        int64_t j = i, cnt = 0;                                     /* the run of surrogates */
        while (j < s.len) {
            int m;
            uint32_t c2 = u8_decode(p + j, &m);
            if (!(c2 >= 0xD800 && c2 <= 0xDFFF)) break;
            j += m;
            cnt++;
        }
        if (eh == EH_UNKNOWN) by_unknown_handler(errs);
        if (eh == EH_NAMEREPLACE) rt_fail("NotImplementedError", "the error handler 'namereplace' is not supported by canopy (it needs the Unicode character names)");
        if (eh == EH_STRICT) by_enc_fail(canon, CK_UTF8, cp, 1, pos);          /* CPython reports a surrogate at a time here */
        int64_t k = 0;
        for (int64_t q = i; q < j; k++) {
            int m;
            uint32_t c2 = u8_decode(p + q, &m);
            char esc[16];
            switch (eh) {
            case EH_IGNORE: break;
            case EH_REPLACE: by_put_cp(u32, be, '?'); break;
            case EH_BACKSLASH: by_cp_escape(esc, c2); for (const char *e = esc; *e; e++) by_put_cp(u32, be, (unsigned char)*e); break;
            case EH_XML: snprintf(esc, sizeof esc, "&#%u;", (unsigned)c2); for (const char *e = esc; *e; e++) by_put_cp(u32, be, (unsigned char)*e); break;
            case EH_SURROGATEPASS: by_put_unit(u32, be, c2); break;
            default: by_enc_fail(canon, CK_UTF8, c2, 1, pos + k);
            }
            q += m;
        }
        i = j;
        pos += cnt - 1;
    }
    return by_take(RT_T_BYTES, mark);
}

rt_val rt_str_encode(rt_str s, rt_val *args, int64_t nargs)
{
    if (nargs > 2) rt_fail_fmt("TypeError", "encode() takes at most 2 arguments (%lld given)", (long long)nargs);
    const char *canon;
    int ck = by_codec(nargs > 0 ? args[0] : rt_val_none(), "encode", &canon);
    rt_val errs = nargs > 1 ? args[1] : rt_val_none();
    int eh = by_handler(errs, "encode");
    if (ck == CK_UTF16 || ck == CK_UTF32) return by_encode_wide(s, ck, canon, eh, errs);
    if (ck == CK_IDNA) return by_encode_idna(s);
    if (ck == CK_UNICODE_ESCAPE) {
        size_t mark = g_sb.len;
        const unsigned char *p = (const unsigned char *)s.p;
        for (int64_t i = 0; i < s.len;) {
            int n;
            uint32_t cp = u8_decode(p + i, &n);
            i += n;
            if (cp == '\\') { sb_puts("\\\\"); }
            else if (cp == '\t') { sb_puts("\\t"); }
            else if (cp == '\n') { sb_puts("\\n"); }
            else if (cp == '\r') { sb_puts("\\r"); }
            else if (cp >= 0x20 && cp < 0x7F) { sb_putc((char)cp); }
            else {
                char esc[16];
                by_cp_escape(esc, cp);
                sb_puts(esc);
            }
        }
        return by_take(RT_T_BYTES, mark);
    }
    bool sig = ck == CK_UTF8SIG;                                    /* utf-8-sig: a byte order mark, then utf-8 */
    if (sig) ck = CK_UTF8;
    if (ck == CK_CHARMAP) by_cm_cur = by_cm_reverse(by_cm_arg);
    const unsigned char *p = (const unsigned char *)s.p;
    if (ck == CK_UTF8 && !sig && (s.len == 0 || !memchr(s.p, 0xED, (size_t)s.len))) return by_new(RT_T_BYTES, p, s.len);
    size_t mark = g_sb.len;
    if (sig) sb_put("\xEF\xBB\xBF", 3);
    int64_t pos = 0;
    for (int64_t i = 0; i < s.len;) {
        int n;
        uint32_t cp = u8_decode(p + i, &n);
        if (by_enc_ok(ck, cp)) {
            if (ck == CK_LATIN1) sb_putc((char)cp);
            else if (ck == CK_CHARMAP) sb_putc((char)by_cm_byte(by_cm_cur, cp));
            else sb_put(s.p + i, (size_t)n);
            i += n;
            pos++;
            continue;
        }
        int64_t j = i, cnt = 0;                                     /* the run of characters this codec cannot encode */
        while (j < s.len) {
            int m;
            uint32_t c2 = u8_decode(p + j, &m);
            if (by_enc_ok(ck, c2)) break;
            j += m;
            cnt++;
        }
        if (eh == EH_UNKNOWN) by_unknown_handler(errs);
        if (eh == EH_NAMEREPLACE) rt_fail("NotImplementedError", "the error handler 'namereplace' is not supported by canopy (it needs the Unicode character names)");
        if (eh == EH_STRICT || (eh == EH_SURROGATEPASS && ck != CK_UTF8)) by_enc_fail(canon, ck, cp, cnt, pos);
        if (eh == EH_SURROGATEESCAPE && ck == CK_CHARMAP) {            /* a charmap codec reports the whole run when any of it cannot be escaped */
            for (int64_t q = i; q < j;) {
                int m;
                uint32_t c2 = u8_decode(p + q, &m);
                if (!(c2 >= 0xDC80 && c2 <= 0xDCFF)) by_enc_fail(canon, ck, cp, cnt, pos);
                q += m;
            }
        }

        int64_t k = 0;
        for (int64_t q = i; q < j; k++) {
            int m;
            uint32_t c2 = u8_decode(p + q, &m);
            char esc[16];
            bool ok = true;
            switch (eh) {
            case EH_IGNORE: break;
            case EH_REPLACE: ok = by_put_repl(ck, "?"); break;
            case EH_BACKSLASH: by_cp_escape(esc, c2); ok = by_put_repl(ck, esc); break;
            case EH_XML: snprintf(esc, sizeof esc, "&#%u;", (unsigned)c2); ok = by_put_repl(ck, esc); break;
            case EH_SURROGATEPASS: sb_put(s.p + q, (size_t)m); break;      /* utf-8: the run is surrogates, which go out as their three bytes */
            default:                                                       /* surrogateescape: CPython's handler turns the escaped bytes into bytes and the error is that of */
                if (!(c2 >= 0xDC80 && c2 <= 0xDCFF)) by_enc_fail(canon, ck, c2, cnt - k, pos + k);       /* the rest of the run, from the first other character */
                sb_putc((char)(c2 - 0xDC00));
                break;
            }
            if (!ok) by_enc_fail(canon, ck, c2, 1, pos + k);
            q += m;
        }
        i = j;
        pos += cnt;
    }
    return by_take(RT_T_BYTES, mark);
}

/* the UTF-8 sequence at p[i]: its length when valid, else 0 with [i, *end) the invalid part and *reason (CPython's decoder) */
static int by_u8_valid(const unsigned char *p, int64_t n, int64_t i, int64_t *end, const char **reason)
{
    unsigned char c = p[i], lo = 0x80, hi = 0xBF;
    int need;
    if (c < 0x80) return 1;
    if (c < 0xC2) { *end = i + 1; *reason = "invalid start byte"; return 0; }
    if (c < 0xE0) need = 1;
    else if (c < 0xF0) { need = 2; if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; }
    else if (c < 0xF5) { need = 3; if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F; }
    else { *end = i + 1; *reason = "invalid start byte"; return 0; }
    for (int k = 1; k <= need; k++) {
        if (i + k >= n) { *end = n; *reason = "unexpected end of data"; return 0; }
        unsigned char d = p[i + k], l = k == 1 ? lo : 0x80, h = k == 1 ? hi : 0xBF;
        if (d < l || d > h) { *end = i + k; *reason = "invalid continuation byte"; return 0; }
    }
    return need + 1;
}

static _Noreturn void by_dec_fail(const char *canon, const unsigned char *p, int64_t i, int64_t end, const char *reason)
{
    if (end - i == 1) rt_fail_fmt("UnicodeDecodeError", "'%s' codec can't decode byte 0x%02x in position %lld: %s", canon, (unsigned)p[i], (long long)i, reason);
    rt_fail_fmt("UnicodeDecodeError", "'%s' codec can't decode bytes in position %lld-%lld: %s", canon, (long long)i, (long long)(end - 1), reason);
}
static uint32_t by_unit(const unsigned char *p, int w, bool be)
{
    uint32_t v = 0;
    for (int k = 0; k < w; k++) v |= (uint32_t)p[be ? k : w - 1 - k] << (8 * (be ? w - 1 - k : w - 1 - k));
    return v;
}

/* What a decoder does with the invalid input [i, end) under the error handler eh; returns where decoding goes on. */
static int64_t by_dec_recover(int eh, rt_val errs, const char *canon, const unsigned char *p, int64_t n, int64_t i, int64_t end, const char *reason)
{
    if (eh == EH_UNKNOWN) by_unknown_handler(errs);
    switch (eh) {
    case EH_IGNORE: break;
    case EH_REPLACE: sb_cp(0xFFFD); break;
    case EH_BACKSLASH:
        for (int64_t k = i; k < end; k++) { sb_puts("\\x"); sb_hex(p[k], 2); }
        break;
    case EH_SURROGATEESCAPE:
        for (int64_t k = i; k < end; k++) {
            if (p[k] < 0x80) by_dec_fail(canon, p, i, end, reason);
            sb_cp(0xDC00u + p[k]);
        }
        break;
    case EH_SURROGATEPASS: {                                        /* only a surrogate of utf-8, utf-16 or utf-32 passes; anything else is the original error */
        int w = strcmp(canon, "utf-8") == 0 ? 1 : strncmp(canon, "utf-32", 6) == 0 ? 4 : strncmp(canon, "utf-16", 6) == 0 ? 2 : 0;
        if (w == 1) {
            if (i + 2 < n && p[i] == 0xED && p[i + 1] >= 0xA0 && p[i + 1] <= 0xBF && (p[i + 2] & 0xC0) == 0x80) {
                sb_cp(0xD000u | ((uint32_t)(p[i + 1] & 0x3F) << 6) | (uint32_t)(p[i + 2] & 0x3F));
                return i + 3;
            }
        } else if (w > 0 && i + w <= n) {
            uint32_t v = by_unit(p + i, w, strcmp(canon + strlen(canon) - 2, "be") == 0);
            if (w == 4 ? (v >= 0xD800 && v <= 0xDFFF) : (v & 0xF800) == 0xD800) { sb_cp(v); return i + w; }
        }
        by_dec_fail(canon, p, i, end, reason);
    }
    case EH_XML: case EH_NAMEREPLACE: rt_fail("TypeError", "don't know how to handle UnicodeDecodeError in error callback");
    default: by_dec_fail(canon, p, i, end, reason);
    }
    return end;
}


static rt_val by_decode_wide(const unsigned char *p, int64_t n, int ck, const char *canon, int eh, rt_val errs)
{
    bool u32 = ck == CK_UTF32, be = by_wide_order == 2;
    int w = u32 ? 4 : 2;
    int64_t i = 0;
    if (by_wide_order == 0) {
        be = !by_little();
        if (n >= w) {                                               /* a byte order mark picks the order and is not part of the text */
            uint32_t le = by_unit(p, w, false);
            if (le == 0xFEFFu) { be = false; i = w; }
            else if (le == (u32 ? 0xFFFE0000u : 0xFFFEu)) { be = true; i = w; }
        }
    }
    canon = u32 ? (be ? "utf-32-be" : "utf-32-le") : (be ? "utf-16-be" : "utf-16-le");   /* CPython's messages name the order that was found */
    size_t mark = g_sb.len;
    while (i < n) {
        if (n - i < w) { i = by_dec_recover(eh, errs, canon, p, n, i, n, "truncated data"); continue; }
        uint32_t ch = by_unit(p + i, w, be);
        if (u32) {
            if (ch > 0x10FFFF) i = by_dec_recover(eh, errs, canon, p, n, i, i + 4, "code point not in range(0x110000)");
            else if (ch >= 0xD800 && ch <= 0xDFFF) i = by_dec_recover(eh, errs, canon, p, n, i, i + 4, "code point in surrogate code point range(0xd800, 0xe000)");
            else { sb_cp(ch); i += 4; }
            continue;
        }
        if (ch < 0xD800 || ch > 0xDFFF) { sb_cp(ch); i += 2; continue; }
        if (ch >= 0xDC00) { i = by_dec_recover(eh, errs, canon, p, n, i, i + 2, "illegal encoding"); continue; }
        if (n - i < 4) { i = by_dec_recover(eh, errs, canon, p, n, i, n, "unexpected end of data"); continue; }
        uint32_t c2 = by_unit(p + i + 2, 2, be);
        if (c2 >= 0xDC00 && c2 <= 0xDFFF) { sb_cp(0x10000u + ((ch - 0xD800u) << 10) + (c2 - 0xDC00u)); i += 4; continue; }
        i = by_dec_recover(eh, errs, canon, p, n, i, i + 2, "illegal UTF-16 surrogate");
    }
    return rt_val_str(sb_take(mark));
}

rt_val by_decode(const unsigned char *p, int64_t n, rt_val *args, int64_t nargs, const char *who)
{
    if (nargs > 2) rt_fail_fmt("TypeError", "%s() takes at most 2 arguments (%lld given)", who, (long long)nargs);
    const char *canon;
    int ck = by_codec(nargs > 0 ? args[0] : rt_val_none(), who, &canon);
    rt_val errs = nargs > 1 ? args[1] : rt_val_none();
    int eh = by_handler(errs, who);
    if (ck == CK_UTF16 || ck == CK_UTF32) return by_decode_wide(p, n, ck, canon, eh, errs);
    if (ck == CK_IDNA) return by_decode(p, n, &(rt_val){0}, 0, who);
    if (ck == CK_UNICODE_ESCAPE) {
        size_t mark = g_sb.len;
        int64_t i = 0;
        while (i < n) {
            unsigned char c = p[i++];
            if (c != '\\') { sb_cp(c); continue; }
            if (i >= n) {
                i = by_dec_recover(eh, errs, canon, p, n, i - 1, n, "\\ at end of string");
                continue;
            }
            unsigned char e = p[i++];
            switch (e) {
            case '\n': break;
            case '\\': sb_putc('\\'); break;
            case '\'': sb_putc('\''); break;
            case '"':  sb_putc('"'); break;
            case 'a':  sb_putc('\a'); break;
            case 'b':  sb_putc('\b'); break;
            case 'f':  sb_putc('\f'); break;
            case 'n':  sb_putc('\n'); break;
            case 'r':  sb_putc('\r'); break;
            case 't':  sb_putc('\t'); break;
            case 'v':  sb_putc('\v'); break;
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                uint32_t v = (uint32_t)(e - '0');
                for (int k = 0; k < 2 && i < n && p[i] >= '0' && p[i] <= '7'; k++) {
                    v = (v << 3) | (uint32_t)(p[i++] - '0');
                }
                sb_cp(v & 0xFFu);
                break;
            }
            case 'x': case 'u': case 'U': {
                int nd = (e == 'x') ? 2 : (e == 'u') ? 4 : 8;
                uint32_t v = 0;
                int ok = 1;
                int64_t start = i - 2;
                for (int k = 0; k < nd; k++) {
                    if (i >= n) { ok = 0; break; }
                    unsigned char h = p[i];
                    uint32_t d;
                    if (h >= '0' && h <= '9') d = (uint32_t)(h - '0');
                    else if (h >= 'a' && h <= 'f') d = (uint32_t)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') d = (uint32_t)(h - 'A' + 10);
                    else { ok = 0; break; }
                    v = (v << 4) | d;
                    i++;
                }
                if (!ok || v > 0x10FFFFu) {
                    const char *why = !ok ? "truncated escape" : "illegal Unicode character";
                    i = by_dec_recover(eh, errs, canon, p, n, start, i, why);
                } else {
                    sb_cp(v);
                }
                break;
            }
            default:
                sb_putc('\\');
                sb_cp(e);
                break;
            }
        }
        return rt_val_str(sb_take(mark));
    }
    if (ck == CK_UTF8SIG) {                                         /* utf-8-sig: a leading byte order mark is dropped; error positions count from after it */
        if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { p += 3; n -= 3; }
        ck = CK_UTF8;
    }
    if (ck == CK_UTF8) {
        int64_t i = 0, end;
        const char *why;
        while (i < n) {
            if (p[i] < 0x80) { i++; continue; }
            int l = by_u8_valid(p, n, i, &end, &why);
            if (!l) break;
            i += l;
        }
        if (i == n) return rt_val_str(make_str(p, (size_t)n));
    }
    size_t mark = g_sb.len;
    int64_t i = 0;
    while (i < n) {
        unsigned char c = p[i];
        int64_t end = i + 1;
        const char *reason = "ordinal not in range(128)";
        if (ck == CK_LATIN1) { sb_cp(c); i++; continue; }
        if (ck == CK_CHARMAP) {
            uint32_t ch = by_cm_char(by_cm_arg, c);
            if (ch != 0xFFFE) { sb_cp(ch); i++; continue; }
            reason = "character maps to <undefined>";
        } else if (ck == CK_ASCII) {
            if (c < 0x80) { sb_putc((char)c); i++; continue; }
        } else {
            int len = by_u8_valid(p, n, i, &end, &reason);
            if (len > 0) { sb_put((const char *)p + i, (size_t)len); i += len; continue; }
        }
        i = by_dec_recover(eh, errs, canon, p, n, i, end, reason);
    }
    return rt_val_str(sb_take(mark));
}

rt_val rt_bytes_decode_val(rt_val b, rt_val *args, int64_t nargs)
{
    const unsigned char *p;
    int64_t n;
    if (by_strided(b)) rt_fail_fmt("TypeError", "decoding to str: need a bytes-like object, %s found", tag_name(b));
    by_need(b, &p, &n);
    return by_decode(p, n, args, nargs, "decode");
}

/* ---------- methods that look at the contents ---------- */

static bool by_isspace(unsigned char c) { return c == ' ' || (c >= 9 && c <= 13); }
static bool by_isalpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool by_isdigit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool by_islower(unsigned char c) { return c >= 'a' && c <= 'z'; }
static bool by_isupper(unsigned char c) { return c >= 'A' && c <= 'Z'; }
static unsigned char by_lower(unsigned char c) { return by_isupper(c) ? (unsigned char)(c + 32) : c; }
static unsigned char by_upper(unsigned char c) { return by_islower(c) ? (unsigned char)(c - 32) : c; }

static void by_range(rt_val *args, int64_t nargs, int64_t first, int64_t len, int64_t *start, int64_t *end)
{
    int64_t s = 0, e = len;
    if (nargs > first && !rt_val_is_none(args[first])) {
        if (!BY_ISINT(args[first]) && !rt_val_is_big(args[first])) rt_fail("TypeError", "slice indices must be integers or None or have an __index__ method");
        s = rt_val_is_big(args[first]) ? (rt_big_cmp(args[first], rt_val_int(0)) < 0 ? INT64_MIN / 2 : INT64_MAX / 2) : rt_val_i48(args[first]);
    }
    if (nargs > first + 1 && !rt_val_is_none(args[first + 1])) {
        if (!BY_ISINT(args[first + 1]) && !rt_val_is_big(args[first + 1])) rt_fail("TypeError", "slice indices must be integers or None or have an __index__ method");
        e = rt_val_is_big(args[first + 1]) ? (rt_big_cmp(args[first + 1], rt_val_int(0)) < 0 ? INT64_MIN / 2 : INT64_MAX / 2) : rt_val_i48(args[first + 1]);
    }
    if (e > len) e = len;
    else if (e < 0) { e += len; if (e < 0) e = 0; }
    if (s < 0) { s += len; if (s < 0) s = 0; }
    *start = s;
    *end = e;
}

/* mode 0 find, 1 rfind, 2 index, 3 rindex, 4 count */
static rt_val by_find_family(rt_val recv, const char *name, rt_val *args, int64_t nargs, int mode)
{
    by_argc(name, nargs, 1, 3);
    unsigned char one;
    const unsigned char *s;
    int64_t sn, st, en;
    rt_val a0 = args[0];
    if (rt_val_is_obj(a0) && rt_cls_ops) {
        if (!rt_cls_ops->pl_unwrap_tag(&a0, RT_T_BYTES) && !rt_cls_ops->pl_unwrap_tag(&a0, RT_T_BYTEARRAY))
            rt_cls_ops->pl_unwrap_tag(&a0, RT_T_INT);
    }
    if (!rt_val_is_big(a0) && !BY_ISINT(a0) && !RT_BYTESLIKE_P(a0)) {
        rt_fail_fmt("TypeError", "argument should be integer or bytes-like object, not '%s'", tag_name(args[0]));
    }
    by_needle(a0, &one, &s, &sn);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    by_range(args, nargs, 1, b->len, &st, &en);
    if (mode == 4) {
        if (en - st < sn) return rt_val_int(0);
        if (sn == 0) return rt_val_int(en - st + 1);
        int64_t cnt = 0, i = st;
        while (i + sn <= en) {
            if (b->p[i] == s[0] && memcmp(b->p + i, s, (size_t)sn) == 0) { cnt++; i += sn; } else i++;
        }
        return rt_val_int(cnt);
    }
    int64_t r = by_search(b->p, st, en, s, sn, mode == 1 || mode == 3);
    if (r < 0 && mode >= 2) rt_fail("ValueError", "subsection not found");
    return rt_val_int(r);
}

static bool by_tail(const rt_bytes *b, rt_val pre, int64_t st, int64_t en, bool at_end, const char *name)
{
    const unsigned char *s;
    int64_t sn;
    if (by_strided(pre)) by_not_contiguous();
    if (!by_buf(pre, &s, &sn)) rt_fail_fmt("TypeError", "%s first arg must be bytes or a tuple of bytes, not %s", name, tag_name(pre));
    if (st > b->len || en - st < sn) return false;
    return memcmp(at_end ? b->p + en - sn : b->p + st, s, (size_t)sn) == 0;
}

static rt_val by_startswith(rt_val recv, const char *name, rt_val *args, int64_t nargs, bool at_end)
{
    by_argc(name, nargs, 1, 3);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    int64_t st, en;
    by_range(args, nargs, 1, b->len, &st, &en);
    if (rt_val_is_tuple(args[0])) {
        for (int64_t k = 0; k < rt_val_tuple_ptr(args[0])->len; k++) {
            const unsigned char *ps;
            int64_t pn;
            rt_val item = rt_val_tuple_ptr(args[0])->items[k];
            if (!by_strided(item) && !by_buf(item, &ps, &pn)) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(item));
            if (by_tail(b, item, st, en, at_end, name)) return rt_val_bool(1);
        }
        return rt_val_bool(0);
    }
    return rt_val_bool(by_tail(b, args[0], st, en, at_end, name));
}

static rt_val by_split(rt_val recv, const char *name, rt_val *args, int64_t nargs, bool rev)
{
    by_argc(name, nargs, 0, 2);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    int tag = by_rtag(recv);
    int64_t maxcount = nargs > 1 && !rt_val_is_none(args[1]) ? by_int(args[1]) : -1;
    if (maxcount < 0) maxcount = INT64_MAX;
    const unsigned char *s = NULL;
    int64_t sn = 0, n = b->len;
    bool ws = nargs == 0 || rt_val_is_none(args[0]);
    if (!ws) {
        by_need(args[0], &s, &sn);
        if (sn == 0) rt_fail("ValueError", "empty separator");
    }
    rt_list *l = rt_list_new();
    if (!rev) {
        int64_t i = 0, j;
        if (ws) {
            while (maxcount-- > 0) {
                while (i < n && by_isspace(b->p[i])) i++;
                if (i == n) break;
                j = i;
                i++;
                while (i < n && !by_isspace(b->p[i])) i++;
                rt_list_append(l, by_new(tag, b->p + j, i - j));
            }
            if (i < n) {
                while (i < n && by_isspace(b->p[i])) i++;
                if (i != n) rt_list_append(l, by_new(tag, b->p + i, n - i));
            }
        } else {
            while (maxcount-- > 0) {
                int64_t pos = by_search(b->p, i, n, s, sn, false);
                if (pos < 0) break;
                rt_list_append(l, by_new(tag, b->p + i, pos - i));
                i = pos + sn;
            }
            rt_list_append(l, by_new(tag, b->p + i, n - i));
        }
    } else {
        int64_t i = n, j = n;
        if (ws) {
            while (maxcount-- > 0) {
                while (i > 0 && by_isspace(b->p[i - 1])) i--;
                if (i == 0) break;
                j = i;
                i--;
                while (i > 0 && !by_isspace(b->p[i - 1])) i--;
                rt_list_append(l, by_new(tag, b->p + i, j - i));
            }
            if (i > 0) {
                while (i > 0 && by_isspace(b->p[i - 1])) i--;
                if (i > 0) rt_list_append(l, by_new(tag, b->p, i));
            }
        } else {
            while (maxcount-- > 0) {
                int64_t pos = by_search(b->p, 0, j, s, sn, true);
                if (pos < 0) break;
                rt_list_append(l, by_new(tag, b->p + pos + sn, j - pos - sn));
                j = pos;
            }
            rt_list_append(l, by_new(tag, b->p, j));
        }
        if (l->kind == RT_LIST_VAL) { for (int64_t a = 0, z = l->len - 1; a < z; a++, z--) { rt_val t = l->u.v[a]; l->u.v[a] = l->u.v[z]; l->u.v[z] = t; } }
    }
    return rt_val_list(l);
}

static rt_val by_splitlines(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("splitlines", nargs, 0, 1);
    bool keep = nargs > 0 && !rt_val_is_none(args[0]) && rt_val_truthy(args[0]);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    int tag = by_rtag(recv);
    rt_list *l = rt_list_new();
    int64_t n = b->len, i = 0;
    while (i < n) {
        int64_t j = i;
        while (j < n && b->p[j] != '\n' && b->p[j] != '\r') j++;
        int64_t eol = j;
        if (j < n) {
            if (b->p[j] == '\r' && j + 1 < n && b->p[j + 1] == '\n') j += 2; else j++;
            if (keep) eol = j;
        }
        rt_list_append(l, by_new(tag, b->p + i, eol - i));
        i = j;
    }
    return rt_val_list(l);
}

static rt_val by_strip(rt_val recv, const char *name, rt_val *args, int64_t nargs, int mode)   /* mode bit 1: left, bit 2: right */
{
    by_argc(name, nargs, 0, 1);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    const unsigned char *cs = NULL;
    int64_t cn = 0;
    bool ws = nargs == 0 || rt_val_is_none(args[0]);
    if (!ws) by_need(args[0], &cs, &cn);
    int64_t i = 0, j = b->len;
    if (mode & 1) while (i < j && (ws ? by_isspace(b->p[i]) : (cn > 0 && memchr(cs, b->p[i], (size_t)cn) != NULL))) i++;
    if (mode & 2) while (j > i && (ws ? by_isspace(b->p[j - 1]) : (cn > 0 && memchr(cs, b->p[j - 1], (size_t)cn) != NULL))) j--;
    return by_new(by_rtag(recv), b->p + i, j - i);
}

static rt_val by_join(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("join", nargs, 1, 1);
    if (IS_NUM(args[0]) || rt_val_is_none(args[0])) rt_fail("TypeError", "can only join an iterable");
    rt_list *l = rt_val_list_ptr(rt_val_to_list(args[0]));
    const rt_bytes *sep = rt_val_bytes_ptr(recv);
    int64_t total = 0;
    for (int64_t k = 0; k < l->len; k++) {
        const unsigned char *p;
        int64_t n;
        rt_val itv = rt_list_item(l, k);
        if (!by_buf(itv, &p, &n)) rt_fail_fmt("TypeError", "sequence item %lld: expected a bytes-like object, %s found", (long long)k, tag_name(itv));
        total += n;
        if (total > BY_MAX) rt_fail("MemoryError", "");
    }
    if (l->len > 1) total += sep->len * (l->len - 1);
    if (total > BY_MAX) rt_fail("MemoryError", "");
    rt_bytes *r = by_alloc(total, total);
    int64_t o = 0;
    for (int64_t k = 0; k < l->len; k++) {
        if (k > 0 && sep->len) { memcpy(r->p + o, sep->p, (size_t)sep->len); o += sep->len; }
        const unsigned char *p;
        int64_t n;
        by_buf(rt_list_item(l, k), &p, &n);
        if (n) { memcpy(r->p + o, p, (size_t)n); o += n; }
    }
    return by_val(by_rtag(recv), r);
}

static rt_val by_partition(rt_val recv, const char *name, rt_val *args, int64_t nargs, bool rev)
{
    by_argc(name, nargs, 1, 1);
    const unsigned char *s;
    int64_t sn;
    by_need(args[0], &s, &sn);
    if (sn == 0) rt_fail("ValueError", "empty separator");
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    int tag = by_rtag(recv);
    int64_t k = by_search(b->p, 0, b->len, s, sn, rev);
    rt_tuple *t = rt_tuple_new(3);
    if (k < 0) {
        t->items[0] = rev ? by_empty(tag) : by_new(tag, b->p, b->len);
        t->items[1] = by_empty(tag);
        t->items[2] = rev ? by_new(tag, b->p, b->len) : by_empty(tag);
    } else {
        t->items[0] = by_new(tag, b->p, k);
        t->items[1] = by_new(tag, s, sn);
        t->items[2] = by_new(tag, b->p + k + sn, b->len - k - sn);
    }
    return rt_val_tuple(t);
}

static rt_val by_replace(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("replace", nargs, 2, 3);
    const unsigned char *o, *nw;
    int64_t on, nn;
    by_need(args[0], &o, &on);
    by_need(args[1], &nw, &nn);
    int64_t count = nargs > 2 ? by_int(args[2]) : -1, done = 0, i = 0;
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    size_t mark = g_sb.len;
    if (on == 0) {
        for (i = 0; i <= b->len; i++) {
            if (count < 0 || done < count) { sb_put((const char *)nw, (size_t)nn); done++; }
            if (i < b->len) sb_putc((char)b->p[i]);
        }
    } else {
        while (i < b->len) {
            if ((count < 0 || done < count) && i + on <= b->len && b->p[i] == o[0] && memcmp(b->p + i, o, (size_t)on) == 0) {
                sb_put((const char *)nw, (size_t)nn);
                i += on;
                done++;
            } else sb_putc((char)b->p[i++]);
        }
    }
    return by_take(by_rtag(recv), mark);
}

static rt_val by_translate(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("translate", nargs, 1, 2);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    const unsigned char *tab = NULL, *del = NULL;
    int64_t tn = 0, dn = 0;
    if (!rt_val_is_none(args[0])) {
        by_need(args[0], &tab, &tn);
        if (tn != 256) rt_fail("ValueError", "translation table must be 256 characters long");
    }
    if (nargs > 1 && !rt_val_is_none(args[1])) by_need(args[1], &del, &dn);
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < b->len; i++) {
        unsigned char c = b->p[i];
        if (dn > 0 && memchr(del, c, (size_t)dn) != NULL) continue;
        sb_putc((char)(tab ? tab[c] : c));
    }
    return by_take(by_rtag(recv), mark);
}

static rt_val by_hex_m(const unsigned char *p, int64_t n, rt_val *args, int64_t nargs)
{
    by_argc("hex", nargs, 0, 2);
    char sepc = 0;
    int64_t bps = 1;
    if (nargs > 0 && !rt_val_is_none(args[0])) {
        const unsigned char *sp;
        int64_t sl;
        rt_val a0 = args[0];
        if (rt_unwrap_str(&a0)) { sp = (const unsigned char *)rt_val_str_ptr(a0)->p; sl = rt_val_str_ptr(a0)->len; }
        else if (!by_buf(args[0], &sp, &sl)) rt_fail("TypeError", "sep must be str or bytes.");
        if (sl != 1) rt_fail("ValueError", "sep must be length 1.");
        if (sp[0] > 127) rt_fail("ValueError", "sep must be ASCII.");
        sepc = (char)sp[0];
        if (nargs > 1) bps = by_int(args[1]);
    }
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < n; i++) {
        if (sepc && i > 0 && bps != 0 && (bps > 0 ? ((n - i) % bps == 0) : (i % -bps == 0))) sb_putc(sepc);
        sb_hex(p[i], 2);
    }
    return rt_val_str(sb_take(mark));
}

static rt_val by_map(rt_val recv, const char *name, int64_t nargs, int mode)      /* 0 lower 1 upper 2 swapcase 3 capitalize 4 title */
{
    by_argc(name, nargs, 0, 0);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    rt_bytes *r = by_alloc(b->len, b->len);
    bool prev = false;
    for (int64_t i = 0; i < b->len; i++) {
        unsigned char c = b->p[i];
        switch (mode) {
        case 0: c = by_lower(c); break;
        case 1: c = by_upper(c); break;
        case 2: c = by_islower(c) ? by_upper(c) : by_lower(c); break;
        case 3: c = i == 0 ? by_upper(c) : by_lower(c); break;
        default:
            if (by_islower(c)) { if (!prev) c = by_upper(c); prev = true; }
            else if (by_isupper(c)) { if (prev) c = by_lower(c); prev = true; }
            else prev = false;
        }
        r->p[i] = c;
    }
    return by_val(by_rtag(recv), r);
}

/* mode 0 isalnum 1 isalpha 2 isascii 3 isdigit 4 islower 5 isspace 6 istitle 7 isupper */
static rt_val by_is(rt_val recv, const char *name, int64_t nargs, int mode)
{
    by_argc(name, nargs, 0, 0);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    if (mode == 2) {
        for (int64_t i = 0; i < b->len; i++) if (b->p[i] >= 0x80) return rt_val_bool(0);
        return rt_val_bool(1);
    }
    if (b->len == 0) return rt_val_bool(0);
    if (mode == 4 || mode == 7 || mode == 6) {
        bool cased = false, prev = false;
        for (int64_t i = 0; i < b->len; i++) {
            unsigned char c = b->p[i];
            if (mode == 4) { if (by_isupper(c)) return rt_val_bool(0); if (by_islower(c)) cased = true; }
            else if (mode == 7) { if (by_islower(c)) return rt_val_bool(0); if (by_isupper(c)) cased = true; }
            else if (by_isupper(c)) { if (prev) return rt_val_bool(0); prev = true; cased = true; }
            else if (by_islower(c)) { if (!prev) return rt_val_bool(0); prev = true; cased = true; }
            else prev = false;
        }
        return rt_val_bool(cased);
    }
    for (int64_t i = 0; i < b->len; i++) {
        unsigned char c = b->p[i];
        bool ok = mode == 0 ? (by_isalpha(c) || by_isdigit(c)) : mode == 1 ? by_isalpha(c) : mode == 3 ? by_isdigit(c) : by_isspace(c);
        if (!ok) return rt_val_bool(0);
    }
    return rt_val_bool(1);
}

static rt_val by_pad(rt_val recv, const char *name, rt_val *args, int64_t nargs, int mode)      /* 0 ljust 1 rjust 2 center */
{
    by_argc(name, nargs, 1, 2);
    int64_t w = by_int(args[0]);
    unsigned char fill = ' ';
    if (nargs > 1) {
        const unsigned char *p;
        int64_t n;
        if (!RT_BYTES_P(args[1]) || !by_buf(args[1], &p, &n) || n != 1) rt_fail_fmt("TypeError", "%s() argument 2 must be a byte string of length 1, not %s", name, tag_name(args[1]));
        fill = p[0];
    }
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    if (w <= b->len) return by_new(by_rtag(recv), b->p, b->len);
    if (w > BY_MAX) rt_fail("MemoryError", "");
    int64_t marg = w - b->len, left = mode == 0 ? 0 : mode == 1 ? marg : marg / 2 + (marg & w & 1);
    rt_bytes *r = by_alloc(w, w);
    memset(r->p, fill, (size_t)w);
    if (b->len) memcpy(r->p + left, b->p, (size_t)b->len);
    return by_val(by_rtag(recv), r);
}

static rt_val by_zfill(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("zfill", nargs, 1, 1);
    int64_t w = by_int(args[0]);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    if (w <= b->len) return by_new(by_rtag(recv), b->p, b->len);
    if (w > BY_MAX) rt_fail("MemoryError", "");
    int64_t fill = w - b->len;
    rt_bytes *r = by_alloc(w, w);
    memset(r->p, '0', (size_t)w);
    int64_t sign = b->len > 0 && (b->p[0] == '+' || b->p[0] == '-') ? 1 : 0;
    if (sign) r->p[0] = b->p[0];
    if (b->len > sign) memcpy(r->p + sign + fill, b->p + sign, (size_t)(b->len - sign));
    return by_val(by_rtag(recv), r);
}

static rt_val by_expandtabs(rt_val recv, rt_val *args, int64_t nargs)
{
    by_argc("expandtabs", nargs, 0, 1);
    int64_t tab = nargs > 0 && !rt_val_is_none(args[0]) ? by_int(args[0]) : 8, col = 0;
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < b->len; i++) {
        unsigned char c = b->p[i];
        if (c == '\t') {
            if (tab > 0) {
                int64_t k = tab - col % tab;
                if (k > BY_MAX || col > BY_MAX) rt_fail("MemoryError", "");
                for (int64_t q = 0; q < k; q++) sb_putc(' ');
                col += k;
            }
        } else {
            sb_putc((char)c);
            col++;
            if (c == '\n' || c == '\r') col = 0;
        }
    }
    return by_take(by_rtag(recv), mark);
}

static rt_val by_affix(rt_val recv, const char *name, rt_val *args, int64_t nargs, bool suffix)
{
    by_argc(name, nargs, 1, 1);
    const unsigned char *s;
    int64_t sn;
    by_need(args[0], &s, &sn);
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    int64_t from = 0, to = b->len;
    if (sn <= b->len && sn > 0) {
        if (!suffix && memcmp(b->p, s, (size_t)sn) == 0) from = sn;
        if (suffix && memcmp(b->p + b->len - sn, s, (size_t)sn) == 0) to = b->len - sn;
    }
    return by_new(by_rtag(recv), b->p + from, to - from);
}

static int by_hexval(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static rt_val by_fromhex(int tag, rt_val *args, int64_t nargs)
{
    by_argc("fromhex", nargs, 1, 1);
    rt_val a0 = args[0];
    if (!rt_unwrap_str(&a0)) rt_fail_fmt("TypeError", "fromhex() argument must be str, not %s", tag_name(a0));
    const unsigned char *p = (const unsigned char *)rt_val_str_ptr(a0)->p;
    int64_t n = rt_val_str_ptr(a0)->len, i = 0;
    size_t mark = g_sb.len;
    while (i < n) {
        unsigned char c = p[i];
        if (c == ' ' || (c >= 9 && c <= 13)) { i++; continue; }
        int hi = by_hexval(c), lo = i + 1 < n ? by_hexval(p[i + 1]) : -1;
        if (hi < 0) rt_fail_fmt("ValueError", "non-hexadecimal number found in fromhex() arg at position %lld", (long long)i);
        if (i + 1 >= n) rt_fail("ValueError", "fromhex() arg must contain an even number of hexadecimal digits");
        if (lo < 0) rt_fail_fmt("ValueError", "non-hexadecimal number found in fromhex() arg at position %lld", (long long)(i + 1));
        sb_putc((char)(hi * 16 + lo));
        i += 2;
    }
    return by_take(tag, mark);
}

static rt_val by_maketrans(rt_val *args, int64_t nargs)
{
    by_argc("maketrans", nargs, 2, 2);
    const unsigned char *f, *t;
    int64_t fn, tn;
    by_need(args[0], &f, &fn);
    by_need(args[1], &t, &tn);
    if (fn != tn) rt_fail("ValueError", "maketrans arguments must have same length");
    rt_bytes *r = by_alloc(256, 256);
    for (int k = 0; k < 256; k++) r->p[k] = (unsigned char)k;
    for (int64_t k = 0; k < fn; k++) r->p[f[k]] = t[k];
    return by_val(RT_T_BYTES, r);
}

/* ---------- bytearray ---------- */

static rt_val ba_method(rt_val recv, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    rt_bytes *b = rt_val_bytes_ptr(recv);
    *found = true;
    if (BYM("append")) {
        by_argc(name, nargs, 1, 1);
        unsigned char c = by_byte(args[0]);
        ba_reserve(b, b->len + 1);
        b->p[b->len++] = c;
        b->p[b->len] = 0;
        return rt_val_none();
    }
    if (BYM("extend")) {
        by_argc(name, nargs, 1, 1);
        const unsigned char *p;
        int64_t n;
        if (by_buf(args[0], &p, &n)) { ba_put(b, p, n); return rt_val_none(); }
        if (by_strided(args[0])) rt_fail("TypeError", "can't set bytearray slice from memoryview");     /* CPython's text, odd as it is */
        switch (rt_val_tag(args[0])) {
        case RT_T_LIST: case RT_T_TUPLE: case RT_T_STR: case RT_T_DICT: case RT_T_VIEW: case RT_T_SET: case RT_T_RANGE: case RT_T_OBJ: break;
        default: rt_fail_fmt("TypeError", "can't extend bytearray with %s", tag_name(args[0]));
        }
        rt_iter it = rt_val_iter(args[0]);
        rt_val v;
        while (rt_iter_next(&it, &v)) {
            unsigned char c = by_byte(v);
            ba_reserve(b, b->len + 1);
            b->p[b->len++] = c;
            b->p[b->len] = 0;
        }
        return rt_val_none();
    }
    if (BYM("insert")) {
        by_argc(name, nargs, 2, 2);
        int64_t i = by_int(args[0]);
        unsigned char c = by_byte(args[1]);
        if (i < 0) { i += b->len; if (i < 0) i = 0; }
        if (i > b->len) i = b->len;
        ba_reserve(b, b->len + 1);
        memmove(b->p + i + 1, b->p + i, (size_t)(b->len - i));
        b->p[i] = c;
        b->len++;
        b->p[b->len] = 0;
        return rt_val_none();
    }
    if (BYM("pop")) {
        by_argc(name, nargs, 0, 1);
        int64_t i = nargs > 0 ? by_int(args[0]) : -1;
        if (b->len == 0) rt_fail("IndexError", "pop from empty bytearray");
        if (!index_ok(&i, b->len)) rt_fail("IndexError", "pop index out of range");
        unsigned char c = b->p[i];
        memmove(b->p + i, b->p + i + 1, (size_t)(b->len - i - 1));
        b->len--;
        b->p[b->len] = 0;
        return rt_val_int(c);
    }
    if (BYM("remove")) {
        by_argc(name, nargs, 1, 1);
        unsigned char c = by_byte(args[0]);
        int64_t i = by_search(b->p, 0, b->len, &c, 1, false);
        if (i < 0) rt_fail("ValueError", "value not found in bytearray");
        memmove(b->p + i, b->p + i + 1, (size_t)(b->len - i - 1));
        b->len--;
        b->p[b->len] = 0;
        return rt_val_none();
    }
    if (BYM("clear")) { by_argc(name, nargs, 0, 0); b->len = 0; b->p[0] = 0; return rt_val_none(); }
    if (BYM("copy")) { by_argc(name, nargs, 0, 0); return by_new(RT_T_BYTEARRAY, b->p, b->len); }
    if (BYM("reverse")) {
        by_argc(name, nargs, 0, 0);
        for (int64_t i = 0, j = b->len - 1; i < j; i++, j--) { unsigned char t = b->p[i]; b->p[i] = b->p[j]; b->p[j] = t; }
        return rt_val_none();
    }
    if (BYM("take_bytes")) {
        by_argc(name, nargs, 0, 1);
        int64_t k = b->len;
        if (nargs == 1 && !rt_val_is_none(args[0])) {
            rt_val nv = args[0];
            if (rt_val_is_obj(nv)) {
                rt_val idx;
                if (obj_dunder(nv, "__index__", NULL, 0, &idx) && (rt_val_is_int(idx) || rt_val_is_bool(idx) || rt_val_is_big(idx))) nv = idx;
                else if (rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&nv, RT_T_INT)) { /* int subclass */ }
            }
            if (rt_val_is_big(nv)) {
                rt_str ns = rt_val_to_str(nv);
                rt_fail_fmt("IndexError", "can't take %.*s bytes outside size %lld", (int)ns.len, ns.p, (long long)b->len);
            }
            if (!BY_ISINT(nv)) rt_fail("TypeError", "n must be an integer or None");
            int64_t req = rt_val_is_bool(nv) ? (rt_val_bval(nv) ? 1 : 0) : rt_val_i48(nv);
            k = req < 0 ? b->len + req : req;
        }
        if (k < 0 || k > b->len) {
            rt_fail_fmt("IndexError", "can't take %lld bytes outside size %lld", (long long)k, (long long)b->len);
        }
        if (b->exports > 0) rt_fail("BufferError", "Existing exports of data: object cannot be re-sized");
        rt_val res = by_new(RT_T_BYTES, b->p, k);
        if (k > 0) {
            int64_t rem = b->len - k;
            if (rem > 0) memmove(b->p, b->p + k, (size_t)rem);
            b->len = rem;
            b->p[rem] = 0;
        }
        return res;
    }
    *found = false;
    return rt_val_none();
}

/* ---------- the method dispatcher ---------- */

static rt_val rt_bytes_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs)
{
    const rt_bytes *b = rt_val_bytes_ptr(recv);
    if (rt_val_is_memview(recv)) {
        const unsigned char *fp;
        int64_t fn;
        by_flat(recv, &fp, &fn);
        if (BYM("tobytes")) { by_argc(name, nargs, 0, 0); return by_new(RT_T_BYTES, fp, fn); }
        if (BYM("hex")) return by_hex_m(fp, fn, args, nargs);
        if (BYM("release")) {
            by_argc(name, nargs, 0, 0);
            if (rt_val_bytes_ptr(recv)->owner) {
                rt_val_bytes_ptr(recv)->owner->exports--;
                rt_val_bytes_ptr(recv)->owner = NULL;
            }
            return rt_val_none();
        }
        if (BYM("__enter__")) {
            by_argc(name, nargs, 0, 0);
            return recv;
        }
        if (BYM("__exit__")) {
            by_argc(name, nargs, 3, 3);
            if (rt_val_bytes_ptr(recv)->owner) {
                rt_val_bytes_ptr(recv)->owner->exports--;
                rt_val_bytes_ptr(recv)->owner = NULL;
            }
            return rt_val_none();
        }
        if (BYM("tolist")) {
            by_argc(name, nargs, 0, 0);
            rt_list *l = rt_list_new_cap(b->len);
            for (int64_t i = 0; i < b->len; i++) rt_list_append(l, mv_read_elem(b, i));
            return rt_val_list(l);
        }
        if (BYM("cast")) {
            by_argc(name, nargs, 1, 2);
            rt_val a0 = args[0];
            if (!rt_unwrap_str(&a0)) rt_fail_fmt("TypeError", "cast() argument 'format' must be str, not %s", tag_name(a0));
            if (by_strided(recv)) rt_fail("TypeError", "memoryview: casts are restricted to C-contiguous views");
            const char *fmt = rt_val_str_ptr(a0)->p;
            int64_t flen = rt_val_str_ptr(a0)->len;
            if (flen == 2 && fmt[0] == '@') { fmt++; flen = 1; }
            int nsz = flen == 1 ? mv_fmt_itemsize(fmt[0]) : 0;
            if (nsz == 0)
                rt_fail_fmt("ValueError", "memoryview: destination format must be a native single character format prefixed with an optional '@'");
            int osz = b->itemsize ? b->itemsize : 1;
            int64_t total_bytes = b->len * osz;
            if (total_bytes % nsz != 0) rt_fail("TypeError", "memoryview: length is not a multiple of itemsize");
            rt_bytes *v = rt_alloc(sizeof *v);
            *v = *rt_val_bytes_ptr(recv);
            v->len = total_bytes / nsz;
            v->cap = total_bytes;
            v->stride = nsz;
            v->fmt = fmt[0];
            v->itemsize = nsz;
            v->exports = 0;
            if (v->owner) v->owner->exports++;
            return by_val(RT_T_MEMVIEW, v);
        }
        rt_attr_err_suffix_hook = sg_fallback_suffix;
        rt_fail_fmt("AttributeError", "'memoryview' object has no attribute '%s'", name);
    }
    switch (name[0]) {
    case 'c':
        if (BYM("count")) return by_find_family(recv, name, args, nargs, 4);
        if (BYM("capitalize")) return by_map(recv, name, nargs, 3);
        if (BYM("center")) return by_pad(recv, name, args, nargs, 2);
        break;
    case 'd': if (BYM("decode")) return by_decode(b->p, b->len, args, nargs, "decode"); break;
    case 'e':
        if (BYM("endswith")) return by_startswith(recv, name, args, nargs, true);
        if (BYM("expandtabs")) return by_expandtabs(recv, args, nargs);
        break;
    case 'f':
        if (BYM("find")) return by_find_family(recv, name, args, nargs, 0);
        break;
    case 'h': if (BYM("hex")) return by_hex_m(b->p, b->len, args, nargs); break;
    case 'i':
        if (BYM("index")) return by_find_family(recv, name, args, nargs, 2);
        if (BYM("isalnum")) return by_is(recv, name, nargs, 0);
        if (BYM("isalpha")) return by_is(recv, name, nargs, 1);
        if (BYM("isascii")) return by_is(recv, name, nargs, 2);
        if (BYM("isdigit")) return by_is(recv, name, nargs, 3);
        if (BYM("islower")) return by_is(recv, name, nargs, 4);
        if (BYM("isspace")) return by_is(recv, name, nargs, 5);
        if (BYM("istitle")) return by_is(recv, name, nargs, 6);
        if (BYM("isupper")) return by_is(recv, name, nargs, 7);
        break;
    case 'j': if (BYM("join")) return by_join(recv, args, nargs); break;
    case 'l':
        if (BYM("lower")) return by_map(recv, name, nargs, 0);
        if (BYM("ljust")) return by_pad(recv, name, args, nargs, 0);
        if (BYM("lstrip")) return by_strip(recv, name, args, nargs, 1);
        break;
    case 'p': if (BYM("partition")) return by_partition(recv, name, args, nargs, false); break;
    case 'r':
        if (BYM("rfind")) return by_find_family(recv, name, args, nargs, 1);
        if (BYM("rindex")) return by_find_family(recv, name, args, nargs, 3);
        if (BYM("rjust")) return by_pad(recv, name, args, nargs, 1);
        if (BYM("rpartition")) return by_partition(recv, name, args, nargs, true);
        if (BYM("rsplit")) return by_split(recv, name, args, nargs, true);
        if (BYM("rstrip")) return by_strip(recv, name, args, nargs, 2);
        if (BYM("replace")) return by_replace(recv, args, nargs);
        if (BYM("removeprefix")) return by_affix(recv, name, args, nargs, false);
        if (BYM("removesuffix")) return by_affix(recv, name, args, nargs, true);
        break;
    case 's':
        if (BYM("split")) return by_split(recv, name, args, nargs, false);
        if (BYM("splitlines")) return by_splitlines(recv, args, nargs);
        if (BYM("startswith")) return by_startswith(recv, name, args, nargs, false);
        if (BYM("strip")) return by_strip(recv, name, args, nargs, 3);
        if (BYM("swapcase")) return by_map(recv, name, nargs, 2);
        break;
    case 't':
        if (BYM("title")) return by_map(recv, name, nargs, 4);
        if (BYM("translate")) return by_translate(recv, args, nargs);
        break;
    case 'u': if (BYM("upper")) return by_map(recv, name, nargs, 1); break;
    case 'z': if (BYM("zfill")) return by_zfill(recv, args, nargs); break;
    default: break;
    }
    if (BYM("fromhex")) return by_fromhex(by_rtag(recv), args, nargs);
    if (BYM("maketrans")) return by_maketrans(args, nargs);
    if (rt_val_is_bytearray(recv)) {
        bool found;
        rt_val r = ba_method(recv, name, args, nargs, &found);
        if (found) return r;
    }
    rt_attr_err_suffix_hook = sg_fallback_suffix;
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", tag_name(recv), name);
}

/* ---------- constructors ---------- */

rt_val rt_bytes_new_call(int tag, rt_val *a, int64_t n)
{
    const char *who = tag == RT_T_BYTES ? "bytes" : "bytearray";
    if (n > 3) rt_fail_fmt("TypeError", "%s() takes at most 3 arguments (%lld given)", who, (long long)n);
    if (n == 0) return by_empty(tag);
    rt_val x = a[0];
    if (n >= 2) {
        if (!rt_unwrap_str(&x)) rt_fail("TypeError", "encoding without a string argument");
        rt_val r = rt_str_encode(*rt_val_str_ptr(x), a + 1, n - 1);
        r = rt_val_bytes_tagged(tag, rt_val_bytes_ptr(r));
        return r;
    }
    rt_val xs = x;
    if (rt_unwrap_str(&xs)) rt_fail("TypeError", "string argument without an encoding");
    if (tag == RT_T_BYTES) {                                   /* bytes(o): the __bytes__ of a program class comes first; bytearray(o) never calls it */
        rt_val dv;
        if (by_dunder_bytes(x, &dv)) return dv;
    }
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(x, &cp, &clen, &cro)) return by_new(tag, cp, clen);
    }
    if (rt_val_is_obj(x)) {                                   /* __index__ gives a count like an int; an object that cannot be iterated cannot be converted */
        rt_val xi;
        rt_val itfn;
        if (rt_obj_special(x, "__index__", NULL, 0, &xi)) {
            if (!rt_val_is_int(xi) && !rt_val_is_bool(xi) && !rt_val_is_big(xi)) rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(xi));
            x = xi;
        } else if (!mro_method(rt_val_obj_ptr(x)->cls, rt_name_c("__iter__"), &itfn)) {
            rt_fail_fmt("TypeError", "cannot convert '%s' object to %s", tag_name(x), who);
        }
    }
    if (BY_ISINT(x) || rt_val_is_big(x)) {
        rt_int cnt;
        if (!rt_big_to_i64(x, &cnt)) rt_fail("OverflowError", "cannot fit 'int' into an index-sized integer");
        if (cnt < 0) rt_fail("ValueError", "negative count");
        if (cnt > BY_MAX) rt_fail("MemoryError", "");
        rt_bytes *r = by_alloc(cnt, cnt);
        memset(r->p, 0, (size_t)cnt);
        return by_val(tag, r);
    }
    const unsigned char *p;
    int64_t len;
    if (by_flat(x, &p, &len)) return by_new(tag, p, len);
    switch (rt_val_tag(x)) {
    case RT_T_LIST: case RT_T_TUPLE: case RT_T_DICT: case RT_T_VIEW: case RT_T_SET: case RT_T_RANGE: case RT_T_OBJ: break;
    default: rt_fail_fmt("TypeError", "cannot convert '%s' object to %s", tag_name(x), who);
    }
    rt_iter it = rt_val_iter(x);
    rt_val v;
    size_t mark = g_sb.len;
    while (rt_iter_next(&it, &v)) {
        if (rt_val_is_big(v)) rt_fail("ValueError", tag == RT_T_BYTES ? "bytes must be in range(0, 256)" : "byte must be in range(0, 256)");
        if (!BY_ISINT(v)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
        if (rt_val_i48(v) < 0 || rt_val_i48(v) > 255) rt_fail("ValueError", tag == RT_T_BYTES ? "bytes must be in range(0, 256)" : "byte must be in range(0, 256)");
        sb_putc((char)rt_val_i48(v));
    }
    return by_take(tag, mark);
}
/* ord() of a Value: a str, bytes or bytearray of length 1 (a memoryview is not accepted, as in CPython) */
rt_int rt_ord_val(rt_val v)
{
    if (rt_val_is_str(v)) return rt_ord(*rt_val_str_ptr(v));
    if (rt_val_is_bytes(v) || rt_val_is_bytearray(v)) {
        if (rt_val_bytes_ptr(v)->len != 1) rt_fail_fmt("TypeError", "ord() expected a character, but string of length %lld found", (long long)rt_val_bytes_ptr(v)->len);
        return rt_val_bytes_ptr(v)->p[0];
    }
    rt_fail_fmt("TypeError", "ord() expected string of length 1, but %s found", tag_name(v));
}

rt_val rt_memoryview_new(rt_val *a, int64_t n)
{
    if (!rt_bytes_ops) rt_bytes_ops = &by_ops_table;
    if (n != 1) rt_fail_fmt("TypeError", "memoryview() takes exactly 1 argument (%lld given)", (long long)n);
    rt_val mv0 = a[0];
    if (rt_val_is_obj(mv0) && rt_cls_ops) {
        if (!rt_cls_ops->pl_unwrap_tag(&mv0, RT_T_BYTES)) rt_cls_ops->pl_unwrap_tag(&mv0, RT_T_BYTEARRAY);
    }
    if (!RT_BYTESLIKE_P(mv0)) {
        if (rt_ctypes_get_buf) {
            unsigned char *cp = NULL;
            int64_t clen = 0;
            int cro = 0;
            if (rt_ctypes_get_buf(mv0, &cp, &clen, &cro)) {
                rt_bytes *v = rt_alloc(sizeof *v);
                v->len = clen;
                v->cap = clen;
                v->p = cp;
                v->ro = cro;
                v->stride = 1;
                v->exports = 0;
                v->owner = NULL;
                v->fmt = 'B';
                v->itemsize = 1;
                return by_val(RT_T_MEMVIEW, v);
            }
        }
        rt_fail_fmt("TypeError", "memoryview: a bytes-like object is required, not '%s'", tag_name(a[0]));
    }
    rt_bytes *v = rt_alloc(sizeof *v);
    *v = *rt_val_bytes_ptr(mv0);
    v->ro = rt_val_is_bytes(mv0) || rt_val_bytes_ptr(mv0)->ro;
    if (!rt_val_is_memview(mv0)) {
        v->stride = 1;
        v->fmt = 'B';
        v->itemsize = 1;
    }
    v->exports = 0;
    v->owner = (rt_val_is_bytearray(mv0)) ? rt_val_bytes_ptr(mv0) : (rt_val_is_memview(mv0) ? rt_val_bytes_ptr(mv0)->owner : NULL);
    if (v->owner) v->owner->exports++;
    return by_val(RT_T_MEMVIEW, v);
}

static rt_val tc_bytes(rt_val *a, int64_t n) { return rt_bytes_new_call(RT_T_BYTES, a, n); }
static rt_val tc_bytearray(rt_val *a, int64_t n) { return rt_bytes_new_call(RT_T_BYTEARRAY, a, n); }
static rt_val tc_memoryview(rt_val *a, int64_t n) { return rt_memoryview_new(a, n); }

rt_class rt_type_bytes = { .name = "bytes", .construct = tc_bytes, .ready = RT_CLS_BUILTIN };
rt_class rt_type_bytearray = { .name = "bytearray", .construct = tc_bytearray, .ready = RT_CLS_BUILTIN };
rt_class rt_type_memoryview = { .name = "memoryview", .construct = tc_memoryview, .ready = RT_CLS_BUILTIN };

/* ---------- int.to_bytes / int.from_bytes ---------- */

static bool by_order(rt_val v)      /* byteorder: true for big */
{
    if (rt_val_is_none(v)) return true;
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "to_bytes() argument 'byteorder' must be str, not %s", tag_name(v));
    if (rt_val_str_ptr(v)->len == 3 && memcmp(rt_val_str_ptr(v)->p, "big", 3) == 0) return true;
    if (rt_val_str_ptr(v)->len == 6 && memcmp(rt_val_str_ptr(v)->p, "little", 6) == 0) return false;
    rt_fail("ValueError", "byteorder must be either 'little' or 'big'");
}

/* F13 hook: an int is an int64 today. When ints beyond 64 bits exist, add a limb based branch here (two's complement, same checks). */
rt_val rt_int_to_bytes(rt_val self, rt_val *args, int64_t nargs)
{
    by_argc("to_bytes", nargs, 0, 3);
    int64_t len = nargs > 0 && !rt_val_is_none(args[0]) ? by_int(args[0]) : 1;
    bool big = nargs > 1 ? by_order(args[1]) : true;
    bool sgn = nargs > 2 && rt_val_truthy(args[2]);
    if (len < 0) rt_fail("ValueError", "length argument must be non-negative");
    if (len > BY_MAX) rt_fail("MemoryError", "");
    /* the magnitude, little-endian, then two's complement over max(len, magnitude) + 1 bytes: the bytes from len on must all be the sign fill */
    bool neg;
    int64_t nb;
    unsigned char small[8];
    const unsigned char *mag = small;
    if (rt_val_is_big(self)) {
        const rt_big *bg = rt_val_big_ptr(self);
        neg = bg->neg != 0;
        nb = bg->n * 4;
        unsigned char *m = rt_alloc((size_t)nb);
        for (int64_t k = 0; k < bg->n; k++) for (int j = 0; j < 4; j++) m[k * 4 + j] = (unsigned char)(bg->d[k] >> (8 * j));
        mag = m;
    } else {
        int64_t v = rt_val_i48(self);
        neg = v < 0;
        uint64_t u = neg ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
        nb = 8;
        for (int j = 0; j < 8; j++) small[j] = (unsigned char)(u >> (8 * j));
    }
    if (!sgn && neg) rt_fail("OverflowError", "can't convert negative int to unsigned");
    int64_t total = (len > nb ? len : nb) + 1;
    unsigned char *tw = rt_alloc((size_t)total);
    bool nonzero = false;
    for (int64_t k = 0; k < nb; k++) { tw[k] = mag[k]; nonzero |= mag[k] != 0; }
    if (neg) {
        unsigned carry = 1;
        for (int64_t k = 0; k < total; k++) { unsigned t = (unsigned)(unsigned char)~tw[k] + carry; tw[k] = (unsigned char)t; carry = t >> 8; }
    }
    unsigned char fill = neg ? 0xFF : 0;
    bool fits = !(len == 0 && nonzero);
    for (int64_t k = len; k < total && fits; k++) if (tw[k] != fill) fits = false;
    if (fits && sgn && len > 0 && ((tw[len - 1] >> 7) != (neg ? 1 : 0))) fits = false;
    if (!fits) rt_fail("OverflowError", "int too big to convert");
    rt_bytes *r = by_alloc(len, len);
    for (int64_t k = 0; k < len; k++) r->p[big ? len - 1 - k : k] = tw[k];
    return by_val(RT_T_BYTES, r);
}

static rt_val rt_int_from_bytes(rt_val *args, int64_t nargs)
{
    by_argc("from_bytes", nargs, 1, 3);
    rt_val bv = args[0];
    if (!RT_BYTESLIKE_P(bv)) bv = rt_bytes_new_call(RT_T_BYTES, &args[0], 1);
    bool big = nargs > 1 ? by_order(args[1]) : true;
    bool sgn = nargs > 2 && rt_val_truthy(args[2]);
    if (by_strided(bv)) by_not_contiguous();
    int64_t n = rt_val_bytes_ptr(bv)->len;
    const unsigned char *src = rt_val_bytes_ptr(bv)->p;
    unsigned char *p = rt_alloc((size_t)n + 1);                 /* the bytes in big-endian order */
    for (int64_t k = 0; k < n; k++) p[k] = big ? src[k] : src[n - 1 - k];
    bool neg = sgn && n > 0 && p[0] >= 0x80;
    if (neg) {                                                  /* the magnitude of a negative two's complement value */
        unsigned carry = 1;
        for (int64_t k = n - 1; k >= 0; k--) { unsigned t = (unsigned)(unsigned char)~p[k] + carry; p[k] = (unsigned char)t; carry = t >> 8; }
    }
    int64_t first = 0;
    while (first < n && p[first] == 0) first++;
    rt_pint r = rt_pi(0);
    /* 8 bytes at a time, from the most significant end: r = r * 2**(8 * m) + chunk */
    int64_t i = first, rem = (n - first) % 8;
    while (i < n) {
        int64_t m = rem ? rem : 8;
        rem = 0;
        uint64_t chunk = 0;
        for (int64_t k = 0; k < m; k++) chunk = (chunk << 8) | p[i + k];
        i += m;
        rt_pint cv = rt_val_to_pint(rt_big_from_u64(chunk, 0));
        if (!r.big && r.i == 0) r = cv;
        else r = rt_iadd(rt_ishl(r, rt_pi(8 * m)), cv);
    }
    return rt_pint_to_val(neg ? rt_ineg(r) : r);
}

/* ---------- attributes of the builtin classes: int.from_bytes, bytes.fromhex, bytes.maketrans ---------- */

static rt_val f_int_from_bytes(rt_val *a, int64_t n) { return rt_int_from_bytes(a, n); }
static rt_val f_bytes_fromhex(rt_val *a, int64_t n) { return by_fromhex(RT_T_BYTES, a, n); }
static rt_val f_bytearray_fromhex(rt_val *a, int64_t n) { return by_fromhex(RT_T_BYTEARRAY, a, n); }
static rt_val f_bytes_maketrans(rt_val *a, int64_t n) { return by_maketrans(a, n); }
static rt_func by_f_int_from_bytes = { .fn = f_int_from_bytes, .name = "from_bytes", .nparams = -1 };
static rt_func by_f_bytes_fromhex = { .fn = f_bytes_fromhex, .name = "fromhex", .nparams = -1 };
static rt_func by_f_bytearray_fromhex = { .fn = f_bytearray_fromhex, .name = "fromhex", .nparams = -1 };
static rt_func by_f_maketrans = { .fn = f_bytes_maketrans, .name = "maketrans", .nparams = -1 };

static int flt_isspace(unsigned char c) { return c == ' ' || (c >= 9 && c <= 13); }
static int flt_isxdigit(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int flt_tolower(unsigned char c) { return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c; }

static rt_val f_float_fromhex(rt_val *args, int64_t nargs)
{
    by_argc("fromhex", nargs, 1, 1);
    if (!rt_val_is_str(args[0])) rt_fail_fmt("TypeError", "fromhex() argument must be str, not %s", tag_name(args[0]));
    const unsigned char *p = (const unsigned char *)rt_val_str_ptr(args[0])->p;
    int64_t n = rt_val_str_ptr(args[0])->len, i = 0;
    while (i < n && flt_isspace(p[i])) i++;
    while (n > i && flt_isspace(p[n - 1])) n--;
    if (i >= n) rt_fail("ValueError", "invalid hexadecimal floating-point string");
    int neg = 0;
    if (p[i] == '+' || p[i] == '-') { neg = (p[i] == '-'); i++; }
    int64_t rem = n - i;
    if (rem == 3 && flt_tolower(p[i]) == 'n' && flt_tolower(p[i + 1]) == 'a' && flt_tolower(p[i + 2]) == 'n') {
        return rt_val_float(NAN);
    }
    if ((rem == 3 && flt_tolower(p[i]) == 'i' && flt_tolower(p[i + 1]) == 'n' && flt_tolower(p[i + 2]) == 'f') ||
        (rem == 8 && flt_tolower(p[i]) == 'i' && flt_tolower(p[i + 1]) == 'n' && flt_tolower(p[i + 2]) == 'f' &&
         flt_tolower(p[i + 3]) == 'i' && flt_tolower(p[i + 4]) == 'n' && flt_tolower(p[i + 5]) == 'i' &&
         flt_tolower(p[i + 6]) == 't' && flt_tolower(p[i + 7]) == 'y')) {
        return rt_val_float(neg ? -INFINITY : INFINITY);
    }
    if (i + 1 < n && p[i] == '0' && (p[i + 1] == 'x' || p[i + 1] == 'X')) i += 2;
    int64_t mstart = i, digits = 0, dots = 0;
    while (i < n && (flt_isxdigit(p[i]) || p[i] == '.')) {
        if (p[i] == '.') dots++;
        else digits++;
        i++;
    }
    if (digits == 0 || dots > 1) rt_fail("ValueError", "invalid hexadecimal floating-point string");
    int64_t mend = i;
    int has_exp = 0;
    if (i < n && (p[i] == 'p' || p[i] == 'P')) {
        has_exp = 1;
        i++;
        if (i < n && (p[i] == '+' || p[i] == '-')) i++;
        int64_t edigits = 0;
        while (i < n && p[i] >= '0' && p[i] <= '9') { edigits++; i++; }
        if (edigits == 0) rt_fail("ValueError", "invalid hexadecimal floating-point string");
    }
    if (i != n) rt_fail("ValueError", "invalid hexadecimal floating-point string");
    int64_t body_len = n - mstart;
    char *buf = rt_alloc((size_t)(body_len + 8));
    int64_t k = 0;
    if (neg) buf[k++] = '-';
    buf[k++] = '0'; buf[k++] = 'x';
    memcpy(buf + k, p + mstart, (size_t)body_len);
    k += body_len;
    if (!has_exp) { buf[k++] = 'p'; buf[k++] = '0'; }
    buf[k] = '\0';
    (void)mend;
    errno = 0;
    char *end = NULL;
    double r = strtod(buf, &end);
    if (end != buf + k) rt_fail("ValueError", "invalid hexadecimal floating-point string");
    if (errno == ERANGE && isinf(r)) rt_fail("OverflowError", "hexadecimal value too large to represent as a float");
    return rt_val_float(r);
}
static rt_func by_f_float_fromhex = { .fn = f_float_fromhex, .name = "fromhex", .nparams = -1 };

bool rt_builtin_class_attr(rt_class *c, const rt_name *n, rt_val *out)
{
    switch (n->wk) {
    case RT_WK_FROM_BYTES:
        if (c == &rt_type_int) { *out = rt_val_func(&by_f_int_from_bytes); return true; }
        return false;
    case RT_WK_FROMHEX:
        if (c == &rt_type_float) { *out = rt_val_func(&by_f_float_fromhex); return true; }
        if (c == &rt_type_bytes) { *out = rt_val_func(&by_f_bytes_fromhex); return true; }
        if (c == &rt_type_bytearray) { *out = rt_val_func(&by_f_bytearray_fromhex); return true; }
        return false;
    case RT_WK_MAKETRANS:
        if (c == &rt_type_bytes || c == &rt_type_bytearray) { *out = rt_val_func(&by_f_maketrans); return true; }
        return false;
    default:
        return false;
    }
}
