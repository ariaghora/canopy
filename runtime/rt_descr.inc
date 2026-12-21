/* canopy runtime: descriptors (property, classmethod, staticmethod). Included by rt.c after rt_obj.inc.
 *
 * A descriptor is an instance (RT_T_OBJ) of one of three builtin classes. It lives as a class attribute (a class slot, cattr or extra-table
 * entry: the decorated members of a class are stored there by `C.name = property(...)` statements that follow the class statement) and the
 * attribute protocol of rt_obj.inc applies it: bind_func (a read through an instance: property calls fget, classmethod binds the class,
 * staticmethod gives the function), attr_lookup on a class value, rt_val_setattr / rt_val_delattr (property fset / fdel), rt_val_call (a
 * staticmethod object is callable, as in CPython 3.10+). descr_live counts the descriptors made: while it is 0 every hook costs one load.
 * docs/DESIGN.md "Closures, cells, decorators and descriptors". */

typedef struct { rt_obj hdr; rt_val fget, fset, fdel, doc; } rt_property;
typedef struct { rt_obj hdr; rt_val fn; } rt_fnwrap;

static rt_val property_make(rt_val *a, int64_t n);
static rt_val classmethod_make(rt_val *a, int64_t n);
static rt_val staticmethod_make(rt_val *a, int64_t n);
static _Noreturn void property_fail(const rt_property *p, const rt_class *cls, const char *what, const rt_name *attr);

static rt_field property_fields[] = {
    RT_FIELD("fget", offsetof(rt_property, fget), -1), RT_FIELD("fset", offsetof(rt_property, fset), -1), RT_FIELD("fdel", offsetof(rt_property, fdel), -1) };
static rt_slot property_slots[] = { RT_SLOT("getter"), RT_SLOT("setter"), RT_SLOT("deleter"), RT_SLOT("__init__"), RT_SLOT("__get__"), RT_SLOT("__set__"), RT_SLOT("__delete__") };
static rt_slot classmethod_slots[] = { RT_SLOT("__init__"), RT_SLOT("__get__") };
static rt_slot staticmethod_slots[] = { RT_SLOT("__init__"), RT_SLOT("__get__") };
static rt_field classmethod_fields[] = { RT_FIELD("__func__", offsetof(rt_fnwrap, fn), -1) };
static rt_field staticmethod_fields[] = { RT_FIELD("__func__", offsetof(rt_fnwrap, fn), -1) };

rt_class rt_type_property = { .name = "property", .fields = property_fields, .nfields = 3, .slots = property_slots, .nslots = 7,
                                     .size = sizeof(rt_property), .construct = property_make, .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(4) };
rt_class rt_type_classmethod = { .name = "classmethod", .fields = classmethod_fields, .nfields = 1, .slots = classmethod_slots, .nslots = 2,
                                        .size = sizeof(rt_fnwrap), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1),
                                        .construct = classmethod_make };
rt_class rt_type_staticmethod = { .name = "staticmethod", .fields = staticmethod_fields, .nfields = 1, .slots = staticmethod_slots, .nslots = 2,
                                         .size = sizeof(rt_fnwrap), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1),
                                         .construct = staticmethod_make };

int descr_kind(rt_val v)      /* 0: not a descriptor, 1 property, 2 classmethod, 3 staticmethod; an instance of a subclass of one of them is the same kind */
{
    if (!rt_val_is_obj(v)) return 0;
    const rt_class *c = rt_val_obj_ptr(v)->cls;
    if (c == &rt_type_property) return 1;
    if (c == &rt_type_classmethod) return 2;
    if (c == &rt_type_staticmethod) return 3;
    for (int32_t k = 1; k < c->nmro; k++) {
        if (c->mro[k] == &rt_type_property) return 1;
        if (c->mro[k] == &rt_type_classmethod) return 2;
        if (c->mro[k] == &rt_type_staticmethod) return 3;
    }
    return 0;
}

static rt_val descr_static_fn(rt_val d) { return ((rt_fnwrap *)rt_val_obj_ptr(d))->fn; }

static const rt_func *descr_prop_fget_info(rt_val d, uint8_t *out_kind)
{
    if (!rt_val_is_obj(d) || rt_val_obj_ptr(d)->cls != &rt_type_property) return NULL;
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(d);
    if (!rt_val_is_func(p->fget)) return NULL;
    const rt_func *fn = rt_val_func_ptr(p->fget);
    if (!fn->sig && !(fn->co_flags & 0x100) && fn->nparams == 1) {
        *out_kind = (fn->has_env & 1) ? RT_AIC_PROPERTY_ENV : RT_AIC_PROPERTY;
        return fn;
    }
    *out_kind = RT_AIC_PROPERTY_CALL;
    return fn;
}

static const rt_func *descr_wrap_func(rt_val d, int kind)
{
    if (!rt_val_is_obj(d)) return NULL;
    const rt_class *want = kind == 2 ? &rt_type_classmethod : &rt_type_staticmethod;
    if (rt_val_obj_ptr(d)->cls != want) return NULL;
    rt_val wf = ((const rt_fnwrap *)rt_val_obj_ptr(d))->fn;
    return rt_val_is_func(wf) ? rt_val_func_ptr(wf) : NULL;
}

/* `__isabstractmethod__` of a property (any of fget, fset, fdel has it), a classmethod or a staticmethod (the wrapped function has it): False
 * when none does. Descriptors of other kinds have no such attribute (false: the lookup goes on). */
static bool descr_isabstract(rt_val d, rt_val *out)
{
    int k = descr_kind(d);
    if (!k) return false;
    rt_val parts[3];
    int np = 0;
    if (k == 1) {
        const rt_property *p = (const rt_property *)rt_val_obj_ptr(d);
        parts[np++] = p->fget;
        parts[np++] = p->fset;
        parts[np++] = p->fdel;
    } else {
        parts[np++] = ((const rt_fnwrap *)rt_val_obj_ptr(d))->fn;
    }
    static const rt_name *nm;
    if (!nm) nm = rt_name_c("__isabstractmethod__");
    for (int i = 0; i < np; i++) {
        if (rt_val_is_none(parts[i])) continue;
        if (rt_val_truthy(rt_val_getattr_default(parts[i], nm, rt_val_bool(0)))) {
            *out = rt_val_bool(1);
            return true;
        }
    }
    *out = rt_val_bool(0);
    return true;
}

static rt_val property_copy(const rt_property *p, rt_val fget, rt_val fset, rt_val fdel)
{
    if (p && p->hdr.cls != &rt_type_property) {            /* a subclass: type(self)(fget, fset, fdel, doc) */
        rt_val args[4] = { fget, fset, fdel, p->doc };
        return rt_val_call(rt_val_class(p->hdr.cls), args, 4);
    }
    rt_property *q = (rt_property *)rt_obj_new(&rt_type_property, sizeof *q);
    q->fget = fget;
    q->fset = fset;
    q->fdel = fdel;
    q->doc = p ? p->doc : rt_val_none();
    descr_live++;
    return rt_val_obj(&q->hdr);
}

/* property.getter(f) / .setter(f) / .deleter(f): a copy of the property with one function replaced */
static rt_val property_getter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "property.getter() takes exactly one argument (%lld given)", (long long)(n - 1));
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(a[0]);
    return property_copy(p, a[1], p->fset, p->fdel);
}

static rt_val property_setter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "property.setter() takes exactly one argument (%lld given)", (long long)(n - 1));
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(a[0]);
    return property_copy(p, p->fget, a[1], p->fdel);
}

static rt_val property_deleter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "property.deleter() takes exactly one argument (%lld given)", (long long)(n - 1));
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(a[0]);
    return property_copy(p, p->fget, p->fset, a[1]);
}

/* property.__init__ / classmethod.__init__ / staticmethod.__init__: what `super().__init__(...)` of a subclass reaches; the instance is made by
 * the subclass (it has the layout of the builtin: rt_class.size), so the arguments are stored in it here */
static rt_val property_init(rt_val *a, int64_t n)
{
    if (n < 1 || descr_kind(a[0]) != 1) rt_fail("TypeError", "descriptor '__init__' requires a 'property' object");
    if (n > 5) rt_fail_fmt("TypeError", "property expected at most 4 arguments, got %lld", (long long)(n - 1));
    rt_property *p = (rt_property *)rt_val_obj_ptr(a[0]);
    p->fget = n > 1 ? a[1] : rt_val_none();
    p->fset = n > 2 ? a[2] : rt_val_none();
    p->fdel = n > 3 ? a[3] : rt_val_none();
    p->doc = n > 4 ? a[4] : rt_val_none();
    rt_gc_wb(p);
    descr_live++;
    return rt_val_none();
}

static rt_val fnwrap_init(rt_val *a, int64_t n, int kind, const char *name)
{
    if (n < 1 || descr_kind(a[0]) != kind) rt_fail_fmt("TypeError", "descriptor '__init__' requires a '%s' object", name);
    if (n != 2) rt_fail_fmt("TypeError", "%s expected 1 argument, got %lld", name, (long long)(n - 1));
    rt_fnwrap *w = (rt_fnwrap *)rt_val_obj_ptr(a[0]);
    w->fn = a[1];
    rt_gc_wb_val(w, a[1]);
    descr_live++;
    return rt_val_none();
}
static rt_val classmethod_init(rt_val *a, int64_t n) { return fnwrap_init(a, n, 2, "classmethod"); }
static rt_val staticmethod_init(rt_val *a, int64_t n) { return fnwrap_init(a, n, 3, "staticmethod"); }

static rt_val descr_get_builtin(rt_val d, rt_val inst, bool has_inst, rt_class *owner)
{
    switch (descr_kind(d)) {
    case 1: {
        if (!has_inst) return d;
        const rt_property *p = (const rt_property *)rt_val_obj_ptr(d);
        if (rt_val_is_none(p->fget)) property_fail(p, rt_val_obj_ptr(inst)->cls, "getter", NULL);
        return rt_val_call(p->fget, &inst, 1);
    }
    case 2: return rt_bound_new(rt_val_class(owner), ((const rt_fnwrap *)rt_val_obj_ptr(d))->fn);
    case 3: return ((const rt_fnwrap *)rt_val_obj_ptr(d))->fn;
    default: return d;
    }
}

static rt_val descr_dunder_get(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "__get__ expected 1 or 2 arguments");
    rt_class *owner = (n == 3 && rt_val_is_class(a[2])) ? rt_val_class_ptr(a[2]) : (rt_val_is_obj(a[1]) ? rt_val_obj_ptr(a[1])->cls : NULL);
    return descr_get_builtin(a[0], a[1], !rt_val_is_none(a[1]), owner);
}

static rt_val property_dunder_set(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail("TypeError", "property.__set__ expected 2 arguments");
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(a[0]);
    if (rt_val_is_none(p->fset)) rt_fail("AttributeError", "property has no setter");
    rt_val args[2] = { a[1], a[2] };
    rt_val_call(p->fset, args, 2);
    return rt_val_none();
}

static rt_val property_dunder_delete(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "property.__delete__ expected 1 argument");
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(a[0]);
    if (rt_val_is_none(p->fdel)) rt_fail("AttributeError", "property has no deleter");
    rt_val_call(p->fdel, &a[1], 1);
    return rt_val_none();
}

void descr_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    static const char *const names[] = { "getter", "setter", "deleter", "__init__", "__get__", "__set__", "__delete__" };
    rt_val funcs[7];
    funcs[0] = rt_val_func(rt_func_new(property_getter, "property.getter", -1, 0, NULL));
    funcs[1] = rt_val_func(rt_func_new(property_setter, "property.setter", -1, 0, NULL));
    funcs[2] = rt_val_func(rt_func_new(property_deleter, "property.deleter", -1, 0, NULL));
    static const char *const prop_init_pnames[] = { "self", "fget", "fset", "fdel", "doc" };
    static rt_val prop_init_defaults[4] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
    rt_func *prop_init_fn = rt_func_new(property_init, "property.__init__", 5, 4, prop_init_defaults);
    prop_init_fn->pnames = prop_init_pnames;
    funcs[3] = rt_val_func(prop_init_fn);
    funcs[4] = rt_val_func(rt_func_new(descr_dunder_get, "property.__get__", -1, 0, NULL));
    funcs[5] = rt_val_func(rt_func_new(property_dunder_set, "property.__set__", -1, 0, NULL));
    funcs[6] = rt_val_func(rt_func_new(property_dunder_delete, "property.__delete__", -1, 0, NULL));
    rt_class_define(&rt_type_property, names, funcs, 7);
    static const char *const wnames[] = { "__init__", "__get__" };
    rt_val cm_fns[2] = {
        rt_val_func(rt_func_new(classmethod_init, "classmethod.__init__", -1, 0, NULL)),
        rt_val_func(rt_func_new(descr_dunder_get, "classmethod.__get__", -1, 0, NULL)),
    };
    rt_class_define(&rt_type_classmethod, wnames, cm_fns, 2);
    rt_val sm_fns[2] = {
        rt_val_func(rt_func_new(staticmethod_init, "staticmethod.__init__", -1, 0, NULL)),
        rt_val_func(rt_func_new(descr_dunder_get, "staticmethod.__get__", -1, 0, NULL)),
    };
    rt_class_define(&rt_type_staticmethod, wnames, sm_fns, 2);
}

rt_val rt_property_new(rt_val fget, rt_val fset, rt_val fdel, rt_val doc)
{
    descr_init();
    rt_property *p = (rt_property *)rt_obj_new(&rt_type_property, sizeof *p);
    p->fget = fget;
    p->fset = fset;
    p->fdel = fdel;
    p->doc = doc;
    descr_live++;
    return rt_val_obj(&p->hdr);
}

static rt_val fnwrap_new(rt_class *c, rt_val fn)
{
    descr_init();
    rt_fnwrap *w = (rt_fnwrap *)rt_obj_new(c, sizeof *w);
    w->fn = fn;
    descr_live++;
    return rt_val_obj(&w->hdr);
}

rt_val rt_classmethod_new(rt_val fn) { return fnwrap_new(&rt_type_classmethod, fn); }
rt_val rt_staticmethod_new(rt_val fn) { return fnwrap_new(&rt_type_staticmethod, fn); }

static rt_val property_make(rt_val *a, int64_t n)
{
    if (n > 4) rt_fail_fmt("TypeError", "property expected at most 4 arguments, got %lld", (long long)n);
    rt_val v[4];
    for (int64_t i = 0; i < 4; i++) v[i] = i < n ? a[i] : rt_val_none();
    return rt_property_new(v[0], v[1], v[2], v[3]);
}

static rt_val property_make_kw(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    static const char *const names[4] = { "fget", "fset", "fdel", "doc" };
    if (n > 4) rt_fail_fmt("TypeError", "property expected at most 4 arguments, got %lld", (long long)n);
    rt_val v[4] = { rt_val_none(), rt_val_none(), rt_val_none(), rt_val_none() };
    bool set[4] = { false, false, false, false };
    for (int64_t i = 0; i < n; i++) {
        v[i] = a[i];
        set[i] = true;
    }
    for (int64_t j = 0; j < nkw; j++) {
        int idx = -1;
        for (int i = 0; i < 4; i++) {
            if (strcmp(kn[j], names[i]) == 0) { idx = i; break; }
        }
        if (idx < 0) rt_fail_fmt("TypeError", "'%s' is an invalid keyword argument for property()", kn[j]);
        if (set[idx]) rt_fail_fmt("TypeError", "argument for property() given by name ('%s') and position (%d)", kn[j], idx + 1);
        v[idx] = kv[j];
        set[idx] = true;
    }
    return rt_property_new(v[0], v[1], v[2], v[3]);
}

static rt_val classmethod_make(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "classmethod expected 1 argument, got %lld", (long long)n);
    return rt_classmethod_new(a[0]);
}

static rt_val staticmethod_make(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "staticmethod expected 1 argument, got %lld", (long long)n);
    return rt_staticmethod_new(a[0]);
}

/* AttributeError: property 'x' of 'C' object has no setter */
static _Noreturn void property_fail(const rt_property *p, const rt_class *cls, const char *what, const rt_name *attr)
{
    if (attr) rt_fail_fmt("AttributeError", "property '%s' of '%s' object has no %s", attr->s.p, cls->name, what); /* __set_name__ gives the class-body name */
    static const rt_name *dunder_name;
    if (!dunder_name) dunder_name = rt_name_c("__name__");
    rt_val fns[3] = { p->fget, p->fset, p->fdel };
    for (int k = 0; k < 3; k++) {
        if (rt_val_is_none(fns[k])) continue;
        rt_val nm = rt_val_getattr_default(fns[k], dunder_name, rt_val_none());
        if (rt_val_is_str(nm)) rt_fail_fmt("AttributeError", "property '%s' of '%s' object has no %s", rt_val_str_ptr(nm)->p, cls->name, what);
    }
    rt_fail_fmt("AttributeError", "property of '%s' object has no %s", cls->name, what);
}

/* d.__get__(inst, owner): `inst` is the instance (has_inst) or a class access; owner is the class of the access */
rt_val descr_get(rt_val d, rt_val inst, bool has_inst, rt_class *owner)
{
    rt_class *dc = rt_val_obj_ptr(d)->cls;
    if (dc != &rt_type_property && dc != &rt_type_classmethod && dc != &rt_type_staticmethod) {
        rt_val get_fn;
        if (mro_method(dc, rt_wk(RT_WK_GET), &get_fn) &&
            (!rt_val_is_func(get_fn) || rt_val_func_ptr(get_fn)->fn != descr_dunder_get)) {
            rt_val args[2] = { has_inst ? inst : rt_val_none(), owner ? rt_val_class(owner) : rt_val_none() };
            return call_self(get_fn, d, args, 2);
        }
    }
    return descr_get_builtin(d, inst, has_inst, owner);
}

/* `o.name = v` when the class holds a property of that name: calls fset (true), else false */
static bool descr_set(rt_obj *o, const rt_name *name, rt_val v)
{
    rt_val d;
    if (!class_find(o->cls, name, &d) || descr_kind(d) != 1) return false;
    rt_class *dc = rt_val_obj_ptr(d)->cls;
    if (dc != &rt_type_property) {
        rt_val set_fn;
        if (mro_method(dc, rt_wk(RT_WK_SET), &set_fn) &&
            (!rt_val_is_func(set_fn) || rt_val_func_ptr(set_fn)->fn != property_dunder_set))
            return false;
    }
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(d);
    if (rt_val_is_none(p->fset)) property_fail(p, o->cls, "setter", name);
    rt_val args[2];
    args[0] = rt_val_obj(o);
    args[1] = v;
    rt_val_call(p->fset, args, 2);
    return true;
}

/* `del o.name` when the class holds a property of that name */
static bool descr_del(rt_obj *o, const rt_name *name)
{
    rt_val d;
    if (!class_find(o->cls, name, &d) || descr_kind(d) != 1) return false;
    rt_class *dc = rt_val_obj_ptr(d)->cls;
    if (dc != &rt_type_property) {
        rt_val del_fn;
        if (mro_method(dc, rt_wk(RT_WK_DELETE), &del_fn) &&
            (!rt_val_is_func(del_fn) || rt_val_func_ptr(del_fn)->fn != property_dunder_delete))
            return false;
    }
    const rt_property *p = (const rt_property *)rt_val_obj_ptr(d);
    if (rt_val_is_none(p->fdel)) property_fail(p, o->cls, "deleter", name);
    rt_val self = rt_val_obj(o);
    rt_val_call(p->fdel, &self, 1);
    return true;
}
