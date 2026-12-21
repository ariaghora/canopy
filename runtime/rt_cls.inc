/* canopy runtime: classes created at run time (F10). Included by rt.c after rt_exc.inc.
 *
 * `type(name, bases, namespace)`, the class statement of a class that is not a plain module-level class (a class in a function, a nested class,
 * a class with a metaclass) and `type.__new__(mcls, name, bases, namespace)` all end in cls_new: it allocates an rt_class with no fields and no
 * method slots, puts every namespace entry into the class's extra table (the table that `C.name = v` writes and that obj_find, class_find,
 * super_find and mro_method read) and lets class_ready compute the C3 order. An instance is an rt_obj whose attributes live in its extra table,
 * the same representation as the instances of a hierarchy class. The metaclass of a class is kept in its extra table under a private name; a
 * class that has none has `type`. cls_live is set by the first class made here, so a program without run-time classes pays one load per call.
 *
 * Metaclasses. A class whose mro holds `type` is a metaclass. Calling it (`M(name, bases, ns, **kw)`) runs the user `__new__` found along its
 * mro (else type.__new__) and then the user `__init__` (cls_meta_call). Calling a class `K` whose metaclass defines `__call__` runs that function,
 * and a class that defines `__new__` has its instances made by it (cls_construct_hook, called from class_construct and rt_call_kw). `super()` in
 * those methods reaches the C implementations of type.__new__, type.__init__ and type.__call__ (cls_super_fallback). docs/DESIGN.md "Classes
 * created at run time". */

static const rt_name *cls_nm(const char *s)
{
    return rt_name_c(s);
}




/* the most derived metaclass among the metaclasses of the bases (and type) */
static rt_class *cls_winner(rt_val bases)
{
    rt_class *w = &rt_type_type;
    for (int64_t i = 0; i < rt_val_tuple_ptr(bases)->len; i++) {
        rt_val b = rt_val_tuple_ptr(bases)->items[i];
        if (!rt_val_is_class(b)) continue;
        rt_class *m = cls_meta(rt_val_class_ptr(b));
        if (rt_class_is_subclass(m, w)) w = m;
        else if (!rt_class_is_subclass(w, m))
            rt_fail("TypeError", "metaclass conflict: the metaclass of a derived class must be a (non-strict) subclass of the metaclasses of all its bases");
    }
    return w;
}

/* a builtin type with a constructor of its own (int, list, property, ...) cannot be the base of a class created at run time: its instances
 * would be plain objects without the builtin's behaviour (docs/GAPS.md) */
static bool cls_unusable_base(rt_class *b)
{
    class_ready(b);
    if (pl_kind(b)) return false;                      /* a builtin type with a payload (list, dict, ...): the instances of the subclass hold the builtin value (rt_payload.inc) */
    if (b == &rt_type_property || b == &rt_type_classmethod || b == &rt_type_staticmethod) {   /* their instances have the layout of rt_property / rt_fnwrap (rt_class.size) */
        descr_init();
        return false;
    }
    if (b == &rt_native_module_class) return false;
    return b->construct != NULL && !b->is_exc && b != &rt_type_type;
}

/* The descriptors that type.__new__ puts in the namespace of a class: `__dict__` and `__weakref__` (getset_descriptor) and one member_descriptor
 * for each name of `__slots__`. They print as CPython's do, and obj_find does not take them for attributes of an instance (cls_is_desc). */
static rt_slot cls_getset_slots[] = { RT_SLOT("__repr__"), RT_SLOT("__get__") };
static rt_slot cls_member_slots[] = { RT_SLOT("__repr__") };

static rt_val cls_desc_repr(rt_val *a, int64_t n)
{
    rt_val t;
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_obj_extra_get(rt_val_obj_ptr(a[0]), cls_nm("__canopy_text__"), &t)) return cstr_val("<descriptor>");
    return t;
}

static rt_val cls_getset_get(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor '__get__' requires a 'getset_descriptor' object");
    if (n < 2 || rt_val_is_none(a[1])) return a[0];
    rt_val fn;
    if (rt_obj_extra_get(rt_val_obj_ptr(a[0]), cls_nm("__canopy_get__"), &fn)) {
        return rt_val_call(fn, &a[1], 1);
    }
    rt_fail("AttributeError", "unreadable attribute");
}

static rt_val cls_type_get_annotations(rt_val *a, int64_t n)
{
    extern int rt_class_is_builtin(rt_class *c);
    if (n < 1 || !rt_val_is_class(a[0])) {
        rt_fail("TypeError", "descriptor '__annotations__' for 'type' objects doesn't apply to this object");
    }
    rt_class *c = rt_val_class_ptr(a[0]);
    const rt_name *an = rt_wk(RT_WK_ANNOTATIONS);
    const ntab_ent *e = ntab_find((const ntab *)c->extra, an);
    if (e) return e->v;
    const ntab_ent *ae = ntab_find((const ntab *)c->extra, cls_nm("__annotate__"));
    if (ae && !rt_val_is_none(ae->v)) {
        rt_val fmt = rt_val_int(1);
        rt_val r = rt_val_call(ae->v, &fmt, 1);
        if (!rt_val_is_dict(r)) rt_fail_fmt("TypeError", "__annotate__ returned non-dict of type '%s'", tag_name(r));
        return r;
    }
    if (rt_class_is_builtin(c)) {
        rt_fail_fmt("AttributeError", "type object '%s' has no attribute '__annotations__'", c->name);
    }
    rt_val d = rt_val_dict(rt_dict_new());
    ntab_put((ntab **)&c->extra, an, d);
    rt_gc_class_wb(c);
    rt_mro_cache_invalidate();
    return d;
}

static rt_val cls_desc_new(rt_class *k, const char *text, const char *dname, rt_class *objcls)
{
    static int done;
    if (!done) {
        done = 1;
        rt_type_getset_descriptor.slots = cls_getset_slots;
        rt_type_getset_descriptor.nslots = 2;
        rt_type_getset_descriptor.ready &= ~RT_CLS_READY;
        rt_type_member_descriptor.slots = cls_member_slots;
        rt_type_member_descriptor.nslots = 1;
        rt_type_member_descriptor.ready &= ~RT_CLS_READY;
        static const char *const gnames[] = { "__repr__", "__get__" };
        static const char *const mnames[] = { "__repr__" };
        rt_val gf[2];
        gf[0] = rt_val_func(rt_func_new(cls_desc_repr, "getset_descriptor.__repr__", 1, 0, NULL));
        gf[1] = rt_val_func(rt_func_new(cls_getset_get, "getset_descriptor.__get__", -1, 0, NULL));
        rt_val mf = rt_val_func(rt_func_new(cls_desc_repr, "member_descriptor.__repr__", 1, 0, NULL));
        rt_class_define(&rt_type_getset_descriptor, gnames, gf, 2);
        rt_class_define(&rt_type_member_descriptor, mnames, &mf, 1);
    }
    rt_obj *o = rt_obj_new(k, sizeof *o);
    rt_obj_extra_put(o, cls_nm("__canopy_text__"), cstr_val(text));
    if (dname) rt_obj_extra_put(o, cls_nm("__name__"), cstr_val(dname));
    if (objcls) rt_obj_extra_put(o, cls_nm("__objclass__"), rt_val_class(objcls));
    return rt_val_obj(o);
}

static bool cls_is_desc(rt_val v)
{
    return rt_val_is_obj(v) && (rt_val_obj_ptr(v)->cls == &rt_type_getset_descriptor || rt_val_obj_ptr(v)->cls == &rt_type_member_descriptor);
}

static char *cls_text2(const char *kind, const char *name, const char *owner)
{
    size_t len = strlen(kind) + strlen(name) + strlen(owner) + 32;
    char *s = rt_alloc_atomic(len);
    if (owner[0]) snprintf(s, len, "<%s '%s' of '%s' objects>", kind, name, owner);
    else snprintf(s, len, "<%s '%s'>", kind, name);
    return s;
}

/* the namespace table of a class created at run time: a dict that is read only for the program (a mappingproxy), or NULL for another class */
static ntab *cls_ns(rt_class *m)
{
    ntab *t = (ntab *)m->extra;
    return t && t->dict && t->dict->proxy ? t : NULL;
}

/* does a class whose first base is c get the `__dict__` (which 0) or the `__weakref__` (which 1) from it, so that type.__new__ adds no descriptor? */
static bool cls_provides(rt_class *c, int which)
{
    extern int rt_class_is_builtin(rt_class *c);
    class_ready(c);
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        class_ready(m);
        if (rt_class_is_builtin(m)) {
            if (m == &rt_type_type || (which == 0 && (m->is_exc || m == &rt_native_module_class))) return true;
            continue;
        }
        ntab *t = cls_ns(m);
        if (!t) return true;                       /* a class of the program that is compiled: its instances have both */
        if (ntab_find(t, cls_nm(which == 0 ? "__dict__" : "__weakref__"))) return true;
    }
    return false;
}

/* Private name mangling for a `__slots__` entry of class `cname`: `__x` (not ending in `__`) -> `_<stripped_cname>__x`. */
static const rt_name *cls_mangle_slot(const char *cname, rt_str s)
{
    if (cname && s.len >= 3 && s.p[0] == '_' && s.p[1] == '_' &&
        !(s.p[s.len - 1] == '_' && s.p[s.len - 2] == '_')) {
        while (*cname == '_') cname++;
        size_t clen = strlen(cname);
        if (clen > 0) {
            size_t total = 1 + clen + (size_t)s.len;
            char *buf = rt_alloc_atomic(total + 1);
            buf[0] = '_';
            memcpy(buf + 1, cname, clen);
            memcpy(buf + 1 + clen, s.p, (size_t)s.len);
            buf[total] = '\0';
            rt_str ms = { buf, (int64_t)total };
            return rt_name_intern(ms);
        }
    }
    return rt_name_intern(s);
}

/* What type.__new__ adds to a namespace, in CPython's order: `__module__` (when the body did not set it), `__dict__` and `__weakref__` (unless
 * the first base has them or `__slots__` leaves them out), the member descriptors of `__slots__`, then `__doc__` as None. */
static void cls_fill_namespace(rt_class *c, rt_val bases)
{
    (void)bases;
    ntab *nt = (ntab *)c->extra;
    const ntab_ent *se = ntab_find(nt, cls_nm("__slots__"));
    bool has_slots = se != NULL, slot_dict = false, slot_weak = false;
    rt_val sv = se ? se->v : rt_val_none();
    rt_val one = sv;
    const rt_val *items = &one;
    int64_t nitems = 0;
    if (has_slots) {
        if (rt_val_is_str(sv)) nitems = 1;
        else if (rt_val_is_tuple(sv)) { items = rt_val_tuple_ptr(sv)->items; nitems = rt_val_tuple_ptr(sv)->len; }
        else if (rt_val_is_list(sv)) { rt_list_box(rt_val_list_ptr(sv)); items = rt_val_list_ptr(sv)->u.v; nitems = rt_val_list_ptr(sv)->len; }
        else if (rt_val_is_dict(sv)) {
            rt_dict *sd = rt_val_dict_ptr(sv);
            rt_list *keys = rt_list_new_cap(sd->len);
            for (int64_t i = 0; i < sd->nent; i++)
                if (!rt_val_is_dummy(sd->ent[i].key)) rt_list_append(keys, sd->ent[i].key);
            rt_list_box(keys);
            items = keys->u.v;
            nitems = keys->len;
        }
    }
    for (int64_t i = 0; i < nitems; i++) {
        if (!rt_val_is_str(items[i])) continue;
        const rt_name *nm = cls_mangle_slot(c->name, *rt_val_str_ptr(items[i]));
        if (nm->wk == RT_WK_DICT) slot_dict = true;
        if (nm->wk == RT_WK_WEAKREF) slot_weak = true;
    }
    rt_class *first = c->nbases > 0 ? c->bases[0] : NULL;
    if (!ntab_find(nt, rt_wk(RT_WK_MODULE))) ntab_put((ntab **)&c->extra, rt_wk(RT_WK_MODULE), cstr_val("__main__"));
    if (!(first && cls_provides(first, 0)) && (!has_slots || slot_dict))
        ntab_put((ntab **)&c->extra, rt_wk(RT_WK_DICT), cls_desc_new(&rt_type_getset_descriptor, cls_text2("attribute", "__dict__", ""), "__dict__", c));
    if (!(first && cls_provides(first, 1)) && (!has_slots || slot_weak))
        ntab_put((ntab **)&c->extra, rt_wk(RT_WK_WEAKREF), cls_desc_new(&rt_type_getset_descriptor, cls_text2("attribute", "__weakref__", ""), "__weakref__", c));
    for (int64_t i = 0; i < nitems; i++) {
        if (!rt_val_is_str(items[i])) continue;
        const rt_name *nm = cls_mangle_slot(c->name, *rt_val_str_ptr(items[i]));
        if (nm->wk == RT_WK_DICT || nm->wk == RT_WK_WEAKREF || ntab_find(nt, nm)) continue;
        ntab_put((ntab **)&c->extra, nm, cls_desc_new(&rt_type_member_descriptor, cls_text2("member", nm->s.p, c->name), nm->s.p, c));
    }
    if (!ntab_find(nt, rt_wk(RT_WK_DOC))) ntab_put((ntab **)&c->extra, rt_wk(RT_WK_DOC), rt_val_none());
}

/* `C.__dict__`: the namespace of a class created at run time itself (live, read only), a copy for a class of the program that is compiled */
static rt_val cls_dict_view(rt_class *c)
{
    ntab *t = cls_ns(c);
    return t ? rt_val_dict(t->dict) : cls_dict_snapshot(c);
}

static rt_class *cls_pyobj_base_proxy(rt_val b)
{
    rt_class *pb = rt_alloc_kind(sizeof *pb, RT_GCK_IMMUTABLE);
    rt_val bname = rt_val_getattr_default(b, rt_name_c("__name__"), cstr_val("PyBase"));
    pb->name = rt_val_is_str(bname) ? rt_name_intern(*rt_val_str_ptr(bname))->s.p : "PyBase";
    rt_val bqual = rt_val_getattr_default(b, rt_name_c("__qualname__"), rt_val_none());
    if (rt_val_is_str(bqual)) pb->qual = rt_name_intern(*rt_val_str_ptr(bqual))->s.p;
    ntab *nt = rt_alloc_kind(sizeof *nt, RT_GCK_NTAB);
    nt->dict = rt_dict_new();
    nt->dict->proxy = 1;
    rt_gc_wb(nt);
    pb->extra = nt;
    rt_gc_wb(pb);
    static const char *const carry[] = {
        "__module__", "_is_protocol", "__protocol_attrs__", "__non_callable_proto_members__",
        "__annotations__", "__doc__", NULL
    };
    rt_val miss = rt_val_dummy();
    for (int i = 0; carry[i]; i++) {
        rt_val v = rt_val_getattr_default(b, rt_name_c(carry[i]), miss);
        if (!rt_val_is_dummy(v)) ntab_put((ntab **)&pb->extra, rt_name_c(carry[i]), v);
    }
    ntab_put((ntab **)&pb->extra, rt_name_c("__canopy_pybase__"), b);
    class_ready(pb);
    return pb;
}

static rt_val cls_new(rt_class *meta, rt_val name, rt_val bases, rt_val ns, const char *const *kn, rt_val *kv, int64_t nkw)
{
    static const rt_name *n_isc, *n_cgi, *n_sn;
    if (!n_isc) {
        n_isc = rt_name_c("__init_subclass__");
        n_cgi = rt_name_c("__class_getitem__");
        n_sn = rt_name_c("__set_name__");
    }
    rt_cls_enable();
    rt_class *c = rt_alloc_kind(sizeof *c, RT_GCK_IMMUTABLE);
    c->name = rt_name_intern(*rt_val_str_ptr(name))->s.p;
    int32_t nb = (int32_t)rt_val_tuple_ptr(bases)->len;
    if (nb > 0) {
        rt_class **bs = rt_alloc_kind((size_t)nb * sizeof *bs, RT_GCK_PTRS);
        int32_t out_nb = 0;
        bool saw_object = false;
        int payload_kind = 0;
        for (int32_t i = 0; i < nb; i++) {
            rt_val b = rt_val_tuple_ptr(bases)->items[i];
            rt_class *bc;
            if (rt_val_is_class(b)) {
                bc = rt_val_class_ptr(b);
            } else if (rt_val_is_pyobj(b) && rt_pybridge_ops && rt_pybridge_ops->is_type(b)) {
                bc = cls_pyobj_base_proxy(b);
            } else {
                rt_fail("TypeError", "bases must be types");
            }
            if (cls_unusable_base(bc))
                rt_fail_fmt("TypeError", "type '%s' is not an acceptable base type in canopy (a class created at run time cannot derive from a builtin type)", bc->name);
            if (bc == &object_cls) {
                saw_object = true;
                continue;
            }
            if (saw_object)
                rt_fail_fmt("TypeError", "Cannot create a consistent method resolution order (MRO) for bases object, %s", bc->name);
            bs[out_nb++] = bc;
            if (bc->size > c->size) c->size = bc->size;
            int bk = pl_base_kind(bc);
            if (bk) {                                    /* the instances hold one builtin value: two different builtin bases cannot be combined */
                if (payload_kind && payload_kind != bk) rt_fail("TypeError", "multiple bases have instance lay-out conflict");
                payload_kind = bk;
                if (c->size < sizeof(rt_pobj)) c->size = sizeof(rt_pobj);
            }
        }
        if (out_nb > 0) {
            c->bases = bs;
            c->nbases = out_nb;
        }
    }
    rt_dict *d = rt_val_dict_ptr(ns);
    ntab *nt = rt_alloc_kind(sizeof *nt, RT_GCK_NTAB);   /* the namespace of the class is a dict: C.__dict__ is that dict, read only (rt_dict.proxy) */
    nt->dict = rt_dict_new();
    nt->dict->proxy = 1;
    rt_gc_wb(nt);
    c->extra = nt;
    rt_gc_wb(c);
    for (int64_t i = 0; i < d->nent; i++) {
        const rt_dict_entry *e = &d->ent[i];
        if (rt_val_is_dummy(e->key)) continue;
        if (!rt_val_is_str(e->key)) rt_fail("TypeError", "type() namespace keys must be strings");
        const rt_name *key = rt_name_intern(*rt_val_str_ptr(e->key));
        rt_val v = e->value;
        if (key->wk == RT_WK_QUALNAME) {                  /* not inherited and not an attribute: kept in the class record */
            if (rt_val_is_str(v)) c->qual = rt_name_intern(*rt_val_str_ptr(v))->s.p;
            continue;
        }
        if ((key == n_isc || key == n_cgi) && rt_val_is_func(v)) v = rt_classmethod_new(v);   /* implicit classmethods */
        if (key->wk == RT_WK_NEW && rt_val_is_func(v)) v = rt_staticmethod_new(v);            /* implicit staticmethod */
        ntab_put((ntab **)&c->extra, key, v);
    }
    if (meta != &rt_type_type) c->meta = meta;
    rt_gc_wb(c);
    cls_fill_namespace(c, bases);
    class_ready(c);
    rt_val cv = rt_val_class(c);
    if (!cls_created) cls_created = rt_list_new();
    rt_list_append(cls_created, cv);
    for (int64_t i = 0; i < d->nent; i++) {              /* __set_name__ of the attributes, in namespace order */
        const rt_dict_entry *e = &d->ent[i];
        if (!rt_val_is_str(e->key) || !rt_val_is_obj(e->value)) continue;
        rt_val sn;
        if (mro_method(rt_val_obj_ptr(e->value)->cls, n_sn, &sn)) {
            rt_val args[2] = { cv, e->key };
            call_self(sn, e->value, args, 2);
        }
    }
    rt_val fn;
    bool bind;
    if (super_find(c, cv, n_isc, &fn, &bind)) {          /* the __init_subclass__ of the next class on the mro */
        rt_val bound = super_class_get(cv, fn);
        if (nkw) rt_call_kw(bound, NULL, 0, kn, kv, nkw);
        else rt_val_call(bound, NULL, 0);
    } else if (nkw > 0) {
        rt_fail_fmt("TypeError", "%s.__init_subclass__() takes no keyword arguments", c->name);
    }
    return cv;
}

/* the checks of type(name, bases, ns) and type.__new__(mcls, name, bases, ns) */
static rt_val cls_new_checked(rt_class *meta, rt_val name, rt_val bases, rt_val ns, const char *const *kn, rt_val *kv, int64_t nkw, const char *what)
{
    for (int k = rt_cls_ns_top - 1; k >= 0; k--) {
        if (rt_val_is(rt_cls_ns_stack[k], ns)) {
            rt_cls_ns_top = k;
            break;
        }
    }
    rt_val name_v = name, bases_v = bases, ns_v = ns;
    if (!rt_val_is_str(name_v) && !pl_unwrap_tag(&name_v, RT_T_STR))
        rt_fail_fmt("TypeError", "%s argument 1 must be str, not %s", what, tag_name(name));
    if (!rt_val_is_tuple(bases_v) && !pl_unwrap_tag(&bases_v, RT_T_TUPLE))
        rt_fail_fmt("TypeError", "%s argument 2 must be tuple, not %s", what, tag_name(bases));
    if (!rt_val_is_dict(ns_v) && !pl_unwrap_tag(&ns_v, RT_T_DICT))
        rt_fail_fmt("TypeError", "%s argument 3 must be dict, not %s", what, tag_name(ns));
    return cls_new(meta, name_v, bases_v, ns_v, kn, kv, nkw);
}

/* `M(name, bases, ns, **kw)` for a class M that derives from type: the user __new__ (or type.__new__), then the user __init__ */
static rt_val cls_meta_call(rt_class *meta, rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    rt_val fn, cls;
    rt_val *buf = rt_alloc((size_t)(n + 1) * sizeof *buf);
    if (mro_method(meta, rt_wk(RT_WK_NEW), &fn)) {
        if (rt_val_is_obj(fn) && rt_class_is_subclass(rt_val_obj_ptr(fn)->cls, &rt_type_staticmethod))
            fn = rt_val_getattr(fn, rt_name_c("__func__"));
        buf[0] = rt_val_class(meta);
        for (int64_t i = 0; i < n; i++) buf[i + 1] = a[i];
        cls = nkw ? rt_call_kw(fn, buf, n + 1, kn, kv, nkw) : rt_val_call(fn, buf, n + 1);
    } else {
        if (n != 3) rt_fail_fmt("TypeError", "type.__new__() takes exactly 3 arguments (%lld given)", (long long)n);
        cls = cls_new_checked(meta, a[0], a[1], a[2], kn, kv, nkw, "type()");
    }
    if (rt_val_is_class(cls) && rt_class_is_subclass(cls_meta(rt_val_class_ptr(cls)), meta) && mro_method(meta, rt_wk(RT_WK_INIT), &fn)) {
        buf[0] = cls;
        for (int64_t i = 0; i < n; i++) buf[i + 1] = a[i];
        rt_val r = nkw ? rt_call_kw(fn, buf, n + 1, kn, kv, nkw) : rt_val_call(fn, buf, n + 1);
        if (!rt_val_is_none(r)) rt_fail_fmt("TypeError", "__init__() should return None, not '%s'", tag_name(r));
    }
    return cls;
}

/* type(...) called with 3 arguments (type_construct_type); the metaclass of the bases decides who creates the class */
rt_val cls_type_call(rt_val *a, int64_t n)
{
    return cls_type_call_kw(a, n, NULL, NULL, 0);
}

/* an instance of an ordinary class: object.__new__ then the first __init__ along the mro (class_construct without the hooks) */
static rt_val cls_default_construct(rt_class *c, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    class_ready(c);
    if (nkw == 0) return class_construct_plain(c, args, nargs);
    rt_val init_fn;
    if (c->construct || !mro_method(c, rt_wk(RT_WK_INIT), &init_fn)) rt_fail_fmt("TypeError", "%s() takes no arguments", c->name);
    rt_val self = c->is_exc ? exc_new_instance(c, args, nargs) : cls_alloc(c, args, nargs);
    rt_val *buf = rt_alloc((size_t)(nargs + 1) * sizeof *buf);
    buf[0] = self;
    for (int64_t i = 0; i < nargs; i++) buf[i + 1] = args[i];
    rt_val r = rt_call_kw(init_fn, buf, nargs + 1, kn, kv, nkw);
    if (!rt_val_is_none(r)) rt_fail_fmt("TypeError", "__init__() should return None, not '%s'", tag_name(r));
    return self;
}

/* Called by class_construct / rt_call_kw before a class is instantiated: a metaclass makes a class, a metaclass __call__ replaces the
 * construction, a user __new__ makes the object. false: the ordinary construction applies. */
static bool cls_construct_hook(rt_class *c, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out)
{
    if (c == &rt_type_type) {
        if (nkw > 0 && nargs == 3) {
            *out = cls_type_call_kw(args, nargs, kn, kv, nkw);
            return true;
        }
        return false;
    }
    if ((c->ready & RT_CLS_BUILTIN) && c->construct) return false;
    class_ready(c);
    if (cls_is_meta(c)) {
        *out = cls_meta_call(c, args, nargs, kn, kv, nkw);
        return true;
    }
    rt_val fn;
    rt_val cv = rt_val_class(c);
    rt_class *m = cls_meta(c);
    if (m != &rt_type_type && mro_method(m, rt_wk(RT_WK_CALL), &fn)) {
        *out = rt_call_special_kw(cv, m, fn, args, nargs, kn, kv, nkw);
        return true;
    }
    if (mro_method(c, rt_wk(RT_WK_NEW), &fn)) {
        if (rt_val_is_obj(fn) && rt_class_is_subclass(rt_val_obj_ptr(fn)->cls, &rt_type_staticmethod))
            fn = rt_val_getattr(fn, rt_name_c("__func__"));
        rt_val sbuf[16];
        rt_val *buf = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof *buf);
        buf[0] = cv;
        for (int64_t i = 0; i < nargs; i++) buf[i + 1] = args[i];
        rt_val obj = nkw ? rt_call_kw(fn, buf, nargs + 1, kn, kv, nkw) : rt_val_call(fn, buf, nargs + 1);
        rt_val init;
        if (rt_val_is_obj(obj) && rt_class_is_subclass(rt_val_obj_ptr(obj)->cls, c) && mro_method(rt_val_obj_ptr(obj)->cls, rt_wk(RT_WK_INIT), &init)) {
            buf[0] = obj;
            rt_val r = nkw ? rt_call_kw(init, buf, nargs + 1, kn, kv, nkw) : rt_val_call(init, buf, nargs + 1);
            if (!rt_val_is_none(r)) rt_fail_fmt("TypeError", "__init__() should return None, not '%s'", tag_name(r));
        }
        *out = obj;
        return true;
    }
    return false;
}

/* ---------- type.__new__, type.__init__, type.__call__ and object.__new__ as values ---------- */

static rt_val cls_new_dispatch(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "object.__new__(X): X is not a type object");
    rt_class *c = rt_val_class_ptr(a[0]);
    class_ready(c);
    if (cls_is_meta(c)) {
        if (n != 4) rt_fail_fmt("TypeError", "type.__new__() takes exactly 3 arguments (%lld given)", (long long)(n - 1));
        return cls_new_checked(c, a[1], a[2], a[3], kn, kv, nkw, "type.__new__()");
    }
    if ((c->ready & RT_CLS_BUILTIN) && c->construct && c != &rt_type_object) {
        return nkw ? rt_call_kw(a[0], a + 1, n - 1, kn, kv, nkw) : c->construct(a + 1, n - 1);
    }
    if (c->is_exc) return exc_new_instance(c, a + 1, n - 1);
    return cls_alloc(c, a + 1, n - 1);
}

static rt_val cls_call_dispatch(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "descriptor '__call__' requires a 'type' object");
    return cls_default_construct(rt_val_class_ptr(a[0]), a + 1, n - 1, kn, kv, nkw);
}

static rt_val cls_native_new(rt_val *a, int64_t n) { return cls_new_dispatch(a, n, NULL, NULL, 0); }
static rt_val cls_native_call(rt_val *a, int64_t n) { return cls_call_dispatch(a, n, NULL, NULL, 0); }
static rt_val cls_native_init(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return rt_val_none();
}

static rt_func cls_fn_new = { .fn = cls_native_new, .name = "type.__new__", .nparams = -1 };
static rt_func cls_fn_call = { .fn = cls_native_call, .name = "type.__call__", .nparams = -1 };
static rt_func cls_fn_init = { .fn = cls_native_init, .name = "type.__init__", .nparams = -1 };

/* `object.__init_subclass__`: takes no arguments */
static rt_val cls_native_isc(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "%s.__init_subclass__() takes no arguments (%lld given)", n > 0 && rt_val_is_class(a[0]) ? rt_val_class_ptr(a[0])->name : "object", (long long)(n - 1));
    return rt_val_none();
}
static rt_func cls_fn_isc = { .fn = cls_native_isc, .name = "object.__init_subclass__", .nparams = -1 };

/* `type.__prepare__`: returns a fresh dict, ignoring positional and keyword arguments */
static rt_val cls_native_prepare(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return rt_val_dict(rt_dict_new());
}
static rt_func cls_fn_prepare = { .fn = cls_native_prepare, .name = "type.__prepare__", .nparams = -1 };

static rt_val cls_native_instancecheck(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_class(a[0])) rt_fail("TypeError", "descriptor '__instancecheck__' for 'type' objects doesn't apply to this object");
    return rt_val_bool(f3_isinstance_plain(a[1], rt_val_class_ptr(a[0])));
}
static rt_val cls_native_subclasscheck(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_class(a[0])) rt_fail("TypeError", "descriptor '__subclasscheck__' for 'type' objects doesn't apply to this object");
    if (rt_val_is_pyobj(a[1]) && rt_pybridge_ops) return rt_val_bool(rt_pybridge_ops->issubclass(a[1], a[0]));
    if (!rt_val_is_class(a[1])) rt_fail("TypeError", "issubclass() arg 1 must be a class");
    return rt_val_bool(rt_class_is_subclass(rt_val_class_ptr(a[1]), rt_val_class_ptr(a[0])));
}
static rt_func cls_fn_instancecheck = { .fn = cls_native_instancecheck, .name = "type.__instancecheck__", .nparams = 2 };
static rt_func cls_fn_subclasscheck = { .fn = cls_native_subclasscheck, .name = "type.__subclasscheck__", .nparams = 2 };

static rt_val cls_prepare_helper_dispatch(rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (npos != 3) rt_fail("TypeError", "__canopy_prepare() takes exactly 3 positional arguments");
    return rt_cls_prepare(pos[0], pos[1], pos[2], kn, kv, nkw);
}
static rt_val cls_prepare_helper_call(rt_val *a, int64_t n)
{
    return cls_prepare_helper_dispatch(a, n, NULL, NULL, 0);
}
static rt_func cls_fn_prepare_helper = { .fn = cls_prepare_helper_call, .name = "__canopy_prepare", .nparams = -1 };

static rt_func ond_f_init;

/* a call of one of the three with keyword arguments (call_func_kw) */
static bool cls_native_kw(const rt_func *f, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out)
{
    if (pl_native_kw(f, pos, npos, kn, kv, nkw, out)) return true;
    if (f == &cls_fn_new || (f >= &pl_new_funcs[1] && f <= &pl_new_funcs[PLK_BYTEARRAY])) { *out = cls_new_dispatch(pos, npos, kn, kv, nkw); return true; }
    if (f == &cls_fn_call) { *out = cls_call_dispatch(pos, npos, kn, kv, nkw); return true; }
    if (f == &cls_fn_init) { *out = rt_val_none(); return true; }
    if (f == &cls_fn_prepare) { *out = rt_val_dict(rt_dict_new()); return true; }
    if (f == &ond_f_init) {
        if ((npos > 1 || nkw > 0) && npos >= 1 && rt_val_is_obj(pos[0])) {
            rt_val nw;
            if (!mro_method(rt_val_obj_ptr(pos[0])->cls, rt_wk(RT_WK_NEW), &nw))
                rt_fail_fmt("TypeError", "%s.__init__() takes exactly one argument (the instance to initialize)", rt_val_obj_ptr(pos[0])->cls->name);
        }
        *out = rt_val_none();
        return true;
    }
    if (f == &cls_fn_prepare_helper) { *out = cls_prepare_helper_dispatch(pos, npos, kn, kv, nkw); return true; }
    if (f == &cls_fn_isc) {
        if (nkw > 0) rt_fail_fmt("TypeError", "%s.__init_subclass__() takes no keyword arguments", npos > 0 && rt_val_is_class(pos[0]) ? rt_val_class_ptr(pos[0])->name : "object");
        *out = cls_native_isc(pos, npos);
        return true;
    }
    return false;
}

/* Has no instance of class c a `__dict__`, and is `name` no slot of it? That is so when every class on the mro of c, down to `object`, lists
 * `__slots__` without `__dict__`; the attribute is then refused like CPython does. A class without `__slots__`, or a static class, gives its
 * instances a `__dict__`. */
static bool cls_slots_deny(rt_class *c, const rt_name *name)
{
    static const rt_name *n_slots, *n_dict;
    if (!n_slots) {
        n_slots = rt_name_c("__slots__");
        n_dict = rt_name_c("__dict__");
    }
    bool listed = false;
    for (int32_t k = 0; k < c->nmro; k++) {
        const ntab_ent *e = ntab_find((const ntab *)c->mro[k]->extra, n_slots);
        if (!e) return false;
        rt_val one = e->v;
        const rt_val *items = &one;
        int64_t n = 0;
        if (rt_val_is_str(e->v)) n = 1;
        else if (rt_val_is_tuple(e->v)) { items = rt_val_tuple_ptr(e->v)->items; n = rt_val_tuple_ptr(e->v)->len; }
        else if (rt_val_is_list(e->v)) { rt_list_box(rt_val_list_ptr(e->v)); items = rt_val_list_ptr(e->v)->u.v; n = rt_val_list_ptr(e->v)->len; }
        else if (rt_val_is_dict(e->v)) {
            const rt_dict *sd = rt_val_dict_ptr(e->v);
            for (int64_t i = 0; i < sd->nent; i++) {
                rt_val kv = sd->ent[i].key;
                if (rt_val_is_dummy(kv) || !rt_val_is_str(kv)) continue;
                const rt_str *ss = rt_val_str_ptr(kv);
                if (ss->len >= 2 && ss->p[0] == '_' && ss->p[1] == '_' && !(ss->len >= 4 && ss->p[ss->len - 2] == '_' && ss->p[ss->len - 1] == '_')) {
                    const rt_name *nm = cls_mangle_slot(c->mro[k]->name, *ss);
                    if (nm == n_dict) return false;
                    if (nm == name) listed = true;
                } else {
                    if (ss->len == 8 && memcmp(ss->p, "__dict__", 8) == 0) return false;
                    if (ss == &name->s || (ss->len == name->s.len && (ss->len == 0 || memcmp(ss->p, name->s.p, (size_t)ss->len) == 0))) listed = true;
                }
            }
            continue;
        }
        for (int64_t i = 0; i < n; i++) {
            if (!rt_val_is_str(items[i])) continue;
            const rt_str *ss = rt_val_str_ptr(items[i]);
            if (ss->len >= 2 && ss->p[0] == '_' && ss->p[1] == '_' && !(ss->len >= 4 && ss->p[ss->len - 2] == '_' && ss->p[ss->len - 1] == '_')) {
                const rt_name *nm = cls_mangle_slot(c->mro[k]->name, *ss);
                if (nm == n_dict) return false;
                if (nm == name) listed = true;
            } else {
                if (ss->len == 8 && memcmp(ss->p, "__dict__", 8) == 0) return false;
                if (ss == &name->s || (ss->len == name->s.len && (ss->len == 0 || memcmp(ss->p, name->s.p, (size_t)ss->len) == 0))) listed = true;
            }
        }
    }
    return !listed;
}

/* isinstance(arg, c) / issubclass(arg, c) when the metaclass of c defines __instancecheck__ / __subclasscheck__ (meth): its answer is *res */
static bool cls_check_hook(rt_class *c, const char *meth, rt_val arg, bool *res)
{
    rt_class *m = cls_meta(c);
    if (m == &rt_type_type) return false;
    rt_val fn;
    const rt_name *mn = (meth[0] == '_' && meth[1] == '_' && meth[2] == 'i' && strcmp(meth, "__instancecheck__") == 0)
        ? rt_wk(RT_WK_INSTANCECHECK)
        : (meth[0] == '_' && meth[1] == '_' && meth[2] == 's' && strcmp(meth, "__subclasscheck__") == 0)
            ? rt_wk(RT_WK_SUBCLASSCHECK)
            : cls_nm(meth);
    if (!mro_method(m, mn, &fn)) return false;
    rt_val r = call_self(fn, rt_val_class(c), &arg, 1);
    *res = rt_val_truthy(r);
    return true;
}

static rt_val cls_type_get_mro(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) {
        rt_fail("TypeError", "descriptor '__mro__' for 'type' objects doesn't apply to this object");
    }
    rt_class *c = rt_val_class_ptr(a[0]);
    class_ready(c);
    rt_val out = rt_val_none();
    if (class_find(c, cls_nm("__mro__"), &out)) return out;
    rt_fail_fmt("AttributeError", "type object '%s' has no attribute '__mro__'", c->name);
}

static rt_val cls_type_get_dict(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) {
        rt_fail("TypeError", "descriptor '__dict__' for 'type' objects doesn't apply to this object");
    }
    return cls_dict_view(rt_val_class_ptr(a[0]));
}

/* `C.__dict__`: a dict of what C itself holds (CPython answers a read-only mappingproxy). The attributes of the class table come in the order
 * their names were first met by the program, which is the order of the class body for the names of one class. */
rt_val cls_dict_snapshot(rt_class *c)
{
    static const rt_name *n_module, *n_doc;
    if (!n_module) {
        n_module = rt_name_c("__module__");
        n_doc = rt_name_c("__doc__");
    }
    class_ready(c);
    rt_dict *d = rt_dict_new();
    rt_val dv = rt_val_dict(d);
    int bkind = pl_kind(c);
    if (bkind) {
        rt_dict_set(d, cstr_val("__new__"), rt_val_func(&pl_new_funcs[bkind]));
        uint64_t mask = pl_mask(bkind);
        for (int id = 0; id < PL_COUNT; id++) {
            if ((mask >> id) & 1) rt_dict_set(d, cstr_val(pl_dunder_names[id]), rt_val_func(pl_funcs[id]));
        }
    }
    if (!ntab_find((const ntab *)c->extra, n_module)) rt_dict_set(d, rt_val_str(n_module->s), cstr_val("__main__"));
    for (int32_t i = 0; i < c->nslots; i++)
        if (c->slots[i].set) {
            rt_val sv = c->slots[i].fn;
            if (c->slots[i].id->wk == RT_WK_NEW && rt_val_is_func(sv) && !bkind && c != &rt_type_object && c != &rt_type_type)
                sv = rt_staticmethod_new(sv);
            rt_dict_set(d, rt_val_str(c->slots[i].id->s), sv);
        }
    for (int32_t i = 0; i < c->ncattrs; i++)
        if (c->cattrs[i].present) rt_dict_set(d, rt_val_str(c->cattrs[i].id->s), c->cattrs[i].value);
    const ntab *t = (const ntab *)c->extra;
    int64_t n = 0;
    const ntab_ent **order = NULL;
    if (t && t->cap) {
        order = rt_alloc((size_t)t->cap * sizeof *order);
        for (int64_t i = 0; i < t->cap; i++) {
            const ntab_ent *e = &t->ent[i];
            if (!e->name || e->name == &ntab_tomb || strncmp(e->name->s.p, "__canopy_", 9) == 0) continue;
            int64_t k = n++;
            while (k > 0 && order[k - 1]->name->id > e->name->id) { order[k] = order[k - 1]; k--; }
            order[k] = e;
        }
    }
    for (int64_t i = 0; i < n; i++) rt_dict_set(d, rt_val_str(order[i]->name->s), order[i]->v);
    if (c == &rt_type_type && !ntab_find(t, cls_nm("__annotations__"))) {
        rt_val ad = cls_desc_new(&rt_type_getset_descriptor, "<attribute '__annotations__' of 'type' objects>", "__annotations__", &rt_type_type);
        rt_obj_extra_put(rt_val_obj_ptr(ad), cls_nm("__canopy_get__"),
                 rt_val_func(rt_func_new(cls_type_get_annotations, "type.__annotations__", 1, 0, NULL)));
        rt_dict_set(d, cstr_val("__annotations__"), ad);
    }
    if (c == &rt_type_type && !ntab_find(t, cls_nm("__mro__"))) {
        rt_val md = cls_desc_new(&rt_type_getset_descriptor, "<attribute '__mro__' of 'type' objects>", "__mro__", &rt_type_type);
        rt_obj_extra_put(rt_val_obj_ptr(md), cls_nm("__canopy_get__"),
                 rt_val_func(rt_func_new(cls_type_get_mro, "type.__mro__", 1, 0, NULL)));
        rt_dict_set(d, cstr_val("__mro__"), md);
    }
    if (c == &rt_type_type && !ntab_find(t, cls_nm("__dict__"))) {
        rt_val dd = cls_desc_new(&rt_type_getset_descriptor, "<attribute '__dict__' of 'type' objects>", "__dict__", &rt_type_type);
        rt_obj_extra_put(rt_val_obj_ptr(dd), cls_nm("__canopy_get__"),
                 rt_val_func(rt_func_new(cls_type_get_dict, "type.__dict__", 1, 0, NULL)));
        rt_dict_set(d, cstr_val("__dict__"), dd);
    }
    if (!ntab_find(t, n_doc)) rt_dict_set(d, rt_val_str(n_doc->s), rt_val_none());
    return dv;
}

static rt_func ond_f_eq, ond_f_ne, ond_f_lt, ond_f_le, ond_f_gt, ond_f_ge, ond_f_hash, ond_f_repr, ond_f_str, ond_f_format,
    ond_f_setattr, ond_f_delattr, ond_f_getattribute, ond_f_subclasshook,
    ond_f_reduce, ond_f_reduce_ex, ond_f_dir, ond_f_getstate, ond_f_sizeof;

/* `C.__new__`, `C.__init__`, `C.__call__`, `C.__prepare__` and `object`'s methods on a class that does not define them */
static bool cls_builtin_attr(rt_class *c, const rt_name *n, rt_val *out)
{
    switch (n->wk) {
    case RT_WK_NEW: *out = rt_val_func(&cls_fn_new); return true;
    case RT_WK_INIT: *out = rt_val_func(&cls_fn_init); return true;
    case RT_WK_CALL: if (cls_is_meta(c)) { *out = rt_val_func(&cls_fn_call); return true; } return false;
    case RT_WK_PREPARE: if (c == &rt_type_type || cls_is_meta(c)) { *out = rt_val_func(&cls_fn_prepare); return true; } return false;
    case RT_WK_INSTANCECHECK: if (c == &rt_type_type || cls_is_meta(c)) { *out = rt_val_func(&cls_fn_instancecheck); return true; } return false;
    case RT_WK_SUBCLASSCHECK: if (c == &rt_type_type || cls_is_meta(c)) { *out = rt_val_func(&cls_fn_subclasscheck); return true; } return false;
    case RT_WK_EQ: *out = rt_val_func(&ond_f_eq); return true;
    case RT_WK_NE: *out = rt_val_func(&ond_f_ne); return true;
    case RT_WK_LT: *out = rt_val_func(&ond_f_lt); return true;
    case RT_WK_LE: *out = rt_val_func(&ond_f_le); return true;
    case RT_WK_GT: *out = rt_val_func(&ond_f_gt); return true;
    case RT_WK_GE: *out = rt_val_func(&ond_f_ge); return true;
    case RT_WK_HASH: *out = rt_val_func(&ond_f_hash); return true;
    case RT_WK_REPR: *out = rt_val_func(&ond_f_repr); return true;
    case RT_WK_STR: *out = rt_val_func(&ond_f_str); return true;
    case RT_WK_FORMAT: *out = rt_val_func(&ond_f_format); return true;
    case RT_WK_SETATTR: *out = rt_val_func(&ond_f_setattr); return true;
    case RT_WK_DELATTR: *out = rt_val_func(&ond_f_delattr); return true;
    case RT_WK_GETATTRIBUTE: *out = rt_val_func(&ond_f_getattribute); return true;
    case RT_WK_REDUCE: *out = rt_val_func(&ond_f_reduce); return true;
    case RT_WK_REDUCE_EX: *out = rt_val_func(&ond_f_reduce_ex); return true;
    case RT_WK_DIR: *out = rt_val_func(&ond_f_dir); return true;
    case RT_WK_GETSTATE: *out = rt_val_func(&ond_f_getstate); return true;
    case RT_WK_SIZEOF: *out = rt_val_func(&ond_f_sizeof); return true;
    case RT_WK_SUBCLASSHOOK: *out = rt_bound_new(rt_val_class(c), rt_val_func(&ond_f_subclasshook)); return true;
    case RT_WK_INIT_SUBCLASS: *out = rt_bound_new(rt_val_class(c), rt_val_func(&cls_fn_isc)); return true;
    default: return false;
    }
}

/* K.name where K's class (its metaclass) defines name: a function binds to K */
static bool cls_meta_attr(rt_val recv, const rt_name *n, rt_val *out)
{
    rt_class *m = cls_meta(rt_val_class_ptr(recv));
    if (m == &rt_type_type) return false;
    rt_val v;
    if (!class_find(m, n, &v)) return false;
    if (rt_val_is_func(v)) *out = (rt_val_func_ptr(v)->has_env & RT_FUNC_NOBIND) ? v : rt_bound_new(recv, v);
    else if (descr_live && rt_val_is_obj(v) && descr_kind(v) != 0) *out = descr_get(v, recv, true, m);
    else if (rt_val_is_obj(v)) {
        rt_val get_fn;
        if (mro_method(rt_val_obj_ptr(v)->cls, rt_wk(RT_WK_GET), &get_fn)) {
            rt_val args[2] = { recv, rt_val_class(m) };
            *out = call_self(get_fn, v, args, 2);
        } else {
            *out = v;
        }
    }
    else *out = v;
    return true;
}

static const rt_name *ond_attr_name(rt_val v);

/* super().name(args) when the mro has no such function: the C implementations of type and object. self is a class (the receiver of a classmethod
 * or of a metaclass method). */
static bool cls_super_fallback(rt_val self, const rt_name *n, rt_val *args, int64_t nargs, rt_val *out)
{
    if (rt_val_is_obj(self)) {
        switch (n->wk) {
        case RT_WK_SETATTR: if (nargs == 2) { rt_raw_setattr(self, ond_attr_name(args[0]), args[1]); *out = rt_val_none(); return true; } return false;
        case RT_WK_DELATTR: if (nargs == 1) { rt_raw_delattr(self, ond_attr_name(args[0])); *out = rt_val_none(); return true; } return false;
        case RT_WK_GETATTRIBUTE: if (nargs == 1) { *out = rt_raw_getattr(self, ond_attr_name(args[0])); return true; } return false;
        case RT_WK_INIT: *out = rt_val_none(); return true;
        case RT_WK_DIR: if (nargs == 0) { *out = rt_dir_default(self); return true; } return false;
        case RT_WK_EQ: if (nargs == 1) { *out = rt_val_is(self, args[0]) ? rt_val_bool(1) : rt_not_implemented(); return true; } return false;
        case RT_WK_HASH:
            if (nargs == 0) {
                int64_t h = mix64((uint64_t)(uintptr_t)rt_val_obj_ptr(self));
                *out = rt_val_int(h == -1 ? -2 : h);
                return true;
            }
            return false;
        default: return false;
        }
    }
    if (!rt_val_is_class(self)) return false;
    switch (n->wk) {
    case RT_WK_NEW: *out = cls_native_new(args, nargs); return true;
    case RT_WK_INIT: *out = rt_val_none(); return true;
    case RT_WK_CALL: *out = cls_default_construct(rt_val_class_ptr(self), args, nargs, NULL, NULL, 0); return true;
    case RT_WK_INSTANCECHECK: if (nargs == 1) { *out = rt_val_bool(f3_isinstance_plain(args[0], rt_val_class_ptr(self))); return true; } return false;
    case RT_WK_SUBCLASSCHECK:
        if (nargs == 1) {
            if (rt_val_is_pyobj(args[0]) && rt_pybridge_ops) {
                *out = rt_val_bool(rt_pybridge_ops->issubclass(args[0], self));
                return true;
            }
            if (!rt_val_is_class(args[0])) rt_fail("TypeError", "issubclass() arg 1 must be a class");
            *out = rt_val_bool(rt_class_is_subclass(rt_val_class_ptr(args[0]), rt_val_class_ptr(self)));
            return true;
        }
        return false;
    case RT_WK_INIT_SUBCLASS:
        if (nargs != 0) rt_fail_fmt("TypeError", "%s.__init_subclass__() takes no arguments (%lld given)", rt_val_class_ptr(self)->name, (long long)nargs);
        *out = rt_val_none();
        return true;
    case RT_WK_PREPARE: *out = rt_val_dict(rt_dict_new()); return true;
    case RT_WK_SETATTR: if (nargs == 2) { rt_raw_setattr(self, ond_attr_name(args[0]), args[1]); *out = rt_val_none(); return true; } return false;
    case RT_WK_DELATTR: if (nargs == 1) { rt_raw_delattr(self, ond_attr_name(args[0])); *out = rt_val_none(); return true; } return false;
    default: return false;
    }
}

/* ---------- the attributes every instance has through `object`, read with a computed name ----------
 * `getattr(o, '__eq__')` and friends: the native function of object bound to the instance. They are reached only when no class on the
 * mro defines the name, so the behaviour is the one of object. A name that is not here (`__reduce__`, `__sizeof__`, `__dir__`, ...) still
 * aborts in object_attr. */
static void ond_argc(int64_t n, int64_t want)      /* n counts the receiver */
{
    if (n - 1 != want) rt_fail_fmt("TypeError", "expected %d argument%s, got %d", (int)want, want == 1 ? "" : "s", (int)(n - 1));
}
static rt_val ond_eq(rt_val *a, int64_t n) { ond_argc(n, 1); return rt_val_is(a[0], a[1]) ? rt_val_bool(1) : rt_not_implemented(); }
static rt_val ond_ne(rt_val *a, int64_t n)
{
    ond_argc(n, 1);
    rt_val r;
    if (obj_dunder_nm(a[0], rt_wk(RT_WK_EQ), &a[1], 1, &r)) return is_not_impl(r) ? r : rt_val_bool(!rt_val_truthy(r));
    return rt_val_is(a[0], a[1]) ? rt_val_bool(0) : rt_not_implemented();
}
static rt_val ond_order(rt_val *a, int64_t n) { (void)a; ond_argc(n, 1); return rt_not_implemented(); }
static rt_val ond_hash(rt_val *a, int64_t n)
{
    ond_argc(n, 0);
    int64_t h = rt_val_is_obj(a[0]) ? mix64((uint64_t)(uintptr_t)rt_val_obj_ptr(a[0])) : rt_val_hash(a[0]);
    return rt_val_int(h == -1 ? -2 : h);
}
static rt_val ond_repr(rt_val *a, int64_t n)
{
    ond_argc(n, 0);
    if (rt_val_is_obj(a[0])) {
        char buf[256];
        int len = snprintf(buf, sizeof buf, "<__main__.%s object at %p>", tag_name(a[0]), (void *)rt_val_obj_ptr(a[0]));
        if (len < 0) len = 0;
        char *p = rt_alloc((size_t)len);
        memcpy(p, buf, (size_t)len);
        return rt_val_str((rt_str){ p, (int64_t)len });
    }
    return rt_val_str(rt_val_repr(a[0]));
}
static rt_val ond_str(rt_val *a, int64_t n) { ond_argc(n, 0); return rt_val_str(rt_val_repr(a[0])); }
static rt_val ond_init(rt_val *a, int64_t n)
{
    if (n > 1 && rt_val_is_obj(a[0])) {
        rt_val nw;
        if (!mro_method(rt_val_obj_ptr(a[0])->cls, rt_wk(RT_WK_NEW), &nw))
            rt_fail_fmt("TypeError", "%s.__init__() takes exactly one argument (the instance to initialize)", rt_val_obj_ptr(a[0])->cls->name);
    }
    return rt_val_none();
}
static rt_val ond_format(rt_val *a, int64_t n)
{
    ond_argc(n, 1);
    rt_val sp = a[1];
    if (!rt_unwrap_str(&sp)) rt_fail_fmt("TypeError", "__format__() argument must be str, not %s", tag_name(sp));
    if (rt_val_str_ptr(sp)->len != 0 && pl_obj_kind(a[0])) return rt_val_str(rt_val_format(pl_self(a[0]), *rt_val_str_ptr(sp)));      /* an int, float or str subclass formats as its value */
    if (rt_val_str_ptr(sp)->len != 0) rt_fail_fmt("TypeError", "unsupported format string passed to %s.__format__", rt_val_obj_ptr(a[0])->cls->name);
    return rt_val_str(rt_val_to_str(a[0]));
}
static const rt_name *ond_attr_name(rt_val v)
{
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "attribute name must be string, not '%s'", tag_name(v));
    return rt_name_intern(*rt_val_str_ptr(v));
}
static rt_val ond_setattr(rt_val *a, int64_t n) { ond_argc(n, 2); rt_raw_setattr(a[0], ond_attr_name(a[1]), a[2]); return rt_val_none(); }
static rt_val ond_delattr(rt_val *a, int64_t n) { ond_argc(n, 1); rt_raw_delattr(a[0], ond_attr_name(a[1])); return rt_val_none(); }
static rt_val ond_getattribute(rt_val *a, int64_t n) { ond_argc(n, 1); return rt_raw_getattr(a[0], ond_attr_name(a[1])); }
static rt_val ond_subclasshook(rt_val *a, int64_t n) { (void)a; ond_argc(n, 1); return rt_not_implemented(); }
static rt_val ond_dir(rt_val *a, int64_t n) { ond_argc(n, 0); return rt_dir_default(a[0]); }
static rt_val ond_newobj(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "__newobj__() missing 1 required positional argument: 'cls'");
    rt_val nw;
    if (attr_lookup(a[0], rt_wk(RT_WK_NEW), &nw)) return rt_val_call(nw, a, n);
    return cls_native_new(a, n);
}
static rt_func ond_f_newobj = { .fn = ond_newobj, .name = "__newobj__", .nparams = -1 };
static void ond_collect_slot(const rt_obj *o, const char *cname, rt_val sv, rt_dict **slotstate)
{
    if (!rt_val_is_str(sv)) return;
    const rt_name *nm = cls_mangle_slot(cname, *rt_val_str_ptr(sv));
    if (nm->wk == RT_WK_DICT || nm->wk == RT_WK_WEAKREF) return;
    rt_val val;
    if (!rt_obj_extra_get(o, nm, &val)) return;
    if (!*slotstate) *slotstate = rt_dict_new();
    rt_val kv = rt_val_str(nm->s);
    if (!rt_dict_has(*slotstate, kv)) rt_dict_set(*slotstate, kv, val);
}
static rt_val ond_getstate(rt_val *a, int64_t n)
{
    ond_argc(n, 0);
    if (!rt_val_is_obj(a[0])) return rt_val_none();
    rt_obj *o = rt_val_obj_ptr(a[0]);
    rt_class *c = o->cls;
    class_ready(c);
    rt_val state_dict = rt_val_none();
    if (!cls_slots_deny(c, rt_wk(RT_WK_DICT))) {
        rt_val dv = rt_val_getattr_default(a[0], rt_wk(RT_WK_DICT), rt_val_none());
        if (rt_val_is_dict(dv) && rt_val_dict_ptr(dv)->len > 0) {
            const rt_dict *src = rt_val_dict_ptr(dv);
            rt_dict *cp = rt_dict_new();
            for (int64_t i = 0; i < src->nent; i++) {
                if (!rt_val_is_dummy(src->ent[i].key)) rt_dict_set(cp, src->ent[i].key, src->ent[i].value);
            }
            state_dict = rt_val_dict(cp);
        }
    }
    static const rt_name *n_slots;
    if (!n_slots) n_slots = rt_name_c("__slots__");
    rt_dict *slotstate = NULL;
    for (int32_t k = 0; k < c->nmro; k++) {
        const ntab_ent *se = ntab_find((const ntab *)c->mro[k]->extra, n_slots);
        if (!se) continue;
        const char *cname = c->mro[k]->name;
        if (rt_val_is_str(se->v)) {
            ond_collect_slot(o, cname, se->v, &slotstate);
        } else if (rt_val_is_tuple(se->v)) {
            const rt_tuple *t = rt_val_tuple_ptr(se->v);
            for (int64_t i = 0; i < t->len; i++) ond_collect_slot(o, cname, t->items[i], &slotstate);
        } else if (rt_val_is_list(se->v)) {
            rt_list *l = rt_val_list_ptr(se->v);
            rt_list_box(l);
            for (int64_t i = 0; i < l->len; i++) ond_collect_slot(o, cname, l->u.v[i], &slotstate);
        } else if (rt_val_is_dict(se->v)) {
            const rt_dict *sd = rt_val_dict_ptr(se->v);
            for (int64_t i = 0; i < sd->nent; i++) {
                if (!rt_val_is_dummy(sd->ent[i].key)) ond_collect_slot(o, cname, sd->ent[i].key, &slotstate);
            }
        }
    }
    if (slotstate && slotstate->len > 0) {
        rt_val pair[2] = { state_dict, rt_val_dict(slotstate) };
        return rt_val_tuple(rt_tuple_from(2, pair));
    }
    return state_dict;
}
static rt_val ond_reduce_common(rt_val self)
{
    if (!rt_val_is_obj(self)) rt_fail_fmt("TypeError", "cannot pickle '%s' object", tag_name(self));
    rt_class *cls = rt_val_obj_ptr(self)->cls;
    rt_val cv = rt_val_class(cls);
    rt_tuple *args = rt_tuple_from(1, &cv);
    rt_val state = rt_obj_call_method(self, rt_wk(RT_WK_GETSTATE), NULL, 0);
    rt_val tup[5] = { rt_val_func(&ond_f_newobj), rt_val_tuple(args), state, rt_val_none(), rt_val_none() };
    return rt_val_tuple(rt_tuple_from(5, tup));
}
static rt_val ond_reduce(rt_val *a, int64_t n) { ond_argc(n, 0); return ond_reduce_common(a[0]); }
static rt_val ond_reduce_ex(rt_val *a, int64_t n)
{
    ond_argc(n, 1);
    if (rt_val_is_obj(a[0])) {
        rt_val red;
        if (mro_method(rt_val_obj_ptr(a[0])->cls, rt_wk(RT_WK_REDUCE), &red))
            return call_self(red, a[0], NULL, 0);
    }
    return ond_reduce_common(a[0]);
}
static rt_val ond_sizeof(rt_val *a, int64_t n) { (void)a; ond_argc(n, 0); return rt_val_int(32); }
static rt_func ond_f_eq = { .fn = ond_eq, .name = "object.__eq__", .nparams = -1 };
static rt_func ond_f_ne = { .fn = ond_ne, .name = "object.__ne__", .nparams = -1 };
static rt_func ond_f_lt = { .fn = ond_order, .name = "object.__lt__", .nparams = -1 };
static rt_func ond_f_le = { .fn = ond_order, .name = "object.__le__", .nparams = -1 };
static rt_func ond_f_gt = { .fn = ond_order, .name = "object.__gt__", .nparams = -1 };
static rt_func ond_f_ge = { .fn = ond_order, .name = "object.__ge__", .nparams = -1 };
static rt_func ond_f_hash = { .fn = ond_hash, .name = "object.__hash__", .nparams = -1 };
static rt_func ond_f_repr = { .fn = ond_repr, .name = "object.__repr__", .nparams = -1 };
static rt_func ond_f_str = { .fn = ond_str, .name = "object.__str__", .nparams = -1 };
static rt_func ond_f_init = { .fn = ond_init, .name = "object.__init__", .nparams = -1 };
static rt_func ond_f_format = { .fn = ond_format, .name = "object.__format__", .nparams = -1 };
static rt_func ond_f_setattr = { .fn = ond_setattr, .name = "object.__setattr__", .nparams = -1 };
static rt_func ond_f_delattr = { .fn = ond_delattr, .name = "object.__delattr__", .nparams = -1 };
static rt_func ond_f_getattribute = { .fn = ond_getattribute, .name = "object.__getattribute__", .nparams = -1 };
static rt_func ond_f_subclasshook = { .fn = ond_subclasshook, .name = "object.__subclasshook__", .nparams = -1 };
static rt_func ond_f_reduce = { .fn = ond_reduce, .name = "object.__reduce__", .nparams = -1 };
static rt_func ond_f_reduce_ex = { .fn = ond_reduce_ex, .name = "object.__reduce_ex__", .nparams = -1 };
static rt_func ond_f_dir = { .fn = ond_dir, .name = "object.__dir__", .nparams = -1 };
static rt_func ond_f_getstate = { .fn = ond_getstate, .name = "object.__getstate__", .nparams = -1 };
static rt_func ond_f_sizeof = { .fn = ond_sizeof, .name = "object.__sizeof__", .nparams = -1 };

bool obj_native_attr(rt_val recv, const rt_name *n, rt_val *out)
{
    static const struct { const char *name; rt_func *fn; } tab[] = {
        { "__eq__", &ond_f_eq }, { "__ne__", &ond_f_ne }, { "__lt__", &ond_f_lt }, { "__le__", &ond_f_le }, { "__gt__", &ond_f_gt },
        { "__ge__", &ond_f_ge }, { "__hash__", &ond_f_hash }, { "__repr__", &ond_f_repr }, { "__str__", &ond_f_str },
        { "__init__", &ond_f_init }, { "__format__", &ond_f_format }, { "__setattr__", &ond_f_setattr },
        { "__delattr__", &ond_f_delattr }, { "__getattribute__", &ond_f_getattribute },
        { "__reduce__", &ond_f_reduce }, { "__reduce_ex__", &ond_f_reduce_ex }, { "__dir__", &ond_f_dir },
        { "__getstate__", &ond_f_getstate }, { "__sizeof__", &ond_f_sizeof },
    };
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) {
        if (is_name(n, tab[i].name)) { *out = rt_bound_new(recv, rt_val_func(tab[i].fn)); return true; }
    }
    if (is_name(n, "__subclasshook__")) { *out = rt_bound_new(rt_val_class(rt_val_obj_ptr(recv)->cls), rt_val_func(&ond_f_subclasshook)); return true; }
    if (is_name(n, "__init_subclass__")) { *out = rt_bound_new(rt_val_class(rt_val_obj_ptr(recv)->cls), rt_val_func(&cls_fn_isc)); return true; }
    if (is_name(n, "__new__")) { *out = rt_val_func(&cls_fn_new); return true; }
    if (is_name(n, "__dir__")) { *out = rt_bound_new(recv, rt_val_func(&ond_f_dir)); return true; }
    return false;
}

/* super().name read as a value */
static bool cls_super_attr_fallback(rt_val self, const rt_name *n, rt_val *out)
{
    if (rt_val_is_obj(self)) return obj_native_attr(self, n, out);
    if (!rt_val_is_class(self)) return false;
    if (is_name(n, "__new__")) { *out = rt_val_func(&cls_fn_new); return true; }
    if (is_name(n, "__init__")) { *out = rt_bound_new(self, rt_val_func(&cls_fn_init)); return true; }
    if (is_name(n, "__call__")) { *out = rt_bound_new(self, rt_val_func(&cls_fn_call)); return true; }
    if (is_name(n, "__init_subclass__")) { *out = rt_bound_new(self, rt_val_func(&cls_fn_isc)); return true; }
    if (is_name(n, "__prepare__")) { *out = rt_val_func(&cls_fn_prepare); return true; }
    if (is_name(n, "__instancecheck__")) { *out = rt_bound_new(self, rt_val_func(&cls_fn_instancecheck)); return true; }
    if (is_name(n, "__subclasscheck__")) { *out = rt_bound_new(self, rt_val_func(&cls_fn_subclasscheck)); return true; }
    if (is_name(n, "__setattr__")) { *out = rt_bound_new(self, rt_val_func(&ond_f_setattr)); return true; }
    if (is_name(n, "__delattr__")) { *out = rt_bound_new(self, rt_val_func(&ond_f_delattr)); return true; }
    return false;
}

rt_val rt_type_call3(rt_val name, rt_val bases, rt_val ns)
{
    rt_val a[3] = { name, bases, ns };
    return cls_type_call(a, 3);
}

static rt_val cls_type_call_kw(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (n != 3) rt_fail("TypeError", "type() takes 1 or 3 arguments");
    if (rt_val_is_tuple(a[1])) {
        rt_class *w = cls_winner(a[1]);
        if (w != &rt_type_type) return cls_meta_call(w, a, n, kn, kv, nkw);
    }
    return cls_new_checked(&rt_type_type, a[0], a[1], a[2], kn, kv, nkw, "type()");
}

rt_val rt_super_call_v(rt_val cls, rt_val self, const rt_name *n, rt_val *args, int64_t nargs)
{
    if (!rt_val_is_class(cls)) rt_fail("TypeError", "super(type, obj): type must be a class");
    return rt_super_call(rt_val_class_ptr(cls), self, n, args, nargs);
}

rt_val rt_super_attr_v(rt_val cls, rt_val self, const rt_name *n)
{
    if (!rt_val_is_class(cls)) rt_fail("TypeError", "super(type, obj): type must be a class");
    return rt_super_attr(rt_val_class_ptr(cls), self, n);
}

/* the most derived metaclass among `start` and the metaclasses of the bases */
static rt_class *cls_calc_meta(rt_class *start, rt_val bases)
{
    rt_class *w = start;
    for (int64_t i = 0; i < rt_val_tuple_ptr(bases)->len; i++) {
        rt_val b = rt_val_tuple_ptr(bases)->items[i];
        if (!rt_val_is_class(b)) continue;
        rt_class *m = cls_meta(rt_val_class_ptr(b));
        if (rt_class_is_subclass(m, w)) w = m;
        else if (!rt_class_is_subclass(w, m))
            rt_fail("TypeError", "metaclass conflict: the metaclass of a derived class must be a (non-strict) subclass of the metaclasses of all its bases");
    }
    return w;
}

/* PEP 3115 class preparation: compute winning metaclass from `meta` and `bases`, call `__prepare__`, return (winner, ns). */
/* PEP 560: resolve non-type bases via __mro_entries__ */
static rt_val cls_resolve_bases(rt_val bases)
{
    if (!rt_val_is_tuple(bases)) return bases;
    rt_tuple *t = rt_val_tuple_ptr(bases);
    bool changed = false;
    for (int64_t i = 0; i < t->len; i++) {
        if (!rt_val_is_class(t->items[i])) { changed = true; break; }
    }
    if (!changed) return bases;
    rt_list *out = rt_list_new();
    for (int64_t i = 0; i < t->len; i++) {
        rt_val b = t->items[i];
        if (rt_val_is_class(b)) {
            rt_list_append(out, b);
            continue;
        }
        rt_val mro_fn;
        if (!attr_lookup(b, cls_nm("__mro_entries__"), &mro_fn)) {
            rt_list_append(out, b);
            continue;
        }
        rt_val entries = rt_val_call(mro_fn, &bases, 1);
        if (!rt_val_is_tuple(entries)) rt_fail("TypeError", "__mro_entries__ must return a tuple");
        for (int64_t j = 0; j < rt_val_tuple_ptr(entries)->len; j++) rt_list_append(out, rt_val_tuple_ptr(entries)->items[j]);
    }
    rt_tuple *res = rt_tuple_new(out->len);
    for (int64_t i = 0; i < out->len; i++) res->items[i] = rt_list_item(out, i);
    return rt_val_tuple(res);
}

rt_val rt_cls_prepare(rt_val meta, rt_val name, rt_val bases, const char *const *kn, rt_val *kv, int64_t nkw)
{
    rt_cls_enable();
    rt_val resolved = cls_resolve_bases(bases);
    rt_val winner = meta;
    if (rt_val_is_class(meta)) {
        rt_class *wm = rt_val_class_ptr(meta);
        if (rt_val_is_tuple(resolved)) wm = cls_calc_meta(wm, resolved);
        winner = rt_val_class(wm);
    }
    rt_val ns;
    if (rt_val_is_class(winner) && rt_val_class_ptr(winner) == &rt_type_type) {
        ns = rt_val_dict(rt_dict_new());
    } else {
        rt_val prep;
        if (attr_lookup(winner, cls_nm("__prepare__"), &prep) && !(rt_val_is_func(prep) && rt_val_func_ptr(prep) == &cls_fn_prepare)) {
            rt_val pargs[2] = { name, resolved };
            ns = nkw ? rt_call_kw(prep, pargs, 2, kn, kv, nkw) : rt_val_call(prep, pargs, 2);
        } else {
            ns = rt_val_dict(rt_dict_new());
        }
    }
    if (!rt_val_is(resolved, bases)) {
        rt_val_setitem(ns, cstr_val("__orig_bases__"), bases);
    }
    {
        static bool cls_ns_rooted;
        if (!cls_ns_rooted) { cls_ns_rooted = true; rt_gc_add_root(rt_cls_ns_stack, sizeof rt_cls_ns_stack); }
        if (rt_cls_ns_top < 64) rt_cls_ns_stack[rt_cls_ns_top++] = ns;
    }
    rt_tuple *res = rt_tuple_new(3);
    res->items[0] = winner;
    res->items[1] = ns;
    res->items[2] = resolved;
    return rt_val_tuple(res);
}

rt_val rt_cls_prepare_fn(void)
{
    rt_cls_enable();
    return rt_val_func(&cls_fn_prepare_helper);
}

rt_bool rt_cls_ns_try(rt_val ns, const char *key, rt_val *out)
{
    rt_val kv = rt_val_str(rt_name_c(key)->s);
    if (rt_val_is_dict(ns)) {
        return rt_dict_lookup(rt_val_dict_ptr(ns), kv, out);
    }
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val r = rt_val_getitem(ns, kv);
        rt_try_pop(&t);
        *out = r;
        return true;
    }
    rt_val exc = rt_try_caught(&t);
    if (rt_exc_match(exc, &rt_exc_KeyError)) return false;
    rt_raise_val(exc);
}

rt_val rt_cls_ns_req(rt_val ns, const char *key)
{
    rt_val out;
    if (rt_cls_ns_try(ns, key, &out)) return out;
    rt_fail_fmt("NameError", "name '%s' is not defined", key);
}

rt_val rt_cls_ns_set(rt_val ns, const char *key, rt_val v)
{
    rt_val_setitem(ns, rt_val_str(rt_name_c(key)->s), v);
    return v;
}
