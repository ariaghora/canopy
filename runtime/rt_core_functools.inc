/* canopy runtime: native core `_functools` (CPython 3.15.3 Modules/_functoolsmodule.c).
 * Included by rt_core_functools.c (and rt.c amalgamation). Decoupled via rt_reg_mod__functools() so
 * programs that never import _functools / functools link zero bytes of this translation unit.
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror.
 *
 * Exports (exact CPython 3.15.3 parity):
 *   Placeholder, _PlaceholderType, partial, reduce, cmp_to_key, _lru_cache_wrapper, __doc__
 */

#include <math.h>
#include <stdlib.h>

/* ---------- shared custom-bind return slot ---------- */

/* Custom rt_sig.bind callbacks for zero-allocation call dispatch (_lru_cache_wrapper.__call__,
 * partial.__call__, partial.__new__, _lru_cache_wrapper.__new__) compute their result directly from
 * the caller's stack arrays (pos, npos, kn, kv, nkw), store it in this thread-local slot, and return
 * a pointer to it; invoke_func immediately calls ft_return_slot() to return it. Re-entrant and thread-safe
 * because ft_call_ret is written only right before returning from bind and read on the very next call. */
static _Thread_local rt_val ft_call_ret;

static rt_val ft_return_slot(rt_val *a, int64_t n)
{
    (void)n;
    return a[0];
}

/* ---------- forward class declarations ---------- */

static rt_class ft_placeholder_cls;
static rt_class ft_kw_cls;
static rt_class ft_lru_cls;
rt_class rt_nc__functools_partial;
static int ft_classes_ready;

static rt_obj ft_placeholder_obj = { &ft_placeholder_cls, NULL };

static inline bool ft_is_placeholder(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v) == &ft_placeholder_obj;
}

static rt_val ft_no_subclass_ph(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    rt_fail("TypeError", "type 'functools._PlaceholderType' is not an acceptable base type");
}

static rt_val ft_no_subclass_kw(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    rt_fail("TypeError", "type 'functools.KeyWrapper' is not an acceptable base type");
}

static rt_val ft_no_subclass_lru(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    rt_fail("TypeError", "type 'functools._lru_cache_wrapper' is not an acceptable base type");
}

/* ---------- Placeholder & _PlaceholderType ---------- */

static rt_val *ft_ph_new_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                              const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn; (void)kn; (void)kv;
    if (npos != 1 || nkw != 0) rt_fail("TypeError", "PlaceholderType takes no arguments");
    if (!rt_val_is_class(pos[0]) || !rt_class_is_subclass(rt_val_class_ptr(pos[0]), &ft_placeholder_cls))
        rt_fail("TypeError", "_PlaceholderType.__new__(X): X is not a subtype of _PlaceholderType");
    ft_call_ret = rt_val_obj(&ft_placeholder_obj);
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val ft_ph_repr(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    return cstr_val("Placeholder");
}

static rt_val ft_ph_reduce(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 1) rt_fail_fmt("TypeError", "__reduce__() takes no arguments (%lld given)", (long long)(n - 1));
    return cstr_val("Placeholder");
}

static rt_val ft_ph_setattr(rt_val *a, int64_t n)
{
    const char *an = (n >= 2 && rt_val_is_str(a[1])) ? rt_val_str_ptr(a[1])->p : "?";
    rt_fail_fmt("AttributeError", "'functools._PlaceholderType' object has no attribute '%s' and no __dict__ for setting new attributes", an);
}

static rt_val ft_ph_delattr(rt_val *a, int64_t n)
{
    const char *an = (n >= 2 && rt_val_is_str(a[1])) ? rt_val_str_ptr(a[1])->p : "?";
    rt_fail_fmt("AttributeError", "'functools._PlaceholderType' object has no attribute '%s' and no __dict__ for setting new attributes", an);
}

static const rt_sig ft_ph_new_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1, .bind = ft_ph_new_bind };
static rt_func ftf_ph_new = { .fn = ft_return_slot, .name = "_PlaceholderType.__new__", .nparams = -1, .sig = &ft_ph_new_sig };
SYS_FUNC(ftf_ph_repr, ft_ph_repr, "_PlaceholderType.__repr__");
SYS_FUNC(ftf_ph_reduce, ft_ph_reduce, "_PlaceholderType.__reduce__");
SYS_FUNC(ftf_ph_setattr, ft_ph_setattr, "_PlaceholderType.__setattr__");
SYS_FUNC(ftf_ph_delattr, ft_ph_delattr, "_PlaceholderType.__delattr__");
SYS_FUNC(ftf_ph_isc, ft_no_subclass_ph, "_PlaceholderType.__init_subclass__");

static rt_slot ft_ph_slots[] = {
    IOS("__new__", ftf_ph_new),
    IOS("__repr__", ftf_ph_repr),
    IOS("__reduce__", ftf_ph_reduce),
    IOS("__setattr__", ftf_ph_setattr),
    IOS("__delattr__", ftf_ph_delattr),
};

static rt_class ft_placeholder_cls = {
    .name = "_PlaceholderType",
    .slots = ft_ph_slots,
    .nslots = (int32_t)(sizeof ft_ph_slots / sizeof ft_ph_slots[0]),
    .size = sizeof(rt_obj),
};

/* ---------- reduce(function, iterable, /[, initial]) ---------- */

static rt_val *ft_reduce_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                              const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 2) rt_fail_fmt("TypeError", "reduce() takes at least 2 positional arguments (%lld given)", (long long)npos);
    if (npos + nkw > 3) rt_fail_fmt("TypeError", "reduce() takes at most 3 arguments (%lld given)", (long long)(npos + nkw));
    rt_val initial = rt_val_dummy();
    bool has_initial = false;
    if (npos == 3) {
        initial = pos[2];
        has_initial = true;
    }
    for (int64_t j = 0; j < nkw; j++) {
        if (strcmp(kn[j], "initial") == 0) {
            if (has_initial) rt_fail("TypeError", "argument for reduce() given by name ('initial') and position (3)");
            initial = kv[j];
            has_initial = true;
        } else {
            rt_fail_fmt("TypeError", "reduce() got an unexpected keyword argument '%s'", kn[j]);
        }
    }
    rt_val func = pos[0];
    rt_iter it = rt_val_iter(pos[1]);
    rt_val accum;
    if (!has_initial) {
        if (!rt_iter_next(&it, &accum))
            rt_fail("TypeError", "reduce() of empty iterable with no initial value");
    } else {
        accum = initial;
    }
    rt_val item;
    while (rt_iter_next(&it, &item)) {
        rt_val args[2];
        args[0] = accum;
        args[1] = item;
        accum = rt_val_call(func, args, 2);
    }
    ft_call_ret = accum;
    *out_n = 1;
    return &ft_call_ret;
}

static const rt_sig ft_reduce_sig = { .nposonly = 2, .nkwonly = 0, .varargs = 0, .varkw = 0, .bind = ft_reduce_bind };
static rt_func ftf_reduce = { .fn = ft_return_slot, .name = "reduce", .nparams = -1, .sig = &ft_reduce_sig };

/* ---------- cmp_to_key(mycmp) & KeyWrapper ---------- */

typedef struct ft_keywrap_obj {
    rt_obj hdr;
    rt_val cmp;
    rt_val obj;
} ft_keywrap_obj;

static ft_keywrap_obj *ft_kw_self(rt_val v, const char *meth)
{
    if (!rt_val_is_obj(v) || rt_val_obj_ptr(v)->cls != &ft_kw_cls)
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'functools.KeyWrapper' object", meth);
    return (ft_keywrap_obj *)rt_val_obj_ptr(v);
}

static rt_val ft_kw_make(rt_val cmp, rt_val obj)
{
    ft_keywrap_obj *k = (ft_keywrap_obj *)rt_obj_new(&ft_kw_cls, sizeof(ft_keywrap_obj));
    k->cmp = cmp;
    k->obj = obj;
    rt_gc_wb_range(k, sizeof *k);
    return rt_val_obj(&k->hdr);
}

static rt_val *ft_c2k_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                           const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos + nkw > 1) rt_fail_fmt("TypeError", "cmp_to_key() takes at most 1 argument (%lld given)", (long long)(npos + nkw));
    rt_val mycmp = rt_val_dummy();
    bool has_cmp = false;
    if (npos == 1) {
        mycmp = pos[0];
        has_cmp = true;
    }
    for (int64_t j = 0; j < nkw; j++) {
        if (strcmp(kn[j], "mycmp") == 0) {
            if (has_cmp) rt_fail("TypeError", "argument for cmp_to_key() given by name ('mycmp') and position (1)");
            mycmp = kv[j];
            has_cmp = true;
        } else {
            rt_fail_fmt("TypeError", "cmp_to_key() got an unexpected keyword argument '%s'", kn[j]);
        }
    }
    if (!has_cmp) rt_fail("TypeError", "cmp_to_key() missing required argument 'mycmp' (pos 1)");
    ft_call_ret = ft_kw_make(mycmp, rt_val_none());
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val *ft_kw_call_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                               const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1) rt_fail("TypeError", "descriptor '__call__' requires a 'functools.KeyWrapper' object");
    ft_keywrap_obj *self = ft_kw_self(pos[0], "__call__");
    int64_t np = npos - 1;
    if (np + nkw > 1) rt_fail_fmt("TypeError", "K() takes at most 1 argument (%lld given)", (long long)(np + nkw));
    rt_val obj = rt_val_dummy();
    bool has_obj = false;
    if (np == 1) {
        obj = pos[1];
        has_obj = true;
    }
    for (int64_t j = 0; j < nkw; j++) {
        if (strcmp(kn[j], "obj") == 0) {
            if (has_obj) rt_fail("TypeError", "argument for K() given by name ('obj') and position (1)");
            obj = kv[j];
            has_obj = true;
        } else {
            rt_fail_fmt("TypeError", "K() got an unexpected keyword argument '%s'", kn[j]);
        }
    }
    if (!has_obj) rt_fail("TypeError", "K() missing required argument 'obj' (pos 1)");
    ft_call_ret = ft_kw_make(self->cmp, obj);
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val ft_kw_cmp(rt_val *a, int64_t n, int op)
{
    if (n != 2) rt_fail("TypeError", "comparison requires 2 arguments");
    ft_keywrap_obj *s = ft_kw_self(a[0], "comparison");
    if (!rt_val_is_obj(a[1]) || rt_val_obj_ptr(a[1])->cls != &ft_kw_cls)
        rt_fail("TypeError", "other argument must be K instance");
    ft_keywrap_obj *o = (ft_keywrap_obj *)rt_val_obj_ptr(a[1]);
    rt_val args[2];
    args[0] = s->obj;
    args[1] = o->obj;
    rt_val c = rt_val_call(s->cmp, args, 2);
    rt_val zero = rt_val_int(0);
    bool res = false;
    switch (op) {
    case 0: res = rt_val_lt(c, zero); break;
    case 1: res = rt_val_le(c, zero); break;
    case 2: res = rt_val_eq(c, zero); break;
    case 3: res = rt_val_ne(c, zero); break;
    case 4: res = rt_val_gt(c, zero); break;
    default: res = rt_val_ge(c, zero); break;
    }
    return rt_val_bool(res);
}

static rt_val ft_kw_lt(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 0); }
static rt_val ft_kw_le(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 1); }
static rt_val ft_kw_eq(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 2); }
static rt_val ft_kw_ne(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 3); }
static rt_val ft_kw_gt(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 4); }
static rt_val ft_kw_ge(rt_val *a, int64_t n) { return ft_kw_cmp(a, n, 5); }

static rt_val ft_kw_obj_get(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor 'obj' requires a 'functools.KeyWrapper' object");
    return ft_kw_self(a[0], "obj")->obj;
}

static rt_val ft_kw_obj_set(rt_val *a, int64_t n)
{
    if (n < 2) rt_fail("TypeError", "descriptor 'obj' requires a value");
    ft_keywrap_obj *k = ft_kw_self(a[0], "obj");
    k->obj = a[1];
    rt_gc_wb_val(&k->obj, a[1]);
    return rt_val_none();
}

static rt_val ft_kw_obj_del(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor 'obj' requires a 'functools.KeyWrapper' object");
    ft_keywrap_obj *k = ft_kw_self(a[0], "obj");
    k->obj = rt_val_none();
    return rt_val_none();
}

static const rt_sig ft_c2k_sig = { .nposonly = 0, .nkwonly = 0, .varargs = 0, .varkw = 0, .bind = ft_c2k_bind };
static rt_func ftf_cmp_to_key = { .fn = ft_return_slot, .name = "cmp_to_key", .nparams = -1, .sig = &ft_c2k_sig };

static const rt_sig ft_kw_call_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 0, .varkw = 0, .bind = ft_kw_call_bind };
static rt_func ftf_kw_call = { .fn = ft_return_slot, .name = "KeyWrapper.__call__", .nparams = -1, .sig = &ft_kw_call_sig };
SYS_FUNC(ftf_kw_lt, ft_kw_lt, "KeyWrapper.__lt__");
SYS_FUNC(ftf_kw_le, ft_kw_le, "KeyWrapper.__le__");
SYS_FUNC(ftf_kw_eq, ft_kw_eq, "KeyWrapper.__eq__");
SYS_FUNC(ftf_kw_ne, ft_kw_ne, "KeyWrapper.__ne__");
SYS_FUNC(ftf_kw_gt, ft_kw_gt, "KeyWrapper.__gt__");
SYS_FUNC(ftf_kw_ge, ft_kw_ge, "KeyWrapper.__ge__");
SYS_FUNC(ftf_kw_obj_get, ft_kw_obj_get, "KeyWrapper.obj");
SYS_FUNC(ftf_kw_obj_set, ft_kw_obj_set, "KeyWrapper.obj");
SYS_FUNC(ftf_kw_obj_del, ft_kw_obj_del, "KeyWrapper.obj");
SYS_FUNC(ftf_kw_isc, ft_no_subclass_kw, "KeyWrapper.__init_subclass__");

static rt_slot ft_kw_slots[] = {
    IOS("__call__", ftf_kw_call),
    IOS("__lt__", ftf_kw_lt),
    IOS("__le__", ftf_kw_le),
    IOS("__eq__", ftf_kw_eq),
    IOS("__ne__", ftf_kw_ne),
    IOS("__gt__", ftf_kw_gt),
    IOS("__ge__", ftf_kw_ge),
};

static rt_class ft_kw_cls = {
    .name = "KeyWrapper",
    .slots = ft_kw_slots,
    .nslots = (int32_t)(sizeof ft_kw_slots / sizeof ft_kw_slots[0]),
    .size = sizeof(ft_keywrap_obj),
    .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(2),
};

/* ---------- partial(func, /, *args, **keywords) ---------- */

/* Dedicated thread-local cycle guard for partial.__repr__ (independent of rt_val_repr()'s
 * own repr_n = 0 reset so recursive rt_val_repr() calls inside partial.__repr__ detect cycles). */
static _Thread_local const void *ft_repr_stack[64];
static _Thread_local int ft_repr_len;

static bool ft_repr_enter(const void *p)
{
    for (int i = 0; i < ft_repr_len; i++) if (ft_repr_stack[i] == p) return false;
    if (ft_repr_len >= 64) rt_recursion_fail();
    ft_repr_stack[ft_repr_len++] = p;
    return true;
}

static void ft_repr_leave(void)
{
    if (ft_repr_len > 0) ft_repr_len--;
}

static rt_partial_obj *ft_partial_self(rt_val v, const char *meth)
{
    if (!rt_val_is_obj(v) || !rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &rt_nc__functools_partial))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'functools.partial' object", meth);
    return (rt_partial_obj *)rt_val_obj_ptr(v);
}

static int64_t ft_count_placeholders(const rt_val *items, int64_t n)
{
    int64_t cnt = 0;
    for (int64_t i = 0; i < n; i++) {
        if (ft_is_placeholder(items[i])) cnt++;
    }
    return cnt;
}

static rt_tuple *ft_merge_partial_args(const rt_tuple *pto_args, int64_t pto_ph,
                                       const rt_val *extra, int64_t nextra,
                                       int64_t *out_ph)
{
    if (pto_ph == 0) {
        int64_t total = pto_args->len + nextra;
        rt_tuple *r = rt_tuple_new(total);
        for (int64_t i = 0; i < pto_args->len; i++) r->items[i] = pto_args->items[i];
        for (int64_t i = 0; i < nextra; i++) r->items[pto_args->len + i] = extra[i];
        *out_ph = ft_count_placeholders(extra, nextra);
        return r;
    }
    int64_t consumed = nextra < pto_ph ? nextra : pto_ph;
    int64_t rem = nextra - consumed;
    int64_t total = pto_args->len + rem;
    rt_tuple *r = rt_tuple_new(total);
    int64_t k = 0;
    int64_t ph = 0;
    for (int64_t i = 0; i < pto_args->len; i++) {
        rt_val v = pto_args->items[i];
        if (ft_is_placeholder(v)) {
            if (k < nextra) {
                v = extra[k++];
                if (ft_is_placeholder(v)) ph++;
            } else {
                ph++;
            }
        }
        r->items[i] = v;
    }
    for (int64_t i = 0; i < rem; i++) {
        rt_val v = extra[k + i];
        if (ft_is_placeholder(v)) ph++;
        r->items[pto_args->len + i] = v;
    }
    *out_ph = ph;
    return r;
}

static rt_val *ft_partial_new_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                                   const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1 || !rt_val_is_class(pos[0]) || !rt_class_is_subclass(rt_val_class_ptr(pos[0]), &rt_nc__functools_partial))
        rt_fail("TypeError", "partial.__new__(X): X is not a subtype of partial");
    rt_class *cls = rt_val_class_ptr(pos[0]);
    if (npos < 2) rt_fail("TypeError", "type 'partial' takes at least one argument");
    rt_val func = pos[1];
    if (!rt_val_truthy(rt_f3_callable(&func, 1)))
        rt_fail("TypeError", "the first argument must be callable");
    rt_val *pargs = pos + 2;
    int64_t npargs = npos - 2;
    if (npargs > 0 && ft_is_placeholder(pargs[npargs - 1]))
        rt_fail("TypeError", "trailing Placeholders are not allowed");
    for (int64_t j = 0; j < nkw; j++) {
        if (ft_is_placeholder(kv[j]))
            rt_fail("TypeError", "Placeholder cannot be passed as a keyword argument");
    }

    rt_tuple *tot_args;
    rt_dict *kw_dict;
    int64_t phcount = 0;

    if (rt_val_is_obj(func) && rt_class_is_subclass(rt_val_obj_ptr(func)->cls, &rt_nc__functools_partial)) {
        rt_partial_obj *pto = (rt_partial_obj *)rt_val_obj_ptr(func);
        rt_tuple *pto_args = rt_val_tuple_ptr(pto->args);
        if (npargs > 0) {
            tot_args = ft_merge_partial_args(pto_args, pto->phcount, pargs, npargs, &phcount);
        } else {
            tot_args = pto_args;
            phcount = pto->phcount;
        }
        rt_dict *pto_kw = rt_val_dict_ptr(pto->kw);
        kw_dict = rt_dict_new_cap(pto_kw->len + nkw);
        for (int64_t i = 0; i < pto_kw->nent; i++) {
            const rt_dict_entry *e = &pto_kw->ent[i];
            if (!rt_val_is_dummy(e->key)) rt_dict_set(kw_dict, e->key, e->value);
        }
        for (int64_t j = 0; j < nkw; j++) {
            rt_dict_set(kw_dict, sys_cstr(kn[j]), kv[j]);
        }
        func = pto->fn;
    } else {
        tot_args = rt_tuple_from(npargs, pargs);
        phcount = ft_count_placeholders(pargs, npargs);
        kw_dict = rt_dict_new_cap(nkw);
        for (int64_t j = 0; j < nkw; j++) {
            rt_dict_set(kw_dict, sys_cstr(kn[j]), kv[j]);
        }
    }

    size_t sz = cls->size >= sizeof(rt_partial_obj) ? cls->size : sizeof(rt_partial_obj);
    rt_partial_obj *p = (rt_partial_obj *)rt_obj_new(cls, sz);
    p->fn = func;
    p->args = rt_val_tuple(tot_args);
    p->kw = rt_val_dict(kw_dict);
    p->phcount = phcount;
    rt_gc_wb_range(p, sizeof *p);
    ft_call_ret = rt_val_obj(&p->hdr);
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val *ft_partial_call_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                                    const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1) rt_fail("TypeError", "descriptor '__call__' requires a 'functools.partial' object");
    rt_partial_obj *p = ft_partial_self(pos[0], "__call__");
    rt_val *cargs = pos + 1;
    int64_t ncargs = npos - 1;
    rt_tuple *pargs = rt_val_tuple_ptr(p->args);
    int64_t npargs = pargs->len;
    rt_dict *pkw = rt_val_dict_ptr(p->kw);

    /* Build combined positional arguments */
    rt_val abuf[16];
    rt_val *all_args = NULL;
    int64_t nall = 0;

    if (p->phcount > 0) {
        if (ncargs < p->phcount) {
            rt_fail_fmt("TypeError",
                        "missing positional arguments in 'partial' call; expected at least %lld, got %lld",
                        (long long)p->phcount, (long long)ncargs);
        }
        int64_t rem = ncargs - p->phcount;
        nall = npargs + rem;
        all_args = nall <= 16 ? abuf : (rt_val *)rt_alloc_kind((size_t)nall * sizeof(rt_val), RT_GCK_VALS);
        int64_t k = 0;
        for (int64_t i = 0; i < npargs; i++) {
            rt_val v = pargs->items[i];
            all_args[i] = ft_is_placeholder(v) ? cargs[k++] : v;
        }
        for (int64_t i = 0; i < rem; i++) all_args[npargs + i] = cargs[k + i];
        if (all_args != abuf) rt_gc_wb_range(all_args, (size_t)nall * sizeof(rt_val));
    } else if (npargs == 0) {
        all_args = cargs;
        nall = ncargs;
    } else if (ncargs == 0) {
        all_args = pargs->items;
        nall = npargs;
    } else {
        nall = npargs + ncargs;
        all_args = nall <= 16 ? abuf : (rt_val *)rt_alloc_kind((size_t)nall * sizeof(rt_val), RT_GCK_VALS);
        for (int64_t i = 0; i < npargs; i++) all_args[i] = pargs->items[i];
        for (int64_t i = 0; i < ncargs; i++) all_args[npargs + i] = cargs[i];
        if (all_args != abuf) rt_gc_wb_range(all_args, (size_t)nall * sizeof(rt_val));
    }

    /* Fast path: no stored keywords */
    rt_val res;
    if (pkw->len == 0) {
        res = nkw > 0 ? rt_call_kw(p->fn, all_args, nall, kn, kv, nkw)
                      : rt_val_call(p->fn, all_args, nall);
    } else {
        int64_t max_kw = pkw->len + nkw;
        const char *kbuf_n[16];
        rt_val kbuf_v[16];
        const char **mkn = max_kw <= 16 ? kbuf_n : (const char **)rt_alloc_kind((size_t)max_kw * sizeof(const char *), RT_GCK_PTRS);
        rt_val *mkv = max_kw <= 16 ? kbuf_v : (rt_val *)rt_alloc_kind((size_t)max_kw * sizeof(rt_val), RT_GCK_VALS);
        int64_t mnkw = 0;
        for (int64_t i = 0; i < pkw->nent; i++) {
            const rt_dict_entry *e = &pkw->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (!rt_val_is_str(e->key)) rt_fail("TypeError", "keywords must be strings");
            mkn[mnkw] = rt_name_intern(*rt_val_str_ptr(e->key))->s.p;
            mkv[mnkw] = e->value;
            mnkw++;
        }
        for (int64_t j = 0; j < nkw; j++) {
            int64_t found = -1;
            for (int64_t k = 0; k < mnkw; k++) {
                if (strcmp(mkn[k], kn[j]) == 0) { found = k; break; }
            }
            if (found >= 0) {
                mkv[found] = kv[j];
            } else {
                mkn[mnkw] = kn[j];
                mkv[mnkw] = kv[j];
                mnkw++;
            }
        }
        if (mkv != kbuf_v) rt_gc_wb_range(mkv, (size_t)mnkw * sizeof(rt_val));
        res = rt_call_kw(p->fn, all_args, nall, mkn, mkv, mnkw);
    }

    ft_call_ret = res;
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val ft_partial_func_get(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor 'func' requires a 'functools.partial' object");
    return ft_partial_self(a[0], "func")->fn;
}

static rt_val ft_partial_args_get(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor 'args' requires a 'functools.partial' object");
    return ft_partial_self(a[0], "args")->args;
}

static rt_val ft_partial_kw_get(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor 'keywords' requires a 'functools.partial' object");
    return ft_partial_self(a[0], "keywords")->kw;
}

static rt_val ft_partial_readonly(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    rt_fail("AttributeError", "readonly attribute");
}

static rt_val ft_partial_get(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "__get__() takes 1 or 2 arguments");
    (void)ft_partial_self(a[0], "__get__");
    if (rt_val_is_none(a[1])) return a[0];
    return rt_bound_new(a[1], a[0]);
}

static rt_val ft_partial_repr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__repr__() takes no arguments (%lld given)", (long long)(n - 1));
    rt_partial_obj *p = ft_partial_self(a[0], "__repr__");
    rt_val cls_v = rt_val_class(p->hdr.cls);
    rt_val mod_v = rt_val_getattr(cls_v, rt_name_c("__module__"));
    rt_val qn_v = rt_val_getattr(cls_v, rt_name_c("__qualname__"));
    rt_str mod_s = rt_val_to_str(mod_v);
    rt_str qn_s = rt_val_to_str(qn_v);

    if (!ft_repr_enter(p)) {
        size_t mark = g_sb.len;
        sb_put(mod_s.p, (size_t)mod_s.len);
        sb_putc('.');
        sb_put(qn_s.p, (size_t)qn_s.len);
        sb_puts("(...)");
        return rt_val_str(sb_take(mark));
    }

    volatile size_t mark = g_sb.len;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        sb_put(mod_s.p, (size_t)mod_s.len);
        sb_putc('.');
        sb_put(qn_s.p, (size_t)qn_s.len);
        sb_putc('(');

        rt_str fn_r = rt_val_repr(p->fn);
        sb_put(fn_r.p, (size_t)fn_r.len);

        rt_tuple *pargs = rt_val_tuple_ptr(p->args);
        for (int64_t i = 0; i < pargs->len; i++) {
            rt_str ar = rt_val_repr(pargs->items[i]);
            sb_puts(", ");
            sb_put(ar.p, (size_t)ar.len);
        }

        rt_dict *pkw = rt_val_dict_ptr(p->kw);
        for (int64_t i = 0; i < pkw->nent; i++) {
            const rt_dict_entry *e = &pkw->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            rt_str ks = rt_val_to_str(e->key);
            rt_str vr = rt_val_repr(e->value);
            sb_puts(", ");
            sb_put(ks.p, (size_t)ks.len);
            sb_putc('=');
            sb_put(vr.p, (size_t)vr.len);
        }

        sb_putc(')');
        rt_try_pop(&t);
        ft_repr_leave();
        return rt_val_str(sb_take(mark));
    } else {
        rt_val exc = rt_try_caught(&t);
        g_sb.len = mark;
        ft_repr_leave();
        rt_raise_again(exc);
    }
}

static rt_val ft_partial_reduce(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__reduce__() takes no arguments (%lld given)", (long long)(n - 1));
    rt_partial_obj *p = ft_partial_self(a[0], "__reduce__");
    rt_val ns = rt_val_none();
    if (p->hdr.extra != NULL) {
        rt_val d = rt_val_getattr(a[0], rt_name_c("__dict__"));
        if (rt_val_is_dict(d) && rt_val_dict_ptr(d)->len > 0) ns = d;
    }
    rt_tuple *ctor_args = rt_tuple_new(1);
    ctor_args->items[0] = p->fn;
    rt_tuple *state = rt_tuple_new(4);
    state->items[0] = p->fn;
    state->items[1] = p->args;
    state->items[2] = p->kw;
    state->items[3] = ns;
    rt_tuple *res = rt_tuple_new(3);
    res->items[0] = rt_val_class(p->hdr.cls);
    res->items[1] = rt_val_tuple(ctor_args);
    res->items[2] = rt_val_tuple(state);
    return rt_val_tuple(res);
}

static rt_val ft_partial_setstate(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "__setstate__() takes exactly one argument (%lld given)", (long long)(n - 1));
    rt_partial_obj *p = ft_partial_self(a[0], "__setstate__");
    rt_val state = a[1];
    if (!rt_val_is_tuple(state)) rt_fail("TypeError", "invalid partial state");
    rt_tuple *st = rt_val_tuple_ptr(state);
    if (st->len != 4) rt_fail("TypeError", "invalid partial state");
    rt_val func = st->items[0];
    rt_val args = st->items[1];
    rt_val kwds = st->items[2];
    rt_val ns = st->items[3];
    if (!rt_val_truthy(rt_f3_callable(&func, 1)) ||
        !rt_val_is_tuple(args) ||
        (!rt_val_is_none(kwds) && !rt_val_is_dict(kwds)) ||
        (!rt_val_is_none(ns) && !rt_val_is_dict(ns))) {
        rt_fail("TypeError", "invalid partial state");
    }
    rt_tuple *at = rt_val_tuple_ptr(args);
    if (at->len > 0 && ft_is_placeholder(at->items[at->len - 1]))
        rt_fail("TypeError", "trailing Placeholders are not allowed");
    rt_dict *kd;
    if (rt_val_is_none(kwds)) {
        kd = rt_dict_new();
    } else {
        kd = rt_val_dict_ptr(kwds);
        for (int64_t i = 0; i < kd->nent; i++) {
            const rt_dict_entry *e = &kd->ent[i];
            if (!rt_val_is_dummy(e->key) && ft_is_placeholder(e->value))
                rt_fail("TypeError", "Placeholder cannot be passed as a keyword argument");
        }
    }
    int64_t ph = ft_count_placeholders(at->items, at->len);
    rt_val ns_dict = rt_val_is_none(ns) ? rt_val_dict(rt_dict_new()) : ns;
    rt_val_setattr(a[0], rt_name_c("__dict__"), ns_dict);
    p->fn = func;
    p->args = args;
    p->kw = rt_val_dict(kd);
    p->phcount = ph;
    rt_gc_wb_range(p, sizeof *p);
    return rt_val_none();
}

static rt_val ft_partial_delattr(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_str(a[1])) rt_fail("TypeError", "delattr() takes 2 arguments");
    if (strcmp(rt_val_str_ptr(a[1])->p, "__dict__") == 0)
        rt_fail("TypeError", "cannot delete __dict__");
    rt_raw_delattr(a[0], rt_name_intern(*rt_val_str_ptr(a[1])));
    return rt_val_none();
}

static rt_val ft_partial_class_getitem(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "__class_getitem__() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    rt_val gargs[2];
    gargs[0] = a[0];
    gargs[1] = a[1];
    return rt_val_call(rt_val_class(&rt_type_generic_alias), gargs, 2);
}

static const rt_sig ft_partial_new_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1, .bind = ft_partial_new_bind };
static rt_func ftf_partial_new = { .fn = ft_return_slot, .name = "partial.__new__", .nparams = -1, .sig = &ft_partial_new_sig };
static const rt_sig ft_partial_call_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1, .bind = ft_partial_call_bind };
static rt_func ftf_partial_call = { .fn = ft_return_slot, .name = "partial.__call__", .nparams = -1, .sig = &ft_partial_call_sig };
SYS_FUNC(ftf_partial_func_get, ft_partial_func_get, "partial.func");
SYS_FUNC(ftf_partial_args_get, ft_partial_args_get, "partial.args");
SYS_FUNC(ftf_partial_kw_get, ft_partial_kw_get, "partial.keywords");
SYS_FUNC(ftf_partial_readonly, ft_partial_readonly, "partial.readonly");
SYS_FUNC(ftf_partial_get, ft_partial_get, "partial.__get__");
SYS_FUNC(ftf_partial_repr, ft_partial_repr, "partial.__repr__");
SYS_FUNC(ftf_partial_reduce, ft_partial_reduce, "partial.__reduce__");
SYS_FUNC(ftf_partial_setstate, ft_partial_setstate, "partial.__setstate__");
SYS_FUNC(ftf_partial_delattr, ft_partial_delattr, "partial.__delattr__");
SYS_FUNC(ftf_partial_cgi, ft_partial_class_getitem, "partial.__class_getitem__");

static rt_slot ft_partial_slots[] = {
    IOS("__new__", ftf_partial_new),
    IOS("__call__", ftf_partial_call),
    IOS("__get__", ftf_partial_get),
    IOS("__repr__", ftf_partial_repr),
    IOS("__reduce__", ftf_partial_reduce),
    IOS("__setstate__", ftf_partial_setstate),
    IOS("__delattr__", ftf_partial_delattr),
};

rt_class rt_nc__functools_partial = {
    .name = "partial",
    .slots = ft_partial_slots,
    .nslots = (int32_t)(sizeof ft_partial_slots / sizeof ft_partial_slots[0]),
    .size = sizeof(rt_partial_obj),
};

/* ---------- _lru_cache_wrapper(user_function, maxsize, typed, cache_info_type) ---------- */

#define FT_LRU_INLINE_ARGS 3

typedef struct ft_lru_node {
    struct ft_lru_node *prev;
    struct ft_lru_node *next;
    uint64_t hash;
    rt_val result;
    rt_val inline_args[FT_LRU_INLINE_ARGS]; /* pos[0..] followed by kv[0..], up to 3 total inline */
    rt_val *extra_args;                     /* overflow args when npos + nkw > FT_LRU_INLINE_ARGS */
    const rt_name **kw_names;               /* interned rt_name*[nkw], NULL when nkw == 0 */
    int32_t npos;
    int32_t nkw;
    uint8_t fast_single;                    /* 1 iff (!typed && nkw == 0 && npos == 1 && exact int/str) */
} ft_lru_node;

static ft_lru_node ft_lru_tomb_node;
#define FT_LRU_TOMB (&ft_lru_tomb_node)

typedef struct ft_lru_obj {
    rt_obj hdr;
    rt_val user_function;
    rt_val cache_info_type;
    ft_lru_node **buckets;   /* open-addressing hash table (power of 2; NULL=empty, FT_LRU_TOMB=deleted) */
    ft_lru_node *head;       /* MRU end (only maintained when maxsize > 0) */
    ft_lru_node *tail;       /* LRU end (only maintained when maxsize > 0) */
    int64_t maxsize;         /* -1 = unbounded (None), 0 = disabled, >0 = bounded */
    int64_t hits;
    int64_t misses;
    int64_t count;           /* live entries */
    int64_t used;            /* live + tombstones */
    int64_t cap;             /* bucket array length (0 or power of 2 >= 8) */
    uint64_t version;        /* bumped on structural mutation for re-entrancy safety */
    uint8_t typed;
} ft_lru_obj;

static ft_lru_obj *ft_lru_self(rt_val v, const char *meth)
{
    if (!rt_val_is_obj(v) || rt_val_obj_ptr(v)->cls != &ft_lru_cls)
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'functools._lru_cache_wrapper' object", meth);
    return (ft_lru_obj *)rt_val_obj_ptr(v);
}

static inline rt_val ft_val_type_fast(rt_val v)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT: case RT_T_BIG: return rt_val_class(&rt_type_int);
    case RT_T_FLOAT: return rt_val_class(&rt_type_float);
    case RT_T_BOOL: return rt_val_class(&rt_type_bool);
    case RT_T_NONE: return rt_val_class(&rt_type_NoneType);
    case RT_T_STR: return rt_val_class(&rt_type_str);
    case RT_T_TUPLE: return rt_val_class(&rt_type_tuple);
    case RT_T_OBJ: return rt_val_class(rt_val_obj_ptr(v)->cls);
    case RT_T_FUNC: return rt_val_class(&rt_type_function);
    case RT_T_BOUND: return rt_val_class(&rt_type_method);
    case RT_T_BYTES: return rt_val_class(&rt_type_bytes);
    case RT_T_COMPLEX: return rt_val_class(&rt_type_complex);
    case RT_T_SET: return rt_val_class(rt_val_set_ptr(v)->frozen ? &rt_type_frozenset : &rt_type_set);
    case RT_T_RANGE: return rt_val_class(&rt_type_range);
    default: return rt_val_type(v);
    }
}

static inline uint64_t ft_hash_val_fast(rt_val v)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT:
    case RT_T_BOOL:
        return (uint64_t)mix64((uint64_t)rt_val_i48(v));
    case RT_T_NONE:
        return 0x3243F6A8885A308DULL;
    case RT_T_CLASS:
        return (uint64_t)mix64((uint64_t)(uintptr_t)rt_val_class_ptr(v));
    case RT_T_FUNC:
        return (uint64_t)mix64((uint64_t)(uintptr_t)rt_val_func_ptr(v));
    default:
        /* Calls rt_val_hash(), which raises TypeError("unhashable type: '...'") on unhashable values */
        return (uint64_t)rt_val_hash(v);
    }
}

static inline bool ft_val_same_key(rt_val a, rt_val b)
{
    if (a.bits == b.bits) {
        if (!rt_val_is_float(a) || !isnan(rt_val_flt(a))) return true;
        return false;
    }
    return rt_key_eq(a, b);
}

static inline rt_val ft_lru_node_arg(const ft_lru_node *node, int64_t idx)
{
    return idx < FT_LRU_INLINE_ARGS ? node->inline_args[idx] : node->extra_args[idx - FT_LRU_INLINE_ARGS];
}

static uint64_t ft_lru_hash_call(const rt_val *pos, int64_t npos,
                                 const char *const *kn, const rt_val *kv, int64_t nkw,
                                 uint8_t typed, uint8_t fast_single,
                                 const rt_name **kw_interned)
{
    if (fast_single) {
        return ft_hash_val_fast(pos[0]) ^ 0x9E3779B97F4A7C15ULL;
    }
    uint64_t h = 0x345678ULL ^ ((uint64_t)npos * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)nkw * 0xBF58476D1CE4E5B9ULL);
    for (int64_t i = 0; i < npos; i++) {
        uint64_t hv = ft_hash_val_fast(pos[i]);
        h = (h ^ hv) * 1000003ULL;
    }
    for (int64_t j = 0; j < nkw; j++) {
        const rt_name *nm = rt_name_c(kn[j]);
        if (kw_interned) kw_interned[j] = nm;
        uint64_t hk = (uint64_t)nm->dict_hash;
        uint64_t hv = ft_hash_val_fast(kv[j]);
        h = (h ^ hk) * 1000003ULL;
        h = (h ^ hv) * 1000003ULL;
    }
    if (typed) {
        for (int64_t i = 0; i < npos; i++) {
            rt_val tv = ft_val_type_fast(pos[i]);
            h = (h ^ (uint64_t)tv.bits) * 1000003ULL;
        }
        for (int64_t j = 0; j < nkw; j++) {
            rt_val tv = ft_val_type_fast(kv[j]);
            h = (h ^ (uint64_t)tv.bits) * 1000003ULL;
        }
    }
    h ^= h >> 33;
    return h;
}

static bool ft_lru_node_matches(const ft_lru_node *node, uint64_t h,
                                const rt_val *pos, int64_t npos,
                                const rt_name *const *kw_names, const rt_val *kv, int64_t nkw,
                                uint8_t typed, uint8_t fast_single)
{
    if (node->hash != h) return false;
    if (node->npos != (int32_t)npos || node->nkw != (int32_t)nkw || node->fast_single != fast_single) return false;
    for (int64_t j = 0; j < nkw; j++) {
        if (node->kw_names[j] != kw_names[j]) return false;
    }
    if (typed) {
        for (int64_t i = 0; i < npos; i++) {
            rt_val ts = ft_val_type_fast(ft_lru_node_arg(node, i));
            rt_val tc = ft_val_type_fast(pos[i]);
            if (ts.bits != tc.bits) return false;
        }
        for (int64_t j = 0; j < nkw; j++) {
            rt_val ts = ft_val_type_fast(ft_lru_node_arg(node, npos + j));
            rt_val tc = ft_val_type_fast(kv[j]);
            if (ts.bits != tc.bits) return false;
        }
    }
    for (int64_t i = 0; i < npos; i++) {
        if (!ft_val_same_key(ft_lru_node_arg(node, i), pos[i])) return false;
    }
    for (int64_t j = 0; j < nkw; j++) {
        if (!ft_val_same_key(ft_lru_node_arg(node, npos + j), kv[j])) return false;
    }
    return true;
}

static void ft_lru_rehash(ft_lru_obj *self, int64_t min_live)
{
    int64_t new_cap = 8;
    while (new_cap < min_live * 3) {
        if (new_cap > ((int64_t)1 << 29)) rt_fail("MemoryError", "");
        new_cap <<= 1;
    }
    ft_lru_node **nb = (ft_lru_node **)rt_alloc_kind((size_t)new_cap * sizeof(ft_lru_node *), RT_GCK_PTRS);
    uint64_t mask = (uint64_t)(new_cap - 1);
    if (self->buckets && self->cap > 0) {
        for (int64_t k = 0; k < self->cap; k++) {
            ft_lru_node *node = self->buckets[k];
            if (!node || node == FT_LRU_TOMB) continue;
            uint64_t perturb = node->hash;
            uint64_t i = perturb & mask;
            while (nb[i] != NULL) {
                perturb >>= 5;
                i = (i * 5u + perturb + 1u) & mask;
            }
            nb[i] = node;
        }
    }
    rt_gc_wb_range(nb, (size_t)new_cap * sizeof(ft_lru_node *));
    self->buckets = nb;
    self->cap = new_cap;
    self->used = self->count;
    self->version++;
    rt_gc_wb_range(self, sizeof *self);
}

static void ft_lru_table_insert(ft_lru_obj *self, ft_lru_node *node)
{
    if (self->cap == 0 || (self->used + 1) * 3 > self->cap * 2) {
        ft_lru_rehash(self, self->count + 1);
    }
    uint64_t mask = (uint64_t)(self->cap - 1);
    uint64_t perturb = node->hash;
    uint64_t i = perturb & mask;
    for (;;) {
        ft_lru_node *cur = self->buckets[i];
        if (!cur) {
            self->buckets[i] = node;
            rt_gc_wb(&self->buckets[i]);
            self->used++;
            self->count++;
            self->version++;
            return;
        }
        if (cur == FT_LRU_TOMB) {
            self->buckets[i] = node;
            rt_gc_wb(&self->buckets[i]);
            self->count++;
            self->version++;
            return;
        }
        perturb >>= 5;
        i = (i * 5u + perturb + 1u) & mask;
    }
}

static void ft_lru_table_remove_ptr(ft_lru_obj *self, ft_lru_node *victim)
{
    uint64_t mask = (uint64_t)(self->cap - 1);
    uint64_t perturb = victim->hash;
    uint64_t i = perturb & mask;
    for (;;) {
        ft_lru_node *cur = self->buckets[i];
        if (!cur) return;
        if (cur == victim) {
            self->buckets[i] = FT_LRU_TOMB;
            self->count--;
            self->version++;
            return;
        }
        perturb >>= 5;
        i = (i * 5u + perturb + 1u) & mask;
    }
}

static inline void ft_lru_move_to_front(ft_lru_obj *self, ft_lru_node *node)
{
    if (self->head == node) return;
    if (node->prev) {
        node->prev->next = node->next;
        rt_gc_wb(&node->prev->next);
    }
    if (node->next) {
        node->next->prev = node->prev;
        rt_gc_wb(&node->next->prev);
    } else {
        self->tail = node->prev;
    }
    node->prev = NULL;
    node->next = self->head;
    if (self->head) {
        self->head->prev = node;
        rt_gc_wb(&self->head->prev);
    } else {
        self->tail = node;
    }
    self->head = node;
    rt_gc_wb_range(node, sizeof *node);
    rt_gc_wb_range(self, sizeof *self);
}

static void ft_lru_push_front(ft_lru_obj *self, ft_lru_node *node)
{
    node->prev = NULL;
    node->next = self->head;
    if (self->head) {
        self->head->prev = node;
        rt_gc_wb(&self->head->prev);
    } else {
        self->tail = node;
    }
    self->head = node;
    rt_gc_wb_range(node, sizeof *node);
    rt_gc_wb_range(self, sizeof *self);
}

static ft_lru_node *ft_lru_pop_tail(ft_lru_obj *self)
{
    ft_lru_node *victim = self->tail;
    if (!victim) return NULL;
    if (victim->prev) {
        self->tail = victim->prev;
        self->tail->next = NULL;
        rt_gc_wb(&self->tail->next);
    } else {
        self->head = NULL;
        self->tail = NULL;
    }
    victim->prev = NULL;
    victim->next = NULL;
    rt_gc_wb_range(self, sizeof *self);
    return victim;
}

static void ft_lru_fill_node(ft_lru_node *node, uint64_t h, rt_val result,
                             const rt_val *pos, int64_t npos,
                             const rt_name *const *kw_names, const rt_val *kv, int64_t nkw,
                             uint8_t fast_single)
{
    node->hash = h;
    node->result = result;
    node->npos = (int32_t)npos;
    node->nkw = (int32_t)nkw;
    node->fast_single = fast_single;
    int64_t total = npos + nkw;
    rt_val *extra = NULL;
    if (total > FT_LRU_INLINE_ARGS) {
        extra = (rt_val *)rt_alloc_kind((size_t)(total - FT_LRU_INLINE_ARGS) * sizeof(rt_val), RT_GCK_VALS);
    }
    for (int64_t i = 0; i < npos; i++) {
        if (i < FT_LRU_INLINE_ARGS) node->inline_args[i] = pos[i];
        else extra[i - FT_LRU_INLINE_ARGS] = pos[i];
    }
    for (int64_t j = 0; j < nkw; j++) {
        int64_t idx = npos + j;
        if (idx < FT_LRU_INLINE_ARGS) node->inline_args[idx] = kv[j];
        else extra[idx - FT_LRU_INLINE_ARGS] = kv[j];
    }
    for (int64_t k = total; k < FT_LRU_INLINE_ARGS; k++) {
        node->inline_args[k] = rt_val_none();
    }
    node->extra_args = extra;
    if (extra) rt_gc_wb_range(extra, (size_t)(total - FT_LRU_INLINE_ARGS) * sizeof(rt_val));
    if (nkw > 0) {
        const rt_name **kns = (const rt_name **)rt_alloc_kind((size_t)nkw * sizeof(const rt_name *), RT_GCK_PTRS);
        memcpy(kns, kw_names, (size_t)nkw * sizeof(const rt_name *));
        rt_gc_wb_range(kns, (size_t)nkw * sizeof(const rt_name *));
        node->kw_names = kns;
    } else {
        node->kw_names = NULL;
    }
    rt_gc_wb_range(node, sizeof *node);
}

static ft_lru_node *ft_lru_find(ft_lru_obj *self, uint64_t h,
                                const rt_val *pos, int64_t npos,
                                const rt_name *const *kw_names, const rt_val *kv, int64_t nkw,
                                uint8_t typed, uint8_t fast_single)
{
restart:
    if (self->count == 0 || !self->buckets) return NULL;
    uint64_t mask = (uint64_t)(self->cap - 1);
    uint64_t perturb = h;
    uint64_t i = perturb & mask;
    uint64_t ver = self->version;
    for (;;) {
        ft_lru_node *node = self->buckets[i];
        if (!node) return NULL;
        if (node != FT_LRU_TOMB && node->hash == h &&
            node->npos == (int32_t)npos && node->nkw == (int32_t)nkw &&
            node->fast_single == fast_single) {
            if (ft_lru_node_matches(node, h, pos, npos, kw_names, kv, nkw, typed, fast_single)) {
                if (self->version != ver) goto restart;
                return node;
            }
            if (self->version != ver) goto restart;
        }
        perturb >>= 5;
        i = (i * 5u + perturb + 1u) & mask;
    }
}

static rt_val *ft_lru_call_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                                const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1) rt_fail("TypeError", "descriptor '__call__' requires a 'functools._lru_cache_wrapper' object");
    ft_lru_obj *self = ft_lru_self(pos[0], "__call__");
    rt_val *cargs = pos + 1;
    int64_t ncargs = npos - 1;

    /* maxsize == 0: no caching, no key hashing, only miss count + call-through */
    if (self->maxsize == 0) {
        bool mt = rt_mt_is_active();
        if (mt) rt_obj_lock(self);
        self->misses++;
        if (mt) rt_obj_unlock(self);
        ft_call_ret = nkw > 0 ? rt_call_kw(self->user_function, cargs, ncargs, kn, kv, nkw)
                              : rt_val_call(self->user_function, cargs, ncargs);
        *out_n = 1;
        return &ft_call_ret;
    }

    uint8_t typed = self->typed;
    uint8_t fast_single = (!typed && nkw == 0 && ncargs == 1 &&
                           (rt_val_is_int(cargs[0]) || rt_val_is_big(cargs[0]) || rt_val_is_str(cargs[0]))) ? 1u : 0u;

    const rt_name *kw_stack[16];
    const rt_name **kw_names = NULL;
    if (nkw > 0) {
        kw_names = nkw <= 16 ? kw_stack : (const rt_name **)rt_alloc_kind((size_t)nkw * sizeof(const rt_name *), RT_GCK_PTRS);
    }

    /* Compute key hash BEFORE acquiring lock (raises TypeError("unhashable type: '...'") on unhashable args) */
    uint64_t h = ft_lru_hash_call(cargs, ncargs, kn, kv, nkw, typed, fast_single, kw_names);

    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(self);
    ft_lru_node *hit = ft_lru_find(self, h, cargs, ncargs, kw_names, kv, nkw, typed, fast_single);
    if (hit) {
        rt_val res = hit->result;
        if (self->maxsize > 0) ft_lru_move_to_front(self, hit);
        self->hits++;
        if (mt) rt_obj_unlock(self);
        ft_call_ret = res;
        *out_n = 1;
        return &ft_call_ret;
    }
    self->misses++;
    if (mt) rt_obj_unlock(self);

    /* Call user_function OUTSIDE the lock (safe for recursion, re-entrancy, and concurrency) */
    rt_val result = nkw > 0 ? rt_call_kw(self->user_function, cargs, ncargs, kn, kv, nkw)
                            : rt_val_call(self->user_function, cargs, ncargs);

    /* Re-acquire lock and insert if not concurrently/re-entrantly added */
    mt = rt_mt_is_active();
    if (mt) rt_obj_lock(self);
    if (!ft_lru_find(self, h, cargs, ncargs, kw_names, kv, nkw, typed, fast_single)) {
        if (self->maxsize < 0) {
            /* Unbounded fast path: no LRU list maintenance */
            ft_lru_node *node = (ft_lru_node *)rt_alloc(sizeof(ft_lru_node));
            ft_lru_fill_node(node, h, result, cargs, ncargs, kw_names, kv, nkw, fast_single);
            ft_lru_table_insert(self, node);
        } else if (self->count >= self->maxsize) {
            /* Bounded & full: evict tail node and recycle it */
            ft_lru_node *victim = ft_lru_pop_tail(self);
            if (victim) {
                ft_lru_table_remove_ptr(self, victim);
            } else {
                victim = (ft_lru_node *)rt_alloc(sizeof(ft_lru_node));
            }
            ft_lru_fill_node(victim, h, result, cargs, ncargs, kw_names, kv, nkw, fast_single);
            ft_lru_push_front(self, victim);
            ft_lru_table_insert(self, victim);
        } else {
            /* Bounded & not full */
            ft_lru_node *node = (ft_lru_node *)rt_alloc(sizeof(ft_lru_node));
            ft_lru_fill_node(node, h, result, cargs, ncargs, kw_names, kv, nkw, fast_single);
            ft_lru_push_front(self, node);
            ft_lru_table_insert(self, node);
        }
    }
    if (mt) rt_obj_unlock(self);

    ft_call_ret = result;
    *out_n = 1;
    return &ft_call_ret;
}

static const char *const ft_lru_ctor_names[4] = { "user_function", "maxsize", "typed", "cache_info_type" };

static rt_val *ft_lru_new_bind(const rt_func *fn, rt_val *pos, int64_t npos,
                               const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1 || !rt_val_is_class(pos[0]) || !rt_class_is_subclass(rt_val_class_ptr(pos[0]), &ft_lru_cls))
        rt_fail("TypeError", "_lru_cache_wrapper.__new__(X): X is not a subtype of _lru_cache_wrapper");
    int64_t np = npos - 1;
    if (np > 4) rt_fail_fmt("TypeError", "lru_cache() takes at most 4 positional arguments (%lld given)", (long long)np);

    rt_val vals[4];
    bool set[4] = { false, false, false, false };
    for (int i = 0; i < 4; i++) vals[i] = rt_val_dummy();
    for (int64_t i = 0; i < np; i++) {
        vals[i] = pos[i + 1];
        set[i] = true;
    }
    for (int64_t j = 0; j < nkw; j++) {
        int idx = -1;
        for (int i = 0; i < 4; i++) {
            if (strcmp(kn[j], ft_lru_ctor_names[i]) == 0) { idx = i; break; }
        }
        if (idx < 0) rt_fail_fmt("TypeError", "lru_cache() got an unexpected keyword argument '%s'", kn[j]);
        if (set[idx]) rt_fail_fmt("TypeError", "argument for lru_cache() given by name ('%s') and position (%d)", kn[j], idx + 1);
        vals[idx] = kv[j];
        set[idx] = true;
    }
    for (int i = 0; i < 4; i++) {
        if (!set[i]) rt_fail_fmt("TypeError", "lru_cache() missing required argument '%s' (pos %d)", ft_lru_ctor_names[i], i + 1);
    }

    rt_val user_function = vals[0];
    rt_val maxsize_v = vals[1];
    rt_val typed_v = vals[2];
    rt_val cache_info_type = vals[3];

    if (!rt_val_truthy(rt_f3_callable(&user_function, 1)))
        rt_fail("TypeError", "the first argument must be callable");

    int64_t maxsize = -1;
    if (rt_val_is_none(maxsize_v)) {
        maxsize = -1;
    } else {
        rt_val mv = maxsize_v;
        if (rt_val_is_obj(mv) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&mv, RT_T_INT);
        rt_int iv = 0;
        if (rt_big_to_i64(mv, &iv)) {
            maxsize = iv < 0 ? 0 : iv;
        } else if (rt_val_is_big(mv)) {
            maxsize = rt_val_lt(mv, rt_val_int(0)) ? 0 : INT64_MAX;
        } else {
            rt_fail("TypeError", "maxsize should be integer or None");
        }
    }

    ft_lru_obj *w = (ft_lru_obj *)rt_obj_new(&ft_lru_cls, sizeof(ft_lru_obj));
    w->user_function = user_function;
    w->cache_info_type = cache_info_type;
    w->buckets = NULL;
    w->head = NULL;
    w->tail = NULL;
    w->maxsize = maxsize;
    w->hits = 0;
    w->misses = 0;
    w->count = 0;
    w->used = 0;
    w->cap = 0;
    w->version = 0;
    w->typed = rt_val_truthy(typed_v) ? 1u : 0u;
    rt_gc_wb_range(w, sizeof *w);

    ft_call_ret = rt_val_obj(&w->hdr);
    *out_n = 1;
    return &ft_call_ret;
}

static rt_val ft_lru_cache_info(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cache_info() takes no arguments (%lld given)", (long long)(n - 1));
    ft_lru_obj *self = ft_lru_self(a[0], "cache_info");
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(self);
    int64_t hits = self->hits;
    int64_t misses = self->misses;
    int64_t maxsize = self->maxsize;
    int64_t currsize = self->count;
    if (mt) rt_obj_unlock(self);
    rt_val ci[4];
    ci[0] = rt_val_int(hits);
    ci[1] = rt_val_int(misses);
    ci[2] = maxsize < 0 ? rt_val_none() : rt_val_int(maxsize);
    ci[3] = rt_val_int(currsize);
    return rt_val_call(self->cache_info_type, ci, 4);
}

static rt_val ft_lru_cache_clear(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "cache_clear() takes no arguments (%lld given)", (long long)(n - 1));
    ft_lru_obj *self = ft_lru_self(a[0], "cache_clear");
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(self);
    self->buckets = NULL;
    self->head = NULL;
    self->tail = NULL;
    self->count = 0;
    self->used = 0;
    self->cap = 0;
    self->hits = 0;
    self->misses = 0;
    self->version++;
    if (mt) rt_obj_unlock(self);
    return rt_val_none();
}

static rt_val ft_lru_get(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "__get__() takes 1 or 2 arguments");
    (void)ft_lru_self(a[0], "__get__");
    if (rt_val_is_none(a[1])) return a[0];
    return rt_bound_new(a[1], a[0]);
}

static rt_val ft_lru_copy(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__copy__() takes no arguments (%lld given)", (long long)(n - 1));
    (void)ft_lru_self(a[0], "__copy__");
    return a[0];
}

static rt_val ft_lru_deepcopy(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "__deepcopy__() takes exactly one argument (%lld given)", (long long)(n - 1));
    (void)ft_lru_self(a[0], "__deepcopy__");
    return a[0];
}

static rt_val ft_lru_reduce(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "__reduce__() takes no arguments (%lld given)", (long long)(n - 1));
    (void)ft_lru_self(a[0], "__reduce__");
    return rt_val_getattr(a[0], rt_name_c("__qualname__"));
}

static const rt_sig ft_lru_new_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1, .bind = ft_lru_new_bind };
static rt_func ftf_lru_new = { .fn = ft_return_slot, .name = "_lru_cache_wrapper.__new__", .nparams = -1, .sig = &ft_lru_new_sig };
static const rt_sig ft_lru_call_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1, .bind = ft_lru_call_bind };
static rt_func ftf_lru_call = { .fn = ft_return_slot, .name = "_lru_cache_wrapper.__call__", .nparams = -1, .sig = &ft_lru_call_sig };
SYS_FUNC(ftf_lru_info, ft_lru_cache_info, "_lru_cache_wrapper.cache_info");
SYS_FUNC(ftf_lru_clear, ft_lru_cache_clear, "_lru_cache_wrapper.cache_clear");
SYS_FUNC(ftf_lru_get, ft_lru_get, "_lru_cache_wrapper.__get__");
SYS_FUNC(ftf_lru_copy, ft_lru_copy, "_lru_cache_wrapper.__copy__");
SYS_FUNC(ftf_lru_deepcopy, ft_lru_deepcopy, "_lru_cache_wrapper.__deepcopy__");
SYS_FUNC(ftf_lru_reduce, ft_lru_reduce, "_lru_cache_wrapper.__reduce__");
SYS_FUNC(ftf_lru_isc, ft_no_subclass_lru, "_lru_cache_wrapper.__init_subclass__");

static rt_slot ft_lru_slots[] = {
    IOS("__new__", ftf_lru_new),
    IOS("__call__", ftf_lru_call),
    IOS("cache_info", ftf_lru_info),
    IOS("cache_clear", ftf_lru_clear),
    IOS("__get__", ftf_lru_get),
    IOS("__copy__", ftf_lru_copy),
    IOS("__deepcopy__", ftf_lru_deepcopy),
    IOS("__reduce__", ftf_lru_reduce),
};

static rt_class ft_lru_cls = {
    .name = "_lru_cache_wrapper",
    .slots = ft_lru_slots,
    .nslots = (int32_t)(sizeof ft_lru_slots / sizeof ft_lru_slots[0]),
    .size = sizeof(ft_lru_obj),
};

/* ---------- module initialization ---------- */

static void ft_init_classes(void)
{
    if (ft_classes_ready) return;
    ft_classes_ready = 1;
    rt_cls_enable();

    rt_class_init(&ft_placeholder_cls);
    rt_class_init(&ft_kw_cls);
    rt_class_init(&rt_nc__functools_partial);
    rt_class_init(&ft_lru_cls);

    const rt_name *n_mod = rt_name_c("__module__");
    const rt_name *n_isc = rt_name_c("__init_subclass__");
    rt_val mod_ft = cstr_val("functools");

    ntab_put((ntab **)&ft_placeholder_cls.extra, n_mod, mod_ft);
    ntab_put((ntab **)&ft_placeholder_cls.extra, n_isc, rt_classmethod_new(sys_func_val(&ftf_ph_isc)));

    ntab_put((ntab **)&ft_kw_cls.extra, n_mod, mod_ft);
    ntab_put((ntab **)&ft_kw_cls.extra, n_isc, rt_classmethod_new(sys_func_val(&ftf_kw_isc)));
    ntab_put((ntab **)&ft_kw_cls.extra, rt_name_c("__hash__"), rt_val_none());
    ntab_put((ntab **)&ft_kw_cls.extra, rt_name_c("obj"),
             rt_property_new(sys_func_val(&ftf_kw_obj_get), sys_func_val(&ftf_kw_obj_set), sys_func_val(&ftf_kw_obj_del), rt_val_none()));

    ntab_put((ntab **)&rt_nc__functools_partial.extra, n_mod, mod_ft);
    ntab_put((ntab **)&rt_nc__functools_partial.extra, rt_name_c("func"),
             rt_property_new(sys_func_val(&ftf_partial_func_get), sys_func_val(&ftf_partial_readonly), sys_func_val(&ftf_partial_readonly), rt_val_none()));
    ntab_put((ntab **)&rt_nc__functools_partial.extra, rt_name_c("args"),
             rt_property_new(sys_func_val(&ftf_partial_args_get), sys_func_val(&ftf_partial_readonly), sys_func_val(&ftf_partial_readonly), rt_val_none()));
    ntab_put((ntab **)&rt_nc__functools_partial.extra, rt_name_c("keywords"),
             rt_property_new(sys_func_val(&ftf_partial_kw_get), sys_func_val(&ftf_partial_readonly), sys_func_val(&ftf_partial_readonly), rt_val_none()));
    ntab_put((ntab **)&rt_nc__functools_partial.extra, rt_name_c("__class_getitem__"),
             rt_classmethod_new(sys_func_val(&ftf_partial_cgi)));

    ntab_put((ntab **)&ft_lru_cls.extra, n_mod, mod_ft);
    ntab_put((ntab **)&ft_lru_cls.extra, n_isc, rt_classmethod_new(sys_func_val(&ftf_lru_isc)));

    rt_gc_class_wb(&ft_placeholder_cls);
    rt_gc_class_wb(&ft_kw_cls);
    rt_gc_class_wb(&rt_nc__functools_partial);
    rt_gc_class_wb(&ft_lru_cls);
    rt_mro_cache_invalidate();
}

static void nm_build__functools(rt_obj *m)
{
    ft_init_classes();
    nm_set(m, "__doc__", cstr_val("Tools that operate on functions."));
    nm_set(m, "Placeholder", rt_val_obj(&ft_placeholder_obj));
    nm_set(m, "_PlaceholderType", rt_val_class(&ft_placeholder_cls));
    nm_set(m, "partial", rt_val_class(&rt_nc__functools_partial));
    nm_set(m, "reduce", sys_func_val(&ftf_reduce));
    nm_set(m, "cmp_to_key", sys_func_val(&ftf_cmp_to_key));
    nm_set(m, "_lru_cache_wrapper", rt_val_class(&ft_lru_cls));
}

void rt_reg_mod__functools(void) { rt_native_register("_functools", nm_build__functools); }
