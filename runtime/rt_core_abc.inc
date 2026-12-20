/* canopy runtime: the native core `_abc` (docs/DESIGN.md, "Native cores"). Included by rt.c after rt_core_sha2.inc.
 *
 * The C accelerator of Lib/abc.py (Modules/_abc.c): get_cache_token, _abc_init, _abc_register, _abc_instancecheck, _abc_subclasscheck, _get_dump,
 * _reset_registry and _reset_caches, with the algorithm and the error texts of _abc.c. `class ABCMeta(type)` of abc.py is CPython's own source.
 * Differences (docs/GAPS.md): the registry and the caches hold the classes themselves (CPython holds weak references, and canopy never frees a class,
 * so a reference never goes dead); `_get_dump` returns sets of classes, not of weakref objects; `Py_TPFLAGS_SEQUENCE` / `MAPPING` (`__abc_tpflags__`,
 * only read by `match`) are dropped; `cls.__subclasses__()` is answered from the list of classes made at run time (cls_created), which holds every
 * class that can derive from an ABC. Instantiating a class whose own `__abstractmethods__` is not empty is refused in cls_alloc (abc_check_abstract),
 * as object_new does. */

typedef struct {
    rt_obj hdr;
    rt_val registry, cache, negative;       /* sets of classes */
    int64_t negative_version;
} abc_data;

static rt_class abc_data_class = { .name = "_abc_data", .size = sizeof(abc_data), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(3) };
static int64_t abc_counter;                  /* abc_invalidation_counter */

static const rt_name *abc_nm(const char *s) { return rt_name_c(s); }

static void abc_argc(const char *fname, int64_t n, int64_t want)
{
    if (n == want) return;
    if (want == 1) rt_fail_fmt("TypeError", "%s() takes exactly one argument (%lld given)", fname, (long long)n);
    rt_fail_fmt("TypeError", "%s() takes exactly %lld arguments (%lld given)", fname, (long long)want, (long long)n);
}

static abc_data *abc_get_impl(rt_val cls)
{
    rt_val impl = rt_val_getattr(cls, abc_nm("_abc_impl"));
    if (!rt_val_is_obj(impl) || rt_val_obj_ptr(impl)->cls != &abc_data_class) rt_fail("TypeError", "_abc_impl is set to a wrong type");
    return (abc_data *)rt_val_obj_ptr(impl);
}

static bool abc_in(rt_val set, rt_val c) { return rt_set_has(rt_val_set_ptr(set), c); }

static rt_val abc_call1(rt_val recv, const char *meth, rt_val arg)
{
    rt_val f = rt_val_getattr(recv, abc_nm(meth));
    return rt_val_call(f, &arg, 1);
}

static bool abc_isabstract(rt_val v)
{
    rt_val flag = rt_val_getattr_default(v, abc_nm("__isabstractmethod__"), rt_val_bool(0));
    return rt_val_truthy(flag);
}

/* compute_abstract_methods of _abc.c */
static void abc_compute_abstracts(rt_val self)
{
    rt_val abstracts = rt_set_empty(0);
    rt_val ns = rt_val_getattr(self, abc_nm("__dict__"));
    if (rt_val_is_dict(ns)) {
        rt_dict *d = rt_val_dict_ptr(ns);
        for (int64_t i = 0; i < d->nent; i++) {
            const rt_dict_entry *e = &d->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (abc_isabstract(e->value)) rt_set_add(rt_val_set_ptr(abstracts), e->key);
        }
    }
    rt_val bases = rt_val_getattr(self, abc_nm("__bases__"));
    if (rt_val_is_tuple(bases)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(bases)->len; i++) {
            rt_val base_abs = rt_val_getattr_default(rt_val_tuple_ptr(bases)->items[i], abc_nm("__abstractmethods__"), rt_val_none());
            if (rt_val_is_none(base_abs)) continue;
            rt_iter it = rt_val_iter(base_abs);
            rt_val key;
            while (rt_iter_next(&it, &key)) {
                if (!rt_val_is_str(key)) continue;
                rt_val value = rt_val_getattr_default(self, rt_name_intern(*rt_val_str_ptr(key)), rt_val_none());
                if (abc_isabstract(value)) rt_set_add(rt_val_set_ptr(abstracts), key);
            }
        }
    }
    rt_val_setattr(self, abc_nm("__abstractmethods__"), rt_set_from(abstracts, 1));
}

static rt_val abc_get_cache_token(rt_val *a, int64_t n)
{
    (void)a;
    abc_argc("get_cache_token", n, 0);
    return rt_val_int(abc_counter);
}

static rt_val abc_f_init(rt_val *a, int64_t n)
{
    abc_argc("_abc_init", n, 1);
    abc_live = 1;
    abc_compute_abstracts(a[0]);
    rt_obj *o = rt_obj_new(&abc_data_class, sizeof(abc_data));
    abc_data *d = (abc_data *)o;
    d->registry = rt_set_empty(0);
    d->cache = rt_set_empty(0);
    d->negative = rt_set_empty(0);
    d->negative_version = abc_counter;
    rt_gc_wb(d);
    rt_val_setattr(a[0], abc_nm("_abc_impl"), rt_val_obj(o));
    if (rt_val_is_class(a[0]) && ntab_find((const ntab *)rt_val_class_ptr(a[0])->extra, abc_nm("__abc_tpflags__"))) rt_val_delattr(a[0], abc_nm("__abc_tpflags__"));
    return rt_val_none();
}

static rt_val abc_f_register(rt_val *a, int64_t n)
{
    abc_argc("_abc_register", n, 2);
    rt_val self = a[0], subclass = a[1];
    if (!rt_val_is_class(subclass) && !(rt_val_is_pyobj(subclass) && rt_pybridge_ops && rt_pybridge_ops->is_type(subclass)))
        rt_fail("TypeError", "Can only register classes");
    if (rt_issubclass(subclass, self)) return subclass;                 /* already a subclass */
    if (rt_issubclass(self, subclass)) rt_fail("RuntimeError", "Refusing to create an inheritance cycle");
    abc_data *d = abc_get_impl(self);
    rt_set_add(rt_val_set_ptr(d->registry), subclass);
    abc_counter++;                                                      /* invalidate negative caches */
    return subclass;
}

static rt_val abc_f_instancecheck(rt_val *a, int64_t n)
{
    abc_argc("_abc_instancecheck", n, 2);
    rt_val self = a[0], instance = a[1];
    abc_data *d = abc_get_impl(self);
    rt_val subclass = rt_val_getattr(instance, abc_nm("__class__"));
    if (abc_in(d->cache, subclass)) return rt_val_bool(1);
    rt_val subtype = rt_val_is_big(instance) ? rt_val_class(&rt_type_int) : rt_val_type(instance);
    if (rt_val_is(subtype, subclass)) {
        if (d->negative_version == abc_counter && abc_in(d->negative, subclass)) return rt_val_bool(0);
        return abc_call1(self, "__subclasscheck__", subclass);
    }
    rt_val result = abc_call1(self, "__subclasscheck__", subclass);
    if (rt_val_truthy(result)) return result;
    return abc_call1(self, "__subclasscheck__", subtype);
}

static rt_val abc_f_subclasscheck(rt_val *a, int64_t n)
{
    abc_argc("_abc_subclasscheck", n, 2);
    rt_val self = a[0], subclass = a[1];
    if (!rt_val_is_class(subclass) && !(rt_val_is_pyobj(subclass) && rt_pybridge_ops && rt_pybridge_ops->is_type(subclass)))
        rt_fail("TypeError", "issubclass() arg 1 must be a class");
    abc_data *d = abc_get_impl(self);
    if (abc_in(d->cache, subclass)) return rt_val_bool(1);
    if (d->negative_version < abc_counter) {
        d->negative = rt_set_empty(0);
        d->negative_version = abc_counter;
        rt_gc_wb_val(d, d->negative);
    } else if (abc_in(d->negative, subclass)) {
        return rt_val_bool(0);
    }
    /* the subclass hook */
    rt_val hook;
    if (rt_val_is_class(self) && class_find(rt_val_class_ptr(self), abc_nm("__subclasshook__"), &hook)) {
        rt_val ok = abc_call1(self, "__subclasshook__", subclass);
        if (rt_val_is_bool(ok)) {
            if (rt_val_i48(ok)) {
                rt_set_add(rt_val_set_ptr(d->cache), subclass);
                return rt_val_bool(1);
            }
            rt_set_add(rt_val_set_ptr(d->negative), subclass);
            return rt_val_bool(0);
        }
        if (!rt_val_is(ok, rt_not_implemented())) rt_fail("AssertionError", "__subclasshook__ must return either False, True, or NotImplemented");
    }
    /* a direct subclass */
    if (rt_val_is_class(subclass)
        ? rt_class_is_subclass(rt_val_class_ptr(subclass), rt_val_class_ptr(self))
        : (rt_pybridge_ops && rt_pybridge_ops->issubclass(subclass, self))) {
        rt_set_add(rt_val_set_ptr(d->cache), subclass);
        return rt_val_bool(1);
    }
    /* the registry */
    rt_val reg = rt_set_from(d->registry, 0);
    rt_iter it = rt_val_iter(reg);
    rt_val rkey;
    while (rt_iter_next(&it, &rkey)) {
        if (rt_issubclass(subclass, rkey)) {
            rt_set_add(rt_val_set_ptr(d->cache), subclass);
            return rt_val_bool(1);
        }
    }
    /* the subclasses of the class */
    if (cls_created) {
        for (int64_t i = 0; i < cls_created->len; i++) {
            rt_val scls = rt_list_item(cls_created, i);
            bool direct = false;
            for (int32_t k = 0; k < rt_val_class_ptr(scls)->nbases; k++) if (rt_val_class_ptr(scls)->bases[k] == rt_val_class_ptr(self)) direct = true;
            if (direct && rt_issubclass(subclass, scls)) {
                rt_set_add(rt_val_set_ptr(d->cache), subclass);
                return rt_val_bool(1);
            }
        }
    }
    rt_set_add(rt_val_set_ptr(d->negative), subclass);
    return rt_val_bool(0);
}

static rt_val abc_f_get_dump(rt_val *a, int64_t n)
{
    abc_argc("_get_dump", n, 1);
    abc_data *d = abc_get_impl(a[0]);
    rt_tuple *t = rt_tuple_new(4);
    t->items[0] = rt_set_from(d->registry, 0);
    t->items[1] = rt_set_from(d->cache, 0);
    t->items[2] = rt_set_from(d->negative, 0);
    t->items[3] = rt_val_int(d->negative_version);
    return rt_val_tuple(t);
}

static rt_val abc_f_reset_registry(rt_val *a, int64_t n)
{
    abc_argc("_reset_registry", n, 1);
    abc_data *d = abc_get_impl(a[0]);
    d->registry = rt_set_empty(0);
    rt_gc_wb(d);
    return rt_val_none();
}

static rt_val abc_f_reset_caches(rt_val *a, int64_t n)
{
    abc_argc("_reset_caches", n, 1);
    abc_data *d = abc_get_impl(a[0]);
    d->cache = rt_set_empty(0);
    d->negative = rt_set_empty(0);
    rt_gc_wb(d);
    return rt_val_none();
}

/* object_new's check: a class whose own `__abstractmethods__` is not empty cannot be instantiated */
static void abc_check_abstract(rt_class *c)
{
    if (!c->extra) return;
    static const rt_name *n_absm;
    if (!n_absm) n_absm = abc_nm("__abstractmethods__");
    const ntab_ent *e = ntab_find((const ntab *)c->extra, n_absm);
    if (!e || !rt_val_is_set(e->v) || rt_val_set_ptr(e->v)->used == 0) return;
    rt_list *names = rt_list_new();
    rt_iter it = rt_val_iter(e->v);
    rt_val k;
    while (rt_iter_next(&it, &k)) rt_list_append(names, k);
    rt_list_sort_kw(names, rt_val_none(), rt_val_bool(0));
    size_t len = 128 + strlen(c->name);
    for (int64_t i = 0; i < names->len; i++) {
        rt_val nm = rt_list_item(names, i);
        len += (rt_val_is_str(nm) ? (size_t)rt_val_str_ptr(nm)->len : 0) + 4;
    }
    char *buf = rt_alloc(len);
    size_t pos = (size_t)snprintf(buf, len, "Can't instantiate abstract class %s without an implementation for abstract method%s ", c->name, names->len > 1 ? "s" : "");
    for (int64_t i = 0; i < names->len; i++) {
        if (i) { buf[pos++] = ','; buf[pos++] = ' '; }
        buf[pos++] = '\'';
        rt_val nm = rt_list_item(names, i);
        if (rt_val_is_str(nm)) {
            memcpy(buf + pos, rt_val_str_ptr(nm)->p, (size_t)rt_val_str_ptr(nm)->len);
            pos += (size_t)rt_val_str_ptr(nm)->len;
        }
        buf[pos++] = '\'';
    }
    buf[pos] = 0;
    rt_fail("TypeError", buf);
}

#define ABC_FUNC(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }
ABC_FUNC(abcf_get_cache_token, abc_get_cache_token, "get_cache_token");
ABC_FUNC(abcf_init, abc_f_init, "_abc_init");
ABC_FUNC(abcf_register, abc_f_register, "_abc_register");
ABC_FUNC(abcf_instancecheck, abc_f_instancecheck, "_abc_instancecheck");
ABC_FUNC(abcf_subclasscheck, abc_f_subclasscheck, "_abc_subclasscheck");
ABC_FUNC(abcf_get_dump, abc_f_get_dump, "_get_dump");
ABC_FUNC(abcf_reset_registry, abc_f_reset_registry, "_reset_registry");
ABC_FUNC(abcf_reset_caches, abc_f_reset_caches, "_reset_caches");

static void nm_build__abc(rt_obj *m)
{
    nm_set(m, "get_cache_token", sys_func_val(&abcf_get_cache_token));
    nm_set(m, "_abc_init", sys_func_val(&abcf_init));
    nm_set(m, "_abc_register", sys_func_val(&abcf_register));
    nm_set(m, "_abc_instancecheck", sys_func_val(&abcf_instancecheck));
    nm_set(m, "_abc_subclasscheck", sys_func_val(&abcf_subclasscheck));
    nm_set(m, "_get_dump", sys_func_val(&abcf_get_dump));
    nm_set(m, "_reset_registry", sys_func_val(&abcf_reset_registry));
    nm_set(m, "_reset_caches", sys_func_val(&abcf_reset_caches));
}

void rt_reg_mod__abc(void)
{
    rt_native_register("_abc", nm_build__abc);
    rt_abc_check_abstract_hook = abc_check_abstract;
}
