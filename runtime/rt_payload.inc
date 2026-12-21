/* canopy runtime: instances of classes that derive from a builtin type (F10). Included by rt.c after rt_exc.inc and before rt_cls.inc.
 *
 * `class D(dict)`, `class L(list)`, `class T(tuple)`, `class S(str)`, `class N(int)` ... are classes created at run time (rt_cls.inc). Their instances are
 * rt_obj instances that hold the builtin value they are made of, the payload, in the rt_val that follows the header (rt_pobj; rt_class.size). The
 * builtin types of rt.h (rt_type_list, rt_type_dict, ...) stand on the mro of such a class, and at their place on the mro the lookups of rt_obj.inc
 * (mro_method, obj_find, class_find, super_find) find the natives of this file: the special methods of the builtin (`__len__`, `__getitem__`,
 * `__eq__`, `__add__`, ...) and its other methods (`append`, `update`, ...), as functions that take the instance first and act on its payload.
 * A user class between the subclass and the builtin on the mro wins over them, as in CPython, and `super().__setitem__(k, v)`, `dict.update(self, x)`
 * and `list.append(l, x)` reach them. A mutable payload (list, dict, set, bytearray) starts empty and `__init__` fills it; an immutable one (tuple,
 * str, int, float, bytes, frozenset) is made by the `__new__` of the builtin, with the arguments of the call (cls_alloc). docs/DESIGN.md "Classes
 * that derive from a builtin type". */

enum { PLK_NONE, PLK_LIST, PLK_DICT, PLK_SET, PLK_FROZENSET, PLK_TUPLE, PLK_STR, PLK_INT, PLK_FLOAT, PLK_COMPLEX, PLK_BYTES, PLK_BYTEARRAY };
_Static_assert(PLK_BYTEARRAY <= 15, "PLK_* must fit in bits 8..11 of rt_class.ready");

/* which builtin type with a payload is the class m (0: none) */
static int pl_kind(const rt_class *m)
{
    if (!m->construct) return PLK_NONE;
    if (m == &rt_type_list) return PLK_LIST;
    if (m == &rt_type_dict) return PLK_DICT;
    if (m == &rt_type_set) return PLK_SET;
    if (m == &rt_type_frozenset) return PLK_FROZENSET;
    if (m == &rt_type_tuple) return PLK_TUPLE;
    if (m == &rt_type_str) return PLK_STR;
    if (m == &rt_type_int) return PLK_INT;
    if (m == &rt_type_float) return PLK_FLOAT;
    if (m == &rt_type_complex) return PLK_COMPLEX;
    if (m == &rt_type_bytes) return PLK_BYTES;
    if (m == &rt_type_bytearray) return PLK_BYTEARRAY;
    return PLK_NONE;
}

/* the kind of the payload of the instances of c: the first builtin type with a payload on its mro */
static int pl_base_kind(rt_class *c)
{
    if (c->ready & RT_CLS_PL_READY) return (c->ready >> 8) & 0x0F;
    class_ready(c);
    int res = PLK_NONE;
    for (int32_t k = 0; k < c->nmro; k++) {
        int pk = pl_kind(c->mro[k]);
        if (pk) { res = pk; break; }
    }
    c->ready = (c->ready & ~(0x0F << 8)) | RT_CLS_PL_READY | ((res & 0x0F) << 8);
    return res;
}

static bool pl_immutable(int kind) { return kind == PLK_FROZENSET || kind == PLK_TUPLE || kind == PLK_STR || kind == PLK_INT || kind == PLK_FLOAT || kind == PLK_COMPLEX || kind == PLK_BYTES; }

static rt_class *pl_class(int kind)
{
    switch (kind) {
    case PLK_LIST: return &rt_type_list;
    case PLK_DICT: return &rt_type_dict;
    case PLK_SET: return &rt_type_set;
    case PLK_FROZENSET: return &rt_type_frozenset;
    case PLK_TUPLE: return &rt_type_tuple;
    case PLK_STR: return &rt_type_str;
    case PLK_INT: return &rt_type_int;
    case PLK_FLOAT: return &rt_type_float;
    case PLK_COMPLEX: return &rt_type_complex;
    case PLK_BYTES: return &rt_type_bytes;
    default: return &rt_type_bytearray;
    }
}

/* the empty value of a kind */
static rt_val pl_default(int kind)
{
    switch (kind) {
    case PLK_LIST: return rt_val_list(rt_list_new());
    case PLK_DICT: return rt_val_dict(rt_dict_new());
    case PLK_SET: return rt_set_empty(0);
    case PLK_FROZENSET: return rt_set_empty(1);
    case PLK_TUPLE: return rt_val_tuple(rt_tuple_new(0));
    case PLK_STR: return cstr_val("");
    case PLK_INT: return rt_val_int(0);
    case PLK_FLOAT: return rt_val_float(0.0);
    case PLK_COMPLEX: return rt_val_none();
    case PLK_BYTES: return rt_bytes_from("", 0);
    default: return rt_bytearray_from("", 0);
    }
}

/* the kind of the payload of v when v is an instance that has one */
int pl_obj_kind(rt_val v)
{
    if (!rt_val_is_obj(v) || !rt_val_obj_ptr(v) || !rt_val_obj_ptr(v)->cls) return PLK_NONE;
    return pl_base_kind(rt_val_obj_ptr(v)->cls);
}

/* v itself, or its payload when v is an instance of a class that derives from a builtin type */
rt_val pl_self(rt_val v)
{
    if (rt_val_is_obj(v) && cls_live && pl_obj_kind(v)) return ((rt_pobj *)rt_val_obj_ptr(v))->payload;
    return v;
}

/* `*v` becomes the payload when it is an instance whose payload has the tag (an int payload also counts for RT_T_INT) */
bool pl_unwrap_tag(rt_val *v, int tag)
{
    if (!rt_val_is_obj(*v) || !cls_live || !pl_obj_kind(*v)) return false;
    rt_val p = ((rt_pobj *)rt_val_obj_ptr(*v))->payload;
    if (rt_val_tag(p) != tag) return false;
    *v = p;
    return true;
}

/* isinstance(v, <builtin type of the tag>) for an instance of a class that derives from the builtin */
bool pl_obj_is_kind(rt_val v, int tag)
{
    if (!cls_live || !pl_obj_kind(v)) return false;
    rt_val p = ((rt_pobj *)rt_val_obj_ptr(v))->payload;
    if (tag == RT_T_INT) return rt_val_is_int(p) || rt_val_is_big(p);
    return rt_val_tag(p) == tag;
}

/* an instance of c: the payload is empty for a mutable kind, built by the builtin's __new__ from the arguments for an immutable one */
static rt_val cls_alloc(rt_class *c, rt_val *args, int64_t nargs)
{
    if (abc_live && rt_abc_check_abstract_hook) rt_abc_check_abstract_hook(c);
    rt_obj *o = rt_obj_new(c, c->size);
    int kind = pl_base_kind(c);
    if (kind) {
        rt_val p = pl_immutable(kind) ? pl_class(kind)->construct(args, nargs) : pl_default(kind);
        ((rt_pobj *)o)->payload = p;
    }
    return rt_val_obj(o);
}

/* may a class that has no __init__ be called with arguments? (the __new__ of an immutable builtin takes them) */
static bool pl_takes_args(rt_class *c) { return pl_immutable(pl_base_kind(c)); }

/* ---------- the special methods ---------- */

#define PL_NAMES(X)                                                                                                                                   \
    X(len) X(getitem) X(setitem) X(delitem) X(contains) X(iter) X(eq) X(ne) X(lt) X(le) X(gt) X(ge) X(hash) X(repr) X(str) X(bool) X(add) X(radd)     \
    X(iadd) X(sub) X(rsub) X(mul) X(rmul) X(imul) X(truediv) X(rtruediv) X(floordiv) X(rfloordiv) X(mod) X(rmod) X(pow) X(rpow) X(neg) X(pos)       \
    X(abs) X(invert) X(and) X(rand) X(or) X(ror) X(xor) X(rxor) X(lshift) X(rlshift) X(rshift) X(rrshift) X(int) X(float) X(index) X(format)         \
    X(init) X(ior) X(iand) X(isub) X(ixor)

#define PL_ENUM(id) PL_##id,
enum { PL_NAMES(PL_ENUM) PL_COUNT };

static rt_val pl_dunder(int id, rt_val *a, int64_t n);
#define PL_DEFINE(id)                                                                                                                                 \
    static rt_val pl_thunk_##id(rt_val *a, int64_t n) { return pl_dunder(PL_##id, a, n); }                                                              \
    static rt_func pl_func_##id = { pl_thunk_##id, "__" #id "__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
PL_NAMES(PL_DEFINE)
#define PL_FPTR(id) &pl_func_##id,
static rt_func *const pl_funcs[PL_COUNT] = { PL_NAMES(PL_FPTR) };
#define PL_NAMESTR(id) "__" #id "__",
static const char *const pl_dunder_names[PL_COUNT] = { PL_NAMES(PL_NAMESTR) };

static const rt_name *pl_dunder_rt[PL_COUNT];
#define PL_TAB_SZ 128u
static const rt_name *pl_tab_key[PL_TAB_SZ];
static int8_t pl_tab_val[PL_TAB_SZ];
static bool pl_tab_ready;

static void pl_tab_init(void)
{
    if (pl_tab_ready) return;
    pl_tab_ready = true;
    for (int i = 0; i < PL_COUNT; i++) {
        const rt_name *nm = rt_name_c(pl_dunder_names[i]);
        pl_dunder_rt[i] = nm;
        uint32_t j = (uint32_t)((uint64_t)nm->id * 2654435761u) & (PL_TAB_SZ - 1u);
        while (pl_tab_key[j]) j = (j + 1u) & (PL_TAB_SZ - 1u);
        pl_tab_key[j] = nm;
        pl_tab_val[j] = (int8_t)i;
    }
}

static int pl_id_of(const rt_name *n)
{
    if (!pl_tab_ready) pl_tab_init();
    uint32_t j = (uint32_t)((uint64_t)n->id * 2654435761u) & (PL_TAB_SZ - 1u);
    while (pl_tab_key[j]) {
        if (pl_tab_key[j] == n) return (int)pl_tab_val[j];
        j = (j + 1u) & (PL_TAB_SZ - 1u);
    }
    return -1;
}

#define PM(id) ((uint64_t)1 << PL_##id)
#define PM_CMP (PM(eq) | PM(ne) | PM(lt) | PM(le) | PM(gt) | PM(ge))
#define PM_NUM (PM(add) | PM(radd) | PM(sub) | PM(rsub) | PM(mul) | PM(rmul) | PM(truediv) | PM(rtruediv) | PM(floordiv) | PM(rfloordiv) | PM(mod) | PM(rmod) | \
                PM(pow) | PM(rpow) | PM(neg) | PM(pos) | PM(abs) | PM_CMP | PM(hash) | PM(repr) | PM(bool) | PM(int) | PM(float) | PM(format))

/* the special methods that the builtin type of the kind has */
static uint64_t pl_mask(int kind)
{
    switch (kind) {
    case PLK_LIST: return PM(len) | PM(getitem) | PM(setitem) | PM(delitem) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(add) | PM(radd) | PM(iadd) | PM(mul) | PM(rmul) | PM(imul) | PM(init);
    case PLK_DICT: return PM(len) | PM(getitem) | PM(setitem) | PM(delitem) | PM(contains) | PM(iter) | PM(eq) | PM(ne) | PM(hash) | PM(repr) | PM(or) | PM(ror) | PM(ior) | PM(init);
    case PLK_SET: return PM(len) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(and) | PM(rand) | PM(or) | PM(ror) | PM(xor) | PM(rxor) | PM(sub) | PM(rsub) | PM(iand) | PM(ior) | PM(ixor) | PM(isub) | PM(init);
    case PLK_FROZENSET: return PM(len) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(and) | PM(rand) | PM(or) | PM(ror) | PM(xor) | PM(rxor) | PM(sub) | PM(rsub);
    case PLK_TUPLE: return PM(len) | PM(getitem) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(add) | PM(radd) | PM(mul) | PM(rmul);
    case PLK_STR: return PM(len) | PM(getitem) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(str) | PM(add) | PM(radd) | PM(mul) | PM(rmul) | PM(mod) | PM(format);
    case PLK_INT: return PM_NUM | PM(index) | PM(invert) | PM(and) | PM(rand) | PM(or) | PM(ror) | PM(xor) | PM(rxor) | PM(lshift) | PM(rlshift) | PM(rshift) | PM(rrshift);
    case PLK_FLOAT: return PM_NUM;
    case PLK_COMPLEX: return PM(add) | PM(radd) | PM(sub) | PM(rsub) | PM(mul) | PM(rmul) | PM(truediv) | PM(rtruediv) | PM(pow) | PM(rpow) | PM(neg) | PM(pos) | PM(abs) | PM(eq) | PM(ne) | PM(hash) | PM(repr) | PM(bool) | PM(format);
    case PLK_BYTES: return PM(len) | PM(getitem) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(add) | PM(radd) | PM(mul) | PM(rmul) | PM(mod);
    case PLK_BYTEARRAY: return PM(len) | PM(getitem) | PM(setitem) | PM(delitem) | PM(contains) | PM(iter) | PM_CMP | PM(hash) | PM(repr) | PM(add) | PM(radd) | PM(mul) | PM(rmul) | PM(mod) | PM(init);
    default: return 0;
    }
}

/* a method of the builtin type that is not a special method */
static rt_val pl_samples[PLK_BYTEARRAY + 1];
static bool pl_samples_made[PLK_BYTEARRAY + 1];
static bool pl_samples_rooted;

static bool pl_has_method(int kind, const rt_name *n)
{
    switch (kind) {
    case PLK_SET: return builtin_pl_has_method_nm(RT_T_SET, 0, n);
    case PLK_FROZENSET: return builtin_pl_has_method_nm(RT_T_SET, 1, n);
    case PLK_BYTES: return builtin_pl_has_method_nm(RT_T_BYTES, 0, n);
    case PLK_BYTEARRAY: return builtin_pl_has_method_nm(RT_T_BYTEARRAY, 0, n);
    case PLK_COMPLEX: return builtin_pl_has_method_nm(RT_T_COMPLEX, 0, n);
    default: break;
    }
    if (!pl_samples_made[kind]) {
        if (!pl_samples_rooted) { pl_samples_rooted = true; rt_gc_add_root(pl_samples, sizeof pl_samples); }
        pl_samples[kind] = pl_default(kind);
        pl_samples_made[kind] = true;
    }
    rt_val tmp;
    return builtin_member_nm(pl_samples[kind], n, &tmp) != 0;
}

/* a method of the builtin as a function that takes the receiver first (an instance or the builtin value itself): the name is its environment */
static rt_val pl_meth_thunk(rt_val *a, int64_t n)
{
    if (n < 2) rt_fail("TypeError", "descriptor needs an object");
    return rt_val_call_method(pl_self(a[1]), rt_val_str_ptr(a[0])->p, a + 2, n - 2);
}

static rt_val pl_method_func(const rt_name *n)
{
    rt_func *f = rt_alloc_kind(sizeof *f, RT_GCK_FUNC);
    f->fn = pl_meth_thunk;
    f->name = n->s.p;
    f->nparams = -1;
    f->env = rt_val_str(n->s);
    f->has_env = 1;
    return rt_val_func(f);
}

static rt_val cls_native_new(rt_val *a, int64_t n);
static rt_func pl_new_funcs[PLK_BYTEARRAY + 1] = {
    { NULL, NULL, -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "list.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "dict.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "set.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "frozenset.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "tuple.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "str.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "int.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "float.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "complex.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "bytes.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
    { cls_native_new, "bytearray.__new__", -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 },
};

/* the attribute n of the builtin type m (a class of the mro that is one of them), as a function that takes the receiver first */
static bool pl_member(rt_class *m, const rt_name *n, rt_val *out)
{
    int kind = pl_kind(m);
    if (!kind) return false;
    if (n->wk == RT_WK_NEW) { *out = rt_val_func(&pl_new_funcs[kind]); return true; }
    if (n->flags & RT_NMF_DUNDER) {
        int id = pl_id_of(n);
        if (id < 0 || !((pl_mask(kind) >> id) & 1)) return false;
        *out = rt_val_func(pl_funcs[id]);
        return true;
    }
    if (!pl_has_method(kind, n)) return false;
    *out = pl_method_func(n);
    return true;
}

/* is the first `name` found on the mro of c the native of the builtin (not a method of a class of the program)? */
static bool pl_native_is(rt_class *c, int id)
{
    if (!pl_tab_ready) pl_tab_init();
    rt_val fn;
    if (!mro_method(c, pl_dunder_rt[id], &fn)) return false;
    return rt_val_is_func(fn) && rt_val_func_ptr(fn) == pl_funcs[id];
}

/* for x in instance: the payload is iterated itself when the class does not define __iter__ */
static bool pl_iter(rt_val o, rt_iter *it)
{
    if (!pl_obj_kind(o) || !pl_native_is(rt_val_obj_ptr(o)->cls, PL_iter)) return false;
    *it = rt_val_iter(((rt_pobj *)rt_val_obj_ptr(o))->payload);
    return true;
}

/* the hash of an instance as a dict key: the __hash__ of a class of the program, else the hash of the builtin value it holds */
static int64_t pl_obj_hash(rt_val o, const char **bad)
{
    rt_val fn;
    rt_class *c = rt_val_obj_ptr(o)->cls;
    if (!mro_method(c, rt_wk(RT_WK_HASH), &fn)) return mix64((uint64_t)(uintptr_t)rt_val_obj_ptr(o));
    if (rt_val_is_func(fn) && rt_val_func_ptr(fn) == pl_funcs[PL_hash]) {
        int64_t h = py_hash(((rt_pobj *)rt_val_obj_ptr(o))->payload, bad);
        if (*bad) *bad = c->name;
        return h;
    }
    rt_val r = call_self(fn, o, NULL, 0);
    if (rt_val_is_big(r)) {
        rt_int iv;
        int64_t h = rt_big_to_i64(r, &iv) ? iv : rt_big_hash(r);
        return h == -1 ? -2 : h;
    }
    if (!rt_val_is_int(r) && !rt_val_is_bool(r)) rt_fail("TypeError", "__hash__ method should return an integer");
    return rt_val_i48(r) == -1 ? -2 : rt_val_i48(r);
}

/* hash(x) of an instance that holds a builtin value and does not define __hash__: CPython's hash of the value */
bool pl_obj_py_hash(rt_val o, const char **bad, int64_t *out)
{
    if (!cls_live || !pl_obj_kind(o) || !pl_native_is(rt_val_obj_ptr(o)->cls, PL_hash)) return false;
    *out = py_hash(((rt_pobj *)rt_val_obj_ptr(o))->payload, bad);
    if (*bad) *bad = rt_val_obj_ptr(o)->cls->name;
    return true;
}

/* x[a:b] of an instance that holds a list, tuple, str or bytes and does not define __getitem__: x becomes its payload */
bool pl_slice_payload(rt_val *x)
{
    if (!cls_live || !pl_obj_kind(*x) || !pl_native_is(rt_val_obj_ptr(*x)->cls, PL_getitem)) return false;
    *x = ((rt_pobj *)rt_val_obj_ptr(*x))->payload;
    return true;
}

static _Noreturn void pl_argc_fail(int id, int64_t given, int64_t want)
{
    rt_fail_fmt("TypeError", "%s expected %lld argument%s, got %lld", pl_dunder_names[id], (long long)want, want == 1 ? "" : "s", (long long)given);
}
#define PL_ARGC(want) do { if (n - 1 != (want)) pl_argc_fail(id, n - 1, (want)); } while (0)

/* the repr of a set or frozenset subclass: the class name, then the braces of the elements (or empty parentheses) */
static rt_str pl_set_repr(rt_val self, rt_val p)
{
    rt_str s = rt_val_repr(p);
    const char *brace = (const char *)memchr(s.p, '{', (size_t)s.len);
    const char *end = s.p + s.len;
    if (brace && brace != s.p) end -= 1;                      /* frozenset repr wraps the braces in parentheses: drop the closing parenthesis too */
    size_t mark = g_sb.len;
    sb_puts(rt_val_obj_ptr(self)->cls->name);
    sb_putc('(');
    if (brace) sb_put(brace, end - brace);
    sb_putc(')');
    return sb_take(mark);
}

/* a.__init__(args) of a list, dict, set or bytearray: the payload is emptied and filled from the argument */
static rt_val pl_init(rt_val *a, int64_t n, int kind, rt_val p)
{
    if (kind == PLK_BYTEARRAY) {
        rt_val init_ba = pl_class(PLK_BYTEARRAY)->construct(a + 1, n - 1);
        rt_bytes *dst = rt_val_bytes_ptr(p);
        rt_bytes *src = rt_val_bytes_ptr(init_ba);
        dst->p = src->p;
        dst->len = src->len;
        dst->cap = src->cap;
        return rt_val_none();
    }
    const char *tn = kind == PLK_LIST ? "list" : kind == PLK_DICT ? "dict" : "set";
    if (n > 2) rt_fail_fmt("TypeError", "%s expected at most 1 argument, got %lld", tn, (long long)(n - 1));
    if (kind == PLK_LIST) {
        rt_val_list_ptr(p)->len = 0;
        if (n == 2) rt_list_extend(rt_val_list_ptr(p), a[1]);
    } else if (kind == PLK_DICT) {
        if (n == 2) dict_update_from(rt_val_dict_ptr(p), a[1]);
    } else if (kind == PLK_SET) {
        rt_val_call_method(p, "clear", NULL, 0);
        if (n == 2) rt_val_call_method(p, "update", a + 1, 1);
    }
    return rt_val_none();
}

static rt_val pl_dunder(int id, rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor needs an object");
    rt_val self = a[0];
    int kind = pl_obj_kind(self);
    rt_val p = kind ? ((rt_pobj *)rt_val_obj_ptr(self))->payload : self;
    rt_val o = n > 1 ? pl_self(a[1]) : p;
    switch (id) {
    case PL_len: PL_ARGC(0); return rt_val_int(rt_val_len(p));
    case PL_getitem:
        PL_ARGC(1);
        if (kind == PLK_DICT) {                                 /* dict.__getitem__ calls __missing__ of the class for an absent key */
            rt_val r, fn;
            if (rt_dict_lookup(rt_val_dict_ptr(p), a[1], &r)) return r;
            if (mro_method(rt_val_obj_ptr(self)->cls, rt_wk(RT_WK_MISSING), &fn)) return call_self(fn, self, &a[1], 1);
        }
        return rt_val_getitem(p, a[1]);
    case PL_setitem: PL_ARGC(2); rt_val_setitem(p, a[1], a[2]); return rt_val_none();
    case PL_delitem: PL_ARGC(1); rt_val_delitem(p, a[1]); return rt_val_none();
    case PL_contains: PL_ARGC(1); return rt_val_bool(rt_val_contains(p, a[1]));
    case PL_iter: PL_ARGC(0); return rt_iter_builtin(p, 0, rt_val_none());
    case PL_eq: PL_ARGC(1); return rt_val_bool(rt_val_eq(p, o));
    case PL_ne: PL_ARGC(1); return rt_val_bool(rt_val_ne(p, o));
    case PL_lt: PL_ARGC(1); return rt_val_bool(rt_val_lt(p, o));
    case PL_le: PL_ARGC(1); return rt_val_bool(rt_val_le(p, o));
    case PL_gt: PL_ARGC(1); return rt_val_bool(rt_val_gt(p, o));
    case PL_ge: PL_ARGC(1); return rt_val_bool(rt_val_ge(p, o));
    case PL_hash:
        PL_ARGC(0);
        if (rt_val_is_list(p) || rt_val_is_dict(p) || rt_val_is_bytearray(p) || (rt_val_is_set(p) && !rt_val_set_ptr(p)->frozen)) rt_fail_fmt("TypeError", "unhashable type: '%s'", tag_name(self));
        return rt_f3_hash(&p, 1);
    case PL_repr:
        PL_ARGC(0);
        if (kind && rt_val_is_set(p)) return rt_val_str(pl_set_repr(self, p));
        return rt_val_str(rt_val_repr(p));
    case PL_str: PL_ARGC(0); return rt_val_is_str(p) ? p : rt_val_str(rt_val_to_str(p));
    case PL_bool: PL_ARGC(0); return rt_val_bool(rt_val_truthy(p));
    case PL_add: PL_ARGC(1); return rt_val_add(p, o);
    case PL_radd: PL_ARGC(1); return rt_val_add(o, p);
    case PL_sub: PL_ARGC(1); return rt_val_sub(p, o);
    case PL_rsub: PL_ARGC(1); return rt_val_sub(o, p);
    case PL_mul: PL_ARGC(1); return rt_val_mul(p, o);
    case PL_rmul: PL_ARGC(1); return rt_val_mul(o, p);
    case PL_truediv: PL_ARGC(1); return rt_val_truediv(p, o);
    case PL_rtruediv: PL_ARGC(1); return rt_val_truediv(o, p);
    case PL_floordiv: PL_ARGC(1); return rt_val_floordiv(p, o);
    case PL_rfloordiv: PL_ARGC(1); return rt_val_floordiv(o, p);
    case PL_mod: PL_ARGC(1); return rt_val_mod(p, o);
    case PL_rmod: PL_ARGC(1); return rt_val_mod(o, p);
    case PL_pow: PL_ARGC(1); return rt_val_pow(p, o);
    case PL_rpow: PL_ARGC(1); return rt_val_pow(o, p);
    case PL_neg: PL_ARGC(0); return rt_val_neg(p);
    case PL_pos: PL_ARGC(0); return rt_val_pos(p);
    case PL_abs: PL_ARGC(0); return rt_val_abs(p);
    case PL_invert: PL_ARGC(0); return rt_val_invert(p);
    case PL_and: PL_ARGC(1); return rt_val_and(p, o);
    case PL_rand: PL_ARGC(1); return rt_val_and(o, p);
    case PL_or: PL_ARGC(1); return rt_val_or(p, o);
    case PL_ror: PL_ARGC(1); return rt_val_or(o, p);
    case PL_xor: PL_ARGC(1); return rt_val_xor(p, o);
    case PL_rxor: PL_ARGC(1); return rt_val_xor(o, p);
    case PL_lshift: PL_ARGC(1); return rt_val_shl(p, o);
    case PL_rlshift: PL_ARGC(1); return rt_val_shl(o, p);
    case PL_rshift: PL_ARGC(1); return rt_val_shr(p, o);
    case PL_rrshift: PL_ARGC(1); return rt_val_shr(o, p);
    case PL_int: PL_ARGC(0); return rt_val_to_int(p);
    case PL_float: PL_ARGC(0); return rt_val_to_float(p);
    case PL_index: PL_ARGC(0); return p;
    case PL_format:
        PL_ARGC(1);
        {
            rt_val sp = a[1];
            if (!rt_unwrap_str(&sp)) rt_fail_fmt("TypeError", "__format__() argument must be str, not %s", tag_name(sp));
            return rt_val_str(rt_val_format(p, *rt_val_str_ptr(sp)));
        }
    case PL_init:
        if (!kind) rt_fail_fmt("TypeError", "descriptor '__init__' requires a '%s' object", "builtin");
        return pl_init(a, n, kind, p);
    case PL_iadd:                                               /* list += any iterable: in place */
        PL_ARGC(1);
        rt_list_extend(rt_val_list_ptr(p), a[1]);
        return self;
    case PL_imul: {                                             /* list *= n: in place */
        PL_ARGC(1);
        rt_list *nl = rt_list_repeat(rt_val_list_ptr(p), vcount(a[1]));
        rt_val_list_ptr(p)->u = nl->u;
        rt_val_list_ptr(p)->kind = nl->kind;
        rt_val_list_ptr(p)->len = nl->len;
        rt_val_list_ptr(p)->cap = nl->cap;
        return self;
    }
    case PL_ior:
        PL_ARGC(1);
        if (rt_val_is_dict(p)) rt_val_dict_ior(p, a[1]); else rt_val_ior(p, o);
        return self;
    case PL_iand: PL_ARGC(1); rt_val_iand(p, o); return self;
    case PL_isub: PL_ARGC(1); rt_val_isub(p, o); return self;
    case PL_ixor: PL_ARGC(1); rt_val_ixor(p, o); return self;
    default: break;
    }
    /* every id of PL_NAMES has a case above, so this point is unreachable; reaching it is an internal error, never a Python exception */
    rt_unreachable();
}

/* a call of the native __init__ of a dict with keyword arguments (dict.__init__(self, m, **kw)) */
static bool pl_native_kw(const rt_func *f, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out)
{
    if (f != &pl_func_init || npos < 1 || pl_obj_kind(pos[0]) != PLK_DICT) return false;
    rt_val p = ((rt_pobj *)rt_val_obj_ptr(pos[0]))->payload;
    if (npos > 2) rt_fail_fmt("TypeError", "dict expected at most 1 argument, got %lld", (long long)(npos - 1));
    if (npos == 2) dict_update_from(rt_val_dict_ptr(p), pos[1]);
    for (int64_t i = 0; i < nkw; i++) rt_dict_set(rt_val_dict_ptr(p), cstr_val(kn[i]), kv[i]);
    *out = rt_val_none();
    return true;
}
