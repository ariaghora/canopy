/* canopy runtime: types.GenericAlias, the type of `list[int]` (C in CPython: Objects/genericaliasobject.c). Included by rt.c after rt_core_abc.inc.
 *
 * `list[int]`, `dict[str, int]`, `tuple[int, ...]`, `set[str]`, `frozenset[int]` and `type[int]` make an instance of rt_type_generic_alias (rt_class_getitem, called
 * by rt_val_getitem for a class value); a class with a `__class_getitem__` of its own (a classmethod, or `classmethod(GenericAlias)` as in _collections_abc.py)
 * is called instead. An instance keeps `__origin__`, `__args__` and `__parameters__` in its attribute table, so a Python subclass (_collections_abc.py's
 * _CallableGenericAlias) reads them as ordinary attributes. The class is subclassable: its `__new__(cls, origin, args)` is what `super().__new__` reaches.
 * Not here (docs/GAPS.md): `list[int] | None`, forwarding of other attributes to the origin, `__orig_class__` after a call, substitution of type variables. */

typedef struct { char *p; size_t len, cap; } ga_buf;

static const rt_name *ga_nm(const char *s) { return rt_name_c(s); }

static void ga_put(ga_buf *b, const char *s, size_t n)
{
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        while (nc < b->len + n) nc *= 2;
        char *np = rt_alloc(nc);
        if (b->len) memcpy(np, b->p, b->len);
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void ga_put_str(ga_buf *b, rt_str s) { ga_put(b, s.p, (size_t)s.len); }
static void ga_put_c(ga_buf *b, const char *s) { ga_put(b, s, strlen(s)); }

static void ga_repr_item(ga_buf *b, rt_val v)
{
    extern int rt_class_is_builtin(rt_class *c);
    if (rt_val_is_class(v) || (rt_val_is_pyobj(v) && rt_pybridge_ops && rt_pybridge_ops->is_type(v))) { /* _Py_typing_type_repr: module.qualname, or the bare qualname for builtins */
        rt_val qual = rt_val_getattr_default(v, ga_nm("__qualname__"), rt_val_getattr(v, ga_nm("__name__")));
        rt_val mod = rt_val_getattr_default(v, ga_nm("__module__"), rt_val_none());
        if (rt_val_is_str(mod) && !(rt_val_str_ptr(mod)->len == 8 && memcmp(rt_val_str_ptr(mod)->p, "builtins", 8) == 0)) {
            ga_put_str(b, *rt_val_str_ptr(mod));
            ga_put_c(b, ".");
        }
        ga_put_str(b, *rt_val_str_ptr(qual));
        return;
    }
    if (rt_val_is_obj(v) && strcmp(rt_val_obj_ptr(v)->cls->name, "TypeAliasType") == 0) {
        rt_val qual = rt_val_getattr_default(v, ga_nm("__qualname__"), rt_val_getattr(v, ga_nm("__name__")));
        rt_val mod = rt_val_getattr_default(v, ga_nm("__module__"), rt_val_none());
        if (rt_val_is_str(mod) && !(rt_val_str_ptr(mod)->len == 8 && memcmp(rt_val_str_ptr(mod)->p, "builtins", 8) == 0)) {
            ga_put_str(b, *rt_val_str_ptr(mod));
            ga_put_c(b, ".");
        }
        if (rt_val_is_str(qual)) ga_put_str(b, *rt_val_str_ptr(qual));
        return;
    }
    if (rt_is_ellipsis(v)) {
        ga_put_c(b, "...");
        return;
    }
    if (rt_val_is_list(v)) {
        ga_put_c(b, "[");
        for (int64_t i = 0; i < rt_val_list_ptr(v)->len; i++) {
            if (i) ga_put_c(b, ", ");
            ga_repr_item(b, rt_list_item(rt_val_list_ptr(v), i));
        }
        ga_put_c(b, "]");
        return;
    }
    ga_put_str(b, rt_val_repr(v));
}

static rt_val ga_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_type_generic_alias))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'types.GenericAlias' object", meth);
    return a[0];
}

static rt_val ga_make(rt_class *cls, rt_val origin, rt_val args)
{
    if (!rt_val_is_tuple(args)) {
        rt_tuple *t = rt_tuple_new(1);
        t->items[0] = args;
        args = rt_val_tuple(t);
    }
    rt_val self = rt_val_obj(rt_obj_new(cls, cls->size));
    rt_val_setattr(self, ga_nm("__origin__"), origin);
    rt_val_setattr(self, ga_nm("__args__"), args);
    rt_val_setattr(self, ga_nm("__parameters__"), rt_typing_ops ? rt_typing_ops->ga_collect_params(args) : rt_val_tuple(rt_tuple_empty()));
    rt_val_setattr(self, ga_nm("__unpacked__"), rt_val_bool(false));
    rt_val_setattr(self, ga_nm("__typing_unpacked_tuple_args__"), rt_val_none());
    return self;
}

static rt_val ga_f_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "GenericAlias.__new__(X): X is not a type object");
    if (n != 3) rt_fail_fmt("TypeError", "GenericAlias expected 2 arguments, got %lld", (long long)(n - 1));
    if (!rt_class_is_subclass(rt_val_class_ptr(a[0]), &rt_type_generic_alias)) rt_fail_fmt("TypeError", "GenericAlias.__new__(%s): %s is not a subtype of GenericAlias", rt_val_class_ptr(a[0])->name, rt_val_class_ptr(a[0])->name);
    return ga_make(rt_val_class_ptr(a[0]), a[1], a[2]);
}

static rt_val ga_f_repr(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__repr__");
    rt_val origin = rt_val_getattr(self, ga_nm("__origin__"));
    rt_val args = rt_val_getattr(self, ga_nm("__args__"));
    ga_buf b = { NULL, 0, 0 };
    ga_repr_item(&b, origin);
    ga_put_c(&b, "[");
    if (rt_val_is_tuple(args) && rt_val_tuple_ptr(args)->len == 0) ga_put_c(&b, "()");
    else if (rt_val_is_tuple(args))
        for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) {
            if (i) ga_put_c(&b, ", ");
            ga_repr_item(&b, rt_val_tuple_ptr(args)->items[i]);
        }
    ga_put_c(&b, "]");
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val ga_f_eq(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__eq__");
    if (n != 2 || !rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_type_generic_alias)) return rt_not_implemented();
    return rt_val_bool(rt_val_eq(rt_val_getattr(self, ga_nm("__origin__")), rt_val_getattr(a[1], ga_nm("__origin__"))) &&
                       rt_val_eq(rt_val_getattr(self, ga_nm("__args__")), rt_val_getattr(a[1], ga_nm("__args__"))));
}

static rt_val ga_f_hash(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__hash__");
    const char *bad = NULL;
    int64_t h = val_hash(rt_val_getattr(self, ga_nm("__origin__")), &bad) ^ val_hash(rt_val_getattr(self, ga_nm("__args__")), &bad);
    if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
    return rt_val_int(h);
}

static rt_val ga_f_call(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__call__");
    return rt_val_call(rt_val_getattr(self, ga_nm("__origin__")), a + 1, n - 1);
}

static rt_val ga_f_mro_entries(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__mro_entries__");
    rt_tuple *t = rt_tuple_new(1);
    t->items[0] = rt_val_getattr(self, ga_nm("__origin__"));
    return rt_val_tuple(t);
}

static rt_val ga_f_getitem(rt_val *a, int64_t n)
{
    rt_val self = ga_self(a, n, "__getitem__");
    if (rt_typing_ops && n == 2) return rt_typing_ops->ga_getitem(self, a[1]);
    rt_val params = rt_val_getattr(self, ga_nm("__parameters__"));
    rt_str r = rt_val_repr(self);
    if (rt_val_is_tuple(params) && rt_val_tuple_ptr(params)->len == 0) rt_fail_fmt("TypeError", "%.*s is not a generic class", (int)r.len, r.p);
    rt_fail("TypeError", "type variables cannot be substituted: canopy has no typing.TypeVar");
}

static rt_val ga_f_or(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_typing_ops) return rt_not_implemented();
    return rt_typing_ops->union_make(a[0], a[1]);
}

static rt_val ga_f_ror(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_typing_ops) return rt_not_implemented();
    return rt_typing_ops->union_make(a[1], a[0]);
}

#define GA_FUNC(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }
GA_FUNC(ga_fn_new, ga_f_new, "GenericAlias.__new__");
GA_FUNC(ga_fn_repr, ga_f_repr, "GenericAlias.__repr__");
GA_FUNC(ga_fn_eq, ga_f_eq, "GenericAlias.__eq__");
GA_FUNC(ga_fn_hash, ga_f_hash, "GenericAlias.__hash__");
GA_FUNC(ga_fn_call, ga_f_call, "GenericAlias.__call__");
GA_FUNC(ga_fn_mro, ga_f_mro_entries, "GenericAlias.__mro_entries__");
GA_FUNC(ga_fn_getitem, ga_f_getitem, "GenericAlias.__getitem__");
GA_FUNC(ga_fn_or, ga_f_or, "GenericAlias.__or__");
GA_FUNC(ga_fn_ror, ga_f_ror, "GenericAlias.__ror__");

#define GA_SLOT(label, fobj) RT_SLOT_FN(label, fobj)
static rt_slot ga_slots[] = {
    GA_SLOT("__new__", ga_fn_new),   GA_SLOT("__repr__", ga_fn_repr),         GA_SLOT("__eq__", ga_fn_eq),           GA_SLOT("__hash__", ga_fn_hash),
    GA_SLOT("__call__", ga_fn_call), GA_SLOT("__mro_entries__", ga_fn_mro), GA_SLOT("__getitem__", ga_fn_getitem),
    GA_SLOT("__or__", ga_fn_or),     GA_SLOT("__ror__", ga_fn_ror),
};

rt_class rt_type_generic_alias = { .name = "GenericAlias", .qual = "types.GenericAlias", .slots = ga_slots, .nslots = 9, .ready = RT_CLS_BUILTIN };

/* C[key] for a class value C (the subscript of rt_val_getitem) */
rt_val rt_class_getitem(rt_val cls, rt_val key)
{
    rt_class *c = rt_val_class_ptr(cls);
    class_ready(c);
    rt_val none_found;
    memset(&none_found, 0, sizeof none_found);
    none_found = rt_val_dummy();
    rt_val fn = rt_val_getattr_default(cls, ga_nm("__class_getitem__"), none_found);
    if (!rt_val_is_dummy(fn)) return rt_val_call(fn, &key, 1);
    if (rt_class_is_subclass(c, &rt_type_list) || rt_class_is_subclass(c, &rt_type_dict) || rt_class_is_subclass(c, &rt_type_tuple) ||
        rt_class_is_subclass(c, &rt_type_set) || rt_class_is_subclass(c, &rt_type_frozenset) || rt_class_is_subclass(c, &rt_type_type))
        return ga_make(&rt_type_generic_alias, cls, key);
    rt_fail_fmt("TypeError", "type '%s' is not subscriptable", c->name);
}
