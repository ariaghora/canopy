/* canopy runtime: native core `_collections` (C in CPython: Modules/_collectionsmodule.c). Included by rt.c after rt_core_gc.inc.
 *
 * Implements deque (circular buffer with optional maxlen), defaultdict (dict subclass with default_factory and __missing__),
 * _count_elements, and _tuplegetter. Plain standard C11, GC-allocated buffers. */

/* ---------- deque ---------- */

typedef struct rt_deque_obj {
    rt_obj hdr;
    rt_val *buf;
    int64_t head, len, cap;
    int64_t maxlen;     /* -1 = unbounded */
} rt_deque_obj;

rt_class rt_nc__collections_deque;
rt_class rt_nc__collections_defaultdict;
static rt_class col_tg_class;
static int col_classes_ready;

static rt_deque_obj *dq_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_nc__collections_deque))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'collections.deque' object", meth);
    return (rt_deque_obj *)rt_val_obj_ptr(a[0]);
}

static void dq_grow(rt_deque_obj *d, int64_t need)
{
    if (need <= d->cap) return;
    int64_t nc = d->cap ? d->cap * 2 : 8;
    while (nc < need) nc *= 2;
    rt_val *nb = rt_alloc((size_t)nc * sizeof(rt_val));
    for (int64_t i = 0; i < d->len; i++) nb[i] = d->buf[(d->head + i) % d->cap];
    d->buf = nb;
    d->head = 0;
    d->cap = nc;
}

static void dq_push_right(rt_deque_obj *d, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    if (d->maxlen == 0) { if (mt) rt_obj_unlock(d); return; }
    if (d->maxlen > 0 && d->len == d->maxlen) {
        int64_t tail = (d->head + d->len) % d->cap;
        d->buf[d->head] = rt_val_none();
        d->buf[tail] = v;
        rt_gc_wb_val(&d->buf[tail], v);
        d->head = (d->head + 1) % d->cap;
        if (mt) rt_obj_unlock(d);
        return;
    }
    dq_grow(d, d->len + 1);
    int64_t idx = (d->head + d->len) % d->cap;
    d->buf[idx] = v;
    rt_gc_wb_val(&d->buf[idx], v);
    d->len++;
    if (mt) rt_obj_unlock(d);
}

static void dq_push_left(rt_deque_obj *d, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    if (d->maxlen == 0) { if (mt) rt_obj_unlock(d); return; }
    if (d->maxlen > 0 && d->len == d->maxlen) {
        d->buf[(d->head + d->len - 1) % d->cap] = rt_val_none();
        d->head = (d->head - 1 + d->cap) % d->cap;
        d->buf[d->head] = v;
        rt_gc_wb_val(&d->buf[d->head], v);
        if (mt) rt_obj_unlock(d);
        return;
    }
    dq_grow(d, d->len + 1);
    d->head = (d->head - 1 + d->cap) % d->cap;
    d->buf[d->head] = v;
    rt_gc_wb_val(&d->buf[d->head], v);
    d->len++;
    if (mt) rt_obj_unlock(d);
}

static rt_val dq_at(const rt_deque_obj *d, int64_t i) { return d->buf[(d->head + i) % d->cap]; }
static void dq_set_at(rt_deque_obj *d, int64_t i, rt_val v) { d->buf[(d->head + i) % d->cap] = v; }

static rt_val dq_init(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__init__");
    rt_val iterable = a[1], maxlen_v = a[2];
    int64_t ml = -1;
    if (!rt_val_is_none(maxlen_v)) {
        ml = tm_int_arg(maxlen_v);
        if (ml < 0) rt_fail("ValueError", "maxlen must be non-negative");
    }
    d->buf = NULL;
    d->head = d->len = d->cap = 0;
    d->maxlen = ml;
    if (!rt_val_is_dummy(iterable)) {
        rt_iter it = rt_val_iter(iterable);
        rt_val item;
        while (rt_iter_next(&it, &item)) dq_push_right(d, item);
    }
    return rt_val_none();
}

static rt_val dq_append(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "append");
    if (n != 2) rt_fail_fmt("TypeError", "append() takes exactly one argument (%lld given)", (long long)(n - 1));
    dq_push_right(d, a[1]);
    return rt_val_none();
}

static rt_val dq_appendleft(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "appendleft");
    if (n != 2) rt_fail_fmt("TypeError", "appendleft() takes exactly one argument (%lld given)", (long long)(n - 1));
    dq_push_left(d, a[1]);
    return rt_val_none();
}

static rt_val dq_pop(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "pop");
    if (n != 1) rt_fail_fmt("TypeError", "pop() takes no arguments (%lld given)", (long long)(n - 1));
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    if (d->len == 0) rt_fail("IndexError", "pop from an empty deque");
    d->len--;
    int64_t idx = (d->head + d->len) % d->cap;
    rt_val v = d->buf[idx];
    d->buf[idx] = rt_val_none();
    if (mt) rt_obj_unlock(d);
    return v;
}

static rt_val dq_popleft(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "popleft");
    if (n != 1) rt_fail_fmt("TypeError", "popleft() takes no arguments (%lld given)", (long long)(n - 1));
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    if (d->len == 0) rt_fail("IndexError", "pop from an empty deque");
    rt_val v = d->buf[d->head];
    d->buf[d->head] = rt_val_none();
    d->head = (d->head + 1) % d->cap;
    d->len--;
    if (mt) rt_obj_unlock(d);
    return v;
}

static rt_val dq_extend(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "extend");
    if (n != 2) rt_fail_fmt("TypeError", "extend() takes exactly one argument (%lld given)", (long long)(n - 1));
    if (rt_val_is_obj(a[1]) && rt_val_obj_ptr(a[1]) == &d->hdr) {
        int64_t orig = d->len;
        rt_val *snap = rt_alloc((size_t)(orig > 0 ? orig : 1) * sizeof(rt_val));
        for (int64_t i = 0; i < orig; i++) snap[i] = dq_at(d, i);
        for (int64_t i = 0; i < orig; i++) dq_push_right(d, snap[i]);
        return rt_val_none();
    }
    rt_iter it = rt_val_iter(a[1]);
    rt_val item;
    while (rt_iter_next(&it, &item)) dq_push_right(d, item);
    return rt_val_none();
}

static rt_val dq_extendleft(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "extendleft");
    if (n != 2) rt_fail_fmt("TypeError", "extendleft() takes exactly one argument (%lld given)", (long long)(n - 1));
    if (rt_val_is_obj(a[1]) && rt_val_obj_ptr(a[1]) == &d->hdr) {
        int64_t orig = d->len;
        rt_val *snap = rt_alloc((size_t)(orig > 0 ? orig : 1) * sizeof(rt_val));
        for (int64_t i = 0; i < orig; i++) snap[i] = dq_at(d, i);
        for (int64_t i = 0; i < orig; i++) dq_push_left(d, snap[i]);
        return rt_val_none();
    }
    rt_iter it = rt_val_iter(a[1]);
    rt_val item;
    while (rt_iter_next(&it, &item)) dq_push_left(d, item);
    return rt_val_none();
}

static rt_val dq_rotate(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "rotate");
    if (n > 2) rt_fail_fmt("TypeError", "rotate expected at most 1 argument, got %lld", (long long)(n - 1));
    int64_t steps = n == 2 ? tm_int_arg(a[1]) : 1;
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    if (d->len <= 1) { if (mt) rt_obj_unlock(d); return rt_val_none(); }
    steps %= d->len;
    if (steps < 0) steps += d->len;
    if (steps <= d->len / 2) {
        for (int64_t i = 0; i < steps; i++) {
            int64_t tail = (d->head + d->len - 1) % d->cap;
            rt_val v = d->buf[tail];
            d->buf[tail] = rt_val_none();
            d->head = (d->head - 1 + d->cap) % d->cap;
            d->buf[d->head] = v;
        }
    } else {
        int64_t left = d->len - steps;
        for (int64_t i = 0; i < left; i++) {
            rt_val v = d->buf[d->head];
            d->buf[d->head] = rt_val_none();
            d->buf[(d->head + d->len) % d->cap] = v;
            d->head = (d->head + 1) % d->cap;
        }
    }
    if (mt) rt_obj_unlock(d);
    return rt_val_none();
}

static rt_val dq_clear(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "clear");
    if (n != 1) rt_fail_fmt("TypeError", "clear() takes no arguments (%lld given)", (long long)(n - 1));
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    for (int64_t i = 0; i < d->len; i++) d->buf[(d->head + i) % d->cap] = rt_val_none();
    d->head = d->len = 0;
    if (mt) rt_obj_unlock(d);
    return rt_val_none();
}

static rt_val dq_copy(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "copy");
    if (n != 1) rt_fail_fmt("TypeError", "copy() takes no arguments (%lld given)", (long long)(n - 1));
    rt_deque_obj *c = (rt_deque_obj *)rt_obj_new(d->hdr.cls, d->hdr.cls->size);
    c->maxlen = d->maxlen;
    c->buf = NULL;
    c->head = c->len = c->cap = 0;
    for (int64_t i = 0; i < d->len; i++) dq_push_right(c, dq_at(d, i));
    return rt_val_obj(&c->hdr);
}

static rt_val dq_count(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "count");
    if (n != 2) rt_fail_fmt("TypeError", "count() takes exactly one argument (%lld given)", (long long)(n - 1));
    int64_t cnt = 0;
    for (int64_t i = 0; i < d->len; i++) if (rt_val_eq(dq_at(d, i), a[1])) cnt++;
    return rt_val_int(cnt);
}

static rt_val dq_index(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "index");
    if (n < 2 || n > 4) rt_fail_fmt("TypeError", "index() takes from 1 to 3 arguments (%lld given)", (long long)(n - 1));
    int64_t start = n >= 3 ? tm_int_arg(a[2]) : 0;
    int64_t stop = n >= 4 ? tm_int_arg(a[3]) : d->len;
    if (start < 0) start += d->len;
    if (start < 0) start = 0;
    if (stop < 0) stop += d->len;
    if (stop > d->len) stop = d->len;
    for (int64_t i = start; i < stop; i++) if (rt_val_eq(dq_at(d, i), a[1])) return rt_val_int(i);
    rt_str r = rt_val_repr(a[1]);
    rt_fail_fmt("ValueError", "%.*s is not in deque", (int)r.len, r.p);
}

static rt_val dq_insert(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "insert");
    if (n != 3) rt_fail_fmt("TypeError", "insert() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    if (d->maxlen >= 0 && d->len >= d->maxlen) rt_fail("IndexError", "deque already at its maximum size");
    int64_t idx = tm_int_arg(a[1]);
    if (idx < 0) idx += d->len;
    if (idx < 0) idx = 0;
    if (idx > d->len) idx = d->len;
    dq_grow(d, d->len + 1);
    d->len++;
    for (int64_t i = d->len - 1; i > idx; i--) dq_set_at(d, i, dq_at(d, i - 1));
    dq_set_at(d, idx, a[2]);
    return rt_val_none();
}

static rt_val dq_remove(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "remove");
    if (n != 2) rt_fail_fmt("TypeError", "remove() takes exactly one argument (%lld given)", (long long)(n - 1));
    for (int64_t i = 0; i < d->len; i++) {
        if (rt_val_eq(dq_at(d, i), a[1])) {
            for (int64_t j = i; j + 1 < d->len; j++) dq_set_at(d, j, dq_at(d, j + 1));
            dq_set_at(d, d->len - 1, rt_val_none());
            d->len--;
            return rt_val_none();
        }
    }
    rt_fail("ValueError", "deque.remove(x): x not in deque");
}

static rt_val dq_reverse(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "reverse");
    if (n != 1) rt_fail_fmt("TypeError", "reverse() takes no arguments (%lld given)", (long long)(n - 1));
    for (int64_t i = 0, j = d->len - 1; i < j; i++, j--) {
        rt_val tmp = dq_at(d, i);
        dq_set_at(d, i, dq_at(d, j));
        dq_set_at(d, j, tmp);
    }
    return rt_val_none();
}

static rt_val dq_len(rt_val *a, int64_t n) { return rt_val_int(dq_self(a, n, "__len__")->len); }
static rt_val dq_bool(rt_val *a, int64_t n) { return rt_val_bool(dq_self(a, n, "__bool__")->len > 0); }

static int64_t dq_norm_index(const rt_deque_obj *d, rt_val idx_v)
{
    int64_t idx = tm_int_arg(idx_v);
    if (idx < 0) idx += d->len;
    if (idx < 0 || idx >= d->len) rt_fail("IndexError", "deque index out of range");
    return idx;
}

static rt_val dq_getitem(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__getitem__");
    return dq_at(d, dq_norm_index(d, a[1]));
}

static rt_val dq_setitem(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__setitem__");
    dq_set_at(d, dq_norm_index(d, a[1]), a[2]);
    return rt_val_none();
}

static rt_val dq_delitem(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__delitem__");
    int64_t idx = dq_norm_index(d, a[1]);
    for (int64_t j = idx; j + 1 < d->len; j++) dq_set_at(d, j, dq_at(d, j + 1));
    dq_set_at(d, d->len - 1, rt_val_none());
    d->len--;
    return rt_val_none();
}

static rt_val dq_to_list_val(const rt_deque_obj *d, int rev)
{
    rt_list *l = rt_list_new();
    if (!rev) {
        for (int64_t i = 0; i < d->len; i++) rt_list_append(l, dq_at(d, i));
    } else {
        for (int64_t i = d->len - 1; i >= 0; i--) rt_list_append(l, dq_at(d, i));
    }
    return rt_val_list(l);
}

static rt_val dq_iter(rt_val *a, int64_t n) { return rt_iter_builtin(dq_to_list_val(dq_self(a, n, "__iter__"), 0), 0, rt_val_none()); }
static rt_val dq_reversed(rt_val *a, int64_t n) { return rt_iter_builtin(dq_to_list_val(dq_self(a, n, "__reversed__"), 1), 0, rt_val_none()); }

static rt_val dq_contains(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__contains__");
    for (int64_t i = 0; i < d->len; i++) if (rt_val_eq(dq_at(d, i), a[1])) return rt_val_bool(1);
    return rt_val_bool(0);
}

static rt_val dq_cmp(rt_val *a, int64_t n, int op)
{
    rt_deque_obj *d = dq_self(a, n, "cmp");
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_nc__collections_deque)) return rt_not_implemented();
    rt_val lhs = dq_to_list_val(d, 0);
    rt_val rhs = dq_to_list_val((rt_deque_obj *)rt_val_obj_ptr(a[1]), 0);
    switch (op) {
    case 0: return rt_val_bool(rt_val_eq(lhs, rhs));
    case 1: return rt_val_bool(rt_val_ne(lhs, rhs));
    case 2: return rt_val_bool(rt_val_lt(lhs, rhs));
    case 3: return rt_val_bool(rt_val_le(lhs, rhs));
    case 4: return rt_val_bool(rt_val_gt(lhs, rhs));
    default: return rt_val_bool(rt_val_ge(lhs, rhs));
    }
}

static rt_val dq_eq(rt_val *a, int64_t n) { return dq_cmp(a, n, 0); }
static rt_val dq_ne(rt_val *a, int64_t n) { return dq_cmp(a, n, 1); }
static rt_val dq_lt(rt_val *a, int64_t n) { return dq_cmp(a, n, 2); }
static rt_val dq_le(rt_val *a, int64_t n) { return dq_cmp(a, n, 3); }
static rt_val dq_gt(rt_val *a, int64_t n) { return dq_cmp(a, n, 4); }
static rt_val dq_ge(rt_val *a, int64_t n) { return dq_cmp(a, n, 5); }

static rt_val dq_add(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__add__");
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_nc__collections_deque))
        rt_fail_fmt("TypeError", "can only concatenate deque (not \"%s\") to deque", tag_name(a[1]));
    rt_deque_obj *o = (rt_deque_obj *)rt_val_obj_ptr(a[1]);
    rt_deque_obj *r = (rt_deque_obj *)rt_obj_new(&rt_nc__collections_deque, sizeof *r);
    r->maxlen = d->maxlen;
    for (int64_t i = 0; i < d->len; i++) dq_push_right(r, dq_at(d, i));
    for (int64_t i = 0; i < o->len; i++) dq_push_right(r, dq_at(o, i));
    return rt_val_obj(&r->hdr);
}

static rt_val dq_mul(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__mul__");
    int64_t k = tm_int_arg(a[1]);
    rt_deque_obj *r = (rt_deque_obj *)rt_obj_new(&rt_nc__collections_deque, sizeof *r);
    r->maxlen = d->maxlen;
    for (int64_t rep = 0; rep < k; rep++) {
        for (int64_t i = 0; i < d->len; i++) dq_push_right(r, dq_at(d, i));
    }
    return rt_val_obj(&r->hdr);
}

static rt_val dq_repr(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "__repr__");
    size_t mark = g_sb.len;
    sb_puts("deque([");
    for (int64_t i = 0; i < d->len; i++) {
        if (i) sb_puts(", ");
        rt_str s = rt_val_repr(dq_at(d, i));
        sb_put(s.p, (size_t)s.len);
    }
    sb_putc(']');
    if (d->maxlen >= 0) {
        char buf[32];
        int l = snprintf(buf, sizeof buf, ", maxlen=%lld", (long long)d->maxlen);
        sb_put(buf, (size_t)l);
    }
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

static rt_val dq_maxlen_get(rt_val *a, int64_t n)
{
    rt_deque_obj *d = dq_self(a, n, "maxlen");
    return d->maxlen < 0 ? rt_val_none() : rt_val_int(d->maxlen);
}

/* ---------- defaultdict ---------- */

typedef struct rt_ddict_obj {
    rt_pobj base;
    rt_val default_factory;
} rt_ddict_obj;

static rt_ddict_obj *dd_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_nc__collections_defaultdict))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'collections.defaultdict' object", meth);
    return (rt_ddict_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val dd_init(rt_val *a, int64_t n)
{
    /* Called through rt_sig: a[0]=self, a[1]=pos args tuple, a[2]=kwargs dict. */
    (void)n;
    rt_ddict_obj *d = dd_self(a, 1, "__init__");
    d->base.payload = rt_val_dict(rt_dict_new());
    d->default_factory = rt_val_none();
    rt_tuple *pos = rt_val_tuple_ptr(a[1]);
    int64_t start = 0;
    if (pos->len >= 1) {
        rt_val f = pos->items[0];
        if (!rt_val_is_none(f) && !rt_val_truthy(rt_f3_callable(&f, 1)))
            rt_fail("TypeError", "first argument must be callable or None");
        d->default_factory = f;
        start = 1;
    }
    if (pos->len - start > 1) rt_fail_fmt("TypeError", "dict expected at most 1 argument, got %lld", (long long)(pos->len - start));
    if (pos->len - start == 1) {
        rt_val src = pos->items[start];
        if (rt_val_is_dict(src)) {
            rt_dict_update_map(rt_val_dict_ptr(d->base.payload), src);
        } else {
            rt_iter it = rt_val_iter(src);
            rt_val item;
            while (rt_iter_next(&it, &item)) {
                rt_val k = rt_val_getitem(item, rt_val_int(0));
                rt_val v = rt_val_getitem(item, rt_val_int(1));
                rt_dict_set(rt_val_dict_ptr(d->base.payload), k, v);
            }
        }
    }
    if (rt_val_is_dict(a[2]) && rt_val_dict_ptr(a[2])->len > 0) rt_dict_update_map(rt_val_dict_ptr(d->base.payload), a[2]);
    return rt_val_none();
}

static rt_val dd_missing(rt_val *a, int64_t n)
{
    rt_ddict_obj *d = dd_self(a, n, "__missing__");
    if (n != 2) rt_fail_fmt("TypeError", "__missing__() takes exactly one argument (%lld given)", (long long)(n - 1));
    if (rt_val_is_none(d->default_factory)) rt_raise_val(exc_new_instance(&rt_exc_KeyError, &a[1], 1));
    rt_val val = rt_val_call(d->default_factory, NULL, 0);
    rt_dict_set(rt_val_dict_ptr(d->base.payload), a[1], val);
    return val;
}

static rt_val dd_copy(rt_val *a, int64_t n)
{
    rt_ddict_obj *d = dd_self(a, n, "copy");
    if (n != 1) rt_fail_fmt("TypeError", "copy() takes no arguments (%lld given)", (long long)(n - 1));
    rt_ddict_obj *c = (rt_ddict_obj *)rt_obj_new(d->base.hdr.cls, d->base.hdr.cls->size);
    rt_dict *nd = rt_dict_new();
    rt_dict_update_map(nd, d->base.payload);
    c->base.payload = rt_val_dict(nd);
    c->default_factory = d->default_factory;
    return rt_val_obj(&c->base.hdr);
}

static rt_val dd_repr(rt_val *a, int64_t n)
{
    rt_ddict_obj *d = dd_self(a, n, "__repr__");
    size_t mark = g_sb.len;
    sb_puts("defaultdict(");
    rt_str fr = rt_val_repr(d->default_factory);
    sb_put(fr.p, (size_t)fr.len);
    sb_puts(", ");
    rt_str dr = rt_val_repr(d->base.payload);
    sb_put(dr.p, (size_t)dr.len);
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

static rt_val dd_factory_get(rt_val *a, int64_t n) { return dd_self(a, n, "default_factory")->default_factory; }
static rt_val dd_factory_set(rt_val *a, int64_t n)
{
    rt_ddict_obj *d = dd_self(a, n, "default_factory");
    if (!rt_val_is_none(a[1]) && !rt_val_truthy(rt_f3_callable(&a[1], 1)))
        rt_fail("TypeError", "first argument must be callable or None");
    d->default_factory = a[1];
    return rt_val_none();
}

/* ---------- _count_elements & _tuplegetter ---------- */

static rt_val col_count_elements(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "_count_elements() takes exactly 2 arguments (%lld given)", (long long)n);
    rt_val mapping = a[0];
    rt_iter it = rt_val_iter(a[1]);
    rt_val elem;
    if (rt_val_is_dict(mapping)) {
        rt_dict *d = rt_val_dict_ptr(mapping);
        while (rt_iter_next(&it, &elem)) {
            rt_val cur;
            if (rt_dict_lookup(d, elem, &cur)) rt_dict_set(d, elem, rt_val_add(cur, rt_val_int(1)));
            else rt_dict_set(d, elem, rt_val_int(1));
        }
        return rt_val_none();
    }
    rt_val get_fn = rt_val_getattr(mapping, rt_name_c("get"));
    while (rt_iter_next(&it, &elem)) {
        rt_val gargs[2] = { elem, rt_val_int(0) };
        rt_val cur = rt_val_call(get_fn, gargs, 2);
        rt_val_setitem(mapping, elem, rt_val_add(cur, rt_val_int(1)));
    }
    return rt_val_none();
}

typedef struct rt_tg_obj {
    rt_obj hdr;
    int64_t index;
    rt_val doc;
} rt_tg_obj;

static rt_val tg_init(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "_tuplegetter() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    rt_tg_obj *t = (rt_tg_obj *)rt_val_obj_ptr(a[0]);
    t->index = tm_int_arg(a[1]);
    t->doc = a[2];
    nm_set(&t->hdr, "__doc__", a[2]);
    return rt_val_none();
}

static rt_val tg_get(rt_val *a, int64_t n)
{
    rt_tg_obj *t = (rt_tg_obj *)rt_val_obj_ptr(a[0]);
    if (n < 2 || rt_val_is_none(a[1])) return a[0];
    return rt_val_getitem(a[1], rt_val_int(t->index));
}

/* ---------- class descriptors ---------- */

static const char *const dq_init_pnames[] = { "self", "iterable", "maxlen" };
static rt_val dq_init_defaults[2];
static rt_func dqf_init = { .fn = dq_init, .name = "deque.__init__", .nparams = 3, .ndefaults = 2, .defaults = dq_init_defaults, .pnames = dq_init_pnames };
SYS_FUNC(dqf_append, dq_append, "deque.append");
SYS_FUNC(dqf_appendleft, dq_appendleft, "deque.appendleft");
SYS_FUNC(dqf_pop, dq_pop, "deque.pop");
SYS_FUNC(dqf_popleft, dq_popleft, "deque.popleft");
SYS_FUNC(dqf_extend, dq_extend, "deque.extend");
SYS_FUNC(dqf_extendleft, dq_extendleft, "deque.extendleft");
SYS_FUNC(dqf_rotate, dq_rotate, "deque.rotate");
SYS_FUNC(dqf_clear, dq_clear, "deque.clear");
SYS_FUNC(dqf_copy, dq_copy, "deque.copy");
SYS_FUNC(dqf_count, dq_count, "deque.count");
SYS_FUNC(dqf_index, dq_index, "deque.index");
SYS_FUNC(dqf_insert, dq_insert, "deque.insert");
SYS_FUNC(dqf_remove, dq_remove, "deque.remove");
SYS_FUNC(dqf_reverse, dq_reverse, "deque.reverse");
SYS_FUNC(dqf_len, dq_len, "deque.__len__");
SYS_FUNC(dqf_bool, dq_bool, "deque.__bool__");
SYS_FUNC(dqf_getitem, dq_getitem, "deque.__getitem__");
SYS_FUNC(dqf_setitem, dq_setitem, "deque.__setitem__");
SYS_FUNC(dqf_delitem, dq_delitem, "deque.__delitem__");
SYS_FUNC(dqf_iter, dq_iter, "deque.__iter__");
SYS_FUNC(dqf_reversed, dq_reversed, "deque.__reversed__");
SYS_FUNC(dqf_contains, dq_contains, "deque.__contains__");
SYS_FUNC(dqf_eq, dq_eq, "deque.__eq__");
SYS_FUNC(dqf_ne, dq_ne, "deque.__ne__");
SYS_FUNC(dqf_lt, dq_lt, "deque.__lt__");
SYS_FUNC(dqf_le, dq_le, "deque.__le__");
SYS_FUNC(dqf_gt, dq_gt, "deque.__gt__");
SYS_FUNC(dqf_ge, dq_ge, "deque.__ge__");
SYS_FUNC(dqf_add, dq_add, "deque.__add__");
SYS_FUNC(dqf_mul, dq_mul, "deque.__mul__");
SYS_FUNC(dqf_repr, dq_repr, "deque.__repr__");
SYS_FUNC(dqf_maxlen, dq_maxlen_get, "deque.maxlen");

static rt_slot dq_slots[] = {
    IOS("__init__", dqf_init), IOS("append", dqf_append), IOS("appendleft", dqf_appendleft),
    IOS("pop", dqf_pop), IOS("popleft", dqf_popleft), IOS("extend", dqf_extend), IOS("extendleft", dqf_extendleft),
    IOS("rotate", dqf_rotate), IOS("clear", dqf_clear), IOS("copy", dqf_copy), IOS("count", dqf_count),
    IOS("index", dqf_index), IOS("insert", dqf_insert), IOS("remove", dqf_remove), IOS("reverse", dqf_reverse),
    IOS("__len__", dqf_len), IOS("__bool__", dqf_bool), IOS("__getitem__", dqf_getitem), IOS("__setitem__", dqf_setitem),
    IOS("__delitem__", dqf_delitem), IOS("__iter__", dqf_iter), IOS("__reversed__", dqf_reversed), IOS("__contains__", dqf_contains),
    IOS("__eq__", dqf_eq), IOS("__ne__", dqf_ne), IOS("__lt__", dqf_lt), IOS("__le__", dqf_le), IOS("__gt__", dqf_gt), IOS("__ge__", dqf_ge),
    IOS("__add__", dqf_add), IOS("__mul__", dqf_mul), IOS("__rmul__", dqf_mul), IOS("__repr__", dqf_repr),
};

rt_class rt_nc__collections_deque = {
    .name = "deque",
    .slots = dq_slots,
    .nslots = (int32_t)(sizeof dq_slots / sizeof dq_slots[0]),
    .size = sizeof(rt_deque_obj),
};

static const char *const dd_init_pnames[] = { "self" };
static const rt_sig dd_init_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1 };
static rt_func ddf_init = { .fn = dd_init, .name = "defaultdict.__init__", .nparams = 1, .ndefaults = 0, .defaults = NULL, .pnames = dd_init_pnames, .sig = &dd_init_sig };
SYS_FUNC(ddf_missing, dd_missing, "defaultdict.__missing__");
SYS_FUNC(ddf_copy, dd_copy, "defaultdict.copy");
SYS_FUNC(ddf_repr, dd_repr, "defaultdict.__repr__");
SYS_FUNC(ddf_fget, dd_factory_get, "defaultdict.default_factory");
SYS_FUNC(ddf_fset, dd_factory_set, "defaultdict.default_factory");

static rt_slot dd_slots[] = {
    IOS("__init__", ddf_init), IOS("__missing__", ddf_missing), IOS("copy", ddf_copy), IOS("__repr__", ddf_repr),
};
static rt_class *dd_bases[1] = { &rt_type_dict };

rt_class rt_nc__collections_defaultdict = {
    .name = "defaultdict",
    .slots = dd_slots,
    .nslots = (int32_t)(sizeof dd_slots / sizeof dd_slots[0]),
    .size = sizeof(rt_ddict_obj),
    .bases = dd_bases,
    .nbases = 1,
};

SYS_FUNC(tgf_init, tg_init, "_tuplegetter.__init__");
SYS_FUNC(tgf_get, tg_get, "_tuplegetter.__get__");
static rt_slot tg_slots[] = { IOS("__init__", tgf_init), IOS("__get__", tgf_get) };
static rt_class col_tg_class = { .name = "_tuplegetter", .slots = tg_slots, .nslots = 2, .size = sizeof(rt_tg_obj) };

SYS_FUNC(colf_count, col_count_elements, "_count_elements");

static void col_init_classes(void)
{
    if (col_classes_ready) return;
    col_classes_ready = 1;
    rt_cls_enable();
    dq_init_defaults[0] = rt_val_none();
    dq_init_defaults[0] = rt_val_dummy();
    dq_init_defaults[1] = rt_val_none();
    rt_class_init(&rt_nc__collections_deque);
    rt_class_init(&rt_nc__collections_defaultdict);
    rt_class_init(&col_tg_class);
    io_set_prop(&rt_nc__collections_deque, "maxlen", &dqf_maxlen);
    rt_val df_prop = rt_property_new(sys_func_val(&ddf_fget), sys_func_val(&ddf_fset), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&rt_nc__collections_defaultdict.extra, rt_name_c("default_factory"), df_prop);
}

static void nm_build__collections(rt_obj *m)
{
    col_init_classes();
    nm_set(m, "deque", rt_val_class(&rt_nc__collections_deque));
    nm_set(m, "defaultdict", rt_val_class(&rt_nc__collections_defaultdict));
    nm_set(m, "_count_elements", sys_func_val(&colf_count));
    nm_set(m, "_tuplegetter", rt_val_class(&col_tg_class));
}

void rt_reg_mod__collections(void) { rt_native_register("_collections", nm_build__collections); }
