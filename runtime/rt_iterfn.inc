/* rt_iterfn.inc (milestone 3): enumerate / zip / reversed iterators for the rt_iter protocol, sorted(), min/max with key= and default=.
 * The iterator kinds RT_IT_ENUM .. RT_IT_REV_DICT are handled by rt_iter_next_ext (rt_iter_next calls it for kinds it does not know).
 * An iterator made here is only ever consumed by a `for` loop, a comprehension, or an eager consumer (rule V2, docs/DESIGN.md M2.14):
 * the compiler never lets one be stored, printed or passed around, so no iterator Value tag exists. */

rt_iter rt_iter_enumerate(rt_iter inner, rt_pint start)
{
    rt_iter it = iter_blank(RT_IT_ENUM);
    it.sub = rt_alloc(sizeof(rt_iter));
    it.sub[0] = inner;
    it.start = 0;
    it.u.bs = rt_alloc(sizeof(rt_val));                                 /* the first index, an int of any size */
    *it.u.bs = rt_pint_to_val(start);
    return it;
}

rt_iter rt_iter_zip(int64_t n, const rt_iter *subs, rt_bool strict)
{
    rt_iter it = iter_blank(RT_IT_ZIP);
    it.n = n;
    it.used = strict ? 1 : 0;
    if (n > 0) {
        it.sub = rt_alloc((size_t)n * sizeof(rt_iter));
        for (int64_t k = 0; k < n; k++) it.sub[k] = subs[k];
    }
    return it;
}

rt_val rt_iter_collect(rt_iter it)
{
    rt_list *l = rt_list_new();
    rt_val v;
    while (rt_iter_next(&it, &v)) rt_list_append(l, v);
    return rt_val_list(l);
}

rt_iter rt_iter_reversed_range(rt_int start, rt_int stop, rt_int step)
{
    rt_iter it = iter_blank(RT_IT_REV_RANGE);
    uint64_t n = rt_range_len(start, stop, step);
    it.start = start; it.step = step;
    it.n = n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
    return it;
}

/* reversed(x): a list is walked from its last index at the time of the call and stays live (CPython's list reverse iterator ends when the
 * index is no longer inside the list); a tuple, a str (as a private list of its characters) and a range are walked from the end; a dict and
 * a dict view are walked backwards over the entries (RuntimeError when the size changes). Anything else is
 * TypeError: 'set' object is not reversible. */
rt_iter rt_iter_reversed(rt_val x)
{
    rt_iter it;
    switch (rt_val_tag(x)) {
    case RT_T_LIST:
        it = iter_blank(RT_IT_REV_LIST);
        it.u.l = rt_val_list_ptr(x);
        it.pos = rt_val_list_ptr(x)->len - 1;
        return it;
    case RT_T_TUPLE:
        it = iter_blank(RT_IT_REV_TUPLE);
        it.u.t = rt_val_tuple_ptr(x);
        it.pos = rt_val_tuple_ptr(x)->len - 1;
        return it;
    case RT_T_STR: {
        rt_list *chars = rt_val_as_list(rt_iter_collect(rt_str_iter(*rt_val_str_ptr(x))));
        it = iter_blank(RT_IT_REV_LIST);
        it.u.l = chars;
        it.pos = chars->len - 1;
        return it;
    }
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: {
        rt_list *items = rt_val_as_list(rt_iter_collect(rt_bytes_iter(x)));
        it = iter_blank(RT_IT_REV_LIST);
        it.u.l = items;
        it.pos = items->len - 1;
        return it;
    }
    case RT_T_RANGE:
        if (rt_val_range_ptr(x)->big) return rt_iter_reversed_range_big(rt_val_to_pint(rt_val_range_ptr(x)->big[0]), rt_val_to_pint(rt_val_range_ptr(x)->big[1]), rt_val_to_pint(rt_val_range_ptr(x)->big[2]));
        return rt_iter_reversed_range(rt_val_range_ptr(x)->start, rt_val_range_ptr(x)->stop, rt_val_range_ptr(x)->step);
    case RT_T_DICT:
    case RT_T_VIEW: {
        rt_dict *d = rt_val_is_dict(x) ? rt_val_dict_ptr(x) : rt_val_view_ptr(x)->d;
        it = iter_blank(RT_IT_REV_DICT);
        it.u.d = d;
        it.used = d->len;
        it.pos = d->nent - 1;
        it.step = rt_val_is_dict(x) ? RT_VIEW_KEYS : rt_val_view_ptr(x)->kind;
        return it;
    }
    case RT_T_OBJ: {
        rt_val rev;
        if (obj_dunder_nm(x, rt_wk(RT_WK_REVERSED), NULL, 0, &rev)) return rt_val_iter(rev);
        if (rt_cls_ops && rt_cls_ops->pl_obj_kind(x)) return rt_iter_reversed(((rt_pobj *)rt_val_obj_ptr(x))->payload);      /* an instance of a class that derives from list, tuple, str, dict ... */
        rt_fail_fmt("TypeError", "'%s' object is not reversible", tag_name(x));
    }
    case RT_T_CLASS: {
        rt_val rev;
        if (obj_dunder_nm(x, rt_wk(RT_WK_REVERSED), NULL, 0, &rev)) return rt_val_iter(rev);
        rt_fail_fmt("TypeError", "'%s' object is not reversible", tag_name(x));
    }
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->reversed_iter(x);
        rt_fail("RuntimeError", "pybridge not initialized");
    default:
        rt_fail_fmt("TypeError", "'%s' object is not reversible", tag_name(x));
    }
}

static rt_bool iter_next_ext(rt_iter *it, rt_val *out, rt_val *fill);

rt_bool rt_iter_next_ext(rt_iter *it, rt_val *out) { return iter_next_ext(it, out, NULL); }

/* The next item of an enumerate / zip iterator written straight into fill[0 .. arity-1] (no tuple is built): `for i, x in enumerate(xs)` and
 * `for a, b in zip(p, q)` reuse one list for every step (the compiler only emits this when the loop target is a hidden name that is unpacked at once). */
rt_bool rt_iter_next_n(rt_iter *it, rt_val *fill)
{
    rt_val unused;
    if (it->kind != RT_IT_ENUM && it->kind != RT_IT_ZIP) return false;
    rt_bool ok = iter_next_ext(it, &unused, fill);
    if (ok) rt_gc_wb_range(fill, (size_t)(it->kind == RT_IT_ENUM ? 2 : it->n) * sizeof(rt_val));
    return ok;
}

static rt_bool iter_next_ext(rt_iter *it, rt_val *out, rt_val *fill)
{
    switch (it->kind) {
    case RT_IT_OBJ: return rt_obj_iter_next(it, out);
    case RT_IT_BYTES: return rt_bytes_iter_next(it, out);
    case RT_IT_PYOBJ: return rt_pybridge_ops ? rt_pybridge_ops->iter_next(it, out) : false;
    case RT_IT_RANGE_BIG:
        if (it->pos < it->n) { *out = rt_pint_to_val(rt_rng_big_at(rt_val_to_pint(it->u.bs[0]), rt_val_to_pint(it->u.bs[1]), (uint64_t)it->pos)); it->pos++; return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_ENUM: {
        rt_val v;
        if (!rt_iter_next(&it->sub[0], &v)) { it->kind = RT_IT_DONE; return false; }
        rt_val idx = rt_pint_to_val(rt_iadd(rt_val_to_pint(*it->u.bs), rt_pi(it->pos)));
        it->pos++;
        if (fill) { fill[0] = idx; fill[1] = v; return true; }
        rt_val kv[2] = { idx, v };
        *out = rt_val_tuple(rt_tuple_from(2, kv));
        return true;
    }
    case RT_IT_ZIP: {
        if (it->n == 0) { it->kind = RT_IT_DONE; return false; }
        rt_val sbuf[16];
        rt_val *dst = fill ? fill : (it->n <= 16 ? sbuf : rt_alloc_kind((size_t)it->n * sizeof(rt_val), RT_GCK_VALS));
        for (int64_t k = 0; k < it->n; k++) {
            if (!rt_iter_next(&it->sub[k], &dst[k])) {
                it->kind = RT_IT_DONE;
                if (it->used) {                                  /* strict: the exhausted iterator must be the first one, and all must end together */
                    if (k > 0) rt_fail_fmt("ValueError", "zip() argument %d is shorter than argument%s%d", (int)k + 1, k == 1 ? " " : "s 1-", (int)k);
                    for (int64_t j = 1; j < it->n; j++) {
                        rt_val extra;
                        if (rt_iter_next(&it->sub[j], &extra)) rt_fail_fmt("ValueError", "zip() argument %d is longer than argument%s%d", (int)j + 1, j == 1 ? " " : "s 1-", (int)j);
                    }
                }
                return false;
            }
            if (!fill && dst != sbuf) rt_gc_wb_val(&dst[k], dst[k]);
        }
        if (!fill) *out = rt_val_tuple(rt_tuple_from(it->n, dst));
        return true;
    }
    case RT_IT_REV_LIST:
        if (it->pos >= 0 && it->pos < it->u.l->len) { *out = rt_list_item(it->u.l, it->pos--); return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_REV_TUPLE:
        if (it->pos >= 0 && it->pos < it->u.t->len) { *out = it->u.t->items[it->pos--]; return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_REV_RANGE:
        if (it->pos < it->n) { *out = rt_val_int(rt_range_at(it->start, it->step, (uint64_t)(it->n - 1 - it->pos))); it->pos++; return true; }
        it->kind = RT_IT_DONE;
        return false;
    case RT_IT_REV_DICT: {
        rt_dict *d = it->u.d;
        if (it->used != d->len) { it->used = -1; rt_fail("RuntimeError", "dictionary changed size during iteration"); }
        int64_t i = it->pos;
        if (i >= d->nent) i = d->nent - 1;
        while (i >= 0 && rt_val_is_dummy(d->ent[i].key)) i--;
        if (i < 0) { it->kind = RT_IT_DONE; return false; }
        it->pos = i - 1;
        const rt_dict_entry *e = &d->ent[i];
        if (it->step == RT_VIEW_KEYS) *out = e->key;
        else if (it->step == RT_VIEW_VALUES) *out = e->value;
        else {
            rt_val kv[2] = { e->key, e->value };
            *out = rt_val_tuple(rt_tuple_from(2, kv));
        }
        return true;
    }
    default:
        return false;
    }
}

/* sorted(iterable, key=key, reverse=reverse): a new list, sorted exactly like list.sort (stable; keys computed once, in order). key None: no key. */
rt_val rt_sorted(rt_val iterable, rt_val key, rt_bool reverse)
{
    list_hint_check(iterable);
    rt_list *l = rt_list_new();
    rt_iter it = rt_val_iter(iterable);
    rt_val v;
    while (rt_iter_next(&it, &v)) rt_list_append(l, v);
    rt_list_sort_kw(l, key, rt_val_bool(reverse));
    return rt_val_list(l);
}

/* min / max one item at a time (see rt.h): the first item is the best so far; a later item replaces it only when strictly smaller
 * (min) or larger (max), compared by key when there is one. rt_minmax_key below runs on the same accumulator. */
void rt_minmax_init(rt_minmax_acc *a, rt_val key, rt_bool is_max)
{
    a->best = rt_val_none();
    a->best_key = rt_val_none();
    a->key = key;
    a->have = false;
    a->is_max = is_max;
    a->keyed = !rt_val_is_none(key);
}

void rt_minmax_step(rt_minmax_acc *a, rt_val x)
{
    rt_val k = a->keyed ? rt_val_call(a->key, &x, 1) : x;
    if (!a->have) {
        a->best = x;
        a->best_key = k;
        a->have = true;
    } else if (a->is_max ? rt_val_gt(k, a->best_key) : rt_val_lt(k, a->best_key)) {
        a->best = x;
        a->best_key = k;
    }
}

rt_val rt_minmax_done(rt_minmax_acc *a, rt_bool has_default, rt_val dflt)
{
    if (!a->have) {
        if (has_default) return dflt;
        rt_fail("ValueError", a->is_max ? "max() iterable argument is empty" : "min() iterable argument is empty");
    }
    return a->best;
}

/* min(iterable, key=key, default=dflt) / max(...): the first of equal items wins (CPython replaces only on a strict < / >). */
rt_val rt_minmax_key(rt_val iterable, rt_val key, rt_bool is_max, rt_bool has_default, rt_val dflt)
{
    if (rt_val_is_list(iterable) && rt_val_list_ptr(iterable)->kind == RT_LIST_INT && rt_val_is_none(key)) {
        int64_t n = rt_val_list_ptr(iterable)->len;
        if (n == 0) {
            if (has_default) return dflt;
            rt_fail("ValueError", is_max ? "max() iterable argument is empty" : "min() iterable argument is empty");
        }
        const rt_int *p = rt_val_list_ptr(iterable)->u.i;
        rt_int best = p[0];
        if (is_max) { for (int64_t k = 1; k < n; k++) if (p[k] > best) best = p[k]; }
        else { for (int64_t k = 1; k < n; k++) if (p[k] < best) best = p[k]; }
        return rt_val_int(best);
    }
    rt_iter it = rt_val_iter(iterable);
    rt_minmax_acc a;
    rt_val x;
    rt_minmax_init(&a, key, is_max);
    while (rt_iter_next(&it, &x)) rt_minmax_step(&a, x);
    return rt_minmax_done(&a, has_default, dflt);
}

/* min(a, b, ...) / max(a, b, ...) with key=: the arguments as an array */
rt_val rt_minmax_args_key(int64_t n, const rt_val *args, rt_val key, rt_bool is_max)
{
    return rt_minmax_key(rt_val_tuple(rt_tuple_from(n, args)), key, is_max, false, rt_val_none());
}

/* the builtins accepted as key= (len, abs, str, repr, bool) as function values */
static rt_val key_len(rt_val *a, int64_t n) { (void)n; return rt_val_int(rt_val_len(a[0])); }
static rt_val key_abs(rt_val *a, int64_t n) { (void)n; return rt_val_abs(a[0]); }
static rt_val key_str(rt_val *a, int64_t n) { (void)n; return rt_val_str(rt_val_to_str(a[0])); }
static rt_val key_repr(rt_val *a, int64_t n) { (void)n; return rt_val_str(rt_val_repr(a[0])); }
static rt_val key_bool(rt_val *a, int64_t n) { (void)n; return rt_val_bool(rt_val_truthy(a[0])); }
static rt_func key_len_fn = { key_len, "len", 1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
static rt_func key_abs_fn = { key_abs, "abs", 1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
static rt_func key_str_fn = { key_str, "str", 1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
static rt_func key_repr_fn = { key_repr, "repr", 1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
static rt_func key_bool_fn = { key_bool, "bool", 1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };

rt_val rt_key_builtin(const char *name)
{
    if (strcmp(name, "len") == 0) return rt_val_func(&key_len_fn);
    if (strcmp(name, "abs") == 0) return rt_val_func(&key_abs_fn);
    if (strcmp(name, "str") == 0) return rt_val_func(&key_str_fn);
    if (strcmp(name, "repr") == 0) return rt_val_func(&key_repr_fn);
    return rt_val_func(&key_bool_fn);
}

static rt_val rt_minmax_call(rt_val *a, int64_t n, rt_bool is_max)
{
    /* rt_sig: nparams=0, nkwonly=2 (key, default), varargs=1 (*args) -> a[0]=key, a[1]=default, a[2]=args tuple */
    (void)n;
    const char *fn = is_max ? "max" : "min";
    rt_val key = (!rt_val_is_dummy(a[0])) ? a[0] : rt_val_none();
    rt_bool has_default = (!rt_val_is_dummy(a[1]));
    rt_val dflt = has_default ? a[1] : rt_val_none();
    rt_tuple *args = rt_val_tuple_ptr(a[2]);
    if (args->len == 0) rt_fail_fmt("TypeError", "%s expected at least 1 argument, got 0", fn);
    if (args->len == 1) return rt_minmax_key(args->items[0], key, is_max, has_default, dflt);
    if (has_default) rt_fail_fmt("TypeError", "Cannot specify a default for %s() with multiple positional arguments", fn);
    return rt_minmax_args_key(args->len, args->items, key, is_max);
}

static rt_val rt_min_call(rt_val *a, int64_t n) { return rt_minmax_call(a, n, false); }
static rt_val rt_max_call(rt_val *a, int64_t n) { return rt_minmax_call(a, n, true); }

static const char *const rt_minmax_pnames[] = { "key", "default" };
static const uint8_t rt_minmax_kwhasdef[] = { 1, 1 };
static const rt_sig rt_minmax_sig = { .nposonly = 0, .nkwonly = 2, .varargs = 1, .varkw = 0, .kwhasdef = rt_minmax_kwhasdef };
static rt_func rt_min_fn = {
    .fn = rt_min_call, .name = "min", .nparams = 0, .ndefaults = 0, .defaults = NULL,
    .pnames = rt_minmax_pnames, .has_env = RT_FUNC_NOBIND, .sig = &rt_minmax_sig,
};
static rt_func rt_max_fn = {
    .fn = rt_max_call, .name = "max", .nparams = 0, .ndefaults = 0, .defaults = NULL,
    .pnames = rt_minmax_pnames, .has_env = RT_FUNC_NOBIND, .sig = &rt_minmax_sig,
};

rt_val rt_min_val(void) { return rt_val_func(&rt_min_fn); }
rt_val rt_max_val(void) { return rt_val_func(&rt_max_fn); }
