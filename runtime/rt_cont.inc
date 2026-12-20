/* canopy runtime, part 3: list, tuple, dict, iterators. Included by rt.c after rt_str.inc. */

/* ---------- list ---------- */

rt_list *rt_list_new_cap(int64_t cap)
{
    rt_list *l = rt_alloc_kind(sizeof *l, RT_GCK_LIST);
    l->len = 0;
    l->cap = cap > 0 ? cap : 0;
    if (l->cap > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    if (l->cap > 0) {
        l->kind = RT_LIST_VAL;
        l->u.v = rt_alloc_kind((size_t)l->cap * sizeof(rt_val), RT_GCK_VALS);
        rt_gc_wb_small(l);
    } else {
        l->kind = RT_LIST_EMPTY;
        l->u.v = NULL;
    }
    return l;
}

rt_list *rt_list_new_int_cap(int64_t cap)
{
    rt_list *l = rt_alloc_kind(sizeof *l, RT_GCK_LIST);
    l->len = 0;
    l->cap = cap > 0 ? cap : 0;
    if (l->cap > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    if (l->cap > 0) {
        l->kind = RT_LIST_INT;
        l->u.i = rt_alloc_atomic((size_t)l->cap * sizeof(rt_int));
        rt_gc_wb_small(l);
    } else {
        l->kind = RT_LIST_EMPTY;
        l->u.v = NULL;
    }
    return l;
}

rt_list *rt_list_new(void) { return rt_list_new_cap(0); }

void rt_list_box(rt_list *l)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (l->kind == RT_LIST_VAL) { if (mt) rt_obj_unlock(l); return; }
    int64_t n = l->len, cap = l->cap;
    rt_val *nv = cap ? rt_alloc_kind((size_t)cap * sizeof(rt_val), RT_GCK_VALS) : NULL;
    if (l->kind == RT_LIST_INT) {
        const rt_int *src = l->u.i;
        for (int64_t k = 0; k < n; k++) nv[k] = rt_val_int(src[k]);
    }
    l->u.v = nv;
    l->kind = RT_LIST_VAL;
    rt_gc_wb_small(l);
    if (mt) rt_obj_unlock(l);
}

static void list_reserve_int(rt_list *l, int64_t need)
{
    if (l->kind == RT_LIST_INT && need <= l->cap) return;
    if (need > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    int64_t nc = l->cap < 4 ? 4 : l->cap + l->cap / 2 + 1;
    if (nc < need) nc = need;
    rt_int *ni = rt_alloc_atomic((size_t)nc * sizeof(rt_int));
    if (l->kind == RT_LIST_INT && l->len > 0) memcpy(ni, l->u.i, (size_t)l->len * sizeof(rt_int));
    l->u.i = ni;
    l->cap = nc;
    l->kind = RT_LIST_INT;
    rt_gc_wb_small(l);
}

static void list_reserve_val(rt_list *l, int64_t need)
{
    if (l->kind != RT_LIST_VAL) rt_list_box(l);
    if (need <= l->cap) return;
    if (need > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    int64_t nc = l->cap < 4 ? 4 : l->cap + l->cap / 2 + 1;
    if (nc < need) nc = need;
    rt_val *ni = rt_alloc_kind((size_t)nc * sizeof(rt_val), RT_GCK_VALS);
    if (l->len > 0) memcpy(ni, l->u.v, (size_t)l->len * sizeof(rt_val));
    l->u.v = ni;
    l->cap = nc;
    rt_gc_wb_small(l);
}

rt_list *rt_list_from(int64_t n, const rt_val *items)
{
    if (n <= 0) return rt_list_new();
    bool all_int = true;
    for (int64_t k = 0; k < n; k++) {
        if (!rt_val_is_int(items[k])) { all_int = false; break; }
    }
    if (all_int) {
        rt_list *l = rt_list_new_int_cap(n);
        for (int64_t k = 0; k < n; k++) l->u.i[k] = rt_val_i48(items[k]);
        l->len = n;
        return l;
    }
    rt_list *l = rt_list_new_cap(n);
    memcpy(l->u.v, items, (size_t)n * sizeof(rt_val));
    l->len = n;
    return l;
}

rt_list *rt_list_from_i64(int64_t n, const rt_int *items)
{
    if (n <= 0) return rt_list_new();
    rt_list *l = rt_list_new_int_cap(n);
    memcpy(l->u.i, items, (size_t)n * sizeof(rt_int));
    l->len = n;
    return l;
}

rt_list *rt_list_from_sbox(const rt_str_box *sbox, const uint32_t *idx, int64_t n)
{
    if (n <= 0) return rt_list_new();
    rt_list *l = rt_list_new_cap(n);
    for (int64_t k = 0; k < n; k++) l->u.v[k] = rt_val_str_box(&sbox[idx[k]]);
    l->len = n;
    return l;
}

rt_list *rt_list_copy(const rt_list *l)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (l->len <= 0) { if (mt) rt_obj_unlock(l); return rt_list_new(); }
    if (l->kind == RT_LIST_INT) {
        rt_list *r = rt_list_new_int_cap(l->len);
        memcpy(r->u.i, l->u.i, (size_t)l->len * sizeof(rt_int));
        r->len = l->len;
        if (mt) rt_obj_unlock(l);
        return r;
    }
    rt_list *r = rt_list_new_cap(l->len);
    memcpy(r->u.v, l->u.v, (size_t)l->len * sizeof(rt_val));
    r->len = l->len;
    if (mt) rt_obj_unlock(l);
    return r;
}

void rt_list_append_slow(rt_list *l, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    rt_int iv;
    if (l->kind == RT_LIST_EMPTY) {
        if (rt_val_is_int(v)) { list_reserve_int(l, 1); l->u.i[l->len++] = rt_val_i48(v); if (mt) rt_obj_unlock(l); return; }
        if (rt_val_is_big(v) && rt_big_to_i64(v, &iv)) { list_reserve_int(l, 1); l->u.i[l->len++] = iv; if (mt) rt_obj_unlock(l); return; }
        list_reserve_val(l, 1);
        rt_val *dst = &l->u.v[l->len++];
        *dst = v;
        rt_gc_wb_buf_val(l->u.v, (size_t)l->cap * sizeof(rt_val), dst, v);
        if (mt) rt_obj_unlock(l);
        return;
    }
    if (l->kind == RT_LIST_INT) {
        if (rt_val_is_int(v)) { list_reserve_int(l, l->len + 1); l->u.i[l->len++] = rt_val_i48(v); if (mt) rt_obj_unlock(l); return; }
        if (rt_val_is_big(v) && rt_big_to_i64(v, &iv)) { list_reserve_int(l, l->len + 1); l->u.i[l->len++] = iv; if (mt) rt_obj_unlock(l); return; }
        rt_list_box(l);
    }
    if (l->len == l->cap) list_reserve_val(l, l->len + 1);
    rt_val *dst = &l->u.v[l->len++];
    *dst = v;
    rt_gc_wb_buf_val(l->u.v, (size_t)l->cap * sizeof(rt_val), dst, v);
    if (mt) rt_obj_unlock(l);
}

rt_val rt_list_get_slow(rt_list *l, rt_int i)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (!index_ok(&i, l->len)) rt_fail("IndexError", "list index out of range");
    rt_val r = rt_list_item(l, i);
    if (mt) rt_obj_unlock(l);
    return r;
}

void rt_list_set_slow(rt_list *l, rt_int i, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (!index_ok(&i, l->len)) rt_fail("IndexError", "list assignment index out of range");
    if (l->kind == RT_LIST_INT) {
        rt_int iv;
        if (rt_val_is_int(v)) { l->u.i[i] = rt_val_i48(v); if (mt) rt_obj_unlock(l); return; }
        if (rt_val_is_big(v) && rt_big_to_i64(v, &iv)) { l->u.i[i] = iv; if (mt) rt_obj_unlock(l); return; }
        rt_list_box(l);
    }
    l->u.v[i] = v;
    rt_gc_wb_buf_val(l->u.v, (size_t)l->cap * sizeof(rt_val), &l->u.v[i], v);
    if (mt) rt_obj_unlock(l);
}




void rt_list_delete(rt_list *l, rt_int i)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (!index_ok(&i, l->len)) rt_fail("IndexError", "list assignment index out of range");
    if (i + 1 < l->len) {
        if (l->kind == RT_LIST_INT) memmove(l->u.i + i, l->u.i + i + 1, (size_t)(l->len - i - 1) * sizeof(rt_int));
        else {
            size_t nb = (size_t)(l->len - i - 1) * sizeof(rt_val);
            memmove(l->u.v + i, l->u.v + i + 1, nb);
            rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + i, nb);
        }
    }
    l->len--;
    if (mt) rt_obj_unlock(l);
}

rt_list *rt_list_slice(rt_list *l, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    int64_t start, step;
    int64_t cnt = slice_adjust(l->len, ha, a, hb, b, hc, c, &start, &step);
    if (cnt <= 0) { if (mt) rt_obj_unlock(l); return rt_list_new(); }
    if (l->kind == RT_LIST_INT) {
        rt_list *r = rt_list_new_int_cap(cnt);
        for (int64_t k = 0; k < cnt; k++) r->u.i[k] = l->u.i[start + k * step];
        r->len = cnt;
        if (mt) rt_obj_unlock(l);
        return r;
    }
    rt_list *r = rt_list_new_cap(cnt);
    for (int64_t k = 0; k < cnt; k++) r->u.v[k] = l->u.v[start + k * step];
    r->len = cnt;
    if (mt) rt_obj_unlock(l);
    return r;
}

rt_list *rt_list_concat(rt_list *a, rt_list *b)
{
    if (rt_mt_is_active()) {
        a = rt_list_copy(a);
        b = rt_list_copy(b);
    }
    if (a->len == 0) return rt_list_copy(b);
    if (b->len == 0) return rt_list_copy(a);
    if (a->kind == RT_LIST_INT && b->kind == RT_LIST_INT) {
        rt_list *r = rt_list_new_int_cap(a->len + b->len);
        memcpy(r->u.i, a->u.i, (size_t)a->len * sizeof(rt_int));
        memcpy(r->u.i + a->len, b->u.i, (size_t)b->len * sizeof(rt_int));
        r->len = a->len + b->len;
        return r;
    }
    rt_list *r = rt_list_new_cap(a->len + b->len);
    if (a->kind == RT_LIST_INT) {
        for (int64_t k = 0; k < a->len; k++) r->u.v[k] = rt_val_int(a->u.i[k]);
    } else {
        memcpy(r->u.v, a->u.v, (size_t)a->len * sizeof(rt_val));
    }
    if (b->kind == RT_LIST_INT) {
        for (int64_t k = 0; k < b->len; k++) r->u.v[a->len + k] = rt_val_int(b->u.i[k]);
    } else {
        memcpy(r->u.v + a->len, b->u.v, (size_t)b->len * sizeof(rt_val));
    }
    r->len = a->len + b->len;
    return r;
}

static void repeat_into(rt_val *dst, const rt_val *src, int64_t len, int64_t n)
{
    for (int64_t k = 0; k < n; k++) memcpy(dst + k * len, src, (size_t)len * sizeof(rt_val));
}

rt_list *rt_list_repeat(rt_list *l, rt_int n)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    if (n <= 0 || l->len == 0) { if (mt) rt_obj_unlock(l); return rt_list_new(); }
    int64_t total;
    if ((uint64_t)n > (uint64_t)RT_MAX_ELEMS / (uint64_t)l->len) rt_fail("MemoryError", "");   /* l->len * n > RT_MAX_ELEMS (n > 1 and len > 0 here) */
    total = l->len * n;
    if (l->kind == RT_LIST_INT) {
        rt_list *r = rt_list_new_int_cap(total);
        if (l->len == 1) {
            rt_int v = l->u.i[0];
            for (int64_t k = 0; k < total; k++) r->u.i[k] = v;
        } else {
            for (int64_t k = 0; k < n; k++) memcpy(r->u.i + k * l->len, l->u.i, (size_t)l->len * sizeof(rt_int));
        }
        r->len = total;
        if (mt) rt_obj_unlock(l);
        return r;
    }
    rt_list *r = rt_list_new_cap(total);
    repeat_into(r->u.v, l->u.v, l->len, n);
    r->len = total;
    if (mt) rt_obj_unlock(l);
    return r;
}

void rt_list_extend(rt_list *l, rt_val iterable)
{
    list_hint_check(iterable);
    if (rt_val_is_list(iterable)) {
        rt_list *s = rt_val_list_ptr(iterable);
        bool mt = rt_mt_is_active();
        if (mt && s != l) s = rt_list_copy(s);
        if (mt) rt_obj_lock(l);
        int64_t n = s->len;
        if (n == 0) { if (mt) rt_obj_unlock(l); return; }
        if ((l->kind == RT_LIST_EMPTY || l->kind == RT_LIST_INT) && s->kind == RT_LIST_INT) {
            list_reserve_int(l, l->len + n);              /* l.extend(l): read source after reserve, n is old len */
            memmove(l->u.i + l->len, s->u.i, (size_t)n * sizeof(rt_int));
            l->len += n;
            if (mt) rt_obj_unlock(l);
            return;
        }
        list_reserve_val(l, l->len + n);                  /* boxes l if needed; if s == l both are now RT_LIST_VAL */
        if (s->kind == RT_LIST_INT) {
            for (int64_t k = 0; k < n; k++) l->u.v[l->len + k] = rt_val_int(s->u.i[k]);
        } else {
            size_t nb = (size_t)n * sizeof(rt_val);
            memmove(l->u.v + l->len, s->u.v, nb);
            rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + l->len, nb);
        }
        l->len += n;
        if (mt) rt_obj_unlock(l);
        return;
    }
    if (rt_val_is_tuple(iterable)) {
        rt_tuple *t = rt_val_tuple_ptr(iterable);
        int64_t n = t->len;
        if (n == 0) return;
        bool mt = rt_mt_is_active();
        if (mt) rt_obj_lock(l);
        if (l->kind == RT_LIST_EMPTY || l->kind == RT_LIST_INT) {
            bool all_int = true;
            for (int64_t k = 0; k < n; k++) if (!rt_val_is_int(t->items[k])) { all_int = false; break; }
            if (all_int) {
                list_reserve_int(l, l->len + n);
                for (int64_t k = 0; k < n; k++) l->u.i[l->len + k] = rt_val_i48(t->items[k]);
                l->len += n;
                if (mt) rt_obj_unlock(l);
                return;
            }
        }
        list_reserve_val(l, l->len + n);
        size_t nb = (size_t)n * sizeof(rt_val);
        memcpy(l->u.v + l->len, t->items, nb);
        rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + l->len, nb);
        l->len += n;
        if (mt) rt_obj_unlock(l);
        return;
    }
    rt_iter it = rt_val_iter(iterable);
    rt_val v;
    while (rt_iter_next(&it, &v)) rt_list_append(l, v);
}

/* l[start:stop] = src's items, for 0 <= start <= stop <= len; src is a private list (CPython's list_ass_slice) */
void rt_list_splice(rt_list *l, int64_t start, int64_t stop, rt_list *src)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    int64_t n = src->len, d = n - (stop - start);
    if ((l->kind == RT_LIST_EMPTY || l->kind == RT_LIST_INT) && (src->kind == RT_LIST_EMPTY || src->kind == RT_LIST_INT)) {
        if (n == 0 && d == 0) { if (mt) rt_obj_unlock(l); return; }
        if (d > 0) list_reserve_int(l, l->len + d);
        if (d != 0 && l->len > stop) memmove(l->u.i + stop + d, l->u.i + stop, (size_t)(l->len - stop) * sizeof(rt_int));
        if (n > 0) memcpy(l->u.i + start, src->u.i, (size_t)n * sizeof(rt_int));
        l->len += d;
        if (mt) rt_obj_unlock(l);
        return;
    }
    if (l->kind != RT_LIST_VAL) rt_list_box(l);
    if (d > 0) list_reserve_val(l, l->len + d);
    if (d != 0 && l->len > stop) memmove(l->u.v + stop + d, l->u.v + stop, (size_t)(l->len - stop) * sizeof(rt_val));
    for (int64_t k = 0; k < n; k++) l->u.v[start + k] = rt_list_item(src, k);
    l->len += d;
    if (l->len > start) rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + start, (size_t)(l->len - start) * sizeof(rt_val));
    if (mt) rt_obj_unlock(l);
}

/* del l[start], l[start + step], ... (cnt items, all inside the list; step may be negative) */
void rt_list_delslice(rt_list *l, int64_t start, int64_t step, int64_t cnt)
{
    if (cnt <= 0) return;
    if (step < 0) {
        start += (cnt - 1) * step;
        step = -step;
    }
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    int64_t w = start;
    if (l->kind == RT_LIST_INT) {
        for (int64_t k = 0; k < cnt; k++) {
            int64_t cur = start + k * step;
            int64_t next = k + 1 < cnt ? cur + step : l->len;
            for (int64_t j = cur + 1; j < next; j++) l->u.i[w++] = l->u.i[j];
        }
    } else {
        for (int64_t k = 0; k < cnt; k++) {
            int64_t cur = start + k * step;
            int64_t next = k + 1 < cnt ? cur + step : l->len;
            for (int64_t j = cur + 1; j < next; j++) l->u.v[w++] = l->u.v[j];
        }
        if (w > start) rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + start, (size_t)(w - start) * sizeof(rt_val));
    }
    l->len -= cnt;
    if (mt) rt_obj_unlock(l);
}

rt_bool rt_list_contains(rt_list *l, rt_val x)
{
    if (rt_mt_is_active()) {
        rt_list *snap = rt_list_copy(l);
        if (snap->kind == RT_LIST_INT && (rt_val_is_int(x) || rt_val_is_bool(x))) {
            rt_int t = rt_val_i48(x);
            for (int64_t i = 0; i < snap->len; i++) if (snap->u.i[i] == t) return true;
            return false;
        }
        for (int64_t i = 0; i < snap->len; i++) if (rt_val_eq(rt_list_item(snap, i), x)) return true;
        return false;
    }
    if (l->kind == RT_LIST_INT && (rt_val_is_int(x) || rt_val_is_bool(x))) {
        rt_int t = rt_val_i48(x);
        for (int64_t i = 0; i < l->len; i++) if (l->u.i[i] == t) return true;
        return false;
    }
    for (int64_t i = 0; i < l->len; i++) if (rt_val_eq(rt_list_item(l, i), x)) return true;
    return false;
}

/* ---------- tuple ---------- */

static rt_tuple *tuple_alloc_uninit(int64_t n)
{
    if (n < 0 || n > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    if (n == 0) return rt_tuple_empty();
    size_t sz = sizeof(rt_tuple) + (size_t)n * sizeof(rt_val);
    rt_tuple *t = sz <= 128u ? rt_alloc_kind_uninit(sz, RT_GCK_TUPLE) : rt_alloc_kind(sz, RT_GCK_TUPLE);
    t->len = n;
    t->py_hash = -1;
    return t;
}

rt_tuple *rt_tuple_new(int64_t n)
{
    if (n < 0 || n > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    if (n == 0) return rt_tuple_empty();
    /* External callers may allocate while populating t->items[], so keep rt_tuple_new conservative. */
    rt_tuple *t = rt_alloc(sizeof(rt_tuple) + (size_t)n * sizeof(rt_val));
    t->len = n;
    t->py_hash = -1;
    for (int64_t i = 0; i < n; i++) t->items[i] = rt_val_none();
    return t;
}

rt_tuple *rt_tuple_new_exact(int64_t n)
{
    if (n < 0 || n > RT_MAX_ELEMS) rt_fail("MemoryError", "");
    if (n == 0) return rt_tuple_empty();
    rt_tuple *t = rt_alloc_kind(sizeof(rt_tuple) + (size_t)n * sizeof(rt_val), RT_GCK_TUPLE);
    t->len = n;
    t->py_hash = -1;
    for (int64_t i = 0; i < n; i++) t->items[i] = rt_val_none();
    return t;
}

rt_tuple *rt_tuple_from(int64_t n, const rt_val *items)
{
    rt_tuple *t = tuple_alloc_uninit(n);
    if (n > 0) memcpy(t->items, items, (size_t)n * sizeof(rt_val));
    return t;
}

rt_tuple *rt_tuple_from_sbox(const rt_str_box *sbox, const uint32_t *idx, int64_t n)
{
    if (n <= 0) return rt_tuple_empty();
    rt_tuple *t = tuple_alloc_uninit(n);
    for (int64_t k = 0; k < n; k++) t->items[k] = rt_val_str_box(&sbox[idx[k]]);
    return t;
}

rt_tuple *rt_tuple_from_list(const rt_list *l)
{
    if (l->len <= 0) return rt_tuple_empty();
    rt_tuple *t = tuple_alloc_uninit(l->len);
    if (l->kind == RT_LIST_INT) {
        for (int64_t k = 0; k < l->len; k++) t->items[k] = rt_val_int(l->u.i[k]);
    } else {
        memcpy(t->items, l->u.v, (size_t)l->len * sizeof(rt_val));
    }
    return t;
}

static rt_tuple *rt_empty_tuple;

rt_tuple *rt_tuple_empty(void)
{
    if (!rt_empty_tuple) {
        bool mt = rt_mt_is_active();
        if (mt) rt_lock_acquire(&rt_name_lock);
        if (!rt_empty_tuple) {
            rt_tuple *t = rt_alloc_kind(sizeof(rt_tuple), RT_GCK_TUPLE);
            t->len = 0;
            t->py_hash = -1;
            rt_gc_add_root(&rt_empty_tuple, sizeof rt_empty_tuple);
            rt_empty_tuple = t;
        }
        if (mt) rt_lock_release(&rt_name_lock);
    }
    return rt_empty_tuple;
}

rt_val rt_tuple_get(rt_tuple *t, rt_int i)
{
    if (!index_ok(&i, t->len)) rt_fail("IndexError", "tuple index out of range");
    return t->items[i];
}

rt_tuple *rt_tuple_slice(rt_tuple *t, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c)
{
    int64_t start, step;
    int64_t cnt = slice_adjust(t->len, ha, a, hb, b, hc, c, &start, &step);
    rt_tuple *r = tuple_alloc_uninit(cnt > 0 ? cnt : 0);
    for (int64_t k = 0; k < cnt; k++) r->items[k] = t->items[start + k * step];
    return r;
}

rt_tuple *rt_tuple_concat(rt_tuple *a, rt_tuple *b)
{
    rt_tuple *r = tuple_alloc_uninit(a->len + b->len);
    if (a->len) memcpy(r->items, a->items, (size_t)a->len * sizeof(rt_val));
    if (b->len) memcpy(r->items + a->len, b->items, (size_t)b->len * sizeof(rt_val));
    return r;
}

rt_tuple *rt_tuple_repeat(rt_tuple *t, rt_int n)
{
    if (n <= 0 || t->len == 0) return rt_tuple_empty();
    int64_t total;
    if ((uint64_t)n > (uint64_t)RT_MAX_ELEMS / (uint64_t)t->len) rt_fail("MemoryError", "");   /* t->len * n > RT_MAX_ELEMS */
    total = t->len * n;
    rt_tuple *r = tuple_alloc_uninit(total);
    repeat_into(r->items, t->items, t->len, n);
    return r;
}

rt_bool rt_tuple_contains(rt_tuple *t, rt_val x)
{
    for (int64_t i = 0; i < t->len; i++) if (rt_val_eq(t->items[i], x)) return true;
    return false;
}

/* ---------- hashing (consistent with equality: 1 == 1.0 == True) ---------- */

int64_t mix64(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (int64_t)x;
}

uint64_t val_ident(rt_val v)                           /* the identity payload of a value: NaN-boxed 64-bit representation */
{
    return v.bits;
}

int64_t val_hash(rt_val v, const char **bad)          /* *bad = type name of an unhashable (sub)object */
{
    switch (rt_val_tag(v)) {
    case RT_T_INT: case RT_T_BOOL: return mix64((uint64_t)rt_val_i48(v));
    case RT_T_BIG: return mix64((uint64_t)rt_big_hash(v));
    case RT_T_FLOAT: {
        double f = rt_val_flt(v);
        if (f == floor(f) && f >= (double)RT_INT48_MIN && f <= (double)RT_INT48_MAX) return mix64((uint64_t)(int64_t)f);
        if (f == floor(f) && isfinite(f)) return mix64((uint64_t)float_py_hash(f));   /* equals a big int: it must hash like one */
        uint64_t u;
        memcpy(&u, &f, sizeof u);
        return mix64(u ^ 0x5bd1e995u);
    }
    case RT_T_COMPLEX:
        if (rt_val_complex_ptr(v)->im == 0.0) return val_hash(rt_val_float(rt_val_complex_ptr(v)->re), bad);
        return mix64((uint64_t)rt_complex_ops->py_hash(rt_val_complex_ptr(v)));
    case RT_T_NONE: return 0x3243F6A8885A308DLL;
    case RT_T_STR: return mix64((uint64_t)py_hash(v, bad));
    case RT_T_TUPLE: {
        int64_t ph = py_hash(v, bad);
        if (*bad) return 0;
        return mix64((uint64_t)ph);
    }
    case RT_T_OBJ: return rt_obj_hash(v, bad);
    case RT_T_PYOBJ: return rt_pybridge_ops ? mix64((uint64_t)rt_pybridge_ops->hash(v, bad)) : 0;
    case RT_T_BYTES: return mix64((uint64_t)rt_bytes_ops->hash(v));
    case RT_T_MEMVIEW:
        if (!rt_val_bytes_ptr(v)->ro) { *bad = "memoryview"; return 0; }
        return mix64((uint64_t)rt_bytes_ops->hash(v));
    case RT_T_CLASS: return mix64((uint64_t)(uintptr_t)rt_val_class_ptr(v));
    case RT_T_FUNC: return mix64((uint64_t)(uintptr_t)rt_val_func_ptr(v));
    case RT_T_SET:
        if (!rt_val_set_ptr(v)->frozen) { *bad = tag_name(v); return 0; }
        return mix64((uint64_t)rt_set_ops->frozen_hash(rt_val_set_ptr(v)));
    case RT_T_BOUND: return mix64(val_ident(rt_val_bound_ptr(v)->self) * 31 + val_ident(rt_val_bound_ptr(v)->fn));
    case RT_T_RANGE: {
        const rt_range *r = rt_val_range_ptr(v);
        if (r->big) {                                           /* the true length, start and step, so that equal ranges hash alike */
            rt_pint st, sp, stp;
            range_bounds(r, &st, &sp, &stp);
            rt_pint len = range_len_pint(r);
            return mix64(pint_hash64(len) * 31 + (rt_itruth(len) ? pint_hash64(st) : 0) * 17 + (rt_igt(len, rt_pi(1)) ? pint_hash64(stp) : 0));
        }
        return mix64((uint64_t)r->len * 31 + (r->len ? (uint64_t)r->start : 0) * 17 + (r->len > 1 ? (uint64_t)r->step : 0));
    }
    default: *bad = tag_name(v); return 0;
    }
}

int64_t rt_val_hash(rt_val v)
{
    const char *bad = NULL;
    int64_t h = val_hash(v, &bad);
    if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
    return h;
}

static int64_t dict_key_hash(rt_val key)
{
    const char *bad = NULL;
    int64_t h = py_hash(key, &bad);
    if (bad) rt_fail_fmt("TypeError", "cannot use '%s' as a dict key (unhashable type: '%s')", tag_name(key), bad);
    return mix64((uint64_t)h);
}

/* ---------- dict: dense entries (insertion order) + open addressing index, like CPython 3.7+ ---------- */

static void dict_alloc(rt_dict *d, int64_t sz)           /* sz: power of two >= 8; len is kept by the caller */
{
    if (sz > ((int64_t)1 << 30)) rt_fail("MemoryError", "");
    int64_t cap = sz * 2 / 3;
    rt_dict_entry *ent = rt_alloc_kind((size_t)cap * sizeof(rt_dict_entry), RT_GCK_DICT_ENT);
    int32_t *idx = rt_alloc_atomic((size_t)sz * sizeof(int32_t));
    memset(idx, 0xFF, (size_t)sz * sizeof(int32_t));           /* -1: empty */
    d->mask = sz - 1;
    d->cap = cap;
    d->ent = ent;
    d->idx = idx;
    d->nent = 0;
    rt_gc_wb_small(d);
}

rt_dict *rt_dict_new_cap(int64_t n)
{
    rt_dict *d = rt_alloc_kind(sizeof *d, RT_GCK_DICT);
    if (n <= 0) return d;
    int64_t sz = 8;
    while (sz * 2 / 3 < n) sz <<= 1;
    dict_alloc(d, sz);
    return d;
}

rt_dict *rt_dict_new(void) { return rt_dict_new_cap(0); }

rt_dict *rt_dict_from_sbox_pairs(const rt_str_box *sbox, const uint32_t *idx, int64_t npairs)
{
    rt_dict *d = rt_dict_new_cap(npairs);
    for (int64_t k = 0; k < npairs; k++) {
        rt_dict_set(d, rt_val_str_box(&sbox[idx[2 * k]]), rt_val_str_box(&sbox[idx[2 * k + 1]]));
    }
    return d;
}

static inline void dict_place_young(rt_dict *d, rt_val key, int64_t h, rt_val value)
{
    uint64_t perturb = (uint64_t)h, i = perturb & (uint64_t)d->mask;
    while (d->idx[i] >= 0) { perturb >>= 5; i = (i * 5 + perturb + 1) & (uint64_t)d->mask; }
    d->idx[i] = (int32_t)d->nent;
    rt_dict_entry *e = &d->ent[d->nent++];
    e->key = key; e->value = value; e->hash = h;
}

static void dict_place_raw(rt_dict *d, rt_val key, int64_t h, rt_val value)
{
    uint64_t perturb = (uint64_t)h, i = perturb & (uint64_t)d->mask;
    while (d->idx[i] >= 0) { perturb >>= 5; i = (i * 5 + perturb + 1) & (uint64_t)d->mask; }
    d->idx[i] = (int32_t)d->nent;
    rt_dict_entry *e = &d->ent[d->nent++];
    e->key = key; e->value = value; e->hash = h;
    if (rt_gc_wb_st.active && (rt_val_is_ptr(key) || rt_val_is_ptr(value))) {
        rt_gc_wb_buf(d->ent, (size_t)d->cap * sizeof(rt_dict_entry), e);
    }
}

static void dict_resize(rt_dict *d, int64_t used)
{
    int64_t sz = 8;
    while (sz < used * 3) sz <<= 1;
    rt_dict_entry *old = d->ent;
    int64_t n = d->nent;
    dict_alloc(d, sz);
    for (int64_t i = 0; i < n; i++) if (!rt_val_is_dummy(old[i].key)) dict_place_young(d, old[i].key, old[i].hash, old[i].value);
}

void dict_copy_from_exact(rt_dict *d, const rt_dict *o)
{
    if (o->len <= 0 || !o->ent) return;
    if (o->nent == o->len && o->idx) {
        size_t ent_bytes = (size_t)o->cap * sizeof(rt_dict_entry);
        size_t idx_bytes = (size_t)(o->mask + 1) * sizeof(int32_t);
        rt_dict_entry *ent = rt_alloc_kind(ent_bytes, RT_GCK_DICT_ENT);
        int32_t *idx = rt_alloc_atomic(idx_bytes);
        memcpy(ent, o->ent, (size_t)o->nent * sizeof(rt_dict_entry));
        memcpy(idx, o->idx, idx_bytes);
        d->len = o->len;
        d->nent = o->nent;
        d->cap = o->cap;
        d->mask = o->mask;
        d->ent = ent;
        d->idx = idx;
        d->keykind = o->keykind;
        rt_gc_wb_small(d);
        return;
    }
    int64_t sz = 8;
    while (sz * 2 / 3 < o->len) sz <<= 1;
    dict_alloc(d, sz);
    d->keykind = o->keykind;
    for (int64_t i = 0; i < o->nent; i++) {
        if (!rt_val_is_dummy(o->ent[i].key)) dict_place_young(d, o->ent[i].key, o->ent[i].hash, o->ent[i].value);
    }
    d->len = o->len;
}

int64_t dict_find(rt_dict *d, rt_val key, int64_t h, int64_t *pslot)   /* entry index or -1 */
{
    if (d->len == 0 || !d->idx) return -1;
    uint64_t perturb = (uint64_t)h, i = perturb & (uint64_t)d->mask;
    for (;;) {
        int32_t ix = d->idx[i];
        if (ix == -1) return -1;
        if (ix >= 0) {
            rt_dict_entry *e = &d->ent[ix];
            if (e->hash == h && rt_key_eq(e->key, key)) {
                if (pslot) *pslot = (int64_t)i;
                return ix;
            }
        }
        perturb >>= 5;
        i = (i * 5 + perturb + 1) & (uint64_t)d->mask;
    }
}

/* Prehashed dict helpers for interned rt_name keys: skips SipHash-1-3 and checks interned rt_str* pointer equality first,
 * while preserving exact CPython semantics for non-interned equal str keys and str-subclass object keys. */
static inline bool dict_entry_matches_name(const rt_dict_entry *e, const rt_name *n)
{
    if (e->hash != n->dict_hash) return false;
    if (rt_val_is_str(e->key)) {
        const rt_str *ks = rt_val_str_ptr(e->key);
        return ks == &n->s || (ks->len == n->s.len && (n->s.len == 0 || memcmp(ks->p, n->s.p, (size_t)n->s.len) == 0));
    }
    if (rt_val_is_obj(e->key)) {
        rt_val k = rt_val_str_ptr_val(&n->s);
        return rt_val_eq(e->key, k);
    }
    return false;
}

static int64_t dict_find_name(rt_dict *d, const rt_name *n, int64_t *pslot)
{
    if (d->len == 0 || !d->idx) return -1;
    int64_t h = n->dict_hash;
    uint64_t perturb = (uint64_t)h, i = perturb & (uint64_t)d->mask;
    for (;;) {
        int32_t ix = d->idx[i];
        if (ix == -1) return -1;
        if (ix >= 0) {
            rt_dict_entry *e = &d->ent[ix];
            if (dict_entry_matches_name(e, n)) {
                if (pslot) *pslot = (int64_t)i;
                return ix;
            }
        }
        perturb >>= 5;
        i = (i * 5 + perturb + 1) & (uint64_t)d->mask;
    }
}

rt_bool dict_lookup_name(rt_dict *d, const rt_name *n, rt_val *out)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int64_t ix = dict_find_name(d, n, NULL);
    if (ix < 0) { if (mt) rt_obj_unlock(d); return false; }
    *out = d->ent[ix].value;
    if (mt) rt_obj_unlock(d);
    return true;
}

void dict_set_name(rt_dict *d, const rt_name *n, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int64_t h = n->dict_hash;
    if (d->keykind == 0) d->keykind = 1;
    if (!d->ent) {
        dict_alloc(d, 8);
    } else {
        int64_t ix = dict_find_name(d, n, NULL);
        if (ix >= 0) { d->ent[ix].value = v; rt_gc_wb_buf_val(d->ent, (size_t)d->cap * sizeof(rt_dict_entry), &d->ent[ix], v); if (mt) rt_obj_unlock(d); return; }
        if (d->nent >= d->cap) dict_resize(d, d->len);
    }
    rt_val key = rt_val_str_ptr_val(&n->s);
    dict_place_raw(d, key, h, v);
    d->len++;
    if (mt) rt_obj_unlock(d);
}

rt_bool dict_delete_name(rt_dict *d, const rt_name *n)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int64_t slot = 0;
    int64_t ix = dict_find_name(d, n, &slot);
    if (ix < 0) { if (mt) rt_obj_unlock(d); return false; }
    d->idx[slot] = -2;
    d->ent[ix].key = rt_val_dummy();
    d->ent[ix].value = rt_val_none();
    d->len--;
    if (mt) rt_obj_unlock(d);
    return true;
}

rt_bool rt_dict_lookup(rt_dict *d, rt_val key, rt_val *out)
{
    int64_t h = dict_key_hash(key);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int64_t ix = dict_find(d, key, h, NULL);
    if (ix < 0) { if (mt) rt_obj_unlock(d); return false; }
    *out = d->ent[ix].value;
    if (mt) rt_obj_unlock(d);
    return true;
}

rt_bool rt_dict_has(rt_dict *d, rt_val key) { return dict_find(d, key, dict_key_hash(key), NULL) >= 0; }

static _Noreturn void key_error(rt_val key) { rt_fail_key(key); }

rt_val rt_dict_get(rt_dict *d, rt_val key)
{
    rt_val v;
    if (!rt_dict_lookup(d, key, &v)) key_error(key);
    return v;
}

void dict_set_raw(rt_dict *d, rt_val key, rt_val v)
{
    int64_t h = dict_key_hash(key);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int kk = rt_val_is_str(key) ? 1 : 2;
    if (d->keykind == 0) d->keykind = kk;
    else if (d->keykind == 1 && kk == 2) { if (d->ent) dict_resize(d, d->len); d->keykind = 2; }   /* CPython converts a str-keyed dict on the first other key, growing it to used*3 */
    if (!d->ent) {
        dict_alloc(d, 8);
    } else {
        int64_t ix = dict_find(d, key, h, NULL);
        if (ix >= 0) { d->ent[ix].value = v; rt_gc_wb_buf_val(d->ent, (size_t)d->cap * sizeof(rt_dict_entry), &d->ent[ix], v); if (mt) rt_obj_unlock(d); return; }
        if (d->nent >= d->cap) dict_resize(d, d->len);              /* CPython: GROWTH_RATE(d) = used * 3 */
    }
    dict_place_raw(d, key, h, v);
    d->len++;
    if (mt) rt_obj_unlock(d);
}

static void dict_delete_raw(rt_dict *d, rt_val key)
{
    int64_t h = dict_key_hash(key);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(d);
    int64_t slot = 0;
    int64_t ix = dict_find(d, key, h, &slot);
    if (ix < 0) key_error(key);
    d->idx[slot] = -2;                                           /* dummy: probing continues over it */
    d->ent[ix].key = rt_val_dummy();
    d->ent[ix].value = rt_val_none();
    d->len--;
    if (mt) rt_obj_unlock(d);
}

void rt_dict_set(rt_dict *d, rt_val key, rt_val v)
{
    if (d->proxy) rt_fail("TypeError", "'mappingproxy' object does not support item assignment");
    dict_set_raw(d, key, v);
}

void rt_dict_delete(rt_dict *d, rt_val key)
{
    if (d->proxy) rt_fail("TypeError", "'mappingproxy' object does not support item deletion");
    dict_delete_raw(d, key);
}

static rt_val make_view(rt_dict *d, int kind)
{
    rt_view *w = rt_alloc_kind_uninit(sizeof *w, RT_GCK_PTR0);
    w->d = d;
    w->kind = kind;
    return rt_val_view(w);
}

rt_val rt_dict_keys(rt_dict *d) { return make_view(d, RT_VIEW_KEYS); }
rt_val rt_dict_values(rt_dict *d) { return make_view(d, RT_VIEW_VALUES); }
rt_val rt_dict_items(rt_dict *d) { return make_view(d, RT_VIEW_ITEMS); }

/* ---------- range value ---------- */

rt_val rt_val_range(rt_int start, rt_int stop, rt_int step)
{
    uint64_t len = rt_range_len(start, stop, step);
    if (len > (uint64_t)INT64_MAX) return rt_val_range_lazy(rt_pi(start), rt_pi(stop), rt_pi(step));      /* range(-2**63, 2**63 - 1) has 2**64 - 1 items: a value in CPython, only len() fails */
    rt_range *r = rt_alloc(sizeof *r);
    r->start = start; r->stop = stop; r->step = step; r->big = NULL;
    r->len = len;
    return rt_val_range_ptr_val(r);
}

/* ---------- iteration ---------- */

rt_iter iter_blank(int kind)
{
    rt_iter it;
    memset(&it, 0, sizeof it);
    it.kind = kind;
    return it;
}

static rt_iter rt_list_iter(rt_list *l) { rt_iter it = iter_blank(RT_IT_LIST); it.u.l = l; return it; }
rt_iter rt_tuple_iter(rt_tuple *t) { rt_iter it = iter_blank(RT_IT_TUPLE); it.u.t = t; return it; }
rt_iter rt_str_iter(rt_str s) { rt_iter it = iter_blank(RT_IT_STR); it.u.s = s; return it; }

static rt_iter dict_iter_kind(rt_dict *d, int kind)
{
    rt_iter it = iter_blank(kind);
    it.u.d = d;
    it.used = d->len;
    it.n = d->len;                                               /* items still expected */
    return it;
}

rt_iter rt_dict_iter(rt_dict *d) { return dict_iter_kind(d, RT_IT_KEYS); }

/* ---------- range with ints of any size (docs/DESIGN.md, "Big ints") ---------- */


rt_pint rt_range_arg(rt_val v)                                           /* a range() argument held in a Value or a Num */
{
    if (rt_val_is_obj(v)) {
        if (rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
        if (rt_val_is_obj(v)) {
            rt_val idx;
            if (obj_dunder_nm(v, rt_wk(RT_WK_INDEX), NULL, 0, &idx)) {
                if (rt_val_is_int(idx) || rt_val_is_big(idx)) return rt_val_to_pint(idx);
                if (rt_val_is_bool(idx)) return rt_pi(rt_val_i48(idx));
                rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(idx));
            }
        }
    }
    if (rt_val_is_int(v) || rt_val_is_big(v)) return rt_val_to_pint(v);
    if (rt_val_is_bool(v)) return rt_pi(rt_val_i48(v));
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

rt_val rt_val_range_lazy(rt_pint start, rt_pint stop, rt_pint step)
{
    rt_range *r = rt_alloc(sizeof *r);
    r->start = 0; r->stop = 0; r->step = 1;
    r->len = rt_pint_sat_u64(rt_range_len_big(start, stop, step));
    r->big = rt_alloc(3 * sizeof(rt_val));
    r->big[0] = rt_pint_to_val(start); r->big[1] = rt_pint_to_val(stop); r->big[2] = rt_pint_to_val(step);
    return rt_val_range_ptr_val(r);
}

rt_val rt_val_range_big(rt_pint start, rt_pint stop, rt_pint step)
{
    return rt_val_range_lazy(start, stop, step);
}

static rt_iter range_iter_pints(rt_pint start, rt_pint step, uint64_t n)    /* n items start + k * step */
{
    rt_iter it = iter_blank(RT_IT_RANGE_BIG);
    it.u.bs = rt_alloc(2 * sizeof(rt_val));
    it.u.bs[0] = rt_pint_to_val(start); it.u.bs[1] = rt_pint_to_val(step);
    it.n = n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
    return it;
}

rt_iter rt_range_iter_big(rt_pint start, rt_pint stop, rt_pint step)
{
    return range_iter_pints(start, step, rt_pint_sat_u64(rt_range_len_big(start, stop, step)));
}

rt_iter rt_iter_reversed_range_big(rt_pint start, rt_pint stop, rt_pint step)
{
    rt_pint len = rt_range_len_big(start, stop, step);
    rt_pint last = rt_iadd(start, rt_imul(rt_isub(len, rt_pi(1)), step));      /* the last item (len 0 never reads it) */
    return range_iter_pints(last, rt_ineg(step), rt_pint_sat_u64(len));
}

rt_iter rt_range_iter(rt_int start, rt_int stop, rt_int step)
{
    rt_iter it = iter_blank(RT_IT_RANGE);
    uint64_t n = rt_range_len(start, stop, step);
    it.start = start; it.step = step;
    it.n = n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
    return it;
}

rt_iter rt_val_iter(rt_val x)
{
    switch (rt_val_tag(x)) {
    case RT_T_LIST: return rt_list_iter(rt_val_list_ptr(x));
    case RT_T_TUPLE: return rt_tuple_iter(rt_val_tuple_ptr(x));
    case RT_T_STR: return rt_str_iter(*rt_val_str_ptr(x));
    case RT_T_DICT: return rt_dict_iter(rt_val_dict_ptr(x));
    case RT_T_SET: return rt_set_ops->iter(rt_val_set_ptr(x));
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: return rt_bytes_ops->iter(x);
    case RT_T_VIEW:
        return dict_iter_kind(rt_val_view_ptr(x)->d, rt_val_view_ptr(x)->kind == RT_VIEW_KEYS ? RT_IT_KEYS : rt_val_view_ptr(x)->kind == RT_VIEW_VALUES ? RT_IT_VALUES : RT_IT_ITEMS);
    case RT_T_RANGE: {
        rt_iter it = iter_blank(RT_IT_RANGE);
        if (rt_val_range_ptr(x)->big) return rt_range_iter_big(rt_val_to_pint(rt_val_range_ptr(x)->big[0]), rt_val_to_pint(rt_val_range_ptr(x)->big[1]), rt_val_to_pint(rt_val_range_ptr(x)->big[2]));
        it.start = rt_val_range_ptr(x)->start; it.step = rt_val_range_ptr(x)->step; it.n = (int64_t)rt_val_range_ptr(x)->len;
        return it;
    }
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->iter(x);
        rt_fail("RuntimeError", "pybridge not initialized");
    default:
        if (rt_val_is_obj(x) || rt_val_is_class(x)) return rt_obj_iter(x);
        if (rt_unpack_mode) rt_fail_fmt("TypeError", "cannot unpack non-iterable %s object", tag_name(x));
        rt_fail_fmt("TypeError", "'%s' object is not iterable", tag_name(x));
    }
}

rt_bool rt_iter_next(rt_iter *it, rt_val *out)
{
    if (it->kind == RT_IT_TUPLE) {
        if (it->pos < it->u.t->len) { *out = it->u.t->items[it->pos++]; return true; }
        it->kind = RT_IT_DONE;
        return false;
    }
    if (it->kind == RT_IT_LIST) {
        rt_list *l = it->u.l;
        if (it->pos < l->len) {
            int64_t p = it->pos++;
            *out = l->kind == RT_LIST_INT ? rt_val_int(l->u.i[p]) : l->u.v[p];
            return true;
        }
        it->kind = RT_IT_DONE;
        return false;
    }
    switch (it->kind) {
    case RT_IT_LIST:
        if (it->pos < it->u.l->len) { *out = rt_list_item(it->u.l, it->pos++); return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_TUPLE:
        if (it->pos < it->u.t->len) { *out = it->u.t->items[it->pos++]; return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_STR: {
        rt_str ch;
        int64_t pos = it->pos;
        if (rt_str_next(it->u.s, &pos, &ch)) { it->pos = pos; *out = rt_val_str(ch); return true; }
        it->kind = RT_IT_DONE;
        return false;
    }
    case RT_IT_KEYS: case RT_IT_VALUES: case RT_IT_ITEMS: {
        rt_dict *d = it->u.d;
        if (it->used != d->len) rt_fail("RuntimeError", "dictionary changed size during iteration");
        while (it->pos < d->nent && rt_val_is_dummy(d->ent[it->pos].key)) it->pos++;
        if (it->pos >= d->nent) { it->kind = RT_IT_DONE; return false; }
        if (it->n == 0) rt_fail("RuntimeError", "dictionary keys changed during iteration");
        it->n--;
        const rt_dict_entry *e = &d->ent[it->pos++];
        if (it->kind == RT_IT_KEYS) *out = e->key;
        else if (it->kind == RT_IT_VALUES) *out = e->value;
        else {
            rt_val kv[2] = { e->key, e->value };
            *out = rt_val_tuple(rt_tuple_from(2, kv));
        }
        return true;
    }
    case RT_IT_RANGE:
        if (it->pos < it->n) { *out = rt_val_int(rt_range_at(it->start, it->step, (uint64_t)it->pos)); it->pos++; return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_SET:
        return rt_set_ops->iter_next(it, out);
    case RT_IT_PYOBJ:
        return rt_pybridge_ops ? rt_pybridge_ops->iter_next(it, out) : false;
    default:
        return rt_iter_next_ext(it, out);
    }
}
