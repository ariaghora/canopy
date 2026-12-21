/* canopy runtime: function values, bound methods, builtin method lookup, function attributes,
 * attribute lookup by name (obj_mro_lookup/obj_find/attr_lookup/rt_val_getattr), and super().
 * Plain ISO C11. Included by runtime/rt_obj.c after rt_name_cls.inc. */

/* ---------- function values, bound methods ---------- */

rt_func *rt_func_new_pn(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults,
                        const char *const *pnames)
{
    rt_func *f = rt_alloc_kind(sizeof *f, RT_GCK_FUNC);
    f->fn = fn;
    f->name = name;
    f->nparams = nparams;
    f->ndefaults = ndefaults;
    f->defaults = defaults;
    f->pnames = pnames;
    f->sig = NULL;
    f->env = rt_val_none();
    f->has_env = 0;
    f->co_flags = 0;
    f->pnames_packed = NULL;
    f->call_kind = 0;
    return f;
}

static rt_func *rt_func_from_desc(const rt_func_desc *d)
{
    rt_func *f = rt_alloc_kind(sizeof *f, RT_GCK_FUNC);
    f->fn = (rt_val (*)(rt_val *, int64_t))d->fn;
    f->name = d->name;
    f->nparams = (int64_t)d->nparams;
    f->ndefaults = (int64_t)d->ndefaults;
    f->defaults = d->defaults;
    f->pnames = NULL;
    f->pnames_packed = d->pnames_packed;
    f->sig = d->sig;
    f->env = rt_val_none();
    f->has_env = 0;
    f->co_flags = (int32_t)d->co_flags;
    f->call_kind = d->call_kind;
    return f;
}

void rt_funcs_init(const rt_func_desc *descs, size_t n, rt_gc_mod_roots *roots)
{
    for (size_t i = 0; i < n; i++) {
        *descs[i].dst = rt_func_from_desc(&descs[i]);
    }
    if (roots) rt_gc_mod_dirty(roots);
}

void rt_class_define_descs(rt_class *c, const rt_func_desc *descs, size_t n, rt_gc_mod_roots *roots)
{
    class_ready(c);
    for (size_t k = 0; k < n; k++) {
        rt_func *f = rt_func_from_desc(&descs[k]);
        *descs[k].dst = f;
        rt_slot *s = &c->slots[k];
        s->fn = rt_val_func(f);
        s->set = 1;
        if (strcmp(s->name, "__del__") == 0) {
            c->ready |= RT_CLS_HAS_DEL;
            rt_gc_mark_subclasses_del(c);
        } else if (strcmp(s->name, "__getattribute__") == 0) {
            c->ready |= RT_CLS_HAS_GETATTRIBUTE;
        } else if (strcmp(s->name, "__getattr__") == 0) {
            c->ready |= RT_CLS_HAS_GETATTR;
        } else if (strcmp(s->name, "__setattr__") == 0) {
            c->ready |= RT_CLS_HAS_SETATTR;
        }
    }
    if (roots) rt_gc_mod_dirty(roots);
    rt_gc_class_wb(c);
    rt_mro_cache_invalidate();
}

static inline bool rt_func_has_pnames(const rt_func *f) { return f->pnames != NULL || f->pnames_packed != NULL; }

static bool rt_func_pname_slice(const rt_func *f, int64_t idx, const char **out_p, size_t *out_len)
{
    if (f->pnames) {
        const char *s = f->pnames[idx];
        if (!s) return false;
        *out_p = s;
        *out_len = strlen(s);
        return true;
    }
    if (!f->pnames_packed || idx < 0) return false;
    const char *p = f->pnames_packed;
    for (int64_t i = 0; i < idx; i++) {
        const char *c = strchr(p, ',');
        if (!c) return false;
        p = c + 1;
    }
    const char *c = strchr(p, ',');
    *out_p = p;
    *out_len = c ? (size_t)(c - p) : strlen(p);
    return true;
}

static int64_t rt_func_pname_find(const rt_func *f, int64_t first, int64_t end, const char *key)
{
    if (f->pnames) {
        for (int64_t i = first; i < end; i++) {
            if (strcmp(f->pnames[i], key) == 0) return i;
        }
        return -1;
    }
    if (!f->pnames_packed) return -1;
    size_t klen = strlen(key);
    const char *p = f->pnames_packed;
    int64_t i = 0;
    while (i < end) {
        const char *c = strchr(p, ',');
        size_t len = c ? (size_t)(c - p) : strlen(p);
        if (i >= first && len == klen && memcmp(p, key, klen) == 0) return i;
        if (!c) break;
        p = c + 1;
        i++;
    }
    return -1;
}

#define RT_DISP_CALL0(R, fp)         ((R (*)(void))(fp))()
#define RT_DISP_CALL1(R, fp, a)      ((R (*)(rt_val))(fp))((a)[0])
#define RT_DISP_CALL2(R, fp, a)      ((R (*)(rt_val, rt_val))(fp))((a)[0], (a)[1])
#define RT_DISP_CALL3(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2])
#define RT_DISP_CALL4(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2], (a)[3])
#define RT_DISP_CALL5(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2], (a)[3], (a)[4])
#define RT_DISP_CALL6(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val, rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5])
#define RT_DISP_CALL7(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val, rt_val, rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5], (a)[6])
#define RT_DISP_CALL8(R, fp, a)      ((R (*)(rt_val, rt_val, rt_val, rt_val, rt_val, rt_val, rt_val, rt_val))(fp))((a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5], (a)[6], (a)[7])
#define RT_DISP_ID(x) (x)
#define RT_DISP_RET(K, R, BOX) \
    case ((K) << 4) | 0: return BOX(RT_DISP_CALL0(R, fp)); \
    case ((K) << 4) | 1: return BOX(RT_DISP_CALL1(R, fp, a)); \
    case ((K) << 4) | 2: return BOX(RT_DISP_CALL2(R, fp, a)); \
    case ((K) << 4) | 3: return BOX(RT_DISP_CALL3(R, fp, a)); \
    case ((K) << 4) | 4: return BOX(RT_DISP_CALL4(R, fp, a)); \
    case ((K) << 4) | 5: return BOX(RT_DISP_CALL5(R, fp, a)); \
    case ((K) << 4) | 6: return BOX(RT_DISP_CALL6(R, fp, a)); \
    case ((K) << 4) | 7: return BOX(RT_DISP_CALL7(R, fp, a)); \
    case ((K) << 4) | 8: return BOX(RT_DISP_CALL8(R, fp, a));

static rt_val rt_func_dispatch_direct(const rt_func *fn, rt_val *a)
{
    rt_fn_ptr fp = (rt_fn_ptr)fn->fn;
    switch (fn->call_kind) {
    RT_DISP_RET(1, rt_val, RT_DISP_ID)
    case (2 << 4) | 0: RT_DISP_CALL0(void, fp); return rt_val_none();
    case (2 << 4) | 1: RT_DISP_CALL1(void, fp, a); return rt_val_none();
    case (2 << 4) | 2: RT_DISP_CALL2(void, fp, a); return rt_val_none();
    case (2 << 4) | 3: RT_DISP_CALL3(void, fp, a); return rt_val_none();
    case (2 << 4) | 4: RT_DISP_CALL4(void, fp, a); return rt_val_none();
    case (2 << 4) | 5: RT_DISP_CALL5(void, fp, a); return rt_val_none();
    case (2 << 4) | 6: RT_DISP_CALL6(void, fp, a); return rt_val_none();
    case (2 << 4) | 7: RT_DISP_CALL7(void, fp, a); return rt_val_none();
    case (2 << 4) | 8: RT_DISP_CALL8(void, fp, a); return rt_val_none();
    RT_DISP_RET(3, rt_bool, rt_val_bool)
    RT_DISP_RET(4, rt_str, rt_val_str)
    RT_DISP_RET(5, rt_list *, rt_val_list)
    RT_DISP_RET(6, rt_dict *, rt_val_dict)
    RT_DISP_RET(7, rt_tuple *, rt_val_tuple)
    RT_DISP_RET(8, rt_pint, rt_pint_to_val)
    RT_DISP_RET(9, rt_float, rt_val_float)
    default: rt_unreachable();
    }
}

static inline rt_val rt_func_dispatch(const rt_func *fn, rt_val *args, int64_t nargs)
{
    if (fn->call_kind == 0) return fn->fn(args, nargs);
    return rt_func_dispatch_direct(fn, args);
}

rt_func *rt_func_new(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults)
{
    return rt_func_new_pn(fn, name, nparams, ndefaults, defaults, NULL);
}

rt_func *rt_builtin_func_new(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name)
{
    rt_func *f = rt_func_new(fn, name, -1, 0, NULL);
    f->has_env = RT_FUNC_NOBIND;
    return f;
}

rt_val rt_bound_new(rt_val self, rt_val fn)
{
    rt_bound *b = rt_alloc_kind_uninit(sizeof *b, RT_GCK_VALS);
    b->self = self;
    b->fn = fn;
    return rt_val_bound(b);
}

/* descriptors (rt_descr.inc): descr_live counts the property / classmethod / staticmethod objects made, so that the hooks cost one load
 * in a program that has none. A function found on the class binds to the receiver; so does a descriptor, by its own rule. */
int descr_live;
static rt_val descr_static_fn(rt_val d);
static bool descr_set(rt_obj *o, const rt_name *name, rt_val v);
static bool descr_del(rt_obj *o, const rt_name *name);

static rt_val bind_func(rt_val self, rt_val v)
{
    if (rt_val_is_func(v)) return (rt_val_func_ptr(v)->has_env & RT_FUNC_NOBIND) ? v : rt_bound_new(self, v);
    if (rt_val_is_obj(v)) {
        if (descr_live && descr_kind(v) != 0) return descr_get(v, self, true, rt_val_obj_ptr(self)->cls);
        rt_val get_fn;
        if (cls_live && mro_method(rt_val_obj_ptr(v)->cls, rt_wk(RT_WK_GET), &get_fn)) {
            rt_val args[2] = { self, rt_val_class(rt_val_obj_ptr(self)->cls) };
            return call_self(get_fn, v, args, 2);
        }
    }
    return v;
}

static const char *func_short_name(const rt_func *f)       /* __name__: the part of the qualified name after the last '.' */
{
    const char *n = f->name ? f->name : "?";
    const char *dot = strrchr(n, '.');
    return dot && dot[1] != '\0' && strncmp(n, "<lambda>", 8) != 0 ? dot + 1 : n;
}

static _Noreturn void arg_count_fail(const rt_func *fn, int64_t nargs)
{
    int64_t required = fn->nparams - fn->ndefaults;
    const char *name = fn->name ? fn->name : "?";
    char b[24];
    size_t mark = g_sb.len;
    sb_puts(name);
    if (nargs > fn->nparams) {
        sb_puts("() takes ");
        if (fn->ndefaults) { sb_puts("from "); sb_put(b, fmt_int(required, b)); sb_puts(" to "); }
        sb_put(b, fmt_int(fn->nparams, b));
        sb_puts(!fn->ndefaults && fn->nparams == 1 ? " positional argument but " : " positional arguments but ");
        sb_put(b, fmt_int(nargs, b));
        sb_puts(nargs == 1 ? " was given" : " were given");
    } else {
        int64_t miss = required - nargs;
        sb_puts("() missing ");
        sb_put(b, fmt_int(miss, b));
        sb_puts(miss == 1 ? " required positional argument" : " required positional arguments");
        if (rt_func_has_pnames(fn)) {
            sb_puts(": ");
            for (int64_t k = 0; k < miss; k++) {
                if (k > 0) sb_puts(miss == 2 ? " and " : k == miss - 1 ? ", and " : ", ");
                sb_putc('\'');
                const char *pn;
                size_t pl;
                if (rt_func_pname_slice(fn, nargs + k, &pn, &pl)) sb_put(pn, pl);
                else sb_putc('?');
                sb_putc('\'');
            }
        }
    }
    rt_fail_str("TypeError", sb_take(mark));
}

/* the C function of a function value; a closure gets its environment in front of the arguments */
static rt_val invoke_func(const rt_func *fn, rt_val *args, int64_t nargs)
{
    rt_val r;
    if (!(fn->has_env & 1)) {
        r = rt_func_dispatch(fn, args, nargs);
    } else if (nargs == 0) {
        rt_val env = fn->env;
        r = rt_func_dispatch(fn, &env, 1);
    } else {
        rt_val sbuf[16];
        rt_val *buf = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
        buf[0] = fn->env;
        for (int64_t i = 0; i < nargs; i++) buf[i + 1] = args[i];
        r = rt_func_dispatch(fn, buf, nargs + 1);
    }
    if ((fn->co_flags & 0x100) && rt_val_is_obj(r) && rt_val_obj_ptr(r)->cls && strcmp(rt_val_obj_ptr(r)->cls->name, "generator") == 0)
        ((rt_gen *)rt_val_obj_ptr(r))->iter_coro = 1;
    return r;
}

static rt_val *bind_sig(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n, rt_val *sbuf, int64_t scap);   /* rt_sig.inc */
static _Noreturn void kw_unexpected(const rt_func *fn, const char *bad, int64_t first);   /* rt_sig.inc */

static rt_val call_func(const rt_func *fn, rt_val *args, int64_t nargs)
{
    if (fn->sig) {
        int64_t n;
        rt_val sbuf[16];
        rt_val *full = bind_sig(fn, args, nargs, NULL, NULL, 0, &n, sbuf, 16);
        return invoke_func(fn, full, n);
    }
    if (fn->nparams < 0) return invoke_func(fn, args, nargs);
    int64_t required = fn->nparams - fn->ndefaults;
    if (nargs > fn->nparams || nargs < required) arg_count_fail(fn, nargs);
    if (nargs == fn->nparams) return invoke_func(fn, args, nargs);
    rt_val fbuf[16];
    rt_val *full = fn->nparams <= 16 ? fbuf : rt_alloc((size_t)fn->nparams * sizeof(rt_val));
    for (int64_t i = 0; i < fn->nparams; i++) full[i] = i < nargs ? args[i] : fn->defaults[i - required];
    return invoke_func(fn, full, fn->nparams);
}

rt_val rt_closure_new(rt_val fnv, rt_val env, rt_val defaults, const char *qualname)
{
    const rt_func *base = rt_val_as_func(fnv);
    rt_tuple *d = rt_val_as_tuple(defaults);
    rt_func *f = rt_alloc_kind(sizeof *f, RT_GCK_FUNC);
    *f = *base;
    f->has_env = 1;
    f->env = env;
    f->name = qualname;
    if (f->nparams > 0) {                                   /* the environment parameter is not one of the visible ones */
        f->nparams -= 1;
        if (f->pnames) f->pnames += 1;
        if (f->pnames_packed) {
            const char *c = strchr(f->pnames_packed, ',');
            f->pnames_packed = c ? c + 1 : NULL;
        }
    }
    int64_t npd = d->len;                                   /* the positional defaults come first in the tuple */
    if (f->sig) {                                           /* a signature counts the environment parameter among the leading positional-only ones */
        rt_sig *sg = rt_alloc_kind(sizeof *sg, RT_GCK_IMMUTABLE);
        *sg = *f->sig;
        if (sg->nposonly > 0) sg->nposonly -= 1;
        int64_t nk2 = 0;
        if (sg->kwhasdef) for (int32_t i = 0; i < sg->nkwonly; i++) if (sg->kwhasdef[i] == 2) nk2++;
        if (nk2 > 0 && nk2 <= d->len) {                     /* keyword-only defaults evaluated where the closure was made: the last items of the tuple */
            rt_val *kvals = rt_alloc_kind((size_t)sg->nkwonly * sizeof(rt_val), RT_GCK_VALS);
            int64_t next = d->len - nk2;
            for (int32_t i = 0; i < sg->nkwonly; i++) {
                if (sg->kwhasdef[i] == 2) kvals[i] = d->items[next++];
                else { kvals[i] = rt_val_dummy(); }
            }
            sg->kwvals = kvals;
            rt_gc_wb(sg);
            npd = d->len - nk2;
        }
        f->sig = sg;
    }
    f->ndefaults = npd;
    f->defaults = NULL;
    if (npd > 0) {
        f->defaults = rt_alloc_kind((size_t)npd * sizeof(rt_val), RT_GCK_VALS);
        for (int64_t i = 0; i < npd; i++) f->defaults[i] = d->items[i];
    }
    rt_gc_wb(f);
    return rt_val_func(f);
}

rt_val rt_cell_new(void)
{
    rt_list *l = rt_list_new_cap(1);
    l->u.v[0] = rt_val_dummy();
    l->len = 1;
    return rt_val_list(l);
}

rt_val rt_cell_get(rt_val cell, const char *name, int64_t free_var)
{
    rt_list *l = rt_val_as_list(cell);
    rt_val v = l->kind == RT_LIST_VAL ? l->u.v[0] : rt_list_item(l, 0);
    if (rt_val_is_dummy(v)) {
        if (free_var) rt_fail_fmt("NameError", "cannot access free variable '%s' where it is not associated with a value in enclosing scope", name);
        rt_fail_fmt("UnboundLocalError", "cannot access local variable '%s' where it is not associated with a value", name);
    }
    return v;
}

rt_val rt_cell_del(rt_val cell, const char *name, int64_t free_var)
{
    rt_list *l = rt_val_as_list(cell);
    if (l->kind != RT_LIST_VAL) rt_list_box(l);
    (void)rt_cell_get(cell, name, free_var);                /* raises when the variable is not associated with a value */
    l->u.v[0] = rt_val_dummy();
    return rt_val_none();
}

rt_val rt_cell_set(rt_val cell, rt_val v)
{
    rt_list *l = rt_val_as_list(cell);
    if (l->kind != RT_LIST_VAL) rt_list_box(l);
    l->u.v[0] = v;
    rt_gc_wb_val(&l->u.v[0], v);
    return v;
}

static const rt_func *descr_prop_fget_info(rt_val d, uint8_t *out_kind);
static const rt_func *descr_wrap_func(rt_val d, int kind);

static inline bool cls_has_getattribute(rt_class *c)
{
    if (!getattribute_mutated) return (c->ready & RT_CLS_HAS_GETATTRIBUTE) != 0;
    rt_val dummy;
    return (c->ready & RT_CLS_HAS_GETATTRIBUTE) != 0 || mro_method(c, rt_wk(RT_WK_GETATTRIBUTE), &dummy);
}
static inline bool cls_has_getattr(rt_class *c)
{
    if (!getattr_mutated) return (c->ready & RT_CLS_HAS_GETATTR) != 0;
    rt_val dummy;
    return (c->ready & RT_CLS_HAS_GETATTR) != 0 || mro_method(c, rt_wk(RT_WK_GETATTR), &dummy);
}
static inline bool cls_has_setattr(rt_class *c)
{
    if (!setattr_mutated) return (c->ready & RT_CLS_HAS_SETATTR) != 0;
    rt_val dummy;
    return (c->ready & RT_CLS_HAS_SETATTR) != 0 || mro_method(c, rt_wk(RT_WK_SETATTR), &dummy);
}

rt_val call_self(rt_val fn, rt_val self, rt_val *args, int64_t nargs)     /* fn(self, *args) */
{
    if (nargs == 0) return rt_val_is_func(fn) ? call_func(rt_val_func_ptr(fn), &self, 1) : rt_val_call(fn, &self, 1);
    rt_val sbuf[16];
    rt_val *buf = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
    buf[0] = self;
    for (int64_t i = 0; i < nargs; i++) buf[i + 1] = args[i];
    return rt_val_is_func(fn) ? call_func(rt_val_func_ptr(fn), buf, nargs + 1) : rt_val_call(fn, buf, nargs + 1);
}

/* Bind and call a special method (`__neg__`, `__call__`, `__init__`, ...) looked up on class `c` for receiver `o`.
 * Respects staticmethod, classmethod, property, custom __get__ descriptors, RT_FUNC_NOBIND, and non-descriptor callables. */
static rt_val call_special(rt_val o, rt_class *c, rt_val fn, rt_val *args, int64_t nargs)
{
    if (rt_val_is_func(fn)) {
        if (rt_val_func_ptr(fn)->has_env & RT_FUNC_NOBIND) return rt_val_call(fn, args, nargs);
        return call_self(fn, o, args, nargs);
    }
    if (rt_val_is_obj(fn)) {
        if (descr_live && descr_kind(fn) != 0) {
            return rt_val_call(descr_get(fn, o, true, c), args, nargs);
        }
        rt_val get_fn;
        if (cls_live && mro_method(rt_val_obj_ptr(fn)->cls, rt_wk(RT_WK_GET), &get_fn)) {
            rt_val gargs[2] = { o, rt_val_class(c) };
            return rt_val_call(call_self(get_fn, fn, gargs, 2), args, nargs);
        }
    }
    return rt_val_call(fn, args, nargs);
}

static rt_val call_special_kw(rt_val o, rt_class *c, rt_val fn, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (nkw == 0) return call_special(o, c, fn, args, nargs);
    if (rt_val_is_func(fn)) {
        if (rt_val_func_ptr(fn)->has_env & RT_FUNC_NOBIND) return rt_call_kw(fn, args, nargs, kn, kv, nkw);
        rt_val sbuf[16];
        rt_val *buf = nargs < 16 ? sbuf : rt_alloc((size_t)(nargs + 1) * sizeof(rt_val));
        buf[0] = o;
        for (int64_t i = 0; i < nargs; i++) buf[i + 1] = args[i];
        return rt_call_kw(fn, buf, nargs + 1, kn, kv, nkw);
    }
    if (rt_val_is_obj(fn)) {
        if (descr_live && descr_kind(fn) != 0) {
            return rt_call_kw(descr_get(fn, o, true, c), args, nargs, kn, kv, nkw);
        }
        rt_val get_fn;
        if (cls_live && mro_method(rt_val_obj_ptr(fn)->cls, rt_wk(RT_WK_GET), &get_fn)) {
            rt_val gargs[2] = { o, rt_val_class(c) };
            return rt_call_kw(call_self(get_fn, fn, gargs, 2), args, nargs, kn, kv, nkw);
        }
    }
    return rt_call_kw(fn, args, nargs, kn, kv, nkw);
}

rt_val rt_call_special_kw(rt_val o, rt_class *c, rt_val fn, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    return call_special_kw(o, c, fn, args, nargs, kn, kv, nkw);
}

rt_val class_construct(rt_class *c, rt_val *args, int64_t nargs)
{
    class_ready(c);
    if (rt_cls_ops) {
        rt_val made;
        if (rt_cls_ops->construct_hook(c, args, nargs, NULL, NULL, 0, &made)) return made;
    }
    return class_construct_plain(c, args, nargs);
}

rt_val class_construct_plain(rt_class *c, rt_val *args, int64_t nargs)
{
    class_ready(c);
    if (c->is_exc && !rt_exc_inited) rt_exc_init();
    if (c->construct) return c->construct(args, nargs);
    rt_val init_fn;
    bool has_init = mro_method(c, rt_wk(RT_WK_INIT), &init_fn);
    if (!has_init && nargs != 0 && !(rt_cls_ops && rt_cls_ops->pl_takes_args(c))) rt_fail_fmt("TypeError", "%s() takes no arguments", c->name);
    rt_val self = c->is_exc ? exc_new_instance(c, args, nargs) : rt_cls_ops ? rt_cls_ops->alloc(c, args, nargs) : rt_val_obj(rt_obj_new(c, c->size));
    if (has_init) {
        rt_enter();   /* CPython 3.13+ runs __init__ behind a shim frame: a constructor call uses two frames (see emc_construct) */
        rt_val r = call_special(self, c, init_fn, args, nargs);
        rt_leave();
        if (!rt_val_is_none(r)) rt_fail_fmt("TypeError", "__init__() should return None, not '%s'", tag_name(r));
    }
    return self;
}

static rt_val rt_val_call_slow(rt_val f, rt_val *args, int64_t nargs)
{
    switch (rt_val_tag(f)) {
    case RT_T_FUNC: return call_func(rt_val_func_ptr(f), args, nargs);
    case RT_T_BOUND: return call_self(rt_val_bound_ptr(f)->fn, rt_val_bound_ptr(f)->self, args, nargs);
    case RT_T_CLASS: return class_construct(rt_val_class_ptr(f), args, nargs);
    case RT_T_OBJ: {
        rt_val fn;
        if (descr_live && descr_kind(f) == 3) return rt_val_call(descr_static_fn(f), args, nargs);   /* a staticmethod object is callable */
        if (mro_method(rt_val_obj_ptr(f)->cls, rt_wk(RT_WK_CALL), &fn)) {
            return call_special(f, rt_val_obj_ptr(f)->cls, fn, args, nargs);
        }
        rt_fail_fmt("TypeError", "'%s' object is not callable", tag_name(f));
    }
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->call(f, args, nargs);
        rt_fail("RuntimeError", "pybridge not initialized");
    default: rt_fail_fmt("TypeError", "'%s' object is not callable", tag_name(f));
    }
}
static rt_val (*volatile rt_val_call_slow_fp)(rt_val, rt_val *, int64_t) = rt_val_call_slow;

rt_val rt_val_call(rt_val f, rt_val *args, int64_t nargs)
{
    if (rt_val_is_func(f)) {
        const rt_func *fn = rt_val_func_ptr(f);
        if (!fn->sig && !(fn->has_env & 1) && !(fn->co_flags & 0x100)
            && (fn->nparams < 0 || nargs == fn->nparams)) {
            return rt_func_dispatch(fn, args, nargs);
        }
    }
    return rt_val_call_slow_fp(f, args, nargs);
}

/* o.name(*args) for a special method (`__str__`, `__len__`, ...) found on the class, not on the instance (CPython's implicit special lookup) */
bool obj_dunder(rt_val o, const char *name, rt_val *args, int64_t nargs, rt_val *out)
{
    return obj_dunder_nm(o, rt_name_c(name), args, nargs, out);
}

bool obj_dunder_nm(rt_val o, const rt_name *nm, rt_val *args, int64_t nargs, rt_val *out)
{
    rt_val fn;
    rt_class *c = rt_val_is_obj(o) ? rt_val_obj_ptr(o)->cls : (rt_val_is_class(o) && cls_live ? cls_meta(rt_val_class_ptr(o)) : NULL);
    if (!c || (rt_val_is_class(o) && c == &rt_type_type)) return false;
    if (!mro_method(c, nm, &fn)) return false;
    *out = call_special(o, c, fn, args, nargs);
    return true;
}

/* ---------- builtin methods as values: [].append, d.keys, s.upper ---------- */

/* a method of a builtin value; out == NULL: presence test only (an unsupported but real method counts as present) */
static bool builtin_attr(rt_val recv, const rt_name *n, rt_val *out)
{
    rt_val tmp;
    if (n->wk == RT_WK_DOC) { if (out) *out = rt_val_none(); return true; }
    if (n->wk == RT_WK_NEW && rt_cls_ops) {
        rt_val tv = rt_val_is_big(recv) ? rt_val_class(&rt_type_int) : rt_val_type(recv);
        return rt_cls_ops->builtin_attr(rt_val_class_ptr(tv), n, out ? out : &tmp);
    }
    int r = builtin_member_nm(recv, n, out ? out : &tmp);
    if (r == 2 && out) rt_fail_fmt("NotImplementedError", "method %s.%s is not supported", tag_name(recv), n->s.p);
    return r != 0;
}

/* ---------- function attributes (f.counter = 0 is legal Python) ---------- */

typedef struct { const rt_func *f; ntab *t; } fattr;
static fattr *fattrs;
static int64_t nfattrs, cfattrs;

static inline uint64_t fattr_hash(const rt_func *f)
{
    uint64_t x = (uint64_t)(uintptr_t)f >> 3;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return x;
}

static ntab **func_attrs(const rt_func *f, bool create)
{
    if (cfattrs) {
        uint64_t mask = (uint64_t)(cfattrs - 1), i = fattr_hash(f) & mask;
        for (;;) {
            if (fattrs[i].f == f) return &fattrs[i].t;
            if (!fattrs[i].f) break;
            i = (i + 1) & mask;
        }
    }
    if (!create) return NULL;
    if ((nfattrs + 1) * 2 > cfattrs) {
        int64_t ncap = cfattrs ? cfattrs * 2 : 32;
        fattr *nf = rt_alloc_kind((size_t)ncap * sizeof *nf, RT_GCK_PTRS);
        uint64_t nmask = (uint64_t)(ncap - 1);
        for (int64_t k = 0; k < cfattrs; k++) {
            if (!fattrs[k].f) continue;
            uint64_t j = fattr_hash(fattrs[k].f) & nmask;
            while (nf[j].f) j = (j + 1) & nmask;
            nf[j] = fattrs[k];
        }
        fattrs = nf;
        cfattrs = ncap;
    }
    uint64_t mask = (uint64_t)(cfattrs - 1), i = fattr_hash(f) & mask;
    while (fattrs[i].f) i = (i + 1) & mask;
    fattrs[i].f = f;
    fattrs[i].t = NULL;
    rt_gc_wb(&fattrs[i]);
    nfattrs++;
    return &fattrs[i].t;
}

/* ---------- attribute lookup by name ---------- */

/* the raw attribute of an instance: *bind is set when the value came from the class (a function there binds to the receiver) */
static void obj_mro_lookup(rt_class *c, const rt_name *n, uint8_t *out_res, rt_val *out_val)
{
    uint32_t slot = mro_cache_slot(c, n, MRO_MODE_OBJ);
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_mro_lock);
    mro_cache_ent *ce = &mro_cache[slot];
    uint64_t start_ep = mro_epoch;
    if (ce->epoch == start_ep && ce->cls == c && ce->name == n && ce->mode == MRO_MODE_OBJ) {
        *out_res = ce->res;
        *out_val = ce->val;
        if (mt) rt_lock_release(&rt_mro_lock);
        return;
    }
    if (mt) rt_lock_release(&rt_mro_lock);
    rt_val v = RT_VAL_NONE_INIT;
    uint8_t res = MRO_RES_MISS;
    bool shadowed_by_desc = false;
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        for (int32_t i = 0; i < m->nslots; i++) {
            if (m->slots[i].id == n && m->slots[i].set) { v = m->slots[i].fn; res = MRO_RES_NONDATA; goto classify; }
        }
        for (int32_t i = 0; i < m->ncattrs; i++) {
            if (m->cattrs[i].id == n && m->cattrs[i].present) { v = m->cattrs[i].value; res = MRO_RES_NONDATA; goto classify; }
        }
        const ntab_ent *e = ntab_find((const ntab *)m->extra, n);
        if (e) {
            rt_val ev = e->v;
            if (rt_cls_ops && rt_cls_ops->is_desc(ev)) {
                /* __dict__, __weakref__ and slot member descriptors on a class shadow superclass data descriptors in class_find,
                 * and are skipped for instance fallback unless a user made them data descriptors. */
                if (!shadowed_by_desc && cls_live && rt_val_is_obj(ev)) {
                    rt_val dummy;
                    if ((descr_live && descr_kind(ev) == 1) ||
                        mro_method(rt_val_obj_ptr(ev)->cls, rt_wk(RT_WK_SET), &dummy) ||
                        mro_method(rt_val_obj_ptr(ev)->cls, rt_wk(RT_WK_DELETE), &dummy)) {
                        v = ev;
                        res = MRO_RES_DATA_DESCR;
                        goto store;
                    }
                }
                shadowed_by_desc = true;
                continue;
            }
            v = ev;
            res = MRO_RES_NONDATA;
            goto classify;
        }
        if (rt_cls_ops && rt_cls_ops->pl_member(m, n, &v)) { res = MRO_RES_NONDATA; goto store; }
    }
    goto store;
classify:
    if (!shadowed_by_desc && cls_live && rt_val_is_obj(v)) {
        rt_val dummy;
        if ((descr_live && descr_kind(v) == 1) ||
            mro_method(rt_val_obj_ptr(v)->cls, rt_wk(RT_WK_SET), &dummy) ||
            mro_method(rt_val_obj_ptr(v)->cls, rt_wk(RT_WK_DELETE), &dummy)) {
            res = MRO_RES_DATA_DESCR;
        }
    }
store:
    if (mt) rt_lock_acquire(&rt_mro_lock);
    if (!mt || mro_epoch == start_ep) {
        ce = &mro_cache[slot];
        ce->epoch = start_ep;
        ce->cls = c;
        ce->name = n;
        ce->val = v;
        ce->mode = MRO_MODE_OBJ;
        ce->res = res;
    }
    if (mt) rt_lock_release(&rt_mro_lock);
    *out_res = res;
    *out_val = v;
}

bool obj_find(rt_val recv, const rt_name *n, rt_val *out, bool *bind)
{
    rt_obj *o = rt_val_obj_ptr(recv);
    rt_class *c = o->cls;
    class_ready(c);
    *bind = false;
    uint8_t mres;
    rt_val mval;
    obj_mro_lookup(c, n, &mres, &mval);
    if (mres == MRO_RES_DATA_DESCR && n->wk != RT_WK_CLASS && n->wk != RT_WK_DICT) {
        *out = mval;
        *bind = true;
        return true;
    }
    if (o->extra && rt_obj_extra_get(o, n, out)) return true;
    if (c->ready & RT_CLS_HAS_FIELDS) {
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            for (int32_t i = 0; i < m->nfields; i++) {
                if (m->fields[i].id != n) continue;
                if (field_present(o, &m->fields[i])) { *out = *field_ref(o, &m->fields[i]); return true; }
                break;                                          /* absent field: the class attribute shows through, as in CPython */
            }
        }
    }
    if (mres != MRO_RES_MISS) {
        *out = mval;
        *bind = true;
        return true;
    }
    if (n->wk == RT_WK_CLASS) { *out = rt_val_class(c); return true; }
    return false;
}
rt_class object_cls = { "object", NULL, 0, NULL, 0, NULL, 0, 0, NULL, NULL, RT_CLS_BUILTIN, NULL, 0, NULL, 0, 0, NULL, NULL };   /* `object` as the last of every __mro__ and the default of __bases__ */

static rt_val type_mro_fn(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "descriptor 'mro' requires a 'type' object");
    rt_class *c = rt_val_class_ptr(a[0]);
    class_ready(c);
    rt_list *res = rt_list_new();
    for (int32_t i = 0; i < c->nmro; i++) rt_list_append(res, rt_val_class(c->mro[i]));
    if (c != &object_cls) rt_list_append(res, rt_val_class(&object_cls));
    return rt_val_list(res);
}
static rt_func type_fn_mro = { .fn = type_mro_fn, .name = "type.mro", .nparams = -1 };

static rt_val dict_fromkeys_fn(rt_val *a, int64_t n)
{
    if (n < 2) rt_fail("TypeError", "fromkeys expected at least 1 argument, got 0");
    if (n > 3) rt_fail_fmt("TypeError", "fromkeys expected at most 2 arguments, got %lld", (long long)(n - 1));
    rt_val val = n == 3 ? a[2] : rt_val_none();
    if (rt_val_is_class(a[0]) && rt_val_class_ptr(a[0]) == &rt_type_dict) {
        rt_dict *d = rt_dict_new();
        rt_iter it = rt_val_iter(a[1]);
        rt_val k;
        while (rt_iter_next(&it, &k)) rt_dict_set(d, k, val);
        return rt_val_dict(d);
    }
    rt_val d = rt_val_call(a[0], NULL, 0);
    rt_iter it = rt_val_iter(a[1]);
    rt_val k;
    while (rt_iter_next(&it, &k)) rt_val_setitem(d, k, val);
    return d;
}
static rt_func dict_fn_fromkeys = { .fn = dict_fromkeys_fn, .name = "dict.fromkeys", .nparams = -1 };
static rt_func str_fn_maketrans = { .fn = rt_str_maketrans, .name = "str.maketrans", .nparams = -1 };

bool class_find(rt_class *c, const rt_name *n, rt_val *out)
{
    class_ready(c);
    if (rt_cls_ops && n->wk == RT_WK_DICT) { *out = rt_cls_ops->dict_view(c); return true; }   /* found on type, before the namespace of the class */
    if (n->wk == RT_WK_ANNOTATIONS) {
        const ntab_ent *e = ntab_find((const ntab *)c->extra, n);
        if (e) { *out = e->v; return true; }
        const ntab_ent *ae = ntab_find((const ntab *)c->extra, rt_name_c("__annotate__"));
        if (ae && !rt_val_is_none(ae->v)) {
            rt_val fmt = rt_val_int(1);
            rt_val r = rt_val_call(ae->v, &fmt, 1);
            if (!rt_val_is_dict(r)) rt_fail_fmt("TypeError", "__annotate__ returned non-dict of type '%s'", tag_name(r));
            *out = r;
            return true;
        }
        *out = rt_val_dict(rt_dict_new());
        return true;
    }
    if (is_name(n, "__annotate__")) {
        extern int rt_class_is_builtin(rt_class *c);
        const ntab_ent *e = ntab_find((const ntab *)c->extra, n);
        if (e) { *out = e->v; return true; }
        if (rt_class_is_builtin(c)) return false;
        *out = rt_val_none();
        return true;
    }
    bool cacheable = (n->flags & RT_NMF_CLS_TAIL) == 0;
    uint32_t slot = 0;
    bool mt = rt_mt_is_active();
    if (cacheable) {
        slot = mro_cache_slot(c, n, MRO_MODE_CLASS);
        if (mt) rt_lock_acquire(&rt_mro_lock);
        mro_cache_ent *ce = &mro_cache[slot];
        if (ce->epoch == mro_epoch && ce->cls == c && ce->name == n && ce->mode == MRO_MODE_CLASS) {
            if (ce->res) { *out = ce->val; if (mt) rt_lock_release(&rt_mro_lock); return true; }
            if (mt) rt_lock_release(&rt_mro_lock);
            return false;
        }
        if (mt) rt_lock_release(&rt_mro_lock);
    }
    rt_val v = RT_VAL_NONE_INIT;
    uint8_t found = 0;
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        for (int32_t i = 0; i < m->nslots; i++) if (m->slots[i].id == n && m->slots[i].set) { v = m->slots[i].fn; found = 1; goto done; }
        for (int32_t i = 0; i < m->ncattrs; i++) if (m->cattrs[i].id == n && m->cattrs[i].present) { v = m->cattrs[i].value; found = 1; goto done; }
        const ntab_ent *e = ntab_find((const ntab *)m->extra, n);
        if (e) { v = e->v; found = 1; goto done; }
        if ((n->flags & RT_NMF_BUILTIN_CLS_ATTR) && rt_builtin_class_attr(m, n, &v)) { found = 1; goto done; }   /* int.from_bytes, bytes.fromhex: class methods, which take no instance first */
        if (m == &rt_type_dict && n->wk == RT_WK_FROMKEYS) { v = rt_bound_new(rt_val_class(c), rt_val_func(&dict_fn_fromkeys)); found = 1; goto done; }
        if (m == &rt_type_str && n->wk == RT_WK_MAKETRANS) { v = rt_val_func(&str_fn_maketrans); found = 1; goto done; }
        if (rt_cls_ops && rt_cls_ops->pl_member(m, n, &v)) { found = 1; goto done; }
        if (!rt_cls_ops) {
            int bt = -1, bf = 0;
            if (m == &rt_type_list) bt = RT_T_LIST;
            else if (m == &rt_type_dict) bt = RT_T_DICT;
            else if (m == &rt_type_str) bt = RT_T_STR;
            else if (m == &rt_type_tuple) bt = RT_T_TUPLE;
            else if (m == &rt_type_set) bt = RT_T_SET;
            else if (m == &rt_type_frozenset) { bt = RT_T_SET; bf = 1; }
            else if (m == &rt_type_range) bt = RT_T_RANGE;
            else if (m == &rt_type_bytes) bt = RT_T_BYTES;
            else if (m == &rt_type_bytearray) bt = RT_T_BYTEARRAY;
            else if (m == &rt_type_int) bt = RT_T_INT;
            else if (m == &rt_type_float) bt = RT_T_FLOAT;
            else if (m == &rt_type_complex) bt = RT_T_COMPLEX;
            if (bt >= 0 && builtin_type_method_by_tag_nm(bt, bf, n, &v)) { found = 1; goto done; }
        }
    }
    if ((n->flags & RT_NMF_BUILTIN_CLS_ATTR) && rt_builtin_class_attr(c, n, &v)) { found = 1; goto done; }
    if (rt_cls_ops && (n->flags & RT_NMF_CLS_BUILTIN) && rt_cls_ops->builtin_attr(c, n, &v)) { found = 1; goto done; }
    if (n->flags & RT_NMF_CLS_TAIL) {
        switch (n->wk) {
        case RT_WK_NAME: *out = cstr_val(c->name); return true;
        case RT_WK_QUALNAME: *out = cstr_val(c->qual ? c->qual : c->name); return true;
        case RT_WK_CLASS: *out = rt_val_class(cls_meta(c)); return true;
        case RT_WK_DICT: *out = cls_dict_snapshot(c); return true;
        case RT_WK_DOC: *out = rt_val_none(); return true;
        case RT_WK_MODULE: { extern int rt_class_is_builtin(rt_class *c); *out = cstr_val(rt_class_is_builtin(c) ? "builtins" : "__main__"); return true; }
        case RT_WK_BASES: {
            int32_t nb = (c->nbases == 0 && c != &object_cls) ? 1 : c->nbases;
            rt_tuple *t = rt_tuple_new(nb);
            for (int32_t i = 0; i < c->nbases; i++) t->items[i] = rt_val_class(c->bases[i]);
            if (c->nbases == 0 && nb == 1) t->items[0] = rt_val_class(&object_cls);
            *out = rt_val_tuple(t);
            return true;
        }
        case RT_WK_MRO: {
            rt_tuple *t = rt_tuple_new(c->nmro + (c == &object_cls ? 0 : 1));
            for (int32_t i = 0; i < c->nmro; i++) t->items[i] = rt_val_class(c->mro[i]);
            if (c != &object_cls) t->items[c->nmro] = rt_val_class(&object_cls);
            *out = rt_val_tuple(t);
            return true;
        }
        case RT_WK_MRO_METHOD:
            *out = c == &rt_type_type ? rt_val_func(&type_fn_mro) : rt_bound_new(rt_val_class(c), rt_val_func(&type_fn_mro));
            return true;
        default: break;
        }
    }
done:
    if (cacheable) {
        if (mt) rt_lock_acquire(&rt_mro_lock);
        mro_cache_ent *ce = &mro_cache[slot];
        ce->epoch = mro_epoch;
        ce->cls = c;
        ce->name = n;
        ce->val = v;
        ce->mode = MRO_MODE_CLASS;
        ce->res = found;
        if (mt) rt_lock_release(&rt_mro_lock);
    }
    if (found) { *out = v; return true; }
    return false;
}

static rt_val func_dunder_get(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "function.__get__() takes 1 or 2 arguments");
    if (rt_val_is_none(a[1])) return a[0];
    return rt_bound_new(a[1], a[0]);
}
static rt_func func_fn_get = { .fn = func_dunder_get, .name = "function.__get__", .nparams = -1 };

static bool func_find(const rt_func *f, const rt_name *n, rt_val *out)
{
    if (!(n->flags & RT_NMF_DUNDER)) {
        ntab **t = func_attrs(f, false);
        const ntab_ent *e = t ? ntab_find(*t, n) : NULL;
        if (e) { *out = e->v; return true; }
        return false;
    }
    if (n->wk == RT_WK_DICT) {
        ntab **tp = func_attrs(f, true);
        ntab *t = *tp;
        if (t && t->dict) { *out = rt_val_dict(t->dict); return true; }
        rt_dict *d = rt_dict_new();
        if (t && t->cap) {
            const ntab_ent **order = rt_alloc((size_t)t->cap * sizeof *order);
            int64_t cnt = 0;
            for (int64_t i = 0; i < t->cap; i++) {
                const ntab_ent *e = &t->ent[i];
                if (e->name && e->name != &ntab_tomb) order[cnt++] = e;
            }
            for (int64_t i = 1; i < cnt; i++) {
                const ntab_ent *key = order[i];
                int64_t j = i - 1;
                while (j >= 0 && order[j]->seq > key->seq) { order[j + 1] = order[j]; j--; }
                order[j + 1] = key;
            }
            for (int64_t i = 0; i < cnt; i++) rt_dict_set(d, ntab_key(order[i]->name), order[i]->v);
        }
        if (!t) {
            t = rt_alloc_kind(sizeof *t, RT_GCK_NTAB);
            *tp = t;
            rt_gc_wb(tp);
        }
        t->dict = d;
        rt_gc_wb(t);
        t->ent = NULL;
        t->cap = t->used = t->live = 0;
        *out = rt_val_dict(d);
        return true;
    }
    ntab **t = func_attrs(f, false);
    const ntab_ent *e = t ? ntab_find(*t, n) : NULL;
    if (e) { *out = e->v; return true; }
    switch (n->wk) {
    case RT_WK_NAME: *out = cstr_val(func_short_name(f)); return true;
    case RT_WK_QUALNAME: *out = cstr_val(f->name ? f->name : "?"); return true;
    case RT_WK_DOC: *out = rt_val_none(); return true;                      /* the docstring of a function is not kept (GAPS.md) */
    case RT_WK_MODULE: *out = cstr_val("__main__"); return true;
    case RT_WK_GET: *out = rt_bound_new(rt_val_func((rt_func *)f), rt_val_func(&func_fn_get)); return true;
    default: break;
    }
    if (is_name(n, "__defaults__")) { *out = f->ndefaults > 0 ? rt_val_tuple(rt_tuple_from(f->ndefaults, f->defaults)) : rt_val_none(); return true; }
    if (is_name(n, "__kwdefaults__")) { *out = rt_val_none(); return true; }
    if (is_name(n, "__globals__")) {
        rt_val gd = rt_val_dict(rt_globals_dict());
        ntab_put(func_attrs(f, true), n, gd);
        *out = gd;
        return true;
    }
    if (is_name(n, "__type_params__")) { *out = rt_val_tuple(rt_tuple_from(0, NULL)); return true; }
    if (is_name(n, "__annotate__")) { *out = rt_val_none(); return true; }
    if (is_name(n, "__annotations__")) {
        const ntab_ent *ae = t ? ntab_find(*t, rt_name_c("__annotate__")) : NULL;
        if (ae && !rt_val_is_none(ae->v)) {
            rt_val fmt = rt_val_int(1);
            rt_val r = rt_val_call(ae->v, &fmt, 1);
            if (!rt_val_is_dict(r)) rt_fail_fmt("TypeError", "__annotate__ returned non-dict of type '%s'", tag_name(r));
            *out = r;
            return true;
        }
        rt_val ad = rt_val_dict(rt_dict_new());
        ntab_put(func_attrs(f, true), n, ad);
        *out = ad;
        return true;
    }
    if (is_name(n, "__code__")) {
        rt_obj *co = rt_obj_new(&rt_type_code, sizeof(rt_obj));
        rt_val cv = rt_val_obj(co);
        int64_t npos = f->nparams > 0 ? f->nparams : 0;
        int64_t nkw = f->sig ? f->sig->nkwonly : 0;
        int64_t has_va = (f->sig && f->sig->varargs) ? 1 : 0;
        int64_t has_vkw = (f->sig && f->sig->varkw) ? 1 : 0;
        int64_t nvars = npos + nkw + has_va + has_vkw;
        rt_tuple *vnames = rt_tuple_new(nvars);
        int64_t vi = 0;
        for (int64_t i = 0; i < npos + nkw; i++) {
            const char *pn;
            size_t pl;
            if (rt_func_pname_slice(f, i, &pn, &pl)) {
                vnames->items[vi++] = rt_val_str(make_str(pn, (int64_t)pl));
            } else {
                char buf[32];
                snprintf(buf, sizeof buf, "arg%lld", (long long)i);
                vnames->items[vi++] = cstr_val(buf);
            }
        }
        if (has_va) {
            const char *pn;
            size_t pl;
            if (rt_func_pname_slice(f, npos + nkw, &pn, &pl))
                vnames->items[vi++] = rt_val_str(make_str(pn, (int64_t)pl));
            else
                vnames->items[vi++] = cstr_val("args");
        }
        if (has_vkw) {
            const char *pn;
            size_t pl;
            if (rt_func_pname_slice(f, npos + nkw + has_va, &pn, &pl))
                vnames->items[vi++] = rt_val_str(make_str(pn, (int64_t)pl));
            else
                vnames->items[vi++] = cstr_val("kwargs");
        }
        rt_val empty_t = rt_val_tuple(rt_tuple_empty());
        rt_obj_extra_put(co, rt_name_c("co_name"), cstr_val(func_short_name(f)));
        rt_obj_extra_put(co, rt_name_c("co_qualname"), cstr_val(f->name ? f->name : "?"));
        rt_obj_extra_put(co, rt_name_c("co_filename"), cstr_val("<compiled>"));
        rt_obj_extra_put(co, rt_name_c("co_firstlineno"), rt_val_int(1));
        rt_obj_extra_put(co, rt_name_c("co_argcount"), rt_val_int(npos));
        rt_obj_extra_put(co, rt_name_c("co_posonlyargcount"), rt_val_int(f->sig ? f->sig->nposonly : 0));
        rt_obj_extra_put(co, rt_name_c("co_kwonlyargcount"), rt_val_int(nkw));
        rt_obj_extra_put(co, rt_name_c("co_nlocals"), rt_val_int(nvars));
        rt_obj_extra_put(co, rt_name_c("co_flags"), rt_val_int((has_va ? 4 : 0) | (has_vkw ? 8 : 0) | f->co_flags));
        rt_obj_extra_put(co, rt_name_c("co_varnames"), rt_val_tuple(vnames));
        rt_obj_extra_put(co, rt_name_c("co_consts"), empty_t);
        rt_obj_extra_put(co, rt_name_c("co_names"), empty_t);
        rt_obj_extra_put(co, rt_name_c("co_freevars"), empty_t);
        rt_obj_extra_put(co, rt_name_c("co_cellvars"), empty_t);
        rt_obj_extra_put(co, rt_name_c("co_code"), rt_bytes_lit("", 0));
        ntab_put(func_attrs(f, true), n, cv);
        *out = cv;
        return true;
    }
    if (is_name(n, "__get__")) { *out = rt_bound_new(rt_val_func((rt_func *)f), rt_val_func(&func_fn_get)); return true; }
    return false;
}

/* What every CPython instance has through `object`: hasattr is true; a value canopy cannot give aborts (it exists, but is not supported). */
static const char *const object_attrs[] = {
    "__delattr__", "__dict__", "__dir__", "__doc__", "__eq__", "__firstlineno__", "__format__", "__ge__", "__getattribute__",
    "__getstate__", "__gt__", "__hash__", "__init__", "__init_subclass__", "__le__", "__lt__", "__ne__", "__new__", "__reduce__",
    "__reduce_ex__", "__repr__", "__setattr__", "__sizeof__", "__static_attributes__", "__str__", "__subclasshook__", NULL };

bool object_attr(rt_val recv, const rt_name *n, bool probe, rt_val *out)
{
    if (is_name(n, "__module__")) { if (!probe) *out = cstr_val("__main__"); return true; }
    if (is_name(n, "__weakref__")) { if (!probe) *out = rt_val_none(); return true; }
    if (is_name(n, "__doc__")) { if (!probe) *out = rt_val_none(); return true; }
    if (!name_in(n->s.p, object_attrs)) return false;
    if (!probe && obj_native_attr(recv, n, out)) return true;
    if (!probe) rt_fail_fmt("NotImplementedError", "the value of the attribute '%s' of an instance is not supported", n->s.p);
    return true;
}
/* an instance of a built-in exception class holds attributes of the C side (errno, the value of a StopIteration, ...) in its table */
static bool obj_hidden_attrs(rt_class *c) { return rt_class_is_subclass(c, &rt_exc_OSError) || rt_class_is_subclass(c, &rt_exc_StopIteration); }
static bool obj_hidden_name(const rt_name *n)
{
    return n->s.p[0] == '\1' || strcmp(n->s.p, "errno") == 0 || strcmp(n->s.p, "strerror") == 0 || strcmp(n->s.p, "filename") == 0 ||
           strcmp(n->s.p, "filename2") == 0 || strcmp(n->s.p, "characters_written") == 0 || strcmp(n->s.p, "value") == 0;
}

/* does an instance of c keep attributes in C struct fields (a class that is not a hierarchy class)? */
static bool cls_has_fields(rt_class *c)
{
    class_ready(c);
    for (int32_t k = 0; k < c->nmro; k++) if (c->mro[k]->nfields > 0) return true;
    return false;
}

/* `o.__dict__` of an instance: the table of its attributes becomes a dict, in the order the attributes were first set (as CPython's), and
 * that dict then holds the attributes: a change through it is a change of the instance and the other way round. An instance that keeps
 * attributes in C struct fields (a class compiled without run-time dispatch; the compiler makes every class a hierarchy class when the
 * program reads an instance `__dict__`, so it is reached only through a computed attribute name) and an instance of an OSError or
 * StopIteration class get a copy of their attributes: a change of such a dict is not seen by the instance (GAPS.md). */
static rt_val obj_dict(rt_obj *o)
{
    rt_shape_bag *bag = (rt_shape_bag *)o->extra;
    if (bag && shape_bag_is_dict(bag)) return bag->slots[0];
    rt_class *c = o->cls;
    class_ready(c);
    rt_dict *d = rt_dict_new();
    bool copy = obj_hidden_attrs(c);
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        for (int32_t i = 0; i < m->nfields; i++) {
            if (!field_present(o, &m->fields[i])) continue;
            rt_val key = ntab_key(m->fields[i].id);
            if (!rt_dict_has(d, key)) rt_dict_set(d, key, *field_ref(o, &m->fields[i]));
            copy = true;
        }
    }
    if (bag && bag->shape->nslots > 0u) {
        const rt_name *names[RT_SHAPE_MAX_SLOTS];
        uint32_t n = bag->shape->nslots;
        shape_collect_names(bag->shape, names);
        for (uint32_t i = 0; i < n; i++) {
            if (obj_hidden_attrs(c) && obj_hidden_name(names[i])) continue;
            rt_dict_set(d, ntab_key(names[i]), bag->slots[i]);
        }
    }
    if (copy) return rt_val_dict(d);
    o->extra = shape_bag_new_dict(d);
    rt_gc_wb(o);
    return rt_val_dict(d);
}

/* `o.__dict__ = d`: the instance now uses the dict d itself; in the copy cases of obj_dict its string keys are set one by one */
static void obj_dict_assign(rt_obj *o, rt_dict *d)
{
    rt_class *c = o->cls;
    if (!cls_has_fields(c) && !obj_hidden_attrs(c)) {
        rt_shape_bag *bag = (rt_shape_bag *)o->extra;
        if (bag && shape_bag_is_dict(bag)) {
            bag->slots[0] = rt_val_dict(d);
            rt_gc_wb(bag);
        } else {
            o->extra = shape_bag_new_dict(d);
            rt_gc_wb(o);
        }
        return;
    }
    for (int64_t i = 0; i < d->nent; i++) {
        const rt_dict_entry *e = &d->ent[i];
        if (!rt_val_is_str(e->key)) continue;
        rt_obj_extra_put(o, rt_name_intern(*rt_val_str_ptr(e->key)), e->value);
    }
}

/* `o.__class__ = C`: allowed between two classes of the program whose instances have the same layout (no C struct fields on either) */
static bool obj_class_swap(rt_obj *o, rt_class *nc)
{
    extern int rt_class_is_builtin(rt_class *c);
    rt_class *oc = o->cls;
    if (cls_has_fields(nc) || cls_has_fields(oc)) return false;
    bool ok_mod = rt_class_is_subclass(oc, &rt_native_module_class) && rt_class_is_subclass(nc, &rt_native_module_class);
    if (!ok_mod && (rt_class_is_builtin(nc) || rt_class_is_builtin(oc))) return false;
    size_t osz = oc->size ? oc->size : sizeof(rt_obj);
    size_t nsz = nc->size ? nc->size : sizeof(rt_obj);
    if (osz != nsz || oc->is_exc != nc->is_exc) return false;
    o->cls = nc;
    rt_gc_wb(o);
    return true;
}

static rt_class rt_super_cls;
static bool super_obj_attr(rt_val recv, const rt_name *n, rt_val *out);
static bool super_attr_lookup(rt_class *cls, rt_val self, const rt_name *n, rt_val *out);

static bool attr_lookup_impl(rt_val recv, const rt_name *n, rt_val *out, bool raw)      /* out == NULL: presence only */
{
    rt_val tmp;
    bool probe = out == NULL;
    if (!out) out = &tmp;
    switch (rt_val_tag(recv)) {
    case RT_T_OBJ: {
        if (rt_val_obj_ptr(recv)->cls == &rt_super_cls) {
            return super_obj_attr(recv, n, out);
        }
        if (!raw && (class_ready(rt_val_obj_ptr(recv)->cls), cls_has_getattribute(rt_val_obj_ptr(recv)->cls))) {
            rt_val gat;
            if (mro_method(rt_val_obj_ptr(recv)->cls, rt_wk(RT_WK_GETATTRIBUTE), &gat)) {
                rt_val arg = rt_val_str(n->s);
                rt_try t;
                rt_try_push(&t);
                if (RT_SETJMP(t.jb) == 0) {
                    rt_val r = call_self(gat, recv, &arg, 1);
                    rt_try_pop(&t);
                    *out = r;
                    return true;
                }
                rt_val exc = rt_try_caught(&t);
                if (rt_exc_match(exc, &rt_exc_AttributeError)) {
                    rt_val ga;
                    if (mro_method(rt_val_obj_ptr(recv)->cls, rt_wk(RT_WK_GETATTR), &ga)) {
                        rt_try t2;
                        rt_try_push(&t2);
                        if (RT_SETJMP(t2.jb) == 0) {
                            rt_val r = call_self(ga, recv, &arg, 1);
                            rt_try_pop(&t2);
                            *out = r;
                            return true;
                        }
                        rt_val exc2 = rt_try_caught(&t2);
                        if (rt_exc_match(exc2, &rt_exc_AttributeError)) {
                            if (probe) return false;
                            rt_raise_val(exc2);
                        }
                        rt_raise_val(exc2);
                    }
                    if (probe) return false;
                    rt_raise_val(exc);
                }
                rt_raise_val(exc);
            }
        }
        bool bind;
        if (!obj_find(recv, n, out, &bind)) {
            if (descr_live && n->wk == RT_WK_ISABSTRACTMETHOD && descr_isabstract(recv, out)) return true;
            if (n->wk == RT_WK_DICT) {
                if (rt_cls_ops && rt_cls_ops->slots_deny(rt_val_obj_ptr(recv)->cls, n)) return false;   /* an instance of a class with __slots__ has no __dict__ */
                if (!probe) *out = obj_dict(rt_val_obj_ptr(recv));
                return true;
            }
            if (object_attr(recv, n, probe, out)) return true;
            if (rt_cls_ops) {
                rt_val pv = rt_cls_ops->pl_self(recv);
                if (!rt_val_is_obj(pv) && builtin_attr(pv, n, probe ? NULL : out)) return true;
            }
            rt_val ga;
            if (!raw && (cls_live || (rt_val_obj_ptr(recv)->cls->ready & RT_CLS_HAS_GETATTR)) && mro_method(rt_val_obj_ptr(recv)->cls, rt_wk(RT_WK_GETATTR), &ga)) {
                rt_val arg = rt_val_str(n->s);
                rt_try t;
                rt_try_push(&t);
                if (RT_SETJMP(t.jb) == 0) {
                    rt_val r = call_self(ga, recv, &arg, 1);
                    rt_try_pop(&t);
                    *out = r;
                    return true;
                }
                rt_val exc = rt_try_caught(&t);
                if (rt_exc_match(exc, &rt_exc_AttributeError)) return false;
                rt_raise_val(exc);
            }
            if (!raw && n->wk != RT_WK_GETATTR && (rt_val_obj_ptr(recv)->cls->ready & RT_CLS_MODULE)) {
                rt_val mga;
                if (rt_obj_extra_get(rt_val_obj_ptr(recv), rt_wk(RT_WK_GETATTR), &mga)) {
                    rt_val arg = rt_val_str(n->s);
                    rt_try t;
                    rt_try_push(&t);
                    if (RT_SETJMP(t.jb) == 0) {
                        rt_val r = rt_val_call(mga, &arg, 1);
                        rt_try_pop(&t);
                        if (!probe) *out = r;
                        return true;
                    }
                    rt_val exc = rt_try_caught(&t);
                    if (rt_exc_match(exc, &rt_exc_AttributeError)) return false;
                    rt_raise_val(exc);
                }
            }
            return false;
        }
        if (bind) {
            if (rt_val_is_func(*out)) {
                if (!(rt_val_func_ptr(*out)->has_env & RT_FUNC_NOBIND)) *out = rt_bound_new(recv, *out);
                return true;
            }
            if (!rt_val_is_obj(*out)) return true;
            rt_val ga;
            bool has_ga = !raw && cls_live && cls_has_getattr(rt_val_obj_ptr(recv)->cls) && mro_method(rt_val_obj_ptr(recv)->cls, rt_wk(RT_WK_GETATTR), &ga);
            if (!probe && !has_ga) {
                *out = bind_func(recv, *out);
                return true;
            }
            rt_try t;
            rt_try_push(&t);
            if (RT_SETJMP(t.jb) == 0) {
                rt_val r = bind_func(recv, *out);
                rt_try_pop(&t);
                *out = r;
                return true;
            }
            rt_val exc = rt_try_caught(&t);
            if (rt_exc_match(exc, &rt_exc_AttributeError)) {
                if (has_ga) {
                    rt_val arg = rt_val_str(n->s);
                    rt_try t2;
                    rt_try_push(&t2);
                    if (RT_SETJMP(t2.jb) == 0) {
                        rt_val r = call_self(ga, recv, &arg, 1);
                        rt_try_pop(&t2);
                        *out = r;
                        return true;
                    }
                    rt_val exc2 = rt_try_caught(&t2);
                    if (rt_exc_match(exc2, &rt_exc_AttributeError)) return false;
                    rt_raise_val(exc2);
                }
                if (probe) return false;
            }
            rt_raise_val(exc);
        }
        return true;
    }
    case RT_T_CLASS: {
        bool found = class_find(rt_val_class_ptr(recv), n, out);
        if (found) {
            if (rt_val_is_obj(*out)) {
                if (descr_live && descr_kind(*out) != 0) {
                    *out = descr_get(*out, rt_val_none(), false, rt_val_class_ptr(recv));
                    return true;
                }
                rt_val get_fn;
                if (cls_live && mro_method(rt_val_obj_ptr(*out)->cls, rt_wk(RT_WK_GET), &get_fn)) {
                    rt_val args[2] = { rt_val_none(), recv };
                    rt_try t;
                    rt_try_push(&t);
                    if (RT_SETJMP(t.jb) == 0) {
                        rt_val r = call_self(get_fn, *out, args, 2);
                        rt_try_pop(&t);
                        *out = r;
                        return true;
                    }
                    rt_val exc = rt_try_caught(&t);
                    if (!rt_exc_match(exc, &rt_exc_AttributeError)) rt_raise_val(exc);
                    found = false;
                }
            }
            if (found) return true;
        }
        if (rt_cls_ops) {
            rt_try t;
            rt_try_push(&t);
            if (RT_SETJMP(t.jb) == 0) {
                bool ok = rt_cls_ops->meta_attr(recv, n, out);
                rt_try_pop(&t);
                if (ok) return true;
            } else {
                rt_val exc = rt_try_caught(&t);
                if (!rt_exc_match(exc, &rt_exc_AttributeError)) rt_raise_val(exc);
            }
            rt_class *m = cls_meta(rt_val_class_ptr(recv));
            rt_val ga;
            if (m != &rt_type_type && mro_method(m, rt_wk(RT_WK_GETATTR), &ga)) {
                rt_val arg = rt_val_str(n->s);
                rt_try t2;
                rt_try_push(&t2);
                if (RT_SETJMP(t2.jb) == 0) {
                    rt_val r = call_self(ga, recv, &arg, 1);
                    rt_try_pop(&t2);
                    *out = r;
                    return true;
                }
                rt_val exc2 = rt_try_caught(&t2);
                if (rt_exc_match(exc2, &rt_exc_AttributeError)) {
                    if (probe) return false;
                    rt_raise_val(exc2);
                }
                rt_raise_val(exc2);
            }
        }
        return false;
    }
    case RT_T_FUNC:
        if (n->wk == RT_WK_CLASS) { *out = rt_val_class(&rt_type_function); return true; }
        return func_find(rt_val_func_ptr(recv), n, out);
    case RT_T_BOUND:
        if (n->wk == RT_WK_CLASS) { *out = rt_val_class(&rt_type_method); return true; }
        if (n->wk == RT_WK_SELF) { *out = rt_val_bound_ptr(recv)->self; return true; }
        if (n->wk == RT_WK_FUNC) { *out = rt_val_bound_ptr(recv)->fn; return true; }
        return rt_val_is_func(rt_val_bound_ptr(recv)->fn) && func_find(rt_val_func_ptr(rt_val_bound_ptr(recv)->fn), n, out);
    case RT_T_PYOBJ:
        return rt_pybridge_ops ? rt_pybridge_ops->getattr(recv, n, probe ? NULL : out) : false;
    default:
        if (n->wk == RT_WK_CLASS) { *out = rt_val_is_big(recv) ? rt_val_class(&rt_type_int) : rt_val_type(recv); return true; }   /* x.__class__ of a builtin value */
        return builtin_attr(recv, n, out == &tmp ? NULL : out);
    }
}

static _Noreturn void attr_fail(rt_val recv, const rt_name *n)
{
    rt_thread_state *ts = rt_tls_get();
    ts->attr_err_obj = recv;
    ts->has_attr_err_obj = true;
    if (rt_val_is_obj(recv)) {
        sg_hint_cls = rt_val_obj_ptr(recv)->cls;
        sg_hint_recv = recv;
        rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", rt_val_obj_ptr(recv)->cls->name, n->s.p);
    }
    if (rt_val_is_class(recv)) rt_attr_fail_class(rt_val_class_ptr(recv), n->s.p);
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", tag_name(recv), n->s.p);
}

rt_val rt_val_getattr(rt_val o, const rt_name *name)
{
    rt_val out;
    if (!attr_lookup(o, name, &out)) attr_fail(o, name);
    return out;
}

bool attr_lookup(rt_val recv, const rt_name *n, rt_val *out)
{
    return attr_lookup_impl(recv, n, out, false);
}

rt_val rt_raw_getattr(rt_val o, const rt_name *name)
{
    rt_val out;
    if (!attr_lookup_impl(o, name, &out, true)) attr_fail(o, name);
    return out;
}

/* ---------- super() ---------- */

/* the attribute n of `self` found on the MRO of its class after `cls` (the class of the super() call); *bind: a function found there binds to self */
bool super_find(rt_class *cls, rt_val self, const rt_name *n, rt_val *out, bool *bind)
{
    rt_class *t = rt_val_is_obj(self) ? rt_val_obj_ptr(self)->cls : rt_val_is_class(self) ? rt_val_class_ptr(self) : NULL;
    if (!t) rt_fail("TypeError", "super(type, obj): obj must be an instance or subtype of type");
    class_ready(t);
    int32_t k = 0;
    while (k < t->nmro && t->mro[k] != cls) k++;
    if (k == t->nmro && cls_live && rt_val_is_class(self)) {      /* a metaclass method: the receiver is a class and the mro is its metaclass's */
        t = cls_meta(rt_val_class_ptr(self));
        class_ready(t);
        k = 0;
        while (k < t->nmro && t->mro[k] != cls) k++;
    }
    if (k == t->nmro) rt_fail("TypeError", "super(type, obj): obj must be an instance or subtype of type");
    *bind = true;
    for (k++; k < t->nmro; k++) {
        rt_class *m = t->mro[k];
        for (int32_t i = 0; i < m->nslots; i++) if (m->slots[i].id == n && m->slots[i].set) { *out = m->slots[i].fn; return true; }
        for (int32_t i = 0; i < m->ncattrs; i++) if (m->cattrs[i].id == n && m->cattrs[i].present) { *out = m->cattrs[i].value; return true; }
        const ntab_ent *e = ntab_find((const ntab *)m->extra, n);
        if (e) { *out = e->v; return true; }
        if (rt_cls_ops && rt_cls_ops->pl_member(m, n, out)) return true;
    }
    return false;
}

/* super(C, cls).name where the receiver is a class (the first argument of a classmethod): a classmethod binds to cls, a staticmethod gives its
 * function, anything else (a plain function, a property object) stays unbound, as in CPython */
rt_val super_class_get(rt_val cls, rt_val v)
{
    int k = descr_live ? descr_kind(v) : 0;
    if (k == 2 || k == 3) return descr_get(v, rt_val_none(), false, rt_val_class_ptr(cls));
    return v;
}

static rt_val super_object_init(const rt_name *n, int64_t nargs)
{
    if (nargs > 0) rt_fail("TypeError", "object.__init__() takes exactly one argument (the instance to initialize)");
    (void)n;
    return rt_val_none();
}

rt_val rt_super_call(rt_class *cls, rt_val self, const rt_name *n, rt_val *args, int64_t nargs)
{
    rt_val fn;
    bool bind;
    if (super_find(cls, self, n, &fn, &bind)) {
        if (rt_val_is_class(self) && !(cls_live && !rt_class_is_subclass(rt_val_class_ptr(self), cls))) return rt_val_call(super_class_get(self, fn), args, nargs);
        if (descr_live && descr_kind(fn) != 0) return rt_val_call(bind_func(self, fn), args, nargs);
        if (rt_val_is_func(fn) && (rt_val_func_ptr(fn)->has_env & RT_FUNC_NOBIND)) return rt_val_call(fn, args, nargs);
        return call_self(fn, self, args, nargs);
    }
    if (rt_cls_ops) {
        rt_val made;
        if (rt_cls_ops->super_fallback(self, n, args, nargs, &made)) return made;
    }
    if (is_name(n, "__init__")) return super_object_init(n, nargs);
    if (n->wk == RT_WK_DIR && nargs == 0) return rt_dir_default(self);
    rt_fail_fmt("AttributeError", "'super' object has no attribute '%s'", n->s.p);
}

rt_val rt_super_attr(rt_class *cls, rt_val self, const rt_name *n)
{
    rt_val out;
    if (super_attr_lookup(cls, self, n, &out)) return out;
    rt_fail_fmt("AttributeError", "'super' object has no attribute '%s'", n->s.p);
}

typedef struct { rt_obj hdr; rt_class *type; rt_val self; rt_class *self_class; } rt_super_obj;

static rt_val super_obj_init_wrap(rt_val *a, int64_t n)
{
    (void)a;
    if (n > 1) rt_fail("TypeError", "object.__init__() takes exactly one argument (the instance to initialize)");
    return rt_val_none();
}

static rt_func super_obj_init_fn = { .fn = super_obj_init_wrap, .name = "__init__", .nparams = -1 };

static rt_val super_obj_repr(rt_val *a, int64_t n)
{
    (void)n;
    rt_super_obj *so = (rt_super_obj *)rt_val_obj_ptr(a[0]);
    size_t mark = g_sb.len;
    sb_puts("<super: <class '");
    sb_puts(so->type->name);
    sb_puts("'>, <");
    sb_puts(so->self_class ? so->self_class->name : "NULL");
    sb_puts(" object>>");
    return rt_val_str(sb_take(mark));
}

static rt_func super_obj_repr_fn = { .fn = super_obj_repr, .name = "__repr__", .nparams = 1 };
static rt_slot super_obj_slots[] = { RT_SLOT("__repr__") };
static rt_class rt_super_cls = { .name = "super", .size = sizeof(rt_super_obj), .slots = super_obj_slots, .nslots = 1 };
static bool super_cls_ready;

static bool super_attr_lookup(rt_class *cls, rt_val self, const rt_name *n, rt_val *out)
{
    rt_val fn;
    bool bind;
    if (super_find(cls, self, n, &fn, &bind)) {
        if (!rt_val_is_class(self)) { *out = bind_func(self, fn); return true; }
        if (cls_live && !rt_class_is_subclass(rt_val_class_ptr(self), cls)) {
            *out = (rt_val_is_func(fn) && !(rt_val_func_ptr(fn)->has_env & RT_FUNC_NOBIND)) ? rt_bound_new(self, fn) : fn;
            return true;
        }
        *out = super_class_get(self, fn);
        return true;
    }
    if (rt_cls_ops && rt_cls_ops->super_attr_fallback(self, n, out)) return true;
    if (n->wk == RT_WK_INIT) { *out = rt_bound_new(self, rt_val_func(&super_obj_init_fn)); return true; }
    return false;
}

static bool super_obj_attr(rt_val recv, const rt_name *n, rt_val *out)
{
    rt_super_obj *so = (rt_super_obj *)rt_val_obj_ptr(recv);
    switch (n->wk) {
    case RT_WK_THISCLASS: *out = rt_val_class(so->type); return true;
    case RT_WK_SELF: *out = so->self; return true;
    case RT_WK_SELF_CLASS: *out = rt_val_class(so->self_class); return true;
    case RT_WK_CLASS: *out = rt_val_class(&rt_super_cls); return true;
    case RT_WK_REPR: *out = rt_bound_new(recv, rt_val_func(&super_obj_repr_fn)); return true;
    default: break;
    }
    return super_attr_lookup(so->type, so->self, n, out);
}

rt_val rt_super_new(rt_class *cls, rt_val self)
{
    rt_class *t = rt_val_is_obj(self) ? rt_val_obj_ptr(self)->cls : rt_val_is_class(self) ? rt_val_class_ptr(self) : NULL;
    if (!t) rt_fail("TypeError", "super(type, obj): obj must be an instance or subtype of type");
    class_ready(t);
    int32_t k = 0;
    while (k < t->nmro && t->mro[k] != cls) k++;
    if (k == t->nmro && cls_live && rt_val_is_class(self)) {
        t = cls_meta(rt_val_class_ptr(self));
        class_ready(t);
        k = 0;
        while (k < t->nmro && t->mro[k] != cls) k++;
    }
    if (k == t->nmro) rt_fail("TypeError", "super(type, obj): obj must be an instance or subtype of type");
    if (!super_cls_ready) {
        super_cls_ready = true;
        static const char *const names[] = { "__repr__" };
        rt_val f1 = rt_val_func(&super_obj_repr_fn);
        rt_class_define(&rt_super_cls, names, &f1, 1);
    }
    rt_super_obj *so = (rt_super_obj *)rt_obj_new(&rt_super_cls, sizeof *so);
    so->type = cls;
    so->self = self;
    so->self_class = t;
    return rt_val_obj(&so->hdr);
}

rt_val rt_super_new_v(rt_val cls, rt_val self)
{
    if (!rt_val_is_class(cls)) rt_fail("TypeError", "super(type, obj): type must be a class");
    return rt_super_new(rt_val_class_ptr(cls), self);
}

