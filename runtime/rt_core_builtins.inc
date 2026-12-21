/* Native cores `builtins` (as a module value) and `_weakref` (C in CPython: Python/bltinmodule.c, Modules/_weakref.c). Included by rt.c after
 * rt_core_posix.inc.
 * builtins: abs, len, repr, ord, chr and the classes the runtime has as values (the builtin types and the exception classes), plus Ellipsis and
 * NotImplemented. The rest of the builtins are compiler builtins (calls only); `builtins.<other>` is an AttributeError (docs/GAPS.md).
 * _weakref: GC-integrated ref (ReferenceType) with weak referent clearing, cached dead hash, identity equality when dead, post-sweep callback
 * dispatch, and _remove_dead_weakref. */

static rt_val bi_abs(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "abs() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_abs(a[0]);
}

static rt_val bi_len(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "len() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int(rt_val_len(a[0]));
}

static rt_val bi_repr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "repr() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_str(rt_val_repr(a[0]));
}

static rt_val bi_ord(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "ord() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int(rt_ord_val(a[0]));
}

static rt_val bi_chr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "chr() takes exactly one argument (%lld given)", (long long)n);
    if (rt_val_is_obj(a[0]) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&a[0], RT_T_INT);
    if (!rt_val_is_int(a[0]) && !rt_val_is_bool(a[0])) {
        rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[0]));
    }
    return rt_val_str(rt_chr(rt_val_i48(a[0])));
}

static rt_val bi_all(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "all() takes exactly one argument (%lld given)", (long long)n);
    rt_iter it = rt_val_iter(a[0]);
    rt_val v;
    while (rt_iter_next(&it, &v)) {
        if (!rt_val_truthy(v)) return rt_val_bool(false);
    }
    return rt_val_bool(true);
}

static rt_val bi_any(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "any() takes exactly one argument (%lld given)", (long long)n);
    rt_iter it = rt_val_iter(a[0]);
    rt_val v;
    while (rt_iter_next(&it, &v)) {
        if (rt_val_truthy(v)) return rt_val_bool(true);
    }
    return rt_val_bool(false);
}

rt_val rt_f3_input(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "input expected at most 1 argument, got %lld", (long long)n);
    rt_dict *mods = rt_sys_modules();
    rt_val sys_mod;
    if (rt_dict_lookup(mods, rt_val_str(RT_STR("sys")), &sys_mod)) {
        rt_val miss = rt_val_dummy();
        rt_val sin = rt_val_getattr_default(sys_mod, rt_name_c("stdin"), miss);
        if (rt_val_is_dummy(sin) || rt_val_is_none(sin)) rt_fail("RuntimeError", "input(): lost sys.stdin");
        rt_val sout = rt_val_getattr_default(sys_mod, rt_name_c("stdout"), miss);
        if (rt_val_is_dummy(sout) || rt_val_is_none(sout)) rt_fail("RuntimeError", "input(): lost sys.stdout");
        if (n == 1 && !rt_val_is_none(a[0])) {
            rt_val p = rt_val_str(rt_val_to_str(a[0]));
            rt_val_call_method(sout, "write", &p, 1);
            rt_val fl = rt_val_getattr_default(sout, rt_name_c("flush"), miss);
            if (!rt_val_is_dummy(fl) && !rt_val_is_none(fl)) rt_val_call(fl, NULL, 0);
        }
        rt_val line_v = rt_val_call_method(sin, "readline", NULL, 0);
        if (rt_val_is_obj(line_v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&line_v, RT_T_STR);
        if (!rt_val_is_str(line_v)) rt_fail("TypeError", "readline() did not return str");
        rt_str line = *rt_val_str_ptr(line_v);
        if (line.len == 0) rt_fail("EOFError", "EOF when reading a line");
        int64_t end = line.len;
        if (end > 0 && line.p[end - 1] == '\n') end--;
        return rt_val_str(make_str(line.p, (size_t)end));
    }
    if (n == 1 && !rt_val_is_none(a[0])) {
        rt_str ps = rt_val_to_str(a[0]);
        if (ps.len > 0) out_bytes(ps.p, (size_t)ps.len);
    }
    out_flush();
    size_t cap = 64, len = 0;
    char *buf = malloc(cap);
    if (!buf) rt_fail("MemoryError", "out of memory");
    int ch;
    while ((ch = fgetc(stdin)) != EOF) {
        if (len + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); rt_fail("MemoryError", "out of memory"); }
            buf = nb;
        }
        buf[len++] = (char)ch;
        if (ch == '\n') break;
    }
    if (len == 0) { free(buf); rt_fail("EOFError", "EOF when reading a line"); }
    if (len > 0 && buf[len - 1] == '\n') {
        len--;
        if (len > 0 && buf[len - 1] == '\r') len--;
    }
    rt_str out = make_str(buf, len);
    free(buf);
    return rt_val_str(out);
}

SYS_FUNC(bif_abs, bi_abs, "abs");
SYS_FUNC(bif_len, bi_len, "len");
SYS_FUNC(bif_repr, bi_repr, "repr");
SYS_FUNC(bif_ord, bi_ord, "ord");
SYS_FUNC(bif_chr, bi_chr, "chr");
SYS_FUNC(bif_all, bi_all, "all");
SYS_FUNC(bif_any, bi_any, "any");
SYS_FUNC(bif_input, rt_f3_input, "input");

static void nm_build_builtins(rt_obj *m)
{
    nm_set(m, "abs", sys_func_val(&bif_abs));
    nm_set(m, "len", sys_func_val(&bif_len));
    nm_set(m, "repr", sys_func_val(&bif_repr));
    nm_set(m, "ord", sys_func_val(&bif_ord));
    nm_set(m, "chr", sys_func_val(&bif_chr));
    nm_set(m, "all", sys_func_val(&bif_all));
    nm_set(m, "any", sys_func_val(&bif_any));
    nm_set(m, "input", sys_func_val(&bif_input));
    if (rt_io_open_val_hook) nm_set(m, "open", rt_io_open_val_hook());
    if (rt_eval_val_hook) nm_set(m, "eval", rt_eval_val_hook());
    if (rt_exec_val_hook) nm_set(m, "exec", rt_exec_val_hook());
    if (rt_compile_val_hook) nm_set(m, "compile", rt_compile_val_hook());
    nm_set(m, "int", rt_val_class(&rt_type_int));
    nm_set(m, "float", rt_val_class(&rt_type_float));
    nm_set(m, "bool", rt_val_class(&rt_type_bool));
    nm_set(m, "str", rt_val_class(&rt_type_str));
    nm_set(m, "list", rt_val_class(&rt_type_list));
    nm_set(m, "dict", rt_val_class(&rt_type_dict));
    nm_set(m, "tuple", rt_val_class(&rt_type_tuple));
    nm_set(m, "set", rt_val_class(&rt_type_set));
    nm_set(m, "frozenset", rt_val_class(&rt_type_frozenset));
    nm_set(m, "range", rt_val_class(&rt_type_range));
    nm_set(m, "frozendict", rt_val_class(&rt_type_frozendict));
    nm_set(m, "type", rt_val_class(&rt_type_type));
    nm_set(m, "object", rt_val_class(&rt_type_object));
    nm_set(m, "property", rt_val_class(&rt_type_property));
    nm_set(m, "classmethod", rt_val_class(&rt_type_classmethod));
    nm_set(m, "staticmethod", rt_val_class(&rt_type_staticmethod));
    nm_set(m, "complex", rt_val_class(&rt_type_complex));
    nm_set(m, "super", rt_val_class(&rt_type_super));
    nm_set(m, "slice", rt_val_class(&rt_type_slice));
    nm_set(m, "sentinel", rt_val_class(&rt_type_sentinel));
    nm_set(m, "bytes", rt_val_class(&rt_type_bytes));
    nm_set(m, "bytearray", rt_val_class(&rt_type_bytearray));
    nm_set(m, "memoryview", rt_val_class(&rt_type_memoryview));
    nm_set(m, "BaseException", rt_val_class(&rt_exc_BaseException));
#define BI_EXC(name, base) nm_set(m, #name, rt_val_class(&rt_exc_##name));
    RT_EXC_LIST(BI_EXC)
#undef BI_EXC
    nm_set(m, "IOError", rt_val_class(&rt_exc_OSError));
    nm_set(m, "EnvironmentError", rt_val_class(&rt_exc_OSError));
    nm_set(m, "Ellipsis", rt_ellipsis());
    nm_set(m, "NotImplemented", rt_not_implemented());
    nm_set(m, "__debug__", rt_val_bool(true));
    nm_set(m, "__import__", rt_builtin_import_val());
}

typedef struct rt_weakref_obj {
    rt_obj base;
    /* Exact GC-traced slot (RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1)): traces callback, NOT referent. */
    rt_val callback;
    rt_val referent;
    int64_t cached_hash;
    uint8_t ready;
    uint8_t inited;
    uint8_t has_hash;
} rt_weakref_obj;
_Static_assert(offsetof(rt_weakref_obj, callback) == sizeof(rt_obj), "rt_weakref_obj.callback must follow rt_obj");

typedef struct {
    rt_weakref_obj *wr;
    rt_val cb;
} wr_cb_ent;

static rt_rlock wr_lock = RT_RLOCK_INIT;
static int wr_hooks_registered;
static int wr_draining;
static rt_weakref_obj **wr_young;
static size_t wr_young_len, wr_young_cap;
static rt_weakref_obj **wr_old;
static size_t wr_old_len, wr_old_cap;
static wr_cb_ent *wr_cb_queue;
static size_t wr_cb_qhead, wr_cb_qtail, wr_cb_qcap;
static rt_atomic_u64 wr_cb_pending;

static void wr_enqueue_cb(rt_weakref_obj *wr, rt_val cb)
{
    if (wr_cb_qhead == wr_cb_qtail) {
        wr_cb_qhead = 0;
        wr_cb_qtail = 0;
    } else if (wr_cb_qhead > 0 && wr_cb_qtail == wr_cb_qcap) {
        size_t n = wr_cb_qtail - wr_cb_qhead;
        memmove(wr_cb_queue, wr_cb_queue + wr_cb_qhead, n * sizeof(wr_cb_ent));
        wr_cb_qhead = 0;
        wr_cb_qtail = n;
    }
    if (wr_cb_qtail == wr_cb_qcap) {
        size_t nc = wr_cb_qcap ? wr_cb_qcap * 2u : 64u;
        wr_cb_ent *nq = (wr_cb_ent *)realloc(wr_cb_queue, nc * sizeof(wr_cb_ent));
        if (!nq) return;
        wr_cb_queue = nq;
        wr_cb_qcap = nc;
    }
    wr_cb_queue[wr_cb_qtail].wr = wr;
    wr_cb_queue[wr_cb_qtail].cb = cb;
    wr_cb_qtail++;
    RT_ATOMIC_STORE_RELAXED(&wr_cb_pending, 1u);
}

static void wr_gc_mark_roots(void)
{
    for (size_t i = wr_cb_qhead; i < wr_cb_qtail; i++) {
        rt_gc_mark_ptr((uintptr_t)wr_cb_queue[i].wr);
        if (rt_val_is_ptr(wr_cb_queue[i].cb)) {
            rt_gc_mark_ptr((uintptr_t)rt_val_ptr(wr_cb_queue[i].cb));
        }
    }
}

static int wr_sweep_one(rt_weakref_obj *wr)
{
    if (!wr || rt_gc_is_dead(wr)) return 0;
    if (!wr->ready) return 0;
    void *rptr = rt_val_is_ptr(wr->referent) ? rt_val_ptr(wr->referent) : NULL;
    if (rptr && rt_gc_is_dead(rptr)) {
        wr->referent = rt_val_none();
        wr->ready = 0;
        if (!rt_val_is_none(wr->callback)) {
            rt_val cb = wr->callback;
            wr->callback = rt_val_none();
            wr_enqueue_cb(wr, cb);
        }
        return 0;
    }
    return 1;
}

static void wr_old_push(rt_weakref_obj *wr)
{
    if (wr_old_len == wr_old_cap) {
        size_t nc = wr_old_cap ? wr_old_cap * 2u : 64u;
        rt_weakref_obj **no = (rt_weakref_obj **)realloc(wr_old, nc * sizeof(rt_weakref_obj *));
        if (!no) return;
        wr_old = no;
        wr_old_cap = nc;
    }
    wr_old[wr_old_len++] = wr;
}

static void wr_gc_sweep(void)
{
    if (rt_gc_in_major() && wr_old_len > 0) {
        size_t keep = 0;
        for (size_t i = 0; i < wr_old_len; i++) {
            rt_weakref_obj *wr = wr_old[i];
            if (wr_sweep_one(wr)) wr_old[keep++] = wr;
        }
        wr_old_len = keep;
    }
    if (wr_young_len > 0) {
        for (size_t i = 0; i < wr_young_len; i++) {
            rt_weakref_obj *wr = wr_young[i];
            if (wr_sweep_one(wr)) wr_old_push(wr);
        }
        wr_young_len = 0;
    }
}

static void wr_drain_callbacks(void)
{
    if (!RT_ATOMIC_LOAD_RELAXED(&wr_cb_pending)) return;
    rt_lock_acquire(&wr_lock);
    if (wr_draining || wr_cb_qhead >= wr_cb_qtail) {
        if (wr_cb_qhead >= wr_cb_qtail) RT_ATOMIC_STORE_RELAXED(&wr_cb_pending, 0u);
        rt_lock_release(&wr_lock);
        return;
    }
    wr_draining = 1;
    while (wr_cb_qhead < wr_cb_qtail) {
        wr_cb_ent ent = wr_cb_queue[wr_cb_qhead++];
        rt_lock_release(&wr_lock);
        rt_thread_state *ts = rt_tls_get();
        rt_val saved_cur_exc = ts->cur_exc;
        rt_val saved_handled = ts->handled;
        const char *saved_stack_what = ts->stack_what;
        bool saved_aug_on = ts->aug_on;
        rt_val saved_aug_a = ts->aug_a;
        rt_val saved_aug_b = ts->aug_b;
        ts->aug_on = false;
        rt_try t;
        rt_try_push(&t);
        if (RT_SETJMP(t.jb) == 0) {
            rt_val arg = rt_val_obj(&ent.wr->base);
            (void)rt_val_call(ent.cb, &arg, 1);
            rt_try_pop(&t);
        } else {
            (void)rt_try_caught(&t);
        }
        ts->cur_exc = saved_cur_exc;
        ts->handled = saved_handled;
        ts->stack_what = saved_stack_what;
        ts->aug_on = saved_aug_on;
        ts->aug_a = saved_aug_a;
        ts->aug_b = saved_aug_b;
        rt_lock_acquire(&wr_lock);
    }
    wr_cb_qhead = 0;
    wr_cb_qtail = 0;
    wr_draining = 0;
    RT_ATOMIC_STORE_RELAXED(&wr_cb_pending, 0u);
    rt_lock_release(&wr_lock);
}

static void wr_register(rt_weakref_obj *s)
{
    rt_lock_acquire(&wr_lock);
    if (!wr_hooks_registered) {
        wr_hooks_registered = 1;
        rt_lock_release(&wr_lock);
        rt_gc_add_root_hook(wr_gc_mark_roots);
        rt_gc_add_sweep_hook(wr_gc_sweep);
        rt_gc_set_weakref_drain(wr_drain_callbacks);
        rt_lock_acquire(&wr_lock);
    }
    if (wr_young_len == wr_young_cap) {
        size_t nc = wr_young_cap ? wr_young_cap * 2u : 64u;
        rt_weakref_obj **ny = (rt_weakref_obj **)realloc(wr_young, nc * sizeof(rt_weakref_obj *));
        if (!ny) { rt_lock_release(&wr_lock); rt_fail("MemoryError", ""); }
        wr_young = ny;
        wr_young_cap = nc;
    }
    wr_young[wr_young_len++] = s;
    rt_lock_release(&wr_lock);
}

static rt_class wr_ref_class;

static rt_weakref_obj *wr_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &wr_ref_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'weakref.ReferenceType' object", meth);
    }
    return (rt_weakref_obj *)rt_val_obj_ptr(a[0]);
}

static void wr_check_referent(rt_val o)
{
    if (!rt_val_is_obj(o) && !rt_val_is_func(o) && !rt_val_is_bound(o) && !rt_val_is_class(o) && !rt_val_is_set(o)) {
        rt_fail_fmt("TypeError", "cannot create weak reference to '%s' object", tag_name(o));
    }
}

static void wr_populate(rt_weakref_obj *s, rt_val o, rt_val cb)
{
    s->referent = o;
    s->callback = cb;
    rt_gc_wb_val(&s->callback, cb);
    s->cached_hash = 0;
    s->has_hash = 0;
    s->ready = 1;
    s->inited = 1;
    wr_register(s);
}

static rt_val wr_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "ref.__new__(X): X is not a type object");
    rt_class *c = rt_val_class_ptr(a[0]);
    if (!rt_class_is_subclass(c, &wr_ref_class))
        rt_fail_fmt("TypeError", "ref.__new__(%s): %s is not a subtype of weakref.ReferenceType", c->name, c->name);
    if (n < 2) rt_fail("TypeError", "__new__() missing required argument 'object' (pos 1)");
    if (n > 3) rt_fail_fmt("TypeError", "__new__() takes at most 2 arguments (%lld given)", (long long)(n - 1));
    wr_check_referent(a[1]);
    rt_class_init(c);
    size_t sz = c->size >= sizeof(rt_weakref_obj) ? c->size : sizeof(rt_weakref_obj);
    rt_weakref_obj *s = (rt_weakref_obj *)rt_obj_new(c, sz);
    wr_populate(s, a[1], n == 3 ? a[2] : rt_val_none());
    return rt_val_obj(&s->base);
}

static rt_val wr_init(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__init__");
    if (n < 2) rt_fail("TypeError", "__new__() missing required argument 'object' (pos 1)");
    if (n > 3) rt_fail_fmt("TypeError", "__init__() takes at most 2 arguments (%lld given)", (long long)(n - 1));
    if (s->inited) return rt_val_none();
    wr_check_referent(a[1]);
    wr_populate(s, a[1], n == 3 ? a[2] : rt_val_none());
    return rt_val_none();
}

static rt_val wr_call(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__call__");
    if (n != 1) rt_fail_fmt("TypeError", "weakref() takes no arguments (%lld given)", (long long)(n - 1));
    return s->ready ? s->referent : rt_val_none();
}

static rt_val wr_hash(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__hash__");
    if (s->has_hash) return rt_val_int(s->cached_hash);
    if (!s->ready) rt_fail("TypeError", "weak object has gone away");
    int64_t h = rt_val_hash(s->referent);
    s->cached_hash = h;
    s->has_hash = 1;
    return rt_val_int(h);
}

static rt_val wr_eq(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__eq__");
    if (n != 2) rt_fail_fmt("TypeError", "expected 1 argument, got %lld", (long long)(n - 1));
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &wr_ref_class)) return rt_not_implemented();
    rt_weakref_obj *o = (rt_weakref_obj *)rt_val_obj_ptr(a[1]);
    if (!s->ready || !o->ready) return rt_val_bool(s == o);
    return rt_val_bool(rt_val_eq(s->referent, o->referent));
}

static rt_val wr_callback(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__callback__");
    return s->ready ? s->callback : rt_val_none();
}

static rt_val wr_ne(rt_val *a, int64_t n)
{
    rt_val r = wr_eq(a, n);
    if (rt_is_not_impl_obj(r)) return r;
    return rt_val_bool(!rt_val_truthy(r));
}

SYS_FUNC(wrf_new, wr_new, "ref.__new__");
SYS_FUNC(wrf_init, wr_init, "ref.__init__");
SYS_FUNC(wrf_call, wr_call, "ref.__call__");
SYS_FUNC(wrf_hash, wr_hash, "ref.__hash__");
SYS_FUNC(wrf_eq, wr_eq, "ref.__eq__");
SYS_FUNC(wrf_ne, wr_ne, "ref.__ne__");
SYS_FUNC(wrf_callback, wr_callback, "ref.__callback__");

static rt_slot wr_slots[] = {
    RT_SLOT_FN("__new__", wrf_new),
    RT_SLOT_FN("__init__", wrf_init),
    RT_SLOT_FN("__call__", wrf_call),
    RT_SLOT_FN("__hash__", wrf_hash),
    RT_SLOT_FN("__eq__", wrf_eq),
    RT_SLOT_FN("__ne__", wrf_ne),
};

static rt_class wr_ref_class = { .name = "ReferenceType", .slots = wr_slots, .nslots = 6, .size = sizeof(rt_weakref_obj), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1) };
static rt_class wr_proxy_class = { .name = "ProxyType", .ready = RT_CLS_BUILTIN };
static rt_class wr_cproxy_class = { .name = "CallableProxyType", .ready = RT_CLS_BUILTIN };

static rt_val wr_proxy(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "proxy expected at most 2 arguments, got %lld", (long long)n);
    return a[0];
}
static rt_val wr_getweakrefcount(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(0); }
static rt_val wr_getweakrefs(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_list(rt_list_new()); }
static rt_val wr_remove_dead(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "_remove_dead_weakref expected 2 arguments, got %lld", (long long)n);
    if (!rt_val_is_dict(a[0])) rt_fail_fmt("TypeError", "argument 1 must be dict, not %s", tag_name(a[0]));
    rt_dict *d = rt_val_dict_ptr(a[0]);
    rt_val existing;
    if (rt_dict_lookup(d, a[1], &existing) && rt_val_is_obj(existing) &&
        rt_class_is_subclass(rt_val_obj_ptr(existing)->cls, &wr_ref_class)) {
        rt_weakref_obj *wr = (rt_weakref_obj *)rt_val_obj_ptr(existing);
        if (!wr->ready) rt_dict_delete(d, a[1]);
    }
    return rt_val_none();
}
SYS_FUNC(wrf_proxy, wr_proxy, "proxy");
SYS_FUNC(wrf_getweakrefcount, wr_getweakrefcount, "getweakrefcount");
SYS_FUNC(wrf_getweakrefs, wr_getweakrefs, "getweakrefs");
SYS_FUNC(wrf_remove_dead, wr_remove_dead, "_remove_dead_weakref");

static void nm_build__weakref(rt_obj *m)
{
    static int wr_prop_done;
    if (!wr_prop_done) {
        wr_prop_done = 1;
        rt_class_init(&wr_ref_class);
        rt_val pa = sys_func_val(&wrf_callback);
        rt_val prop = rt_val_call(rt_val_class(&rt_type_property), &pa, 1);
        ntab_put((ntab **)&wr_ref_class.extra, rt_name_c("__callback__"), prop);
        rt_mro_cache_invalidate();
    }
    nm_set(m, "ref", rt_val_class(&wr_ref_class));
    nm_set(m, "ReferenceType", rt_val_class(&wr_ref_class));
    nm_set(m, "ProxyType", rt_val_class(&wr_proxy_class));
    nm_set(m, "CallableProxyType", rt_val_class(&wr_cproxy_class));
    nm_set(m, "proxy", sys_func_val(&wrf_proxy));
    nm_set(m, "getweakrefcount", sys_func_val(&wrf_getweakrefcount));
    nm_set(m, "getweakrefs", sys_func_val(&wrf_getweakrefs));
    nm_set(m, "_remove_dead_weakref", sys_func_val(&wrf_remove_dead));
}

void rt_reg_mod_builtins(void) { rt_native_register("builtins", nm_build_builtins); }
void rt_reg_mod__weakref(void) { rt_native_register("_weakref", nm_build__weakref); }
