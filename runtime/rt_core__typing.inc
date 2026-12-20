/* canopy runtime: native core _typing (CPython 3.15 Modules/_typingmodule.c + Objects/unionobject.c).
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */

typedef struct { char *p; size_t len, cap; } typ_buf;

static void typ_put(typ_buf *b, const char *s, size_t n)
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

static void typ_put_str(typ_buf *b, rt_str s) { typ_put(b, s.p, (size_t)s.len); }
static void typ_put_c(typ_buf *b, const char *s) { typ_put(b, s, strlen(s)); }

typedef struct {
    rt_obj hdr;
    rt_val name;
    rt_val bound;
    rt_val constraints;
    rt_val default_val;
    int covariant;
    int contravariant;
    int infer_variance;
    int has_default;
} rt_typevar_obj;

typedef struct {
    rt_obj hdr;
    rt_val name;
    rt_val bound;
    rt_val default_val;
    int covariant;
    int contravariant;
    int infer_variance;
    int has_default;
} rt_paramspec_obj;

typedef struct {
    rt_obj hdr;
    rt_val origin;
} rt_ps_attr_obj;

typedef struct {
    rt_obj hdr;
    rt_val name;
    rt_val default_val;
    int has_default;
} rt_tvt_obj;

typedef struct {
    rt_obj hdr;
    rt_val name;
    rt_val value;
    rt_val type_params;
    rt_val module_name;
} rt_typealias_obj;

static rt_class typ_nodefault_cls;
static rt_class typ_typevar_cls;
static rt_class typ_paramspec_cls;
static rt_class typ_psargs_cls;
static rt_class typ_pskwargs_cls;
static rt_class typ_tvt_cls;
static rt_class typ_typealias_cls;
static rt_class typ_generic_cls;
static rt_class typ_forwardref_cls;
static int typ_classes_ready;
static int typ_roots_registered;
static rt_val typ_nodefault_val;
static rt_val typ_annotationlib_val;

static void typ_ensure_roots(void)
{
    if (typ_roots_registered) return;
    typ_roots_registered = 1;
    rt_gc_add_root(&typ_nodefault_val, sizeof typ_nodefault_val);
    rt_gc_add_root(&typ_annotationlib_val, sizeof typ_annotationlib_val);
}

static bool typ_typing_attr(const char *attr, rt_val *out)
{
    rt_dict *mods = rt_sys_modules();
    rt_val tmod;
    if (!rt_dict_lookup(mods, cstr_val("typing"), &tmod)) return false;
    rt_val miss;
    memset(&miss, 0, sizeof miss);
    miss = rt_val_dummy();
    rt_val v = rt_val_getattr_default(tmod, rt_name_c(attr), miss);
    if (rt_val_is_dummy(v)) return false;
    *out = v;
    return true;
}

static bool typ_is_none_type(rt_val v)
{
    return rt_val_is_class(v) && rt_val_class_ptr(v) == &rt_type_NoneType;
}

static bool typ_is_typevar(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &typ_typevar_cls;
}

static bool typ_is_paramspec(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &typ_paramspec_cls;
}

static bool typ_is_tvt(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &typ_tvt_cls;
}

static bool typ_is_typealias(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &typ_typealias_cls;
}

static bool typ_is_union(rt_val v)
{
    return rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &rt_type_union;
}

static bool typ_is_genalias(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &rt_type_generic_alias);
}

static bool typ_is_typevar_like(rt_val v)
{
    return typ_is_typevar(v) || typ_is_paramspec(v) || typ_is_tvt(v);
}

static rt_val typ_type_check(rt_val arg, const char *msg)
{
    if (rt_val_is_none(arg)) return rt_val_class(&rt_type_NoneType);
    rt_val tc;
    if (typ_typing_attr("_type_check", &tc)) {
        rt_val a[2] = { arg, cstr_val(msg) };
        return rt_val_call(tc, a, 2);
    }
    return arg;
}

static void typ_format_type_repr(typ_buf *b, rt_val v)
{
    if (typ_is_none_type(v)) {
        typ_put_c(b, "None");
        return;
    }
    if (rt_val_is_class(v) || (rt_val_is_pyobj(v) && rt_pybridge_ops && rt_pybridge_ops->is_type(v))) {
        rt_val qual = rt_val_getattr_default(v, rt_name_c("__qualname__"), rt_val_getattr(v, rt_name_c("__name__")));
        rt_val mod = rt_val_getattr_default(v, rt_name_c("__module__"), rt_val_none());
        if (rt_val_is_str(mod) && !(rt_val_str_ptr(mod)->len == 8 && memcmp(rt_val_str_ptr(mod)->p, "builtins", 8) == 0)) {
            typ_put_str(b, *rt_val_str_ptr(mod));
            typ_put_c(b, ".");
        }
        if (rt_val_is_str(qual)) typ_put_str(b, *rt_val_str_ptr(qual));
        else if (rt_val_is_class(v)) typ_put_c(b, rt_val_class_ptr(v)->name);
        else typ_put_str(b, rt_val_repr(v));
        return;
    }
    if (typ_is_typealias(v)) {
        rt_typealias_obj *ta = (rt_typealias_obj *)rt_val_obj_ptr(v);
        if (rt_val_is_str(ta->module_name) && !(rt_val_str_ptr(ta->module_name)->len == 8 && memcmp(rt_val_str_ptr(ta->module_name)->p, "builtins", 8) == 0)) {
            typ_put_str(b, *rt_val_str_ptr(ta->module_name));
            typ_put_c(b, ".");
        }
        typ_put_str(b, *rt_val_str_ptr(ta->name));
        return;
    }
    if (rt_is_ellipsis(v)) {
        typ_put_c(b, "...");
        return;
    }
    if (rt_val_is_list(v)) {
        typ_put_c(b, "[");
        for (int64_t i = 0; i < rt_val_list_ptr(v)->len; i++) {
            if (i) typ_put_c(b, ", ");
            typ_format_type_repr(b, rt_list_item(rt_val_list_ptr(v), i));
        }
        typ_put_c(b, "]");
        return;
    }
    typ_put_str(b, rt_val_repr(v));
}

/* ---------- parameter collection ---------- */

static void typ_collect_one(rt_val item, rt_list *out)
{
    if (typ_is_typevar_like(item)) {
        for (int64_t i = 0; i < out->len; i++) {
            if (rt_val_is(rt_list_item(out, i), item)) return;
        }
        rt_list_append(out, item);
        return;
    }
    if (rt_val_is_tuple(item)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(item)->len; i++) typ_collect_one(rt_val_tuple_ptr(item)->items[i], out);
        return;
    }
    if (rt_val_is_list(item)) {
        for (int64_t i = 0; i < rt_val_list_ptr(item)->len; i++) typ_collect_one(rt_list_item(rt_val_list_ptr(item), i), out);
        return;
    }
    if (rt_val_is_class(item) || (rt_val_is_pyobj(item) && rt_pybridge_ops && rt_pybridge_ops->is_type(item))) return;
    rt_val miss;
    memset(&miss, 0, sizeof miss);
    miss = rt_val_dummy();
    rt_val params = rt_val_getattr_default(item, rt_name_c("__parameters__"), miss);
    if (rt_val_is_tuple(params)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(params)->len; i++) typ_collect_one(rt_val_tuple_ptr(params)->items[i], out);
    }
}

static rt_val typ_collect_params(rt_val args)
{
    rt_list *out = rt_list_new();
    if (rt_val_is_tuple(args)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) typ_collect_one(rt_val_tuple_ptr(args)->items[i], out);
    } else {
        typ_collect_one(args, out);
    }
    rt_tuple *res = rt_tuple_new(out->len);
    for (int64_t i = 0; i < out->len; i++) res->items[i] = rt_list_item(out, i);
    return rt_val_tuple(res);
}

/* ---------- substitution helper (shared by Union.__getitem__ and GenericAlias.__getitem__) ---------- */

static rt_val typ_subst_rec(rt_val item, rt_tuple *params, rt_tuple *args)
{
    for (int64_t i = 0; i < params->len; i++) {
        if (rt_val_is(item, params->items[i])) {
            rt_val arg = args->items[i];
            rt_val miss;
            memset(&miss, 0, sizeof miss);
            miss = rt_val_dummy();
            rt_val subfn = rt_val_getattr_default(item, rt_name_c("__typing_subst__"), miss);
            if (!rt_val_is_dummy(subfn)) return rt_val_call(subfn, &arg, 1);
            return arg;
        }
    }
    if (rt_val_is_list(item)) {
        rt_list *nl = rt_list_new();
        for (int64_t i = 0; i < rt_val_list_ptr(item)->len; i++) {
            rt_list_append(nl, typ_subst_rec(rt_list_item(rt_val_list_ptr(item), i), params, args));
        }
        return rt_val_list(nl);
    }
    if (rt_val_is_tuple(item)) {
        rt_tuple *nt = rt_tuple_new(rt_val_tuple_ptr(item)->len);
        for (int64_t i = 0; i < rt_val_tuple_ptr(item)->len; i++) {
            nt->items[i] = typ_subst_rec(rt_val_tuple_ptr(item)->items[i], params, args);
        }
        return rt_val_tuple(nt);
    }
    if (rt_val_is_class(item) || (rt_val_is_pyobj(item) && rt_pybridge_ops && rt_pybridge_ops->is_type(item))) return item;
    rt_val miss;
    memset(&miss, 0, sizeof miss);
    miss = rt_val_dummy();
    rt_val subparams = rt_val_getattr_default(item, rt_name_c("__parameters__"), miss);
    if (rt_val_is_tuple(subparams) && rt_val_tuple_ptr(subparams)->len > 0) {
        rt_tuple *sp = rt_val_tuple_ptr(subparams);
        rt_tuple *subargs = rt_tuple_new(sp->len);
        for (int64_t i = 0; i < sp->len; i++) {
            rt_val found = sp->items[i];
            for (int64_t j = 0; j < params->len; j++) {
                if (rt_val_is(sp->items[i], params->items[j])) {
                    found = args->items[j];
                    break;
                }
            }
            subargs->items[i] = found;
        }
        rt_val key = sp->len == 1 ? subargs->items[0] : rt_val_tuple(subargs);
        return rt_val_getitem(item, key);
    }
    return item;
}

static rt_tuple *typ_prepare_subst(rt_val self, rt_tuple *params, rt_val key)
{
    rt_val args_val;
    if (rt_val_is_tuple(key)) {
        args_val = key;
    } else {
        rt_tuple *one = rt_tuple_new(1);
        one->items[0] = key;
        args_val = rt_val_tuple(one);
    }
    rt_val miss;
    memset(&miss, 0, sizeof miss);
    miss = rt_val_dummy();
    for (int64_t i = 0; i < params->len; i++) {
        rt_val prep = rt_val_getattr_default(params->items[i], rt_name_c("__typing_prepare_subst__"), miss);
        if (!rt_val_is_dummy(prep)) {
            rt_val ca[2] = { self, args_val };
            args_val = rt_val_call(prep, ca, 2);
        }
    }
    if (!rt_val_is_tuple(args_val)) {
        rt_tuple *one = rt_tuple_new(1);
        one->items[0] = args_val;
        args_val = rt_val_tuple(one);
    }
    rt_tuple *at = rt_val_tuple_ptr(args_val);
    if (at->len != params->len) {
        rt_str sr = rt_val_repr(self);
        rt_fail_fmt("TypeError", "Too %s arguments for %.*s; actual %lld, expected %lld",
            at->len > params->len ? "many" : "few", (int)sr.len, sr.p ? sr.p : "",
            (long long)at->len, (long long)params->len);
    }
    return at;
}

/* ---------- Union (types.UnionType / typing.Union) ---------- */

static bool typ_union_item_eq(rt_val a, rt_val b)
{
    if (rt_val_is(a, b)) return true;
    rt_val ta = rt_val_type(a);
    rt_val tb = rt_val_type(b);
    if (!rt_val_is(ta, tb)) return false;
    return rt_val_eq(a, b);
}

static bool typ_is_unionable(rt_val v)
{
    if (rt_val_is_none(v) || rt_val_is_class(v)) return true;
    if (rt_val_is_pyobj(v) && rt_pybridge_ops && rt_pybridge_ops->is_unionable(v)) return true;
    if (typ_is_union(v) || typ_is_genalias(v) || typ_is_typevar(v) || typ_is_paramspec(v) || typ_is_typealias(v)) return true;
    if (rt_val_is_obj(v)) {
        rt_val miss;
        memset(&miss, 0, sizeof miss);
        miss = rt_val_dummy();
        rt_val orig = rt_val_getattr_default(v, rt_name_c("__origin__"), miss);
        if (!rt_val_is_dummy(orig)) return true;
        rt_val sub = rt_val_getattr_default(v, rt_name_c("__typing_subst__"), miss);
        if (!rt_val_is_dummy(sub)) return true;
        if (strcmp(rt_val_obj_ptr(v)->cls->name, "ForwardRef") == 0 || strcmp(rt_val_obj_ptr(v)->cls->name, "_SpecialForm") == 0) return true;
    }
    return false;
}

static void typ_union_flatten_add(rt_list *out, rt_val item)
{
    if (rt_val_is_none(item)) item = rt_val_class(&rt_type_NoneType);
    if (typ_is_union(item) || (rt_val_is_pyobj(item) && rt_pybridge_ops && rt_pybridge_ops->is_union(item))) {
        rt_val sub = rt_val_getattr(item, rt_name_c("__args__"));
        if (rt_val_is_tuple(sub)) {
            for (int64_t i = 0; i < rt_val_tuple_ptr(sub)->len; i++) typ_union_flatten_add(out, rt_val_tuple_ptr(sub)->items[i]);
            return;
        }
    }
    for (int64_t i = 0; i < out->len; i++) {
        if (typ_union_item_eq(rt_list_item(out, i), item)) return;
    }
    rt_list_append(out, item);
}

static rt_val typ_make_union(const rt_val *items, int64_t n)
{
    rt_list *flat = rt_list_new();
    for (int64_t i = 0; i < n; i++) typ_union_flatten_add(flat, items[i]);
    if (flat->len == 0) rt_fail("TypeError", "Cannot take a Union of no types.");
    if (flat->len == 1) return rt_list_item(flat, 0);
    rt_tuple *args = rt_tuple_new(flat->len);
    for (int64_t i = 0; i < flat->len; i++) args->items[i] = rt_list_item(flat, i);
    rt_obj *u = rt_obj_new(&rt_type_union, sizeof(rt_obj));
    rt_val uv = rt_val_obj(u);
    rt_raw_setattr(uv, rt_name_c("__args__"), rt_val_tuple(args));
    return uv;
}

static rt_val typ_union_or_op(rt_val a, rt_val b)
{
    if (!typ_is_unionable(a) || !typ_is_unionable(b)) return rt_not_implemented();
    if (rt_val_is_none(a) && rt_val_is_none(b)) return rt_not_implemented();
    rt_val pair[2] = { a, b };
    return typ_make_union(pair, 2);
}

static rt_val typ_union_construct(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "cannot create 'typing.Union' instances");
}

static rt_val typ_union_class_getitem(rt_val *a, int64_t n)
{
    /* classmethod: a[0] = cls, a[1] = params */
    if (n != 2) rt_fail_fmt("TypeError", "__class_getitem__() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    rt_val params = a[1];
    if (rt_val_is_tuple(params)) {
        if (rt_val_tuple_ptr(params)->len == 0) rt_fail("TypeError", "Cannot take a Union of no types.");
        rt_val *checked = rt_alloc((size_t)rt_val_tuple_ptr(params)->len * sizeof(rt_val));
        for (int64_t i = 0; i < rt_val_tuple_ptr(params)->len; i++) {
            checked[i] = typ_type_check(rt_val_tuple_ptr(params)->items[i], "Union[arg, ...]: each arg must be a type.");
        }
        return typ_make_union(checked, rt_val_tuple_ptr(params)->len);
    }
    rt_val one = typ_type_check(params, "Union[arg, ...]: each arg must be a type.");
    return typ_make_union(&one, 1);
}

static rt_val typ_union_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !typ_is_union(a[0])) rt_fail("TypeError", "descriptor '__repr__' requires a 'typing.Union' object");
    rt_val args = rt_val_getattr(a[0], rt_name_c("__args__"));
    typ_buf b = { NULL, 0, 0 };
    if (rt_val_is_tuple(args)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) {
            if (i) typ_put_c(&b, " | ");
            typ_format_type_repr(&b, rt_val_tuple_ptr(args)->items[i]);
        }
    }
    return rt_val_str((rt_str){ b.p ? b.p : "", (int64_t)b.len });
}

static rt_val typ_union_eq(rt_val *a, int64_t n)
{
    if (n != 2 || !typ_is_union(a[0])) return rt_not_implemented();
    if (!typ_is_union(a[1])) return rt_not_implemented();
    rt_val la = rt_val_getattr(a[0], rt_name_c("__args__"));
    rt_val lb = rt_val_getattr(a[1], rt_name_c("__args__"));
    if (!rt_val_is_tuple(la) || !rt_val_is_tuple(lb)) return rt_val_bool(false);
    rt_tuple *ta = rt_val_tuple_ptr(la), *tb = rt_val_tuple_ptr(lb);
    if (ta->len != tb->len) return rt_val_bool(false);
    for (int64_t i = 0; i < ta->len; i++) {
        bool found = false;
        for (int64_t j = 0; j < tb->len; j++) {
            if (typ_union_item_eq(ta->items[i], tb->items[j])) { found = true; break; }
        }
        if (!found) return rt_val_bool(false);
    }
    return rt_val_bool(true);
}

static rt_val typ_union_ne(rt_val *a, int64_t n)
{
    rt_val r = typ_union_eq(a, n);
    if (is_not_impl(r)) return r;
    return rt_val_bool(!rt_val_i48(r));
}

static rt_val typ_union_hash(rt_val *a, int64_t n)
{
    if (n < 1 || !typ_is_union(a[0])) rt_fail("TypeError", "descriptor '__hash__' requires a 'typing.Union' object");
    rt_val args = rt_val_getattr(a[0], rt_name_c("__args__"));
    uint64_t h = 0x554e494f4eULL;
    if (rt_val_is_tuple(args)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) {
            const char *bad = NULL;
            uint64_t eh = (uint64_t)val_hash(rt_val_tuple_ptr(args)->items[i], &bad);
            if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
            h ^= eh;
        }
    }
    return rt_val_int((int64_t)h);
}

static rt_val typ_union_or(rt_val *a, int64_t n)
{
    if (n != 2) return rt_not_implemented();
    return typ_union_or_op(a[0], a[1]);
}

static rt_val typ_union_ror(rt_val *a, int64_t n)
{
    if (n != 2) return rt_not_implemented();
    return typ_union_or_op(a[1], a[0]);
}

static rt_val typ_union_getitem(rt_val *a, int64_t n)
{
    if (n != 2 || !typ_is_union(a[0])) rt_fail("TypeError", "descriptor '__getitem__' requires a 'typing.Union' object");
    rt_val args = rt_val_getattr(a[0], rt_name_c("__args__"));
    rt_val pv = typ_collect_params(args);
    rt_tuple *params = rt_val_tuple_ptr(pv);
    if (params->len == 0) {
        rt_str sr = rt_val_repr(a[0]);
        rt_fail_fmt("TypeError", "%.*s is not a generic class", (int)sr.len, sr.p ? sr.p : "");
    }
    rt_tuple *sub_args = typ_prepare_subst(a[0], params, a[1]);
    rt_tuple *orig = rt_val_tuple_ptr(args);
    rt_val *out = rt_alloc((size_t)orig->len * sizeof(rt_val));
    for (int64_t i = 0; i < orig->len; i++) {
        out[i] = typ_subst_rec(orig->items[i], params, sub_args);
    }
    return typ_make_union(out, orig->len);
}

static rt_val typ_union_mro_entries(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Cannot subclass typing.Union");
}

static rt_val typ_union_get_origin(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return rt_val_class(&rt_type_union);
}

static rt_val typ_union_get_params(rt_val *a, int64_t n)
{
    if (n < 1 || !typ_is_union(a[0])) rt_fail("TypeError", "descriptor '__parameters__' requires a 'typing.Union' object");
    return typ_collect_params(rt_val_getattr(a[0], rt_name_c("__args__")));
}

/* ---------- GenericAlias hook ---------- */

static rt_val typ_ga_getitem(rt_val self, rt_val key)
{
    rt_val args = rt_val_getattr(self, rt_name_c("__args__"));
    rt_val pv = rt_val_getattr(self, rt_name_c("__parameters__"));
    if (!rt_val_is_tuple(pv) || rt_val_tuple_ptr(pv)->len == 0) {
        rt_str sr = rt_val_repr(self);
        rt_fail_fmt("TypeError", "%.*s is not a generic class", (int)sr.len, sr.p ? sr.p : "");
    }
    rt_tuple *params = rt_val_tuple_ptr(pv);
    rt_tuple *sub_args = typ_prepare_subst(self, params, key);
    rt_tuple *orig = rt_val_tuple_ptr(args);
    rt_list *new_args = rt_list_new();
    for (int64_t i = 0; i < orig->len; i++) {
        rt_val item = orig->items[i];
        rt_val miss;
        memset(&miss, 0, sizeof miss);
        miss = rt_val_dummy();
        rt_val is_unp = rt_val_getattr_default(item, rt_name_c("__typing_is_unpacked_typevartuple__"), miss);
        if (rt_val_is_bool(is_unp) && rt_val_i48(is_unp)) {
            rt_val inner_args = rt_val_getattr(item, rt_name_c("__args__"));
            if (rt_val_is_tuple(inner_args) && rt_val_tuple_ptr(inner_args)->len == 1) {
                rt_val tvt = rt_val_tuple_ptr(inner_args)->items[0];
                for (int64_t j = 0; j < params->len; j++) {
                    if (rt_val_is(tvt, params->items[j])) {
                        rt_val sub = sub_args->items[j];
                        if (rt_val_is_tuple(sub)) {
                            for (int64_t k = 0; k < rt_val_tuple_ptr(sub)->len; k++) rt_list_append(new_args, rt_val_tuple_ptr(sub)->items[k]);
                        } else {
                            rt_list_append(new_args, sub);
                        }
                        break;
                    }
                }
                continue;
            }
        }
        rt_list_append(new_args, typ_subst_rec(item, params, sub_args));
    }
    rt_tuple *nt = rt_tuple_new(new_args->len);
    for (int64_t i = 0; i < new_args->len; i++) nt->items[i] = rt_list_item(new_args, i);
    rt_val origin = rt_val_getattr(self, rt_name_c("__origin__"));
    rt_val call_args[2] = { origin, rt_val_tuple(nt) };
    return rt_val_call(rt_val_class(rt_val_obj_ptr(self)->cls), call_args, 2);
}

static const rt_typing_ops_t typ_ops_table = {
    .union_make = typ_union_or_op,
    .ga_collect_params = typ_collect_params,
    .ga_getitem = typ_ga_getitem,
};

/* ---------- _idfunc & NoDefault ---------- */

static rt_val typ_idfunc(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "_idfunc() takes exactly one argument (%lld given)", (long long)n);
    return a[0];
}

static rt_val typ_nodefault_construct(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "NoDefaultType takes no arguments");
    return typ_nodefault_val;
}

static rt_val typ_nodefault_repr(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return cstr_val("typing.NoDefault");
}

static rt_val typ_nodefault_reduce(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return cstr_val("NoDefault");
}

/* ---------- TypeVar ---------- */

static rt_typevar_obj *tv_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !typ_is_typevar(a[0]))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'typing.TypeVar' object", meth);
    return (rt_typevar_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val tv_init(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=name, a[2]=bound, a[3]=covariant, a[4]=contravariant, a[5]=infer_variance, a[6]=default, a[7]=*constraints */
    (void)n;
    rt_typevar_obj *tv = tv_self(a, 1, "__init__");
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "TypeVar() argument 'name' must be str, not %s", tag_name(a[1]));
    rt_val bound = rt_val_is_dummy(a[2]) ? rt_val_none() : a[2];
    int cov = rt_val_is_dummy(a[3]) ? 0 : (rt_val_truthy(a[3]) ? 1 : 0);
    int contra = rt_val_is_dummy(a[4]) ? 0 : (rt_val_truthy(a[4]) ? 1 : 0);
    int infer = rt_val_is_dummy(a[5]) ? 0 : (rt_val_truthy(a[5]) ? 1 : 0);
    int has_def = !rt_val_is_dummy(a[6]) && !rt_val_is(a[6], typ_nodefault_val);
    rt_val defval = has_def ? typ_type_check(a[6], "Default must be a type.") : typ_nodefault_val;
    rt_tuple *ct = rt_val_is_tuple(a[7]) ? rt_val_tuple_ptr(a[7]) : rt_tuple_empty();

    if (cov && contra) rt_fail("ValueError", "Bivariant types are not supported.");
    if (infer && (cov || contra)) rt_fail("ValueError", "Variance cannot be specified with infer_variance");
    if (ct->len == 1) rt_fail("TypeError", "A single constraint is not allowed");
    if (ct->len > 0 && !rt_val_is_none(bound)) rt_fail("TypeError", "Constraints cannot be combined with bound=");

    if (!rt_val_is_none(bound)) bound = typ_type_check(bound, "Bound must be a type.");
    rt_tuple *checked_ct = rt_tuple_new(ct->len);
    for (int64_t i = 0; i < ct->len; i++) {
        checked_ct->items[i] = typ_type_check(ct->items[i], "TypeVar(name, constraint, ...): constraints must be types.");
    }

    tv->name = a[1];
    tv->bound = bound;
    tv->constraints = rt_val_tuple(checked_ct);
    tv->default_val = defval;
    tv->covariant = cov;
    tv->contravariant = contra;
    tv->infer_variance = infer;
    tv->has_default = has_def;

    rt_raw_setattr(a[0], rt_name_c("__name__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__bound__"), bound);
    rt_raw_setattr(a[0], rt_name_c("__constraints__"), tv->constraints);
    rt_raw_setattr(a[0], rt_name_c("__covariant__"), rt_val_bool(cov != 0));
    rt_raw_setattr(a[0], rt_name_c("__contravariant__"), rt_val_bool(contra != 0));
    rt_raw_setattr(a[0], rt_name_c("__infer_variance__"), rt_val_bool(infer != 0));
    rt_raw_setattr(a[0], rt_name_c("__default__"), defval);
    rt_raw_setattr(a[0], rt_name_c("evaluate_bound"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("evaluate_constraints"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("evaluate_default"), rt_val_none());
    return rt_val_none();
}

static rt_val tv_repr(rt_val *a, int64_t n)
{
    rt_typevar_obj *tv = tv_self(a, n, "__repr__");
    char prefix = tv->covariant ? '+' : tv->contravariant ? '-' : '~';
    typ_buf b = { NULL, 0, 0 };
    typ_put(&b, &prefix, 1);
    typ_put_str(&b, *rt_val_str_ptr(tv->name));
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val tv_has_default(rt_val *a, int64_t n)
{
    rt_typevar_obj *tv = tv_self(a, n, "has_default");
    if (n != 1) rt_fail_fmt("TypeError", "has_default() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(tv->has_default != 0);
}

static rt_val tv_reduce(rt_val *a, int64_t n)
{
    rt_typevar_obj *tv = tv_self(a, n, "__reduce__");
    return tv->name;
}

static rt_val tv_mro_entries(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Cannot subclass an instance of TypeVar");
}

static rt_val tv_typing_subst(rt_val *a, int64_t n)
{
    (void)tv_self(a, n, "__typing_subst__");
    if (n != 2) rt_fail("TypeError", "__typing_subst__() takes exactly one argument");
    return typ_type_check(a[1], "Expected a type.");
}

static rt_val tv_typing_prepare_subst(rt_val *a, int64_t n)
{
    rt_typevar_obj *tv = tv_self(a, n, "__typing_prepare_subst__");
    if (n != 3) rt_fail("TypeError", "__typing_prepare_subst__() takes exactly 2 arguments");
    rt_val alias = a[1], args = a[2];
    if (!rt_val_is_tuple(args)) return args;
    rt_val params = rt_val_getattr(alias, rt_name_c("__parameters__"));
    if (!rt_val_is_tuple(params)) return args;
    int64_t idx = -1;
    for (int64_t i = 0; i < rt_val_tuple_ptr(params)->len; i++) {
        if (rt_val_is(rt_val_tuple_ptr(params)->items[i], a[0])) { idx = i; break; }
    }
    if (idx >= 0 && rt_val_tuple_ptr(args)->len <= idx && tv->has_default) {
        rt_tuple *nt = rt_tuple_new(rt_val_tuple_ptr(args)->len + 1);
        for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) nt->items[i] = rt_val_tuple_ptr(args)->items[i];
        nt->items[rt_val_tuple_ptr(args)->len] = tv->default_val;
        return rt_val_tuple(nt);
    }
    return args;
}

/* ---------- ParamSpec, ParamSpecArgs, ParamSpecKwargs ---------- */

static rt_ps_attr_obj *psa_self(rt_val *a, int64_t n, rt_class *cls, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != cls)
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'typing.%s' object", meth, cls->name);
    return (rt_ps_attr_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val psargs_init(rt_val *a, int64_t n)
{
    rt_ps_attr_obj *o = psa_self(a, n, &typ_psargs_cls, "__init__");
    if (n != 2) rt_fail("TypeError", "ParamSpecArgs() takes exactly 1 argument");
    o->origin = a[1];
    rt_raw_setattr(a[0], rt_name_c("__origin__"), a[1]);
    return rt_val_none();
}

static rt_val pskwargs_init(rt_val *a, int64_t n)
{
    rt_ps_attr_obj *o = psa_self(a, n, &typ_pskwargs_cls, "__init__");
    if (n != 2) rt_fail("TypeError", "ParamSpecKwargs() takes exactly 1 argument");
    o->origin = a[1];
    rt_raw_setattr(a[0], rt_name_c("__origin__"), a[1]);
    return rt_val_none();
}

static rt_val psargs_repr(rt_val *a, int64_t n)
{
    rt_ps_attr_obj *o = psa_self(a, n, &typ_psargs_cls, "__repr__");
    rt_val nm = rt_val_getattr(o->origin, rt_name_c("__name__"));
    typ_buf b = { NULL, 0, 0 };
    if (rt_val_is_str(nm)) typ_put_str(&b, *rt_val_str_ptr(nm));
    typ_put_c(&b, ".args");
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val pskwargs_repr(rt_val *a, int64_t n)
{
    rt_ps_attr_obj *o = psa_self(a, n, &typ_pskwargs_cls, "__repr__");
    rt_val nm = rt_val_getattr(o->origin, rt_name_c("__name__"));
    typ_buf b = { NULL, 0, 0 };
    if (rt_val_is_str(nm)) typ_put_str(&b, *rt_val_str_ptr(nm));
    typ_put_c(&b, ".kwargs");
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val psattr_eq(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || !rt_val_is_obj(a[1])) return rt_not_implemented();
    if (rt_val_obj_ptr(a[0])->cls != rt_val_obj_ptr(a[1])->cls) return rt_not_implemented();
    rt_ps_attr_obj *x = (rt_ps_attr_obj *)rt_val_obj_ptr(a[0]);
    rt_ps_attr_obj *y = (rt_ps_attr_obj *)rt_val_obj_ptr(a[1]);
    return rt_val_bool(rt_val_eq(x->origin, y->origin));
}

static rt_val psattr_ne(rt_val *a, int64_t n)
{
    rt_val r = psattr_eq(a, n);
    if (is_not_impl(r)) return r;
    return rt_val_bool(!rt_val_i48(r));
}

static rt_val psattr_mro_entries(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Cannot subclass an instance of ParamSpecArgs or ParamSpecKwargs");
}

static rt_paramspec_obj *ps_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !typ_is_paramspec(a[0]))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'typing.ParamSpec' object", meth);
    return (rt_paramspec_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val ps_init(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=name, a[2]=bound, a[3]=covariant, a[4]=contravariant, a[5]=infer_variance, a[6]=default */
    (void)n;
    rt_paramspec_obj *ps = ps_self(a, 1, "__init__");
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "ParamSpec() argument 'name' must be str, not %s", tag_name(a[1]));
    rt_val bound = rt_val_is_dummy(a[2]) ? rt_val_none() : a[2];
    int cov = rt_val_is_dummy(a[3]) ? 0 : (rt_val_truthy(a[3]) ? 1 : 0);
    int contra = rt_val_is_dummy(a[4]) ? 0 : (rt_val_truthy(a[4]) ? 1 : 0);
    int infer = rt_val_is_dummy(a[5]) ? 0 : (rt_val_truthy(a[5]) ? 1 : 0);
    int has_def = !rt_val_is_dummy(a[6]) && !rt_val_is(a[6], typ_nodefault_val);
    rt_val defval = has_def ? a[6] : typ_nodefault_val;
    if (cov && contra) rt_fail("ValueError", "Bivariant types are not supported.");
    if (infer && (cov || contra)) rt_fail("ValueError", "Variance cannot be specified with infer_variance");
    if (!rt_val_is_none(bound)) bound = typ_type_check(bound, "Bound must be a type.");

    ps->name = a[1];
    ps->bound = bound;
    ps->default_val = defval;
    ps->covariant = cov;
    ps->contravariant = contra;
    ps->infer_variance = infer;
    ps->has_default = has_def;

    rt_raw_setattr(a[0], rt_name_c("__name__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__bound__"), bound);
    rt_raw_setattr(a[0], rt_name_c("__covariant__"), rt_val_bool(cov != 0));
    rt_raw_setattr(a[0], rt_name_c("__contravariant__"), rt_val_bool(contra != 0));
    rt_raw_setattr(a[0], rt_name_c("__infer_variance__"), rt_val_bool(infer != 0));
    rt_raw_setattr(a[0], rt_name_c("__default__"), defval);
    rt_raw_setattr(a[0], rt_name_c("evaluate_default"), rt_val_none());
    return rt_val_none();
}

static rt_val ps_repr(rt_val *a, int64_t n)
{
    rt_paramspec_obj *ps = ps_self(a, n, "__repr__");
    char prefix = ps->covariant ? '+' : ps->contravariant ? '-' : '~';
    typ_buf b = { NULL, 0, 0 };
    typ_put(&b, &prefix, 1);
    typ_put_str(&b, *rt_val_str_ptr(ps->name));
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val ps_has_default(rt_val *a, int64_t n)
{
    rt_paramspec_obj *ps = ps_self(a, n, "has_default");
    if (n != 1) rt_fail_fmt("TypeError", "has_default() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(ps->has_default != 0);
}

static rt_val ps_get_args(rt_val *a, int64_t n)
{
    (void)ps_self(a, n, "args");
    rt_ps_attr_obj *o = (rt_ps_attr_obj *)rt_obj_new(&typ_psargs_cls, sizeof(rt_ps_attr_obj));
    o->origin = a[0];
    rt_val ov = rt_val_obj(&o->hdr);
    rt_raw_setattr(ov, rt_name_c("__origin__"), a[0]);
    return ov;
}

static rt_val ps_get_kwargs(rt_val *a, int64_t n)
{
    (void)ps_self(a, n, "kwargs");
    rt_ps_attr_obj *o = (rt_ps_attr_obj *)rt_obj_new(&typ_pskwargs_cls, sizeof(rt_ps_attr_obj));
    o->origin = a[0];
    rt_val ov = rt_val_obj(&o->hdr);
    rt_raw_setattr(ov, rt_name_c("__origin__"), a[0]);
    return ov;
}

static rt_val ps_reduce(rt_val *a, int64_t n)
{
    rt_paramspec_obj *ps = ps_self(a, n, "__reduce__");
    return ps->name;
}

static rt_val ps_mro_entries(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Cannot subclass an instance of ParamSpec");
}

static rt_val ps_typing_subst(rt_val *a, int64_t n)
{
    (void)ps_self(a, n, "__typing_subst__");
    if (n != 2) rt_fail("TypeError", "__typing_subst__() takes exactly one argument");
    rt_val arg = a[1];
    if (rt_is_ellipsis(arg) || typ_is_paramspec(arg)) return arg;
    if (rt_val_is_obj(arg) && strcmp(rt_val_obj_ptr(arg)->cls->name, "_ConcatenateGenericAlias") == 0) return arg;
    if (rt_val_is_list(arg)) {
        rt_tuple *nt = rt_tuple_new(rt_val_list_ptr(arg)->len);
        for (int64_t i = 0; i < rt_val_list_ptr(arg)->len; i++) {
            nt->items[i] = typ_type_check(rt_list_item(rt_val_list_ptr(arg), i), "Expected a type.");
        }
        return rt_val_tuple(nt);
    }
    if (rt_val_is_tuple(arg)) {
        rt_tuple *nt = rt_tuple_new(rt_val_tuple_ptr(arg)->len);
        for (int64_t i = 0; i < rt_val_tuple_ptr(arg)->len; i++) {
            nt->items[i] = typ_type_check(rt_val_tuple_ptr(arg)->items[i], "Expected a type.");
        }
        return rt_val_tuple(nt);
    }
    rt_fail("TypeError", "Expected a list of types, an ellipsis, ParamSpec, or Concatenate.");
}

static rt_val ps_typing_prepare_subst(rt_val *a, int64_t n)
{
    rt_paramspec_obj *ps = ps_self(a, n, "__typing_prepare_subst__");
    if (n != 3) rt_fail("TypeError", "__typing_prepare_subst__() takes exactly 2 arguments");
    rt_val alias = a[1], args = a[2];
    rt_val params = rt_val_getattr(alias, rt_name_c("__parameters__"));
    if (!rt_val_is_tuple(params) || !rt_val_is_tuple(args)) return args;
    int64_t i = -1;
    for (int64_t k = 0; k < rt_val_tuple_ptr(params)->len; k++) {
        if (rt_val_is(rt_val_tuple_ptr(params)->items[k], a[0])) { i = k; break; }
    }
    if (i < 0) return args;
    if (rt_val_tuple_ptr(params)->len == 1 && rt_val_tuple_ptr(args)->len == 0 && ps->has_default) {
        rt_tuple *nt = rt_tuple_new(1);
        nt->items[0] = ps->default_val;
        return rt_val_tuple(nt);
    }
    if (rt_val_tuple_ptr(params)->len == 1 && !(rt_val_tuple_ptr(args)->len == 1 && (rt_val_is_list(rt_val_tuple_ptr(args)->items[0]) || rt_val_is_tuple(rt_val_tuple_ptr(args)->items[0]) ||
            rt_is_ellipsis(rt_val_tuple_ptr(args)->items[0]) || typ_is_paramspec(rt_val_tuple_ptr(args)->items[0]) ||
            (rt_val_is_obj(rt_val_tuple_ptr(args)->items[0]) && strcmp(rt_val_obj_ptr(rt_val_tuple_ptr(args)->items[0])->cls->name, "_ConcatenateGenericAlias") == 0)))) {
        rt_tuple *wrap = rt_tuple_new(1);
        wrap->items[0] = args;
        return rt_val_tuple(wrap);
    }
    if (rt_val_tuple_ptr(args)->len <= i && ps->has_default) {
        rt_tuple *nt = rt_tuple_new(rt_val_tuple_ptr(args)->len + 1);
        for (int64_t k = 0; k < rt_val_tuple_ptr(args)->len; k++) nt->items[k] = rt_val_tuple_ptr(args)->items[k];
        nt->items[rt_val_tuple_ptr(args)->len] = ps->default_val;
        return rt_val_tuple(nt);
    }
    return args;
}

/* ---------- TypeVarTuple ---------- */

static rt_tvt_obj *tvt_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !typ_is_tvt(a[0]))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'typing.TypeVarTuple' object", meth);
    return (rt_tvt_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val tvt_init(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=name, a[2]=default */
    (void)n;
    rt_tvt_obj *tvt = tvt_self(a, 1, "__init__");
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "TypeVarTuple() argument 'name' must be str, not %s", tag_name(a[1]));
    int has_def = !rt_val_is_dummy(a[2]) && !rt_val_is(a[2], typ_nodefault_val);
    rt_val defval = has_def ? a[2] : typ_nodefault_val;

    tvt->name = a[1];
    tvt->default_val = defval;
    tvt->has_default = has_def;

    rt_raw_setattr(a[0], rt_name_c("__name__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__default__"), defval);
    rt_raw_setattr(a[0], rt_name_c("__bound__"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("__covariant__"), rt_val_bool(false));
    rt_raw_setattr(a[0], rt_name_c("__contravariant__"), rt_val_bool(false));
    rt_raw_setattr(a[0], rt_name_c("__infer_variance__"), rt_val_bool(false));
    rt_raw_setattr(a[0], rt_name_c("evaluate_default"), rt_val_none());
    return rt_val_none();
}

static rt_val tvt_repr(rt_val *a, int64_t n)
{
    rt_tvt_obj *tvt = tvt_self(a, n, "__repr__");
    typ_buf b = { NULL, 0, 0 };
    typ_put_c(&b, "~");
    typ_put_str(&b, *rt_val_str_ptr(tvt->name));
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val tvt_has_default(rt_val *a, int64_t n)
{
    rt_tvt_obj *tvt = tvt_self(a, n, "has_default");
    if (n != 1) rt_fail_fmt("TypeError", "has_default() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(tvt->has_default != 0);
}

static rt_val tvt_iter(rt_val *a, int64_t n)
{
    (void)tvt_self(a, n, "__iter__");
    rt_val unpack_form;
    if (!typ_typing_attr("Unpack", &unpack_form))
        rt_fail("RuntimeError", "typing.Unpack is not available");
    rt_val unpacked = rt_val_getitem(unpack_form, a[0]);
    rt_list *lst = rt_list_new();
    rt_list_append(lst, unpacked);
    return rt_iter_builtin(rt_val_list(lst), 0, rt_val_none());
}

static rt_val tvt_reduce(rt_val *a, int64_t n)
{
    rt_tvt_obj *tvt = tvt_self(a, n, "__reduce__");
    return tvt->name;
}

static rt_val tvt_mro_entries(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Cannot subclass an instance of TypeVarTuple");
}

static rt_val tvt_typing_subst(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "Substitution of bare TypeVarTuple is not supported");
}

static rt_val tvt_typing_prepare_subst(rt_val *a, int64_t n)
{
    rt_tvt_obj *tvt = tvt_self(a, n, "__typing_prepare_subst__");
    if (n != 3) rt_fail("TypeError", "__typing_prepare_subst__() takes exactly 2 arguments");
    rt_val alias = a[1], args = a[2];
    rt_val params = rt_val_getattr(alias, rt_name_c("__parameters__"));
    if (!rt_val_is_tuple(params) || !rt_val_is_tuple(args)) return args;
    int64_t idx = -1;
    for (int64_t i = 0; i < rt_val_tuple_ptr(params)->len; i++) {
        if (rt_val_is(rt_val_tuple_ptr(params)->items[i], a[0])) { idx = i; break; }
    }
    if (idx < 0) return args;
    int64_t nparams = rt_val_tuple_ptr(params)->len;
    int64_t nargs = rt_val_tuple_ptr(args)->len;
    int64_t after = nparams - idx - 1;
    if (nargs < nparams - 1) {
        if (tvt->has_default && nargs == idx) {
            rt_tuple *nt = rt_tuple_new(nargs + 1);
            for (int64_t i = 0; i < nargs; i++) nt->items[i] = rt_val_tuple_ptr(args)->items[i];
            rt_tuple *dslice = rt_tuple_new(1);
            dslice->items[0] = tvt->default_val;
            nt->items[nargs] = rt_val_tuple(dslice);
            return rt_val_tuple(nt);
        }
        return args;
    }
    int64_t take = nargs - (nparams - 1);
    rt_tuple *slice = rt_tuple_new(take);
    for (int64_t i = 0; i < take; i++) slice->items[i] = rt_val_tuple_ptr(args)->items[idx + i];
    rt_tuple *nt = rt_tuple_new(nparams);
    for (int64_t i = 0; i < idx; i++) nt->items[i] = rt_val_tuple_ptr(args)->items[i];
    nt->items[idx] = rt_val_tuple(slice);
    for (int64_t i = 0; i < after; i++) nt->items[idx + 1 + i] = rt_val_tuple_ptr(args)->items[idx + take + i];
    return rt_val_tuple(nt);
}

/* ---------- TypeAliasType ---------- */

static rt_typealias_obj *ta_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !typ_is_typealias(a[0]))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'typing.TypeAliasType' object", meth);
    return (rt_typealias_obj *)rt_val_obj_ptr(a[0]);
}

static rt_val ta_init(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=name, a[2]=value, a[3]=type_params */
    (void)n;
    rt_typealias_obj *ta = ta_self(a, 1, "__init__");
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "TypeAliasType() argument 'name' must be str, not %s", tag_name(a[1]));
    rt_val tp = rt_val_is_dummy(a[3]) ? rt_val_tuple(rt_tuple_empty()) : a[3];
    if (!rt_val_is_tuple(tp)) rt_fail("TypeError", "type_params must be a tuple");

    ta->name = a[1];
    ta->value = a[2];
    ta->type_params = tp;
    ta->module_name = cstr_val("__main__");

    rt_raw_setattr(a[0], rt_name_c("__name__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__qualname__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__value__"), a[2]);
    rt_raw_setattr(a[0], rt_name_c("__type_params__"), tp);
    rt_raw_setattr(a[0], rt_name_c("__parameters__"), typ_collect_params(tp));
    rt_raw_setattr(a[0], rt_name_c("__module__"), ta->module_name);
    rt_raw_setattr(a[0], rt_name_c("evaluate_value"), rt_val_none());
    return rt_val_none();
}

static rt_val ta_repr(rt_val *a, int64_t n)
{
    rt_typealias_obj *ta = ta_self(a, n, "__repr__");
    return ta->name;
}

static rt_val ta_reduce(rt_val *a, int64_t n)
{
    rt_typealias_obj *ta = ta_self(a, n, "__reduce__");
    return ta->name;
}

static rt_val ta_getitem(rt_val *a, int64_t n)
{
    rt_typealias_obj *ta = ta_self(a, n, "__getitem__");
    if (n != 2) rt_fail("TypeError", "__getitem__() takes exactly one argument");
    if (!rt_val_is_tuple(ta->type_params) || rt_val_tuple_ptr(ta->type_params)->len == 0)
        rt_fail("TypeError", "Only generic type aliases are subscriptable");
    rt_val call_args[2] = { a[0], a[1] };
    return rt_val_call(rt_val_class(&rt_type_generic_alias), call_args, 2);
}

static rt_val ta_iter(rt_val *a, int64_t n)
{
    (void)ta_self(a, n, "__iter__");
    rt_val unpack_form;
    if (!typ_typing_attr("Unpack", &unpack_form))
        rt_fail("RuntimeError", "typing.Unpack is not available");
    rt_val unpacked = rt_val_getitem(unpack_form, a[0]);
    rt_list *lst = rt_list_new();
    rt_list_append(lst, unpacked);
    return rt_iter_builtin(rt_val_list(lst), 0, rt_val_none());
}

/* ---------- Generic ---------- */

static rt_val typ_generic_class_getitem(rt_val *a, int64_t n)
{
    /* classmethod: a[0]=cls, a[1]=params */
    if (n != 2) rt_fail_fmt("TypeError", "__class_getitem__() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    rt_val fn;
    if (!typ_typing_attr("_generic_class_getitem", &fn))
        rt_fail("RuntimeError", "typing._generic_class_getitem is not available");
    return rt_val_call(fn, a, 2);
}

static rt_val typ_generic_init_subclass(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=cls, a[1]=*args tuple, a[2]=**kwargs dict */
    (void)n;
    rt_val fn;
    if (!typ_typing_attr("_generic_init_subclass", &fn))
        rt_fail("RuntimeError", "typing._generic_init_subclass is not available");
    rt_tuple *pos = rt_val_is_tuple(a[1]) ? rt_val_tuple_ptr(a[1]) : rt_tuple_empty();
    rt_val *buf = rt_alloc((size_t)(pos->len + 1) * sizeof(rt_val));
    buf[0] = a[0];
    for (int64_t i = 0; i < pos->len; i++) buf[i + 1] = pos->items[i];
    if (rt_val_is_dict(a[2]) && rt_val_dict_ptr(a[2])->len > 0) {
        rt_dict *kd = rt_val_dict_ptr(a[2]);
        const char **kn = rt_alloc((size_t)kd->len * sizeof(char *));
        rt_val *kv = rt_alloc((size_t)kd->len * sizeof(rt_val));
        int64_t nkw = 0;
        for (int64_t i = 0; i < kd->nent; i++) {
            if (rt_val_is_dummy(kd->ent[i].key)) continue;
            kn[nkw] = rt_val_is_str(kd->ent[i].key) ? rt_name_intern(*rt_val_str_ptr(kd->ent[i].key))->s.p : "";
            kv[nkw] = kd->ent[i].value;
            nkw++;
        }
        return rt_call_kw(fn, buf, pos->len + 1, kn, kv, nkw);
    }
    return rt_val_call(fn, buf, pos->len + 1);
}

/* ---------- _getattr_static and _annotationlib helpers for Lib/typing.py ---------- */

static rt_val typ_getattr_static(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "getattr_static() takes 2 or 3 arguments (%lld given)", (long long)n);
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "attribute name must be string, not '%s'", tag_name(a[1]));
    const rt_name *nm = rt_name_intern(*rt_val_str_ptr(a[1]));
    rt_val out;
    bool bind = false;
    if (rt_val_is_class(a[0])) {
        if (class_find(rt_val_class_ptr(a[0]), nm, &out)) return out;
    } else if (rt_val_is_obj(a[0])) {
        if (obj_find(a[0], nm, &out, &bind)) return out;
    } else {
        rt_val tc = rt_val_type(a[0]);
        if (rt_val_is_class(tc) && class_find(rt_val_class_ptr(tc), nm, &out)) return out;
    }
    if (n == 3) return a[2];
    rt_fail_fmt("AttributeError", "%s", nm->s.p);
}

static rt_val typ_ann_type_repr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "type_repr() takes exactly one argument (%lld given)", (long long)n);
    rt_val v = a[0];
    if (rt_val_is_class(v) || rt_val_is_func(v) || (rt_val_is_pyobj(v) && rt_pybridge_ops && rt_pybridge_ops->is_type(v))) {
        rt_val qual = rt_val_getattr_default(v, rt_name_c("__qualname__"), rt_val_getattr_default(v, rt_name_c("__name__"), cstr_val("?")));
        rt_val mod = rt_val_getattr_default(v, rt_name_c("__module__"), rt_val_none());
        if (rt_val_is_none(mod) || (rt_val_is_str(mod) && rt_val_str_ptr(mod)->len == 8 && memcmp(rt_val_str_ptr(mod)->p, "builtins", 8) == 0)) {
            return qual;
        }
        if (rt_val_is_str(mod) && rt_val_is_str(qual)) {
            typ_buf b = { NULL, 0, 0 };
            typ_put_str(&b, *rt_val_str_ptr(mod));
            typ_put_c(&b, ".");
            typ_put_str(&b, *rt_val_str_ptr(qual));
            return rt_val_str((rt_str){ b.p, (int64_t)b.len });
        }
        return qual;
    }
    if (rt_is_ellipsis(v)) return cstr_val("...");
    return rt_val_str(rt_val_repr(v));
}

static rt_val typ_ann_to_string(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_dict(a[0])) rt_fail("TypeError", "annotations_to_string() expects a dict");
    rt_dict *src = rt_val_dict_ptr(a[0]);
    rt_dict *dst = rt_dict_new();
    for (int64_t i = 0; i < src->nent; i++) {
        if (rt_val_is_dummy(src->ent[i].key)) continue;
        rt_val v = src->ent[i].value;
        if (!rt_val_is_str(v)) {
            rt_val arg = v;
            v = typ_ann_type_repr(&arg, 1);
        }
        rt_dict_set(dst, src->ent[i].key, v);
    }
    return rt_val_dict(dst);
}

static rt_val typ_ann_get_from_ns(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "get_annotate_from_class_namespace() takes 1 argument");
    if (rt_val_is_dict(a[0])) {
        rt_val v;
        if (rt_dict_lookup(rt_val_dict_ptr(a[0]), cstr_val("__annotate__"), &v)) return v;
        if (rt_dict_lookup(rt_val_dict_ptr(a[0]), cstr_val("__annotate_func__"), &v)) return v;
    }
    return rt_val_none();
}

static rt_val typ_ann_call_annotate(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=annotate, a[1]=format, a[2]=owner, a[3]=_is_evaluate */
    (void)n;
    rt_val fmt = a[1];
    return rt_val_call(a[0], &fmt, 1);
}

static rt_val typ_ann_get_annotations(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=obj, a[1]=globals, a[2]=locals, a[3]=eval_str, a[4]=format */
    (void)n;
    rt_val obj = a[0];
    int64_t fmt = (rt_val_is_int(a[4]) || rt_val_is_bool(a[4])) ? rt_val_i48(a[4]) : 1;
    rt_val miss;
    memset(&miss, 0, sizeof miss);
    miss = rt_val_dummy();
    rt_val ann = miss;
    rt_val afn = rt_val_getattr_default(obj, rt_name_c("__annotate__"), miss);
    if (!rt_val_is_dummy(afn) && !rt_val_is_none(afn)) {
        rt_val fv = rt_val_int(fmt);
        ann = rt_val_call(afn, &fv, 1);
    } else {
        ann = rt_val_getattr_default(obj, rt_name_c("__annotations__"), miss);
    }
    if (!rt_val_is_dict(ann)) return rt_val_dict(rt_dict_new());
    if (fmt == 4) return typ_ann_to_string(&ann, 1);
    rt_dict *copy = rt_dict_new();
    for (int64_t i = 0; i < rt_val_dict_ptr(ann)->nent; i++) {
        if (!rt_val_is_dummy(rt_val_dict_ptr(ann)->ent[i].key)) rt_dict_set(copy, rt_val_dict_ptr(ann)->ent[i].key, rt_val_dict_ptr(ann)->ent[i].value);
    }
    return rt_val_dict(copy);
}

static rt_val typ_fref_init(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=arg, a[2]=module, a[3]=owner, a[4]=is_argument, a[5]=is_class */
    (void)n;
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "Forward reference must be a string -- got %s", tag_name(a[1]));
    rt_val mod = rt_val_is_dummy(a[2]) ? rt_val_none() : a[2];
    rt_val owner = rt_val_is_dummy(a[3]) ? rt_val_none() : a[3];
    rt_val is_arg = rt_val_is_dummy(a[4]) ? rt_val_bool(true) : rt_val_bool(rt_val_truthy(a[4]));
    rt_val is_cls = rt_val_is_dummy(a[5]) ? rt_val_bool(false) : rt_val_bool(rt_val_truthy(a[5]));
    rt_raw_setattr(a[0], rt_name_c("__arg__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__forward_arg__"), a[1]);
    rt_raw_setattr(a[0], rt_name_c("__forward_module__"), mod);
    rt_raw_setattr(a[0], rt_name_c("__owner__"), owner);
    rt_raw_setattr(a[0], rt_name_c("__forward_is_argument__"), is_arg);
    rt_raw_setattr(a[0], rt_name_c("__forward_is_class__"), is_cls);
    rt_raw_setattr(a[0], rt_name_c("__forward_evaluated__"), rt_val_bool(false));
    rt_raw_setattr(a[0], rt_name_c("__forward_value__"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("__code__"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("__globals__"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("__cell__"), rt_val_none());
    rt_raw_setattr(a[0], rt_name_c("__extra_names__"), rt_val_none());
    return rt_val_none();
}

static rt_val typ_fref_code(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor '__forward_code__' requires a 'ForwardRef' object");
    rt_val cached = rt_val_getattr_default(a[0], rt_name_c("__code__"), rt_val_none());
    if (!rt_val_is_none(cached)) return cached;
    rt_val arg = rt_val_getattr(a[0], rt_name_c("__forward_arg__"));
    rt_val fcode = rt_val_none();
    if (rt_compile_val_hook) {
        rt_try t;
        rt_try_push(&t);
        if (RT_SETJMP(t.jb) == 0) {
            rt_val cargs[3] = { arg, sys_cstr("<string>"), sys_cstr("eval") };
            fcode = rt_val_call(rt_compile_val_hook(), cargs, 3);
            rt_try_pop(&t);
        } else {
            rt_val exc = rt_try_caught(&t);
            if (rt_exc_match(exc, &rt_exc_SyntaxError)) {
                rt_str ar = rt_val_repr(arg);
                rt_fail_fmt("SyntaxError", "Forward reference must be an expression -- got %.*s", (int)ar.len, ar.p);
            }
            rt_raise_again(exc);
        }
    }
    rt_raw_setattr(a[0], rt_name_c("__code__"), fcode);
    return fcode;
}

static rt_val typ_fref_eval_impl(rt_val self, rt_val owner, rt_val globals, rt_val locals, rt_val type_params, int64_t fmt)
{
    if (fmt == 4) return rt_val_getattr(self, rt_name_c("__forward_arg__"));
    if (rt_val_is_none(owner)) owner = rt_val_getattr_default(self, rt_name_c("__owner__"), rt_val_none());
    if (rt_val_is_none(globals)) {
        rt_val fmod = rt_val_getattr_default(self, rt_name_c("__forward_module__"), rt_val_none());
        if (rt_val_is_str(fmod)) {
            rt_val mobj;
            if (rt_dict_lookup(rt_sys_modules(), fmod, &mobj) && rt_val_is_obj(mobj)) {
                globals = rt_val_getattr_default(mobj, rt_name_c("__dict__"), rt_val_none());
            }
        }
        if (rt_val_is_none(globals) && !rt_val_is_none(owner)) {
            globals = rt_val_getattr_default(owner, rt_name_c("__globals__"), rt_val_none());
        }
        if (rt_val_is_none(globals)) globals = rt_val_dict(rt_dict_new());
    }
    if (rt_val_is_none(locals)) locals = rt_val_dict(rt_dict_new());
    if (!rt_val_is_none(type_params)) {
        rt_dict *ld = rt_dict_new();
        if (rt_val_is_dict(locals)) {
            for (int64_t i = 0; i < rt_val_dict_ptr(locals)->nent; i++) {
                if (!rt_val_is_dummy(rt_val_dict_ptr(locals)->ent[i].key)) rt_dict_set(ld, rt_val_dict_ptr(locals)->ent[i].key, rt_val_dict_ptr(locals)->ent[i].value);
            }
        }
        rt_iter it = rt_val_iter(type_params);
        rt_val tp;
        while (rt_iter_next(&it, &tp)) {
            rt_val nm = rt_val_getattr(tp, rt_name_c("__name__"));
            if (!rt_dict_has(ld, nm)) rt_dict_set(ld, nm, tp);
        }
        locals = rt_val_dict(ld);
    }
    rt_val code = typ_fref_code(&self, 1);
    if (!rt_eval_val_hook) return self;
    volatile rt_val v_code = code;
    volatile rt_val v_globals = globals;
    volatile rt_val v_locals = locals;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val eargs[3] = { v_code, v_globals, v_locals };
        rt_val res = rt_val_call(rt_eval_val_hook(), eargs, 3);
        rt_try_pop(&t);
        return res;
    }
    rt_val exc = rt_try_caught(&t);
    if (fmt == 3) return self;
    rt_raise_again(exc);
}

static rt_val typ_fref_evaluate(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=owner, a[2]=globals, a[3]=locals, a[4]=type_params, a[5]=format */
    (void)n;
    if (!rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor 'evaluate' requires a 'ForwardRef' object");
    rt_val owner = rt_val_is_dummy(a[1]) ? rt_val_none() : a[1];
    rt_val globals = rt_val_is_dummy(a[2]) ? rt_val_none() : a[2];
    rt_val locals = rt_val_is_dummy(a[3]) ? rt_val_none() : a[3];
    rt_val type_params = rt_val_is_dummy(a[4]) ? rt_val_none() : a[4];
    int64_t fmt = (rt_val_is_dummy(a[5]) || rt_val_is_none(a[5])) ? 1 : rt_val_as_int(a[5]);
    return typ_fref_eval_impl(a[0], owner, globals, locals, type_params, fmt);
}

static rt_val typ_fref__evaluate(rt_val *a, int64_t n)
{
    /* rt_sig: a[0]=self, a[1]=globalns, a[2]=localns, a[3]=type_params, a[4]=recursive_guard */
    (void)n;
    if (!rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor '_evaluate' requires a 'ForwardRef' object");
    rt_val globals = a[1];
    rt_val locals = a[2];
    rt_val type_params = rt_val_is_dummy(a[3]) ? rt_val_none() : a[3];
    rt_val res = typ_fref_eval_impl(a[0], rt_val_none(), globals, locals, type_params, 1);
    rt_raw_setattr(a[0], rt_name_c("__forward_evaluated__"), rt_val_bool(true));
    rt_raw_setattr(a[0], rt_name_c("__forward_value__"), res);
    return res;
}

static rt_val typ_fref_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor '__repr__' requires a 'ForwardRef' object");
    rt_val arg = rt_val_getattr(a[0], rt_name_c("__forward_arg__"));
    rt_val mod = rt_val_getattr_default(a[0], rt_name_c("__forward_module__"), rt_val_none());
    rt_val is_cls = rt_val_getattr_default(a[0], rt_name_c("__forward_is_class__"), rt_val_bool(false));
    rt_val owner = rt_val_getattr_default(a[0], rt_name_c("__owner__"), rt_val_none());
    typ_buf b = { NULL, 0, 0 };
    typ_put_c(&b, "ForwardRef(");
    typ_put_str(&b, rt_val_repr(arg));
    if (!rt_val_is_none(mod)) {
        typ_put_c(&b, ", module=");
        typ_put_str(&b, rt_val_repr(mod));
    }
    if (rt_val_truthy(is_cls)) {
        typ_put_c(&b, ", is_class=True");
    }
    if (!rt_val_is_none(owner)) {
        typ_put_c(&b, ", owner=");
        typ_put_str(&b, rt_val_repr(owner));
    }
    typ_put_c(&b, ")");
    return rt_val_str((rt_str){ b.p, (int64_t)b.len });
}

static rt_val typ_fref_eq(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || !rt_val_is_obj(a[1]) || rt_val_obj_ptr(a[1])->cls != &typ_forwardref_cls) return rt_not_implemented();
    return rt_val_bool(rt_val_eq(rt_val_getattr(a[0], rt_name_c("__forward_arg__")), rt_val_getattr(a[1], rt_name_c("__forward_arg__"))) &&
                       rt_val_eq(rt_val_getattr(a[0], rt_name_c("__forward_module__")), rt_val_getattr(a[1], rt_name_c("__forward_module__"))));
}

static rt_val typ_fref_hash(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "descriptor '__hash__' requires a 'ForwardRef' object");
    const char *bad = NULL;
    int64_t h = val_hash(rt_val_getattr(a[0], rt_name_c("__forward_arg__")), &bad) ^ val_hash(rt_val_getattr(a[0], rt_name_c("__forward_module__")), &bad);
    if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
    return rt_val_int(h);
}

/* ---------- Signatures, slots, class initialization & module registration ---------- */

static const char *const tv_init_pnames[] = { "self", "name", "bound", "covariant", "contravariant", "infer_variance", "default" };
static const uint8_t tv_init_kwhasdef[] = { 1, 1, 1, 1, 1 };
static const rt_sig tv_init_sig = { .nposonly = 2, .nkwonly = 5, .varargs = 1, .kwhasdef = tv_init_kwhasdef };
static rt_func typf_tv_init = {
    .fn = tv_init, .name = "TypeVar.__init__", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = tv_init_pnames, .sig = &tv_init_sig,
};

static const char *const ps_init_pnames[] = { "self", "name", "bound", "covariant", "contravariant", "infer_variance", "default" };
static const uint8_t ps_init_kwhasdef[] = { 1, 1, 1, 1, 1 };
static const rt_sig ps_init_sig = { .nposonly = 2, .nkwonly = 5, .kwhasdef = ps_init_kwhasdef };
static rt_func typf_ps_init = {
    .fn = ps_init, .name = "ParamSpec.__init__", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = ps_init_pnames, .sig = &ps_init_sig,
};

static const char *const tvt_init_pnames[] = { "self", "name", "default" };
static const uint8_t tvt_init_kwhasdef[] = { 1 };
static const rt_sig tvt_init_sig = { .nposonly = 2, .nkwonly = 1, .kwhasdef = tvt_init_kwhasdef };
static rt_func typf_tvt_init = {
    .fn = tvt_init, .name = "TypeVarTuple.__init__", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = tvt_init_pnames, .sig = &tvt_init_sig,
};

static const char *const ta_init_pnames[] = { "self", "name", "value", "type_params" };
static const uint8_t ta_init_kwhasdef[] = { 1 };
static const rt_sig ta_init_sig = { .nposonly = 3, .nkwonly = 1, .kwhasdef = ta_init_kwhasdef };
static rt_func typf_ta_init = {
    .fn = ta_init, .name = "TypeAliasType.__init__", .nparams = 3, .ndefaults = 0, .defaults = NULL,
    .pnames = ta_init_pnames, .sig = &ta_init_sig,
};

static const char *const gen_isc_pnames[] = { "cls" };
static const rt_sig gen_isc_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1 };
static rt_func typf_generic_isc = {
    .fn = typ_generic_init_subclass, .name = "Generic.__init_subclass__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = gen_isc_pnames, .sig = &gen_isc_sig,
};

static const char *const ann_call_pnames[] = { "annotate", "format", "owner", "_is_evaluate" };
static const uint8_t ann_call_kwhasdef[] = { 1, 1 };
static const rt_sig ann_call_sig = { .nposonly = 0, .nkwonly = 2, .kwhasdef = ann_call_kwhasdef };
static rt_func typf_ann_call = {
    .fn = typ_ann_call_annotate, .name = "call_annotate_function", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = ann_call_pnames, .sig = &ann_call_sig,
};

static const char *const ann_get_pnames[] = { "obj", "globals", "locals", "eval_str", "format" };
static const uint8_t ann_get_kwhasdef[] = { 1, 1, 1, 1 };
static const rt_sig ann_get_sig = { .nposonly = 0, .nkwonly = 4, .kwhasdef = ann_get_kwhasdef };
static rt_func typf_ann_get = {
    .fn = typ_ann_get_annotations, .name = "get_annotations", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = ann_get_pnames, .sig = &ann_get_sig,
};

static const char *const fref_init_pnames[] = { "self", "arg", "module", "owner", "is_argument", "is_class" };
static const uint8_t fref_init_kwhasdef[] = { 1, 1, 1, 1 };
static const rt_sig fref_init_sig = { .nposonly = 2, .nkwonly = 4, .kwhasdef = fref_init_kwhasdef };
static rt_func typf_fref_init = {
    .fn = typ_fref_init, .name = "ForwardRef.__init__", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = fref_init_pnames, .sig = &fref_init_sig,
};
static const char *const fref_eval_pnames[] = { "self", "owner", "globals", "locals", "type_params", "format" };
static const uint8_t fref_eval_kwhasdef[] = { 1, 1, 1, 1, 1 };
static const rt_sig fref_eval_sig = { .nposonly = 1, .nkwonly = 5, .kwhasdef = fref_eval_kwhasdef };
static rt_func typf_fref_evaluate = {
    .fn = typ_fref_evaluate, .name = "ForwardRef.evaluate", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = fref_eval_pnames, .sig = &fref_eval_sig,
};
static const char *const fref__eval_pnames[] = { "self", "globalns", "localns", "type_params", "recursive_guard" };
static rt_val fref__eval_dflts[1] = { RT_VAL_DUMMY_INIT };
static const uint8_t fref__eval_kwhasdef[] = { 1 };
static const rt_sig fref__eval_sig = { .nposonly = 0, .nkwonly = 1, .kwhasdef = fref__eval_kwhasdef };
static rt_func typf_fref__evaluate = {
    .fn = typ_fref__evaluate, .name = "ForwardRef._evaluate", .nparams = 4, .ndefaults = 1, .defaults = fref__eval_dflts,
    .pnames = fref__eval_pnames, .sig = &fref__eval_sig,
};
SYS_FUNC(typf_fref_code, typ_fref_code, "ForwardRef.__forward_code__");

SYS_FUNC(typf_getattr_static, typ_getattr_static, "getattr_static");
SYS_FUNC(typf_ann_type_repr, typ_ann_type_repr, "type_repr");
SYS_FUNC(typf_ann_to_string, typ_ann_to_string, "annotations_to_string");
SYS_FUNC(typf_ann_from_ns, typ_ann_get_from_ns, "get_annotate_from_class_namespace");
SYS_FUNC(typf_fref_repr, typ_fref_repr, "ForwardRef.__repr__");
SYS_FUNC(typf_fref_eq, typ_fref_eq, "ForwardRef.__eq__");
SYS_FUNC(typf_fref_hash, typ_fref_hash, "ForwardRef.__hash__");

static rt_func typf_idfunc = { .fn = typ_idfunc, .name = "_idfunc", .nparams = -1, .has_env = RT_FUNC_NOBIND };
SYS_FUNC(typf_nd_repr, typ_nodefault_repr, "NoDefaultType.__repr__");
SYS_FUNC(typf_nd_reduce, typ_nodefault_reduce, "NoDefaultType.__reduce__");

SYS_FUNC(typf_tv_repr, tv_repr, "TypeVar.__repr__");
SYS_FUNC(typf_tv_has_def, tv_has_default, "TypeVar.has_default");
SYS_FUNC(typf_tv_reduce, tv_reduce, "TypeVar.__reduce__");
SYS_FUNC(typf_tv_mro, tv_mro_entries, "TypeVar.__mro_entries__");
SYS_FUNC(typf_tv_subst, tv_typing_subst, "TypeVar.__typing_subst__");
SYS_FUNC(typf_tv_prep, tv_typing_prepare_subst, "TypeVar.__typing_prepare_subst__");

SYS_FUNC(typf_ps_repr, ps_repr, "ParamSpec.__repr__");
SYS_FUNC(typf_ps_has_def, ps_has_default, "ParamSpec.has_default");
SYS_FUNC(typf_ps_args, ps_get_args, "ParamSpec.args");
SYS_FUNC(typf_ps_kwargs, ps_get_kwargs, "ParamSpec.kwargs");
SYS_FUNC(typf_ps_reduce, ps_reduce, "ParamSpec.__reduce__");
SYS_FUNC(typf_ps_mro, ps_mro_entries, "ParamSpec.__mro_entries__");
SYS_FUNC(typf_ps_subst, ps_typing_subst, "ParamSpec.__typing_subst__");
SYS_FUNC(typf_ps_prep, ps_typing_prepare_subst, "ParamSpec.__typing_prepare_subst__");

SYS_FUNC(typf_psa_init, psargs_init, "ParamSpecArgs.__init__");
SYS_FUNC(typf_psa_repr, psargs_repr, "ParamSpecArgs.__repr__");
SYS_FUNC(typf_psk_init, pskwargs_init, "ParamSpecKwargs.__init__");
SYS_FUNC(typf_psk_repr, pskwargs_repr, "ParamSpecKwargs.__repr__");
SYS_FUNC(typf_psattr_eq, psattr_eq, "ParamSpecArgs.__eq__");
SYS_FUNC(typf_psattr_ne, psattr_ne, "ParamSpecArgs.__ne__");
SYS_FUNC(typf_psattr_mro, psattr_mro_entries, "ParamSpecArgs.__mro_entries__");

SYS_FUNC(typf_tvt_repr, tvt_repr, "TypeVarTuple.__repr__");
SYS_FUNC(typf_tvt_has_def, tvt_has_default, "TypeVarTuple.has_default");
SYS_FUNC(typf_tvt_iter, tvt_iter, "TypeVarTuple.__iter__");
SYS_FUNC(typf_tvt_reduce, tvt_reduce, "TypeVarTuple.__reduce__");
SYS_FUNC(typf_tvt_mro, tvt_mro_entries, "TypeVarTuple.__mro_entries__");
SYS_FUNC(typf_tvt_subst, tvt_typing_subst, "TypeVarTuple.__typing_subst__");
SYS_FUNC(typf_tvt_prep, tvt_typing_prepare_subst, "TypeVarTuple.__typing_prepare_subst__");

SYS_FUNC(typf_ta_repr, ta_repr, "TypeAliasType.__repr__");
SYS_FUNC(typf_ta_reduce, ta_reduce, "TypeAliasType.__reduce__");
SYS_FUNC(typf_ta_getitem, ta_getitem, "TypeAliasType.__getitem__");
SYS_FUNC(typf_ta_iter, ta_iter, "TypeAliasType.__iter__");

SYS_FUNC(typf_generic_cgi, typ_generic_class_getitem, "Generic.__class_getitem__");

SYS_FUNC(typf_u_cgi, typ_union_class_getitem, "Union.__class_getitem__");
SYS_FUNC(typf_u_repr, typ_union_repr, "Union.__repr__");
SYS_FUNC(typf_u_eq, typ_union_eq, "Union.__eq__");
SYS_FUNC(typf_u_ne, typ_union_ne, "Union.__ne__");
SYS_FUNC(typf_u_hash, typ_union_hash, "Union.__hash__");
SYS_FUNC(typf_u_or, typ_union_or, "Union.__or__");
SYS_FUNC(typf_u_ror, typ_union_ror, "Union.__ror__");
SYS_FUNC(typf_u_getitem, typ_union_getitem, "Union.__getitem__");
SYS_FUNC(typf_u_mro, typ_union_mro_entries, "Union.__mro_entries__");
SYS_FUNC(typf_u_origin, typ_union_get_origin, "Union.__origin__");
SYS_FUNC(typf_u_params, typ_union_get_params, "Union.__parameters__");

static rt_slot typ_nd_slots[] = { IOS("__repr__", typf_nd_repr), IOS("__reduce__", typf_nd_reduce) };
static rt_class typ_nodefault_cls = {
    .name = "NoDefaultType", .qual = "NoDefaultType",
    .slots = typ_nd_slots, .nslots = (int32_t)(sizeof typ_nd_slots / sizeof typ_nd_slots[0]),
    .size = sizeof(rt_obj), .construct = typ_nodefault_construct,
};

static rt_slot typ_tv_slots[] = {
    IOS("__init__", typf_tv_init), IOS("__repr__", typf_tv_repr),
    IOS("has_default", typf_tv_has_def), IOS("__reduce__", typf_tv_reduce),
    IOS("__mro_entries__", typf_tv_mro), IOS("__or__", typf_u_or), IOS("__ror__", typf_u_ror),
    IOS("__typing_subst__", typf_tv_subst), IOS("__typing_prepare_subst__", typf_tv_prep),
};
static rt_class typ_typevar_cls = {
    .name = "TypeVar", .qual = "TypeVar",
    .slots = typ_tv_slots, .nslots = (int32_t)(sizeof typ_tv_slots / sizeof typ_tv_slots[0]),
    .size = sizeof(rt_typevar_obj),
};

static rt_slot typ_ps_slots[] = {
    IOS("__init__", typf_ps_init), IOS("__repr__", typf_ps_repr),
    IOS("has_default", typf_ps_has_def), IOS("__reduce__", typf_ps_reduce),
    IOS("__mro_entries__", typf_ps_mro), IOS("__or__", typf_u_or), IOS("__ror__", typf_u_ror),
    IOS("__typing_subst__", typf_ps_subst), IOS("__typing_prepare_subst__", typf_ps_prep),
};
static rt_class typ_paramspec_cls = {
    .name = "ParamSpec", .qual = "ParamSpec",
    .slots = typ_ps_slots, .nslots = (int32_t)(sizeof typ_ps_slots / sizeof typ_ps_slots[0]),
    .size = sizeof(rt_paramspec_obj),
};

static rt_slot typ_psa_slots[] = {
    IOS("__init__", typf_psa_init), IOS("__repr__", typf_psa_repr),
    IOS("__eq__", typf_psattr_eq), IOS("__ne__", typf_psattr_ne), IOS("__mro_entries__", typf_psattr_mro),
};
static rt_class typ_psargs_cls = {
    .name = "ParamSpecArgs", .qual = "ParamSpecArgs",
    .slots = typ_psa_slots, .nslots = (int32_t)(sizeof typ_psa_slots / sizeof typ_psa_slots[0]),
    .size = sizeof(rt_ps_attr_obj),
};

static rt_slot typ_psk_slots[] = {
    IOS("__init__", typf_psk_init), IOS("__repr__", typf_psk_repr),
    IOS("__eq__", typf_psattr_eq), IOS("__ne__", typf_psattr_ne), IOS("__mro_entries__", typf_psattr_mro),
};
static rt_class typ_pskwargs_cls = {
    .name = "ParamSpecKwargs", .qual = "ParamSpecKwargs",
    .slots = typ_psk_slots, .nslots = (int32_t)(sizeof typ_psk_slots / sizeof typ_psk_slots[0]),
    .size = sizeof(rt_ps_attr_obj),
};

static rt_slot typ_tvt_slots[] = {
    IOS("__init__", typf_tvt_init), IOS("__repr__", typf_tvt_repr),
    IOS("has_default", typf_tvt_has_def), IOS("__iter__", typf_tvt_iter),
    IOS("__reduce__", typf_tvt_reduce), IOS("__mro_entries__", typf_tvt_mro),
    IOS("__typing_subst__", typf_tvt_subst), IOS("__typing_prepare_subst__", typf_tvt_prep),
};
static rt_class typ_tvt_cls = {
    .name = "TypeVarTuple", .qual = "TypeVarTuple",
    .slots = typ_tvt_slots, .nslots = (int32_t)(sizeof typ_tvt_slots / sizeof typ_tvt_slots[0]),
    .size = sizeof(rt_tvt_obj),
};

static rt_slot typ_ta_slots[] = {
    IOS("__init__", typf_ta_init), IOS("__repr__", typf_ta_repr),
    IOS("__reduce__", typf_ta_reduce), IOS("__getitem__", typf_ta_getitem),
    IOS("__iter__", typf_ta_iter), IOS("__or__", typf_u_or), IOS("__ror__", typf_u_ror),
};
static rt_class typ_typealias_cls = {
    .name = "TypeAliasType", .qual = "TypeAliasType",
    .slots = typ_ta_slots, .nslots = (int32_t)(sizeof typ_ta_slots / sizeof typ_ta_slots[0]),
    .size = sizeof(rt_typealias_obj),
};

static rt_class typ_generic_cls = {
    .name = "Generic", .qual = "Generic",
    .size = sizeof(rt_obj),
};

static rt_slot typ_fref_slots[] = {
    IOS("__init__", typf_fref_init), IOS("__repr__", typf_fref_repr),
    IOS("__eq__", typf_fref_eq), IOS("__hash__", typf_fref_hash),
    IOS("__or__", typf_u_or), IOS("__ror__", typf_u_ror),
    IOS("evaluate", typf_fref_evaluate), IOS("_evaluate", typf_fref__evaluate),
};
static rt_class typ_forwardref_cls = {
    .name = "ForwardRef", .qual = "ForwardRef",
    .slots = typ_fref_slots, .nslots = (int32_t)(sizeof typ_fref_slots / sizeof typ_fref_slots[0]),
    .size = sizeof(rt_obj),
};

static rt_slot typ_union_slots[] = {
    IOS("__repr__", typf_u_repr), IOS("__eq__", typf_u_eq), IOS("__ne__", typf_u_ne),
    IOS("__hash__", typf_u_hash), IOS("__or__", typf_u_or), IOS("__ror__", typf_u_ror),
    IOS("__getitem__", typf_u_getitem), IOS("__mro_entries__", typf_u_mro),
};

static void typ_set_mod(rt_class *c, const char *mod)
{
    ntab_put((ntab **)&c->extra, rt_name_c("__module__"), cstr_val(mod));
}

static void typ_init_classes(void)
{
    if (typ_classes_ready) return;
    typ_classes_ready = 1;
    typ_ensure_roots();
    rt_cls_enable();
    rt_typing_ops = &typ_ops_table;

    rt_class_init(&typ_nodefault_cls);
    typ_set_mod(&typ_nodefault_cls, "builtins");
    typ_nodefault_val = rt_val_obj(rt_obj_new(&typ_nodefault_cls, sizeof(rt_obj)));

    rt_class_init(&typ_typevar_cls);
    typ_set_mod(&typ_typevar_cls, "typing");

    rt_class_init(&typ_paramspec_cls);
    typ_set_mod(&typ_paramspec_cls, "typing");
    io_set_prop(&typ_paramspec_cls, "args", &typf_ps_args);
    io_set_prop(&typ_paramspec_cls, "kwargs", &typf_ps_kwargs);

    rt_class_init(&typ_psargs_cls);
    typ_set_mod(&typ_psargs_cls, "typing");
    ntab_put((ntab **)&typ_psargs_cls.extra, rt_name_c("__hash__"), rt_val_none());

    rt_class_init(&typ_pskwargs_cls);
    typ_set_mod(&typ_pskwargs_cls, "typing");
    ntab_put((ntab **)&typ_pskwargs_cls.extra, rt_name_c("__hash__"), rt_val_none());

    rt_class_init(&typ_tvt_cls);
    typ_set_mod(&typ_tvt_cls, "typing");

    rt_class_init(&typ_typealias_cls);
    typ_set_mod(&typ_typealias_cls, "typing");

    rt_class_init(&typ_generic_cls);
    typ_set_mod(&typ_generic_cls, "typing");
    ntab_put((ntab **)&typ_generic_cls.extra, rt_name_c("__class_getitem__"), rt_classmethod_new(sys_func_val(&typf_generic_cgi)));
    ntab_put((ntab **)&typ_generic_cls.extra, rt_name_c("__init_subclass__"), rt_classmethod_new(sys_func_val(&typf_generic_isc)));

    /* Configure rt_type_union (= types.UnionType = typing.Union) */
    rt_type_union.name = "Union";
    rt_type_union.qual = "Union";
    rt_type_union.slots = typ_union_slots;
    rt_type_union.nslots = (int32_t)(sizeof typ_union_slots / sizeof typ_union_slots[0]);
    rt_type_union.construct = typ_union_construct;
    rt_type_union.ready = RT_CLS_BUILTIN;
    rt_class_init(&rt_type_union);
    typ_set_mod(&rt_type_union, "typing");
    ntab_put((ntab **)&rt_type_union.extra, rt_name_c("__class_getitem__"), rt_classmethod_new(sys_func_val(&typf_u_cgi)));
    io_set_prop(&rt_type_union, "__origin__", &typf_u_origin);
    io_set_prop(&rt_type_union, "__parameters__", &typf_u_params);

    rt_class_init(&typ_forwardref_cls);
    typ_set_mod(&typ_forwardref_cls, "annotationlib");
    io_set_prop(&typ_forwardref_cls, "__forward_code__", &typf_fref_code);
    {
        static const char *const fref_slot_names[] = {
            "__forward_is_argument__", "__forward_is_class__", "__forward_module__", "__weakref__",
            "__arg__", "__globals__", "__extra_names__", "__code__", "__ast_node__", "__cell__",
            "__owner__", "__stringifier_dict__", "__resolved_str_cache__", "__forward_arg__",
            "__forward_evaluated__", "__forward_value__",
        };
        rt_tuple *st = rt_tuple_new((int64_t)(sizeof fref_slot_names / sizeof fref_slot_names[0]));
        for (size_t i = 0; i < sizeof fref_slot_names / sizeof fref_slot_names[0]; i++)
            st->items[i] = cstr_val(fref_slot_names[i]);
        ntab_put((ntab **)&typ_forwardref_cls.extra, rt_name_c("__slots__"), rt_val_tuple(st));
    }

    rt_val amod = rt_mod_new((rt_str){ "annotationlib", 13 });
    rt_class_init(&itl_ns_class);
    rt_obj *fmt_ns = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(fmt_ns, "VALUE", rt_val_int(1));
    nm_set(fmt_ns, "VALUE_WITH_FAKE_GLOBALS", rt_val_int(2));
    nm_set(fmt_ns, "FORWARDREF", rt_val_int(3));
    nm_set(fmt_ns, "STRING", rt_val_int(4));
    nm_set(rt_val_obj_ptr(amod), "Format", rt_val_obj(fmt_ns));
    nm_set(rt_val_obj_ptr(amod), "ForwardRef", rt_val_class(&typ_forwardref_cls));
    nm_set(rt_val_obj_ptr(amod), "type_repr", sys_func_val(&typf_ann_type_repr));
    nm_set(rt_val_obj_ptr(amod), "annotations_to_string", sys_func_val(&typf_ann_to_string));
    nm_set(rt_val_obj_ptr(amod), "get_annotate_from_class_namespace", sys_func_val(&typf_ann_from_ns));
    nm_set(rt_val_obj_ptr(amod), "call_annotate_function", sys_func_val(&typf_ann_call));
    nm_set(rt_val_obj_ptr(amod), "get_annotations", sys_func_val(&typf_ann_get));
    typ_annotationlib_val = amod;
}

static void nm_build__typing(rt_obj *m)
{
    typ_init_classes();
    nm_set(m, "_idfunc", sys_func_val(&typf_idfunc));
    nm_set(m, "TypeVar", rt_val_class(&typ_typevar_cls));
    nm_set(m, "ParamSpec", rt_val_class(&typ_paramspec_cls));
    nm_set(m, "TypeVarTuple", rt_val_class(&typ_tvt_cls));
    nm_set(m, "ParamSpecArgs", rt_val_class(&typ_psargs_cls));
    nm_set(m, "ParamSpecKwargs", rt_val_class(&typ_pskwargs_cls));
    nm_set(m, "TypeAliasType", rt_val_class(&typ_typealias_cls));
    nm_set(m, "Generic", rt_val_class(&typ_generic_cls));
    nm_set(m, "Union", rt_val_class(&rt_type_union));
    nm_set(m, "NoDefault", typ_nodefault_val);
    nm_set(m, "_annotationlib", typ_annotationlib_val);
    nm_set(m, "_getattr_static", sys_func_val(&typf_getattr_static));
}

void rt_reg_mod__typing(void) { rt_native_register("_typing", nm_build__typing); }
