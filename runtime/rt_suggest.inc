/* "Did you mean" for an uncaught AttributeError (CPython 3.15's traceback display, not str(e)): the display adds
 *     ". Did you mean '.name' instead of '.wrong'?"
 * when a name of dir(obj) is close to the missing one, or a hint such as ". Did you mean to use a 'list' object?" for the mutating methods of an
 * immutable twin. Included by rt.c after rt_descr.inc, before rt_exc.inc.
 *
 * rt_throw calls sg_note for every AttributeError the runtime itself raises (so a program's own `raise AttributeError("...")` never gets a
 * suggestion): the text is parsed for the type and the name, and the failing site's hint (sg_hint_cls, sg_hint_recv: set in rt_obj.inc just
 * before the error of a user class) says which class. uncaught() asks sg_suffix for the text to append. The candidates are those of CPython's
 * traceback._compute_suggestion_error: dir(obj) (the tables of rt_dirnames.inc for a builtin type; for a user class the object names plus the
 * methods, class attributes and instance attributes of the mro), without the names that begin with "_" unless the missing name does (CPython
 * also keeps them when the failing frame's `self` is the object; canopy has no frames to look at), sorted, at most 750 of them, scored by
 * kw_lev (rt_sig.inc), the first best one wins. Not done: a module attribute ("module 'm' has no attribute 'x'"), and an instance field that is
 * absent is still offered when the failing site did not pass the instance (a field read of a class known at compile time). */

#include "rt_dirnames.inc"

static const rt_obj *sg_exc;          /* the exception object of the last runtime AttributeError for a missing name */
static const rt_class *sg_cls;        /* the user class it was raised on, or NULL (a builtin type) */
static rt_val sg_recv;                /* the instance when known (tag RT_T_OBJ) */
static const char *sg_type, *sg_name; /* the type name and the missing name of that error */
static bool sg_on_class;              /* "type object 'T' has no attribute 'n'" */
static bool sg_rooted;

static void sg_roots_init(void)
{
    if (sg_rooted) return;
    sg_rooted = true;
    rt_gc_add_root(&sg_exc, sizeof sg_exc);
    rt_gc_add_root(&sg_cls, sizeof sg_cls);
    rt_gc_add_root(&sg_recv, sizeof sg_recv);
    rt_gc_add_root(&sg_type, sizeof sg_type);
    rt_gc_add_root(&sg_name, sizeof sg_name);
}

void sg_note(rt_val e, const char *msg)
{
    sg_roots_init();
    const rt_class *hint = sg_hint_cls;
    rt_val hrecv = sg_hint_recv;
    sg_hint_cls = NULL;
    sg_exc = NULL;
    bool on_class = strncmp(msg, "type object '", 13) == 0;
    const char *mid = on_class ? "' has no attribute '" : "' object has no attribute '";
    const char *t = on_class ? msg + 13 : (msg[0] == '\'' ? msg + 1 : NULL);
    const char *te = t ? strstr(t, mid) : NULL;
    if (!te) return;
    const char *n = te + strlen(mid);
    size_t nl = strlen(n), tl = (size_t)(te - t);
    if (nl < 1 || n[nl - 1] != '\'') return;
    nl--;
    char *tc = arena_alloc(tl + 1), *nc = arena_alloc(nl + 1);
    memcpy(tc, t, tl); tc[tl] = 0;
    memcpy(nc, n, nl); nc[nl] = 0;
    sg_exc = rt_val_obj_ptr(e);
    sg_on_class = on_class;
    sg_type = tc;
    sg_name = nc;
    sg_cls = hint && strcmp(hint->name, tc) == 0 ? hint : NULL;
    sg_recv = hrecv;
}

#define SG_MAX 750

static int sg_cmp(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static void sg_add(const char **cand, int *n, const char *s)
{
    if (*n < SG_MAX + 1) cand[*n] = s;
    (*n)++;
}

static void sg_add_table(const char **cand, int *n, const char *kind)
{
    for (size_t i = 0; i < sizeof dn_types / sizeof dn_types[0]; i++) {
        if (strcmp(dn_types[i].type, kind) != 0) continue;
        for (const char *const *p = dn_types[i].names; *p; p++) sg_add(cand, n, *p);
        return;
    }
}

static void sg_add_ntab(const char **cand, int *n, const ntab *t)
{
    if (!t) return;
    if (t->dict) {                                  /* the instance gave out its __dict__: the dict holds the attributes */
        for (int64_t i = 0; i < t->dict->nent; i++) {
            const rt_val k = t->dict->ent[i].key;
            if (!rt_val_is_str(k)) continue;
            char *s = arena_alloc((size_t)rt_val_str_ptr(k)->len + 1);
            memcpy(s, rt_val_str_ptr(k)->p, (size_t)rt_val_str_ptr(k)->len);
            s[rt_val_str_ptr(k)->len] = 0;
            sg_add(cand, n, s);
        }
        return;
    }
    for (int64_t i = 0; i < t->cap; i++) {
        const rt_name *nm = t->ent[i].name;
        if (nm && nm != &ntab_tomb) sg_add(cand, n, nm->s.p);
    }
}

static void sg_add_obj_extra(const char **cand, int *n, const rt_obj *o)
{
    const rt_shape_bag *bag = (const rt_shape_bag *)o->extra;
    if (!bag) return;
    if (shape_bag_is_dict(bag)) {
        const rt_dict *d = shape_bag_dict(bag);
        for (int64_t i = 0; i < d->nent; i++) {
            const rt_val k = d->ent[i].key;
            if (!rt_val_is_str(k)) continue;
            char *s = arena_alloc((size_t)rt_val_str_ptr(k)->len + 1);
            memcpy(s, rt_val_str_ptr(k)->p, (size_t)rt_val_str_ptr(k)->len);
            s[rt_val_str_ptr(k)->len] = 0;
            sg_add(cand, n, s);
        }
        return;
    }
    for (const rt_shape *p = bag->shape; p && p->slot_idx >= 0; p = p->parent) {
        sg_add(cand, n, p->name->s.p);
    }
}

/* the best name of dir(obj) for the missing sg_name, or NULL */
static const char *sg_best(void)
{
    const char *cand[SG_MAX + 1];
    int n = 0;
    if (sg_cls) {
        rt_class *c = (rt_class *)sg_cls;
        class_ready(c);
        sg_add_table(cand, &n, c->is_exc ? (sg_on_class ? "exc_cls" : "exc_inst") : (sg_on_class ? "object_cls" : "object_inst"));
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            for (int32_t i = 0; i < m->nslots; i++) if (m->slots[i].set) sg_add(cand, &n, m->slots[i].name);
            for (int32_t i = 0; i < m->ncattrs; i++) if (m->cattrs[i].present) sg_add(cand, &n, m->cattrs[i].name);
            sg_add_ntab(cand, &n, (const ntab *)m->extra);
            if (sg_on_class) continue;
            for (int32_t i = 0; i < m->nfields; i++)
                if (!rt_val_is_obj(sg_recv) || field_present(rt_val_obj_ptr(sg_recv), &m->fields[i])) sg_add(cand, &n, m->fields[i].name);
        }
        if (!sg_on_class && rt_val_is_obj(sg_recv)) sg_add_obj_extra(cand, &n, rt_val_obj_ptr(sg_recv));
    } else if (!sg_on_class) {
        sg_add_table(cand, &n, sg_type);
    }
    if (n == 0 || n >= SG_MAX) return NULL;
    qsort(cand, (size_t)n, sizeof cand[0], sg_cmp);
    bool hide = sg_name[0] != '_';
    size_t nb = strlen(sg_name);
    const char *best = NULL;
    int64_t bestd = INT64_MAX;
    for (int i = 0; i < n; i++) {
        const char *it = cand[i];
        if (hide && it[0] == '_') continue;
        if (strcmp(it, sg_name) == 0) continue;
        int64_t maxd = (int64_t)(nb + strlen(it) + 3) * 2 / 6;
        if (bestd - 1 < maxd) maxd = bestd - 1;
        int64_t d = kw_lev(sg_name, nb, it, strlen(it), maxd);
        if (d > maxd) continue;
        if (!best || d < bestd) { best = it; bestd = d; }
    }
    return best;
}

/* the methods an immutable twin lacks: CPython names the type that has them */
static const char *sg_twin(void)
{
    static const struct { const char *type, *name, *use; } twins[] = {
        { "tuple", "append", "list" }, { "tuple", "extend", "list" }, { "tuple", "insert", "list" }, { "tuple", "remove", "list" },
        { "list", "add", "set" },
        { "frozenset", "remove", "set" }, { "frozenset", "add", "set" }, { "frozenset", "discard", "set" }, { "frozenset", "update", "set" },
    };
    if (sg_cls || sg_on_class) return NULL;
    for (size_t i = 0; i < sizeof twins / sizeof twins[0]; i++)
        if (strcmp(twins[i].type, sg_type) == 0 && strcmp(twins[i].name, sg_name) == 0) return twins[i].use;
    return NULL;
}

/* the text uncaught() appends to the message of exc ("" when CPython adds nothing) */
const char *sg_suffix(rt_val exc, char *buf, size_t cap)
{
    buf[0] = 0;
    if (!rt_val_is_obj(exc) || rt_val_obj_ptr(exc) != sg_exc) return buf;
    const char *best = sg_best();
    if (best) snprintf(buf, cap, ". Did you mean '.%s' instead of '.%s'?", best, sg_name);
    else if (sg_twin()) snprintf(buf, cap, ". Did you mean to use a '%s' object?", sg_twin());
    return buf;
}

const char *sg_fallback_suffix(const char *msg, char *buf, size_t cap)
{
    buf[0] = 0;
    rt_val dummy = rt_val_none();
    sg_note(dummy, msg);
    if (!sg_name) return buf;
    const char *best = sg_best();
    if (best) snprintf(buf, cap, ". Did you mean '.%s' instead of '.%s'?", best, sg_name);
    else if (sg_twin()) snprintf(buf, cap, ". Did you mean to use a '%s' object?", sg_twin());
    return buf;
}

/* ---------- 1-argument dir(obj) ---------- */

typedef struct {
    rt_str *items;
    int64_t len;
    int64_t cap;
} dir_buf;

static void dir_push_str(dir_buf *b, rt_str s)
{
    if (b->len >= b->cap) {
        int64_t ncap = b->cap ? b->cap * 2 : 64;
        rt_str *ni = rt_alloc((size_t)ncap * sizeof *ni);
        if (b->len > 0) memcpy(ni, b->items, (size_t)b->len * sizeof *ni);
        b->items = ni;
        b->cap = ncap;
    }
    b->items[b->len++] = s;
}

static void dir_push_cstr(dir_buf *b, const char *s)
{
    if (!s) return;
    dir_push_str(b, make_str(s, strlen(s)));
}

static bool dir_add_table(dir_buf *b, const char *kind)
{
    if (!kind) return false;
    for (size_t i = 0; i < sizeof dn_types / sizeof dn_types[0]; i++) {
        if (strcmp(dn_types[i].type, kind) != 0) continue;
        for (const char *const *p = dn_types[i].names; *p; p++) dir_push_cstr(b, *p);
        return true;
    }
    return false;
}

static void dir_add_ntab(dir_buf *b, const ntab *t)
{
    if (!t) return;
    if (t->dict) {
        for (int64_t i = 0; i < t->dict->nent; i++) {
            const rt_val k = t->dict->ent[i].key;
            if (rt_val_is_str(k)) dir_push_str(b, *rt_val_str_ptr(k));
        }
        return;
    }
    for (int64_t i = 0; i < t->cap; i++) {
        const rt_name *nm = t->ent[i].name;
        if (nm && nm != &ntab_tomb) dir_push_str(b, nm->s);
    }
}

static void dir_add_obj_extra(dir_buf *b, const rt_obj *o)
{
    const rt_shape_bag *bag = (const rt_shape_bag *)o->extra;
    if (!bag) return;
    if (shape_bag_is_dict(bag)) {
        const rt_dict *d = shape_bag_dict(bag);
        for (int64_t i = 0; i < d->nent; i++) {
            const rt_val k = d->ent[i].key;
            if (rt_val_is_str(k)) dir_push_str(b, *rt_val_str_ptr(k));
        }
        return;
    }
    for (const rt_shape *p = bag->shape; p && p->slot_idx >= 0; p = p->parent) {
        dir_push_str(b, p->name->s);
    }
}

static int dir_str_cmp(const void *x, const void *y)
{
    const rt_str *a = (const rt_str *)x, *b = (const rt_str *)y;
    int64_t m = a->len < b->len ? a->len : b->len;
    int c = m ? memcmp(a->p, b->p, (size_t)m) : 0;
    return c ? c : (a->len < b->len ? -1 : a->len > b->len ? 1 : 0);
}

static rt_val dir_finish(dir_buf *b)
{
    if (b->len > 1) qsort(b->items, (size_t)b->len, sizeof *b->items, dir_str_cmp);
    rt_list *l = rt_list_new();
    for (int64_t i = 0; i < b->len; i++) {
        if (i > 0 && b->items[i].len == b->items[i - 1].len &&
            (b->items[i].len == 0 || memcmp(b->items[i].p, b->items[i - 1].p, (size_t)b->items[i].len) == 0))
            continue;
        rt_list_append(l, rt_val_str(b->items[i]));
    }
    return rt_val_list(l);
}

static rt_val dir_from_iterable(rt_val it_val)
{
    rt_iter it = rt_val_iter(it_val);
    rt_list *l = rt_list_new();
    rt_val v;
    while (rt_iter_next(&it, &v)) rt_list_append(l, v);
    if (l->len > 1) rt_list_sort_kw(l, rt_val_none(), rt_val_bool(0));
    return rt_val_list(l);
}

static void dir_add_class_mro(dir_buf *b, rt_class *c, bool is_inst)
{
    class_ready(c);
    if (c->is_exc) {
        dir_add_table(b, is_inst ? "exc_inst" : "exc_cls");
    } else {
        bool matched = false;
        if (!is_inst && (c->ready & RT_CLS_BUILTIN)) matched = dir_add_table(b, c->name);
        if (!matched) dir_add_table(b, is_inst ? "object_inst" : "object_cls");
    }
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        if (m->ready & RT_CLS_BUILTIN) dir_add_table(b, m->name);
        for (int32_t i = 0; i < m->nslots; i++) if (m->slots[i].set) dir_push_cstr(b, m->slots[i].name);
        for (int32_t i = 0; i < m->ncattrs; i++) if (m->cattrs[i].present) dir_push_cstr(b, m->cattrs[i].name);
        dir_add_ntab(b, (const ntab *)m->extra);
    }
}

rt_val rt_dir_default(rt_val x)
{
    dir_buf b = { NULL, 0, 0 };
    if (rt_val_is_obj(x)) {
        rt_class *c = rt_val_obj_ptr(x)->cls;
        if (rt_class_is_subclass(c, &rt_native_module_class)) {
            dir_add_obj_extra(&b, rt_val_obj_ptr(x));
            return dir_finish(&b);
        }
        dir_add_class_mro(&b, c, true);
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            for (int32_t i = 0; i < m->nfields; i++)
                if (field_present(rt_val_obj_ptr(x), &m->fields[i])) dir_push_cstr(&b, m->fields[i].name);
        }
        dir_add_obj_extra(&b, rt_val_obj_ptr(x));
        return dir_finish(&b);
    }
    if (rt_val_is_class(x)) {
        dir_add_class_mro(&b, rt_val_class_ptr(x), false);
        return dir_finish(&b);
    }
    if (!dir_add_table(&b, tag_name(x))) {
        dir_add_table(&b, "object_inst");
        if (rt_val_is_func(x)) {
            static const char *const fn_attrs[] = {
                "__annotations__", "__call__", "__closure__", "__code__", "__defaults__", "__dict__",
                "__doc__", "__globals__", "__kwdefaults__", "__module__", "__name__", "__qualname__", NULL
            };
            for (const char *const *p = fn_attrs; *p; p++) dir_push_cstr(&b, *p);
            ntab **ft = func_attrs(rt_val_func_ptr(x), false);
            if (ft && *ft) dir_add_ntab(&b, *ft);
        } else if (rt_val_is_bound(x)) {
            static const char *const bm_attrs[] = { "__call__", "__func__", "__self__", NULL };
            for (const char *const *p = bm_attrs; *p; p++) dir_push_cstr(&b, *p);
        } else if (rt_val_is_memview(x)) {
            static const char *const mv_attrs[] = {
                "c_contiguous", "cast", "contiguous", "f_contiguous", "format", "hex", "itemsize",
                "nbytes", "ndim", "obj", "readonly", "release", "shape", "strides", "suboffsets",
                "tobytes", "tolist", "toreadonly", NULL
            };
            for (const char *const *p = mv_attrs; *p; p++) dir_push_cstr(&b, *p);
        }
    }
    return dir_finish(&b);
}

rt_val rt_dir_val(rt_val x)
{
    if (rt_val_is_pyobj(x) && rt_pybridge_ops) return rt_pybridge_ops->dir_list(x);
    rt_val res;
    if (obj_dunder_nm(x, rt_wk(RT_WK_DIR), NULL, 0, &res)) return dir_from_iterable(res);
    if (rt_val_is_obj(x) && rt_class_is_subclass(rt_val_obj_ptr(x)->cls, &rt_native_module_class)) {
        rt_val dflt = RT_VAL_DUMMY_INIT;
        rt_val mfn = rt_val_getattr_default(x, rt_wk(RT_WK_DIR), dflt);
        if (!rt_val_is_dummy(mfn)) {
            res = rt_val_call(mfn, NULL, 0);
            return dir_from_iterable(res);
        }
    }
    return rt_dir_default(x);
}
