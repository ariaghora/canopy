/* Native core `_types` (C in CPython: Modules/_typesmodule.c).
 * Exposes the runtime's built-in type objects plus MappingProxyType and SimpleNamespace so CPython 3.15.3's unmodified
 * Lib/types.py loads cleanly via `from _types import *`. */

typedef struct {
    rt_obj hdr;
    rt_val mapping;
} ty_mp_obj;

static rt_class ty_mp_cls;
static rt_class ty_ns_cls;
static rt_class ty_cell_cls = { .name = "cell", .ready = RT_CLS_BUILTIN };
static rt_class ty_flp_cls = { .name = "FrameLocalsProxy", .ready = RT_CLS_BUILTIN };
static rt_class ty_wrapper_cls = { .name = "wrapper_descriptor", .ready = RT_CLS_BUILTIN };
static rt_class ty_mwrap_cls = { .name = "method-wrapper", .ready = RT_CLS_BUILTIN };
static rt_class ty_mdesc_cls = { .name = "method_descriptor", .ready = RT_CLS_BUILTIN };
static rt_class ty_cmdesc_cls = { .name = "classmethod_descriptor", .ready = RT_CLS_BUILTIN };
static rt_class ty_capsule_cls = { .name = "PyCapsule", .ready = RT_CLS_BUILTIN };
static rt_class ty_lazyimp_cls = { .name = "lazy_import", .ready = RT_CLS_BUILTIN };

static ty_mp_obj *ty_mp_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &ty_mp_cls))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'mappingproxy' object", meth);
    return (ty_mp_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val ty_mp_construct(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "mappingproxy() takes exactly 1 argument (%lld given)", (long long)n);
    rt_val m = a[0];
    if (!rt_val_is_dict(m) && !rt_val_is_obj(m))
        rt_fail_fmt("TypeError", "mappingproxy() argument must be a mapping, not %s", tag_name(m));
    ty_mp_obj *o = (ty_mp_obj *)rt_obj_new(&ty_mp_cls, sizeof *o);
    o->mapping = m;
    return rt_val_obj(&o->hdr);
}

static rt_val ty_mp_getitem(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__getitem__");
    if (n != 2) rt_fail("TypeError", "mappingproxy.__getitem__() takes exactly one argument");
    return rt_val_getitem(o->mapping, a[1]);
}

static rt_val ty_mp_setitem(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "'mappingproxy' object does not support item assignment");
}

static rt_val ty_mp_delitem(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "'mappingproxy' object does not support item deletion");
}

static rt_val ty_mp_contains(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__contains__");
    if (n != 2) rt_fail("TypeError", "mappingproxy.__contains__() takes exactly one argument");
    return rt_val_bool(rt_val_contains(o->mapping, a[1]));
}

static rt_val ty_mp_len(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__len__");
    return rt_val_int(rt_val_len(o->mapping));
}

static rt_val ty_mp_iter(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__iter__");
    return rt_iter_builtin(o->mapping, 0, rt_val_none());
}

static rt_val ty_mp_eq(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__eq__");
    if (n != 2) return rt_not_implemented();
    rt_val other = a[1];
    if (rt_val_is_obj(other) && rt_class_is_subclass(rt_val_obj_ptr(other)->cls, &ty_mp_cls))
        other = ((ty_mp_obj *)rt_val_obj_ptr(other))->mapping;
    return rt_val_bool(rt_val_eq(o->mapping, other));
}

static rt_val ty_mp_ne(rt_val *a, int64_t n)
{
    rt_val eq = ty_mp_eq(a, n);
    if (rt_is_not_impl_obj(eq)) return eq;
    return rt_val_bool(!rt_val_truthy(eq));
}

static rt_dict *ty_dict_copy(const rt_dict *src)
{
    rt_dict *d = rt_dict_new();
    for (int64_t i = 0; i < src->nent; i++) {
        if (rt_val_is_dummy(src->ent[i].key)) continue;
        rt_dict_set(d, src->ent[i].key, src->ent[i].value);
    }
    return d;
}

static rt_val ty_mp_repr(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__repr__");
    rt_str inner = rt_val_repr(o->mapping);
    rt_str pre = RT_STR("mappingproxy(");
    rt_str suf = RT_STR(")");
    return rt_val_str(rt_str_concat(rt_str_concat(pre, inner), suf));
}

static rt_val ty_mp_str(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__str__");
    return rt_val_str(rt_val_to_str(o->mapping));
}

static rt_val ty_mp_get(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "get");
    if (n < 2 || n > 3) rt_fail("TypeError", "get expected at least 1 argument");
    rt_val dflt = n == 3 ? a[2] : rt_val_none();
    if (rt_val_is_dict(o->mapping)) {
        rt_val out;
        return rt_dict_lookup(rt_val_dict_ptr(o->mapping), a[1], &out) ? out : dflt;
    }
    rt_val gargs[2] = { a[1], dflt };
    return rt_val_call_method(o->mapping, "get", gargs, 2);
}

static rt_val ty_mp_keys(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "keys");
    if (rt_val_is_dict(o->mapping)) return rt_dict_keys(rt_val_dict_ptr(o->mapping));
    return rt_val_call_method(o->mapping, "keys", NULL, 0);
}

static rt_val ty_mp_values(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "values");
    if (rt_val_is_dict(o->mapping)) return rt_dict_values(rt_val_dict_ptr(o->mapping));
    return rt_val_call_method(o->mapping, "values", NULL, 0);
}

static rt_val ty_mp_items(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "items");
    if (rt_val_is_dict(o->mapping)) return rt_dict_items(rt_val_dict_ptr(o->mapping));
    return rt_val_call_method(o->mapping, "items", NULL, 0);
}

static rt_val ty_mp_copy(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "copy");
    if (rt_val_is_dict(o->mapping)) return rt_val_dict(ty_dict_copy(rt_val_dict_ptr(o->mapping)));
    return rt_val_call_method(o->mapping, "copy", NULL, 0);
}

static rt_val ty_mp_or(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__or__");
    if (n != 2) return rt_not_implemented();
    rt_val other = a[1];
    if (rt_val_is_obj(other) && rt_class_is_subclass(rt_val_obj_ptr(other)->cls, &ty_mp_cls))
        other = ((ty_mp_obj *)rt_val_obj_ptr(other))->mapping;
    if (rt_val_is_dict(o->mapping) && rt_val_is_dict(other)) {
        rt_dict *d = ty_dict_copy(rt_val_dict_ptr(o->mapping));
        for (int64_t i = 0; i < rt_val_dict_ptr(other)->nent; i++) {
            if (rt_val_is_dummy(rt_val_dict_ptr(other)->ent[i].key)) continue;
            rt_dict_set(d, rt_val_dict_ptr(other)->ent[i].key, rt_val_dict_ptr(other)->ent[i].value);
        }
        return rt_val_dict(d);
    }
    return rt_not_implemented();
}

static rt_val ty_mp_ror(rt_val *a, int64_t n)
{
    ty_mp_obj *o = ty_mp_self(a, n, "__ror__");
    if (n != 2) return rt_not_implemented();
    if (rt_val_is_dict(a[1]) && rt_val_is_dict(o->mapping)) {
        rt_dict *d = ty_dict_copy(rt_val_dict_ptr(a[1]));
        for (int64_t i = 0; i < rt_val_dict_ptr(o->mapping)->nent; i++) {
            if (rt_val_is_dummy(rt_val_dict_ptr(o->mapping)->ent[i].key)) continue;
            rt_dict_set(d, rt_val_dict_ptr(o->mapping)->ent[i].key, rt_val_dict_ptr(o->mapping)->ent[i].value);
        }
        return rt_val_dict(d);
    }
    return rt_not_implemented();
}

static rt_slot ty_mp_slots[] = {
    RT_SLOT("__getitem__"), RT_SLOT("__setitem__"), RT_SLOT("__delitem__"),
    RT_SLOT("__contains__"), RT_SLOT("__len__"), RT_SLOT("__iter__"),
    RT_SLOT("__eq__"), RT_SLOT("__ne__"), RT_SLOT("__repr__"), RT_SLOT("__str__"),
    RT_SLOT("get"), RT_SLOT("keys"), RT_SLOT("values"), RT_SLOT("items"), RT_SLOT("copy"),
    RT_SLOT("__or__"), RT_SLOT("__ror__"),
};

static rt_class ty_mp_cls = {
    .name = "mappingproxy",
    .slots = ty_mp_slots,
    .nslots = (int32_t)(sizeof ty_mp_slots / sizeof ty_mp_slots[0]),
    .size = sizeof(ty_mp_obj),
    .construct = ty_mp_construct,
    .ready = RT_CLS_BUILTIN,
};

static rt_val ty_ns_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) return cstr_val("namespace()");
    return rt_val_str(rt_obj_extra_ns_repr(rt_val_obj_ptr(a[0])));
}

static rt_val ty_ns_init(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "namespace.__init__() requires a namespace object");
    rt_val self = a[0];
    if (n >= 2 && rt_val_is_dict(a[1])) {
        rt_dict *d = rt_val_dict_ptr(a[1]);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key)) continue;
            if (!rt_val_is_str(d->ent[i].key)) rt_fail("TypeError", "keywords must be strings");
            rt_val_setattr(self, rt_name_intern(*rt_val_str_ptr(d->ent[i].key)), d->ent[i].value);
        }
    }
    return rt_val_none();
}

static rt_val *ty_ns_init_bind(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    (void)fn;
    if (npos < 1 || npos > 2) rt_fail_fmt("TypeError", "SimpleNamespace expected at most 1 argument, got %lld", (long long)(npos - 1));
    rt_dict *kw = rt_dict_new();
    if (npos == 2) {
        if (rt_val_is_dict(pos[1])) {
            for (int64_t i = 0; i < rt_val_dict_ptr(pos[1])->nent; i++) {
                if (rt_val_is_dummy(rt_val_dict_ptr(pos[1])->ent[i].key)) continue;
                rt_dict_set(kw, rt_val_dict_ptr(pos[1])->ent[i].key, rt_val_dict_ptr(pos[1])->ent[i].value);
            }
        } else {
            rt_iter it = rt_val_iter(pos[1]);
            rt_val item;
            while (rt_iter_next(&it, &item)) {
                rt_list *pair = rt_unpack(item, 2, -1);
                rt_dict_set(kw, rt_list_item(pair, 0), rt_list_item(pair, 1));
            }
        }
    }
    for (int64_t i = 0; i < nkw; i++) rt_dict_set(kw, cstr_val(kn[i]), kv[i]);
    rt_val *full = rt_alloc(2 * sizeof(rt_val));
    full[0] = pos[0];
    full[1] = rt_val_dict(kw);
    *out_n = 2;
    return full;
}

static const rt_sig ty_ns_init_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 0, .varkw = 1, .bind = ty_ns_init_bind };
static rt_func ty_ns_init_fn = { .fn = ty_ns_init, .name = "types.SimpleNamespace.__init__", .nparams = -1, .sig = &ty_ns_init_sig };

static rt_slot ty_ns_slots[] = { RT_SLOT("__init__"), RT_SLOT("__repr__") };
static rt_class ty_ns_cls = {
    .name = "types.SimpleNamespace",
    .slots = ty_ns_slots,
    .nslots = 2,
    .size = sizeof(rt_obj),
    .ready = RT_CLS_BUILTIN,
};

static void ty_init_classes(void)
{
    static int done;
    if (done) return;
    done = 1;
    rt_exc_init();
    rt_gen_init_props();
    static const char *const mp_names[] = {
        "__getitem__", "__setitem__", "__delitem__", "__contains__", "__len__", "__iter__",
        "__eq__", "__ne__", "__repr__", "__str__", "get", "keys", "values", "items", "copy",
        "__or__", "__ror__",
    };
    rt_val mp_fns[] = {
        rt_val_func(rt_func_new(ty_mp_getitem, "mappingproxy.__getitem__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_setitem, "mappingproxy.__setitem__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_delitem, "mappingproxy.__delitem__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_contains, "mappingproxy.__contains__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_len, "mappingproxy.__len__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_iter, "mappingproxy.__iter__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_eq, "mappingproxy.__eq__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_ne, "mappingproxy.__ne__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_repr, "mappingproxy.__repr__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_str, "mappingproxy.__str__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_get, "mappingproxy.get", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_keys, "mappingproxy.keys", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_values, "mappingproxy.values", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_items, "mappingproxy.items", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_copy, "mappingproxy.copy", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_or, "mappingproxy.__or__", -1, 0, NULL)),
        rt_val_func(rt_func_new(ty_mp_ror, "mappingproxy.__ror__", -1, 0, NULL)),
    };
    rt_class_define(&ty_mp_cls, mp_names, mp_fns, (int32_t)(sizeof mp_names / sizeof mp_names[0]));

    static const char *const ns_names[] = { "__init__", "__repr__" };
    rt_val ns_fns[] = {
        rt_val_func(&ty_ns_init_fn),
        rt_val_func(rt_func_new(ty_ns_repr, "types.SimpleNamespace.__repr__", -1, 0, NULL)),
    };
    rt_class_define(&ty_ns_cls, ns_names, ns_fns, 2);
}

static void nm_build__types(rt_obj *m)
{
    ty_init_classes();
    nm_set(m, "FunctionType", rt_val_class(&rt_type_function));
    nm_set(m, "LambdaType", rt_val_class(&rt_type_function));
    nm_set(m, "BuiltinFunctionType", rt_val_class(&rt_type_function));
    nm_set(m, "BuiltinMethodType", rt_val_class(&rt_type_function));
    nm_set(m, "MethodType", rt_val_class(&rt_type_method));
    nm_set(m, "NoneType", rt_val_class(&rt_type_NoneType));
    nm_set(m, "EllipsisType", rt_val_class(&ellipsis_cls));
    nm_set(m, "NotImplementedType", rt_val_class(&notimpl_cls));
    nm_set(m, "GeneratorType", rt_val_class(&rt_gen_class));
    nm_set(m, "CoroutineType", rt_val_class(&rt_coro_class));
    nm_set(m, "AsyncGeneratorType", rt_val_class(&rt_agen_class));
    nm_set(m, "GenericAlias", rt_val_class(&rt_type_generic_alias));
    nm_set(m, "ModuleType", rt_val_class(&rt_native_module_class));
    nm_set(m, "MappingProxyType", rt_val_class(&ty_mp_cls));
    nm_set(m, "SimpleNamespace", rt_val_class(&ty_ns_cls));
    nm_set(m, "CodeType", rt_val_class(&rt_type_code));
    nm_set(m, "CellType", rt_val_class(&ty_cell_cls));
    nm_set(m, "TracebackType", rt_val_class(&rt_type_traceback));
    nm_set(m, "FrameType", rt_val_class(&rt_type_frame));
    nm_set(m, "FrameLocalsProxyType", rt_val_class(&ty_flp_cls));
    nm_set(m, "GetSetDescriptorType", rt_val_class(&rt_type_getset_descriptor));
    nm_set(m, "MemberDescriptorType", rt_val_class(&rt_type_member_descriptor));
    nm_set(m, "WrapperDescriptorType", rt_val_class(&ty_wrapper_cls));
    nm_set(m, "MethodWrapperType", rt_val_class(&ty_mwrap_cls));
    nm_set(m, "MethodDescriptorType", rt_val_class(&ty_mdesc_cls));
    nm_set(m, "ClassMethodDescriptorType", rt_val_class(&ty_cmdesc_cls));
    nm_set(m, "UnionType", rt_val_class(&rt_type_union));
    nm_set(m, "CapsuleType", rt_val_class(&ty_capsule_cls));
    nm_set(m, "LazyImportType", rt_val_class(&ty_lazyimp_cls));
}

void rt_reg_mod__types(void) { rt_native_register("_types", nm_build__types); }
