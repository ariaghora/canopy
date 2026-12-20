/* Native cores `builtins` (as a module value) and `_weakref` (C in CPython: Python/bltinmodule.c, Modules/_weakref.c). Included by rt.c after
 * rt_core_posix.inc.
 * builtins: abs, len, repr, ord, chr and the classes the runtime has as values (the builtin types and the exception classes), plus Ellipsis and
 * NotImplemented. The rest of the builtins are compiler builtins (calls only); `builtins.<other>` is an AttributeError (docs/GAPS.md).
 * _weakref: ref (ReferenceType). canopy never frees an object, so a weak reference never goes dead: ref(o)() is always o, and a callback is
 * stored but never called (docs/GAPS.md). Not here: proxy, getweakrefcount, getweakrefs, CallableProxyType, ProxyType, _remove_dead_weakref. */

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

SYS_FUNC(bif_abs, bi_abs, "abs");
SYS_FUNC(bif_len, bi_len, "len");
SYS_FUNC(bif_repr, bi_repr, "repr");
SYS_FUNC(bif_ord, bi_ord, "ord");
SYS_FUNC(bif_chr, bi_chr, "chr");
SYS_FUNC(bif_all, bi_all, "all");
SYS_FUNC(bif_any, bi_any, "any");

static void nm_build_builtins(rt_obj *m)
{
    nm_set(m, "abs", sys_func_val(&bif_abs));
    nm_set(m, "len", sys_func_val(&bif_len));
    nm_set(m, "repr", sys_func_val(&bif_repr));
    nm_set(m, "ord", sys_func_val(&bif_ord));
    nm_set(m, "chr", sys_func_val(&bif_chr));
    nm_set(m, "all", sys_func_val(&bif_all));
    nm_set(m, "any", sys_func_val(&bif_any));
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
    nm_set(m, "__import__", rt_builtin_import_val());
}

typedef struct rt_weakref_obj {
    rt_obj base;
    rt_val referent, callback;
    int ready;
} rt_weakref_obj;

static rt_class wr_ref_class;

static rt_weakref_obj *wr_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &wr_ref_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'weakref.ReferenceType' object", meth);
    }
    return (rt_weakref_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val wr_init(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__init__");
    if (n < 2) rt_fail("TypeError", "__new__() missing required argument 'object' (pos 1)");
    if (n > 3) rt_fail_fmt("TypeError", "__init__() takes at most 2 arguments (%lld given)", (long long)(n - 1));
    rt_val o = a[1];
    if (!rt_val_is_obj(o) && !rt_val_is_func(o) && !rt_val_is_bound(o) && !rt_val_is_class(o) && !rt_val_is_set(o)) {
        rt_fail_fmt("TypeError", "cannot create weak reference to '%s' object", tag_name(o));
    }
    s->referent = o;
    s->callback = n == 3 ? a[2] : rt_val_none();
    s->ready = 1;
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
    if (!s->ready) rt_fail("TypeError", "weak object has gone away");
    return rt_val_int(rt_val_hash(s->referent));
}

static rt_val wr_eq(rt_val *a, int64_t n)
{
    rt_weakref_obj *s = wr_self(a, n, "__eq__");
    if (n != 2) rt_fail_fmt("TypeError", "expected 1 argument, got %lld", (long long)(n - 1));
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &wr_ref_class)) return rt_not_implemented();
    rt_weakref_obj *o = (rt_weakref_obj *)rt_val_obj_ptr(a[1]);
    return rt_val_bool(rt_val_eq(s->referent, o->referent));
}

static rt_val wr_ne(rt_val *a, int64_t n)
{
    rt_val r = wr_eq(a, n);
    if (rt_is_not_impl_obj(r)) return r;
    return rt_val_bool(!rt_val_truthy(r));
}

SYS_FUNC(wrf_init, wr_init, "ref.__init__");
SYS_FUNC(wrf_call, wr_call, "ref.__call__");
SYS_FUNC(wrf_hash, wr_hash, "ref.__hash__");
SYS_FUNC(wrf_eq, wr_eq, "ref.__eq__");
SYS_FUNC(wrf_ne, wr_ne, "ref.__ne__");

static rt_slot wr_slots[] = {
    RT_SLOT_FN("__init__", wrf_init),
    RT_SLOT_FN("__call__", wrf_call),
    RT_SLOT_FN("__hash__", wrf_hash),
    RT_SLOT_FN("__eq__", wrf_eq),
    RT_SLOT_FN("__ne__", wrf_ne),
};

static rt_class wr_ref_class = { .name = "ReferenceType", .slots = wr_slots, .nslots = 5, .size = sizeof(rt_weakref_obj) };
static rt_class wr_proxy_class = { .name = "ProxyType", .ready = RT_CLS_BUILTIN };
static rt_class wr_cproxy_class = { .name = "CallableProxyType", .ready = RT_CLS_BUILTIN };

static rt_val wr_proxy(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "proxy expected at most 2 arguments, got %lld", (long long)n);
    return a[0];
}
static rt_val wr_getweakrefcount(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(0); }
static rt_val wr_getweakrefs(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_list(rt_list_new()); }
static rt_val wr_remove_dead(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_none(); }
SYS_FUNC(wrf_proxy, wr_proxy, "proxy");
SYS_FUNC(wrf_getweakrefcount, wr_getweakrefcount, "getweakrefcount");
SYS_FUNC(wrf_getweakrefs, wr_getweakrefs, "getweakrefs");
SYS_FUNC(wrf_remove_dead, wr_remove_dead, "_remove_dead_weakref");

static void nm_build__weakref(rt_obj *m)
{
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
