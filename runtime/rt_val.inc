/* canopy runtime, part 4: the generic tagged-value operations (rt_val_*). Included by rt.c after rt_cont.inc. */

#define IS_SEQ(v) (rt_val_is_str((v)) ||rt_val_is_list((v)) ||rt_val_is_tuple((v)))
static _Noreturn void index_type_error(const char *what, rt_val i);

/* ---------- range values with bounds or a length beyond int64 ----------
 * A range with such a bound, or with more than 2**63 - 1 items, keeps its bounds in r->big (rt_val_range_lazy). Its items, slices, membership,
 * equality and repr are computed here in ints of any size with the arithmetic of CPython's rangeobject.c. */

static bool range_pint_of(rt_val x, rt_pint *out)                /* an int, a bool or a float with an integer value, as an int of any size */
{
    if (IS_INTLIKE(x)) { *out = rt_val_to_pint(x); return true; }
    if (rt_val_is_float(x)) {
        double f = rt_val_flt(x);
        if (!isfinite(f) || f != floor(f)) return false;
        *out = (f >= -9223372036854775808.0 && f < 9223372036854775808.0) ? rt_pi((rt_int)f) : rt_val_to_pint(rt_big_from_double(f));
        return true;
    }
    return false;
}

static bool range_find_pint(const rt_range *r, rt_pint v, rt_pint *pos)      /* the position of the integer v among the items */
{
    rt_pint st, sp, stp;
    range_bounds(r, &st, &sp, &stp);
    rt_pint len = range_len_pint(r);
    if (!rt_itruth(len)) return false;
    rt_pint d = rt_isub(v, st);
    if (rt_itruth(rt_imod(d, stp))) return false;                      /* between two items */
    rt_pint q = rt_ifloordiv(d, stp);
    if (rt_ilt(q, rt_pi(0)) || !rt_ilt(q, len)) return false;
    *pos = q;
    return true;
}

bool range_search(const rt_range *r, rt_val x, rt_pint *pos)     /* x equals an item: the position of the first one */
{
    if (rt_val_is_obj(x)) {                                       /* an instance: its __eq__ decides, so the items are compared one by one like CPython's iteration */
        rt_val rv = rt_val_range_ptr_val((rt_range *)r);
        rt_iter it = rt_val_iter(rv);
        rt_val e;
        int64_t k = 0;
        while (rt_iter_next(&it, &e)) {
            if (rt_val_eq(e, x)) { *pos = rt_pi(k); return true; }
            k++;
        }
        return false;
    }
    rt_pint v;
    return range_pint_of(x, &v) && range_find_pint(r, v, pos);
}

static bool range_eq_big(const rt_range *x, const rt_range *y)          /* == where a range has big[] */
{
    rt_pint lx = range_len_pint(x), ly = range_len_pint(y);
    if (rt_ine(lx, ly)) return false;
    if (!rt_itruth(lx)) return true;                                   /* two empty ranges are equal */
    rt_pint sx, ex, px, sy, ey, py;
    range_bounds(x, &sx, &ex, &px);
    range_bounds(y, &sy, &ey, &py);
    return rt_ieq(sx, sy) && (rt_ieq(lx, rt_pi(1)) || rt_ieq(px, py));
}

/* r[i] where r has big[] or i is beyond int64: CPython's compute_item */
static rt_val range_item_pint(const rt_range *r, rt_val i)
{
    rt_pint st, sp, stp;
    range_bounds(r, &st, &sp, &stp);
    rt_pint len = range_len_pint(r), k = rt_val_to_pint(i);
    if (rt_ilt(k, rt_pi(0))) k = rt_iadd(k, len);
    if (rt_ilt(k, rt_pi(0)) || !rt_ilt(k, len)) rt_fail("IndexError", "range object index out of range");
    return rt_pint_to_val(rt_iadd(st, rt_imul(k, stp)));
}

static rt_pint slice_pint(rt_val v)                                     /* a bound of a slice of a range, as an int of any size */
{
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) v = idx;
    if (!IS_INTLIKE(v)) rt_fail("TypeError", "slice indices must be integers or None or have an __index__ method");
    return rt_val_to_pint(v);
}

/* r[a:b:c] where r has big[] or a bound of the slice is beyond int64: CPython's compute_slice with _PySlice_GetLongIndices */
static rt_val range_slice_pint(const rt_range *r, rt_val a, rt_val b, rt_val c)
{
    rt_pint st0, sp0, stp0;
    range_bounds(r, &st0, &sp0, &stp0);
    rt_pint len = range_len_pint(r), zero = rt_pi(0), one = rt_pi(1);
    rt_pint step = rt_val_is_none(c) ? one : slice_pint(c);          /* the step first (0 is an error), then start, then stop */
    if (!rt_itruth(step)) rt_fail("ValueError", "slice step cannot be zero");
    bool neg = rt_ilt(step, zero);
    rt_pint lower = neg ? rt_pi(-1) : zero, upper = neg ? rt_isub(len, one) : len;
    rt_val ends[2] = { a, b };
    rt_pint at[2];
    for (int k = 0; k < 2; k++) {
        if (rt_val_is_none(ends[k])) { at[k] = (k == 0) == neg ? upper : lower; continue; }
        rt_pint x = slice_pint(ends[k]);
        if (rt_ilt(x, zero)) { x = rt_iadd(x, len); if (rt_ilt(x, lower)) x = lower; }
        else if (rt_igt(x, upper)) x = upper;
        at[k] = x;
    }
    return rt_val_rangep(rt_iadd(st0, rt_imul(at[0], stp0)), rt_iadd(st0, rt_imul(at[1], stp0)), rt_imul(stp0, step));
}

const char *tag_name(rt_val v)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT: case RT_T_BIG: return "int";
    case RT_T_FLOAT: return "float";
    case RT_T_BOOL: return "bool";
    case RT_T_NONE: return "NoneType";
    case RT_T_STR: return "str";
    case RT_T_LIST: return "list";
    case RT_T_DICT: return rt_val_dict_ptr(v)->proxy ? "mappingproxy" : "dict";
    case RT_T_TUPLE: return "tuple";
    case RT_T_OBJ: return rt_val_obj_ptr(v)->cls ? rt_val_obj_ptr(v)->cls->name : "object";
    case RT_T_CLASS: return "type";
    case RT_T_FUNC: return "function";
    case RT_T_VIEW: return rt_val_view_ptr(v)->kind == RT_VIEW_KEYS ? "dict_keys" : rt_val_view_ptr(v)->kind == RT_VIEW_VALUES ? "dict_values" : "dict_items";
    case RT_T_RANGE: return "range";
    case RT_T_BOUND: return "method";
    case RT_T_SET: return rt_val_set_ptr(v)->frozen ? "frozenset" : "set";
    case RT_T_BYTES: return "bytes";
    case RT_T_BYTEARRAY: return "bytearray";
    case RT_T_MEMVIEW: return "memoryview";
    case RT_T_COMPLEX: return "complex";
    case RT_T_PYOBJ: return rt_pybridge_ops ? rt_pybridge_ops->type_name(v) : "object";
    default: return "object";
    }
}

rt_str rt_val_type_name(rt_val a)
{
    if (rt_val_is_class(a)) {                       /* the type of a class is its metaclass: `type` unless the class has another */
        const char *cn = rt_val_class_ptr(rt_val_type(a))->name;
        return (rt_str){ cn, (int64_t)strlen(cn) };
    }
    const char *n = tag_name(a);
    return (rt_str){ n, (int64_t)strlen(n) };
}

rt_bool rt_val_isinstance_kind(rt_val v, int kind)
{
    if (rt_val_is_pyobj(v) && rt_pybridge_ops) return rt_pybridge_ops->isinstance_kind(v, kind);
    if (kind == RT_T_INT) return rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v) || (rt_val_is_obj(v) && rt_cls_ops && rt_cls_ops->pl_obj_is_kind(v, kind));
    return rt_val_tag(v) == kind || (rt_val_is_obj(v) && rt_cls_ops && rt_cls_ops->pl_obj_is_kind(v, kind));
}

/* ---------- boxing / unboxing ---------- */

rt_val rt_val_str(rt_str s)
{
    rt_str_box *p = rt_alloc_kind_uninit(sizeof *p, RT_GCK_PTR0);
    p->s = s;
    p->py_hash = -1;
    return rt_val_str_ptr_val(&p->s);
}

_Noreturn void expected(const char *what, rt_val v) { rt_fail_fmt("TypeError", "expected %s, got %s", what, tag_name(v)); }

/* Try to coerce an object via int-subclass payload or __index__ (PyNumber_Index). */
bool rt_obj_try_index(rt_val v, rt_val *out)
{
    if (!rt_val_is_obj(v)) return false;
    rt_val u = v;
    if (rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&u, RT_T_INT)) { *out = u; return true; }
    rt_val idx;
    if (obj_dunder_nm(v, rt_wk(RT_WK_INDEX), NULL, 0, &idx)) {
        if (rt_val_is_obj(idx) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&idx, RT_T_INT);
        if (rt_val_is_int(idx) || rt_val_is_bool(idx) || rt_val_is_big(idx)) { *out = idx; return true; }
        rt_fail_fmt("TypeError", "%s.__index__() must return an int, not %s", tag_name(v), tag_name(idx));
    }
    return false;
}

rt_int rt_val_as_int(rt_val v)
{
    if (rt_val_is_pyobj(v) && rt_pybridge_ops) v = rt_pybridge_ops->to_index(v);
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) {
        if (rt_val_is_bool(idx)) return rt_val_i48(idx);
        v = idx;
    }
    if (rt_val_is_int(v)) return rt_val_i48(v);
    if (rt_val_is_big(v)) {
        rt_int i;
        if (rt_big_to_i64(v, &i)) return i;
        rt_big_index_fail(1);
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}
/* a Value used as a repeat count (`xs * v`, `xs *= v`): an int or a bool, else CPython's TypeError */
rt_int rt_val_count(rt_val v)
{
    if (rt_val_is_pyobj(v) && rt_pybridge_ops) v = rt_pybridge_ops->to_index(v);
    if (rt_val_is_obj(v)) {
        if (rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
        if (rt_val_is_obj(v)) {
            rt_val idx;
            if (obj_dunder_nm(v, rt_wk(RT_WK_INDEX), NULL, 0, &idx)) {
                if (rt_val_is_int(idx) || rt_val_is_bool(idx)) return rt_val_i48(idx);
                if (rt_val_is_big(idx)) {
                    rt_int i;
                    if (rt_big_to_i64(idx, &i)) return i;
                    rt_big_index_fail(1);
                }
                rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(idx));
            }
        }
    }
    if (rt_val_is_bool(v) || rt_val_is_int(v)) return rt_val_i48(v);
    if (rt_val_is_big(v)) {
        rt_int i;
        if (rt_big_to_i64(v, &i)) return i;
        rt_big_index_fail(1);
    }
    rt_fail_fmt("TypeError", "can't multiply sequence by non-int of type '%s'", tag_name(v));
}
rt_pint rt_val_as_pint(rt_val v)    /* a Value that must be an int (enumerate's start, an int slot): the text of __index__ */
{
    if (rt_val_is_pyobj(v) && rt_pybridge_ops) v = rt_pybridge_ops->to_index(v);
    if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_INT);
    if (!rt_val_is_int(v) && !rt_val_is_big(v)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    return rt_val_to_pint(v);
}
rt_float rt_val_as_float(rt_val v) { if (!rt_val_is_float(v)) expected("float", v); return rt_val_flt(v); }
rt_bool rt_val_as_bool(rt_val v) { if (!rt_val_is_bool(v)) expected("bool", v); return rt_val_i48(v) != 0; }
rt_str rt_val_as_str(rt_val v) { if (!rt_val_is_str(v) && !(rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&v, RT_T_STR))) expected("str", v); return *rt_val_str_ptr(v); }
rt_none rt_val_as_none(rt_val v) { if (!rt_val_is_none(v)) expected("None", v); return RT_NONE; }
rt_list *rt_val_as_list(rt_val v) { if (!rt_val_is_list(v) && !(rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&v, RT_T_LIST))) expected("list", v); return rt_val_list_ptr(v); }
rt_dict *rt_val_as_dict(rt_val v) { if (!rt_val_is_dict(v) && !(rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&v, RT_T_DICT))) expected("dict", v); return rt_val_dict_ptr(v); }
rt_tuple *rt_val_as_tuple(rt_val v) { if (!rt_val_is_tuple(v) && !(rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&v, RT_T_TUPLE))) expected("tuple", v); return rt_val_tuple_ptr(v); }
rt_obj *rt_val_as_obj(rt_val v) { if (!rt_val_is_obj(v)) expected("object", v); return rt_val_obj_ptr(v); }
rt_class *rt_val_as_class(rt_val v) { if (!rt_val_is_class(v)) expected("class", v); return rt_val_class_ptr(v); }
rt_func *rt_val_as_func(rt_val v) { if (!rt_val_is_func(v)) expected("function", v); return rt_val_func_ptr(v); }
rt_num rt_val_as_num(rt_val v) { if (!IS_NUM(v)) expected("number", v); return v; }

/* ---------- equality and ordering ---------- */

static rt_bool view_contains(const rt_view *w, rt_val item);

static rt_val view_item(const rt_view *w, const rt_dict_entry *e)
{
    if (w->kind != RT_VIEW_ITEMS) return e->key;
    rt_val kv[2] = { e->key, e->value };
    return rt_val_tuple(rt_tuple_from(2, kv));
}

/* keys()/items() views compare like sets, also against a set or frozenset; values() views compare only by identity */
static rt_bool view_eq(rt_val a, rt_val b)
{
    const rt_view *x = rt_val_is_view(a) ? rt_val_view_ptr(a) : rt_val_view_ptr(b);
    rt_val other = rt_val_is_view(a) ? b : a;
    if (x->kind == RT_VIEW_VALUES) return rt_val_is_view(a) && rt_val_is_view(b) && rt_val_view_ptr(a) == rt_val_view_ptr(b);
    if (rt_val_is_view(other)) {
        const rt_view *y = rt_val_view_ptr(other);
        if (x == y) return true;
        if (y->kind == RT_VIEW_VALUES || x->d->len != y->d->len) return false;
        rt_enter();
        for (int64_t i = 0; i < x->d->nent; i++) {
            const rt_dict_entry *e = &x->d->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (!view_contains(y, view_item(x, e))) { rt_leave(); return false; }
        }
        rt_leave();
        return true;
    }
    if (rt_val_is_set(other)) {
        if ((int64_t)rt_val_set_ptr(other)->used != x->d->len) return false;
        rt_enter();
        for (int64_t i = 0; i < x->d->nent; i++) {
            const rt_dict_entry *e = &x->d->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (!rt_set_ops->has(rt_val_set_ptr(other), view_item(x, e))) { rt_leave(); return false; }
        }
        rt_leave();
        return true;
    }
    return false;
}

#define RT_EQ_RARE ((1u << RT_T_OBJ) | (1u << RT_T_CLASS) | (1u << RT_T_VIEW) | (1u << RT_T_BYTES) | (1u << RT_T_BYTEARRAY) | (1u << RT_T_MEMVIEW))
_Static_assert(RT_T_OBJ < 32 && RT_T_VIEW < 32 && RT_T_BYTES < 32 && RT_T_BYTEARRAY < 32 && RT_T_MEMVIEW < 32, "the tags of instances, views and bytes fit a 32-bit mask");

/* The instance paths of the generic operations live in these helpers, which return the result (RT_T_DUMMY: no special method answered), so that
 * no address-taken local sits in the frame of the number-only paths: with such a local the compiler gave every call of rt_val_add and friends a
 * larger frame, and the Value-heavy bench programs ran 3 to 8 % slower than before instances had special methods (measured, docs/STATUS.md M5).
 * The helpers used to be marked noinline, a compiler attribute; plain C11 has none. Measured with the whole portable change, noinline gone included
 * (bench/compare.py, best of 7 interleaved, against the build that still had it): value_tree +2.4 %, value_untyped +1.4 %, class_particles -1.5 %,
 * all inside the noise of those short runs. */
static rt_val obj_cmp_val(const rt_name *m, const rt_name *rm, rt_val a, rt_val b)
{
    rt_val r;
    if (rt_obj_cmp_nm(m, rm, a, b, &r)) return r;
    r = rt_val_dummy();
    return r;
}

static rt_val obj_binop_val(const rt_name *m, const rt_name *rm, rt_val a, rt_val b)
{
    rt_val r;
    if (rt_obj_binop_nm(m, rm, a, b, &r)) return r;
    r = rt_val_dummy();
    return r;
}

static rt_val obj_unary_val(rt_val a, const rt_name *m)
{
    rt_val r;
    if (rt_obj_special_nm(a, m, NULL, 0, &r)) return r;
    r = rt_val_dummy();
    return r;
}

static rt_val obj_iadd_val(rt_val a, rt_val b)
{
    rt_val r;
    if (rt_obj_special_nm(a, rt_wk(RT_WK_IADD), &b, 1, &r) && !rt_is_not_impl_obj(r)) return r;
    r = rt_val_dummy();
    return r;
}

static rt_val val_eq_val(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_val_bool(rt_num_cmp(a, b) == 0);
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) return rt_pybridge_ops->richcmp(RT_PYCMP_EQ, a, b);
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_val_bool(rt_complex_ops->eq(a, b));
    if (rt_val_tag(a) != rt_val_tag(b) || ((RT_EQ_RARE >> rt_val_tag(a)) & 1u)) {      /* the rare cases: different tags, instances (their __eq__), views */
        if (rt_val_is_obj(a) || rt_val_is_obj(b) || rt_val_is_class(a) || rt_val_is_class(b)) {
            rt_val r = obj_cmp_val(rt_wk(RT_WK_EQ), rt_wk(RT_WK_EQ), a, b);
            if (!rt_val_is_dummy(r)) return r;
        }
        if (IS_NUM(a)) return rt_val_bool(false);
        if (RT_BYTESLIKE_P(a) && RT_BYTESLIKE_P(b)) return rt_val_bool(rt_bytes_ops->eq(a, b));      /* bytes, bytearray and memoryview compare by content, across the three types */
        if (rt_val_is_view(a) || rt_val_is_view(b)) return rt_val_bool(view_eq(a, b));
        if (rt_val_tag(a) != rt_val_tag(b)) return rt_val_bool(false);
    }
    switch (rt_val_tag(a)) {
    case RT_T_NONE: return rt_val_bool(true);
    case RT_T_STR: {
        const rt_str *sa = rt_val_str_ptr(a), *sb = rt_val_str_ptr(b);
        if (sa == sb) return rt_val_bool(true);
        if (sa->len != sb->len) return rt_val_bool(false);
        int64_t ha = ((const rt_str_box *)sa)->py_hash, hb = ((const rt_str_box *)sb)->py_hash;
        if (ha != -1 && hb != -1 && ha != hb) return rt_val_bool(false);
        return rt_val_bool(sa->len == 0 || memcmp(sa->p, sb->p, (size_t)sa->len) == 0);
    }
    case RT_T_LIST: {
        if (rt_val_list_ptr(a) == rt_val_list_ptr(b)) return rt_val_bool(true);
        if (rt_val_list_ptr(a)->len != rt_val_list_ptr(b)->len) return rt_val_bool(false);
        if (rt_val_list_ptr(a)->kind == RT_LIST_INT && rt_val_list_ptr(b)->kind == RT_LIST_INT)
            return rt_val_bool(rt_val_list_ptr(a)->len == 0 || memcmp(rt_val_list_ptr(a)->u.i, rt_val_list_ptr(b)->u.i, (size_t)rt_val_list_ptr(a)->len * sizeof(rt_int)) == 0);
        rt_enter();
        for (int64_t i = 0; i < rt_val_list_ptr(a)->len && i < rt_val_list_ptr(b)->len; i++) {
            if (!rt_key_eq(rt_list_item(rt_val_list_ptr(a), i), rt_list_item(rt_val_list_ptr(b), i))) { rt_leave(); return rt_val_bool(false); }
        }
        rt_leave();
        return rt_val_bool(rt_val_list_ptr(a)->len == rt_val_list_ptr(b)->len);
    }
    case RT_T_TUPLE: {
        const rt_tuple *ta = rt_val_tuple_ptr(a), *tb = rt_val_tuple_ptr(b);
        if (ta == tb) return rt_val_bool(true);
        if (ta->len != tb->len) return rt_val_bool(false);
        if (ta->py_hash != -1 && tb->py_hash != -1 && ta->py_hash != tb->py_hash) return rt_val_bool(false);
        rt_enter();
        for (int64_t i = 0; i < ta->len; i++) if (!rt_key_eq(ta->items[i], tb->items[i])) { rt_leave(); return rt_val_bool(false); }
        rt_leave();
        return rt_val_bool(true);
    }
    case RT_T_DICT: {
        const rt_dict *x = rt_val_dict_ptr(a), *y = rt_val_dict_ptr(b);
        if (x == y) return rt_val_bool(true);
        if (x->len != y->len) return rt_val_bool(false);
        rt_enter();
        for (int64_t i = 0; i < x->nent; i++) {
            const rt_dict_entry *e = &x->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            int64_t j = dict_find((rt_dict *)y, e->key, e->hash, NULL);
            if (j < 0 || !rt_val_eq(e->value, y->ent[j].value)) { rt_leave(); return rt_val_bool(false); }
        }
        rt_leave();
        return rt_val_bool(true);
    }
    case RT_T_OBJ: return rt_val_bool(rt_val_obj_ptr(a) == rt_val_obj_ptr(b));
    case RT_T_SET: return rt_val_bool(rt_set_ops->eq(rt_val_set_ptr(a), rt_val_set_ptr(b)));
    case RT_T_CLASS: return rt_val_bool(rt_val_class_ptr(a) == rt_val_class_ptr(b));
    case RT_T_FUNC: return rt_val_bool(rt_val_func_ptr(a) == rt_val_func_ptr(b));
    case RT_T_BOUND: return rt_val_bool(rt_val_bound_ptr(a) == rt_val_bound_ptr(b) || (rt_val_tag(rt_val_bound_ptr(a)->self) == rt_val_tag(rt_val_bound_ptr(b)->self) && val_ident(rt_val_bound_ptr(a)->self) == val_ident(rt_val_bound_ptr(b)->self) && val_ident(rt_val_bound_ptr(a)->fn) == val_ident(rt_val_bound_ptr(b)->fn)));
    case RT_T_RANGE: {
        const rt_range *x = rt_val_range_ptr(a), *y = rt_val_range_ptr(b);
        if (x->big || y->big) return rt_val_bool(range_eq_big(x, y));
        if (x->len != y->len) return rt_val_bool(false);
        if (x->len == 0) return rt_val_bool(true);
        return rt_val_bool(x->start == y->start && (x->len == 1 || x->step == y->step));
    }
    default: return rt_val_bool(false);
    }
}

static rt_val val_ne_val(rt_val a, rt_val b)
{
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) return rt_pybridge_ops->richcmp(RT_PYCMP_NE, a, b);
    if (rt_val_is_obj(a) || rt_val_is_obj(b) || rt_val_is_class(a) || rt_val_is_class(b)) {
        rt_val r = obj_cmp_val(rt_wk(RT_WK_NE), rt_wk(RT_WK_NE), a, b);
        if (!rt_val_is_dummy(r)) return r;
    }
    return rt_val_bool(!rt_val_eq(a, b));
}

rt_bool rt_val_eq(rt_val a, rt_val b)
{
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) return rt_pybridge_ops->cmp_bool(RT_PYCMP_EQ, a, b);
    rt_val r = val_eq_val(a, b);
    return rt_val_is_bool(r) ? rt_val_i48(r) != 0 : rt_val_truthy(r);
}

rt_bool rt_val_ne(rt_val a, rt_val b)
{
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) return rt_pybridge_ops->cmp_bool(RT_PYCMP_NE, a, b);
    rt_val r = val_ne_val(a, b);
    return rt_val_is_bool(r) ? rt_val_i48(r) != 0 : rt_val_truthy(r);
}

enum { ORD_LT, ORD_LE, ORD_GT, ORD_GE };

static bool ord_ints(int64_t x, int64_t y, int op)
{
    switch (op) { case ORD_LT: return x < y; case ORD_LE: return x <= y; case ORD_GT: return x > y; default: return x >= y; }
}

static rt_val val_order_val(rt_val a, rt_val b, int op);

bool view_setlike(rt_val v) { return rt_val_is_view(v) && rt_val_view_ptr(v)->kind != RT_VIEW_VALUES; }

/* all_contained_in of CPython's dictview_richcompare: every item of s is in t */
static bool view_all_in(rt_val s, rt_val t)
{
    rt_iter it = rt_val_iter(s);
    rt_val k;
    rt_enter();
    while (rt_iter_next(&it, &k)) if (!rt_val_contains(t, k)) { rt_leave(); return false; }
    rt_leave();
    return true;
}

/* < <= > >= with a keys() / items() view and a set, frozenset or such a view (dictview_richcompare): 1 or 0; -1 is NotImplemented, which
 * leaves the TypeError (values() views and everything else are unordered). */
static int view_order(rt_val a, rt_val b, int op)
{
    bool left = view_setlike(a);
    if (!left && !view_setlike(b)) return -1;
    rt_val x = left ? a : b, o = left ? b : a;
    if (!rt_val_is_set(o) && !view_setlike(o)) return -1;
    if (!left) op ^= 2;                                         /* the reflected operator: LT <-> GT, LE <-> GE */
    int64_t lx = rt_val_len(x), lo = rt_val_len(o);
    switch (op) {
    case ORD_LT: return lx < lo && view_all_in(x, o);
    case ORD_LE: return lx <= lo && view_all_in(x, o);
    case ORD_GT: return lx > lo && view_all_in(o, x);
    default: return lx >= lo && view_all_in(o, x);
    }
}

static rt_val seq_order_val(const rt_val *x, int64_t nx, const rt_val *y, int64_t ny, int op)
{
    int64_t i = 0;
    rt_enter();
    while (i < nx && i < ny && rt_key_eq(x[i], y[i])) i++;
    rt_val r = i >= nx || i >= ny ? rt_val_bool(ord_ints(nx, ny, op)) : val_order_val(x[i], y[i], op);
    rt_leave();
    return r;
}

static rt_val list_order_val(rt_list *x, rt_list *y, int op)
{
    if (x->kind == RT_LIST_INT && y->kind == RT_LIST_INT) {
        int64_t nx = x->len, ny = y->len, i = 0;
        const rt_int *xi = x->u.i, *yi = y->u.i;
        while (i < nx && i < ny && xi[i] == yi[i]) i++;
        return rt_val_bool(i >= nx || i >= ny ? ord_ints(nx, ny, op) : ord_ints(xi[i], yi[i], op));
    }
    int64_t i = 0;
    rt_enter();
    while (i < x->len && i < y->len && rt_key_eq(rt_list_item(x, i), rt_list_item(y, i))) i++;
    rt_val r = i >= x->len || i >= y->len ? rt_val_bool(ord_ints(x->len, y->len, op)) : val_order_val(rt_list_item(x, i), rt_list_item(y, i), op);
    rt_leave();
    return r;
}

static rt_val val_order_val(rt_val a, rt_val b, int op)
{
    static const char *const syms[] = { "<", "<=", ">", ">=" };
    if (IS_NUM(a) && IS_NUM(b)) {
        int c = rt_num_cmp(a, b);
        if (c == 2) return rt_val_bool(false);
        return rt_val_bool(ord_ints(c, 0, op));
    }
    if (rt_val_tag(a) == rt_val_tag(b)) {
        if (rt_val_is_str(a)) return rt_val_bool(ord_ints(rt_str_cmp(*rt_val_str_ptr(a), *rt_val_str_ptr(b)), 0, op));
        if (rt_val_is_list(a)) return list_order_val(rt_val_list_ptr(a), rt_val_list_ptr(b), op);
        if (rt_val_is_tuple(a)) return seq_order_val(rt_val_tuple_ptr(a)->items, rt_val_tuple_ptr(a)->len, rt_val_tuple_ptr(b)->items, rt_val_tuple_ptr(b)->len, op);
        if (rt_val_is_set(a)) return rt_val_bool(rt_set_ops->order(rt_val_set_ptr(a), rt_val_set_ptr(b), op));
    }
    if (RT_BYTES_P(a) && RT_BYTES_P(b)) return rt_val_bool(ord_ints(rt_bytes_ops->cmp(a, b), 0, op));     /* bytes and bytearray order by content; a memoryview is unordered */
    if (rt_val_is_view(a) || rt_val_is_view(b)) {
        int r = view_order(a, b, op);
        if (r >= 0) return rt_val_bool(r != 0);
    }
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) {
        static const int py_ops[] = { RT_PYCMP_LT, RT_PYCMP_LE, RT_PYCMP_GT, RT_PYCMP_GE };
        return rt_pybridge_ops->richcmp(py_ops[op], a, b);
    }
    if (rt_val_is_obj(a) || rt_val_is_obj(b) || rt_val_is_class(a) || rt_val_is_class(b)) {
        static const int names[] = { RT_WK_LT, RT_WK_LE, RT_WK_GT, RT_WK_GE };
        static const int reflected[] = { RT_WK_GT, RT_WK_GE, RT_WK_LT, RT_WK_LE };
        rt_val r = obj_cmp_val(rt_wk(names[op]), rt_wk(reflected[op]), a, b);
        if (!rt_val_is_dummy(r)) return r;
    }
    rt_fail_fmt("TypeError", "'%s' not supported between instances of '%s' and '%s'", syms[op], tag_name(a), tag_name(b));
}

static bool val_order(rt_val a, rt_val b, int op)
{
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) {
        static const int py_ops[] = { RT_PYCMP_LT, RT_PYCMP_LE, RT_PYCMP_GT, RT_PYCMP_GE };
        return rt_pybridge_ops->cmp_bool(py_ops[op], a, b);
    }
    rt_val r = val_order_val(a, b, op);
    return rt_val_is_bool(r) ? rt_val_i48(r) != 0 : rt_val_truthy(r);
}

rt_bool rt_val_lt(rt_val a, rt_val b) { return val_order(a, b, ORD_LT); }
rt_bool rt_val_le(rt_val a, rt_val b) { return val_order(a, b, ORD_LE); }
rt_bool rt_val_gt(rt_val a, rt_val b) { return val_order(a, b, ORD_GT); }
rt_bool rt_val_ge(rt_val a, rt_val b) { return val_order(a, b, ORD_GE); }

rt_val rt_val_richcmp(int op, rt_val a, rt_val b)
{
    switch (op) {
    case RT_PYCMP_EQ: return val_eq_val(a, b);
    case RT_PYCMP_NE: return val_ne_val(a, b);
    case RT_PYCMP_LT: return val_order_val(a, b, ORD_LT);
    case RT_PYCMP_LE: return val_order_val(a, b, ORD_LE);
    case RT_PYCMP_GT: return val_order_val(a, b, ORD_GT);
    default: return val_order_val(a, b, ORD_GE);
    }
}

rt_bool rt_val_truthy(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_INT: case RT_T_BOOL: return rt_val_i48(a) != 0;
    case RT_T_FLOAT: return rt_val_flt(a) != 0.0;
    case RT_T_COMPLEX: return rt_val_complex_ptr(a)->re != 0.0 || rt_val_complex_ptr(a)->im != 0.0;
    case RT_T_NONE: return false;
    case RT_T_STR: return rt_val_str_ptr(a)->len != 0;
    case RT_T_LIST: return rt_val_list_ptr(a)->len != 0;
    case RT_T_TUPLE: return rt_val_tuple_ptr(a)->len != 0;
    case RT_T_DICT: return rt_val_dict_ptr(a)->len != 0;
    case RT_T_VIEW: return rt_val_view_ptr(a)->d->len != 0;
    case RT_T_SET: return rt_val_set_ptr(a)->used != 0;
    case RT_T_RANGE: return rt_val_range_ptr(a)->len != 0;
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: return rt_val_bytes_ptr(a)->len != 0;
    case RT_T_OBJ: return rt_obj_truthy(a);
    case RT_T_CLASS: return rt_obj_truthy(a);
    case RT_T_PYOBJ: return rt_pybridge_ops ? rt_pybridge_ops->truthy(a) : true;
    default: return true;
    }
}

/* ---------- arithmetic ---------- */

/* `a op= b` on Values: the emitter calls rt_aug_set(a, b) before the operator and rt_aug_clear() after it, so the TypeError of an operator that
 * no operand supports says "+=" as CPython does for an augmented assignment. The pair is compared, so an operator that a user method runs inside
 * the statement keeps the plain text; any exception clears the mark (rt_throw). */
void rt_aug_set(rt_val a, rt_val b)
{
    rt_thread_state *ts = rt_tls_get();
    ts->aug_a = a; ts->aug_b = b; ts->aug_on = true;
}
void rt_aug_clear(void) { rt_aug_on = false; }
static bool aug_same(rt_val x, rt_val y)         /* a str is boxed afresh for each call, so it is compared by content */
{
    if (rt_val_tag(x) != rt_val_tag(y)) return false;
    if (rt_val_is_str(x)) return rt_val_str_ptr(x)->len == rt_val_str_ptr(y)->len && (rt_val_str_ptr(x)->len == 0 || memcmp(rt_val_str_ptr(x)->p, rt_val_str_ptr(y)->p, (size_t)rt_val_str_ptr(x)->len) == 0);
    return rt_val_i48(x) == rt_val_i48(y);
}
static _Noreturn void unsupported_op(const char *op, rt_val a, rt_val b)
{
    if (rt_aug_on && aug_same(a, rt_aug_a) && aug_same(b, rt_aug_b))
        rt_fail_fmt("TypeError", "unsupported operand type(s) for %s=: '%s' and '%s'", strcmp(op, "** or pow()") == 0 ? "**" : op, tag_name(a), tag_name(b));
    rt_fail_fmt("TypeError", "unsupported operand type(s) for %s: '%s' and '%s'", op, tag_name(a), tag_name(b));
}

#define OBJ_BINOP(m, rm) do { if (rt_val_is_obj(a) || rt_val_is_obj(b) || (cls_live && (rt_val_is_class(a) || rt_val_is_class(b)))) { rt_val r_ = obj_binop_val(rt_wk(m), rt_wk(rm), a, b); if (!rt_val_is_dummy(r_)) return r_; } } while (0)
#define OBJ_UNARY(m) do { if (rt_val_is_obj(a)) { rt_val r_ = obj_unary_val(a, rt_wk(m)); if (!rt_val_is_dummy(r_)) return r_; } } while (0)
#define PY_BINOP(op_, iop_) do { if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) { int pop_ = (rt_val_is_pyobj(a) && rt_aug_on && aug_same(a, rt_aug_a) && aug_same(b, rt_aug_b)) ? (iop_) : (op_); return rt_pybridge_ops->binop(pop_, a, b); } } while (0)

/* | & - ^ with a keys() / items() view on either side (dictviews_or, _PyDictView_Intersect, dictviews_sub, dictviews_xor): the result is a set and
 * the other operand is any iterable; a values() view has no such operators. */
static rt_val view_binop(int op, rt_val a, rt_val b)
{
    if (op == '&') {
        rt_val self = view_setlike(a) ? a : b, other = view_setlike(a) ? b : a;
        int64_t len = rt_val_view_ptr(self)->d->len;
        if (rt_val_is_set(other) && !rt_val_set_ptr(other)->frozen && len <= (int64_t)rt_val_set_ptr(other)->used) return rt_set_call_method(other, "intersection", &self, 1);
        if (view_setlike(other) && rt_val_view_ptr(other)->d->len > len) { rt_val t = self; self = other; other = t; }
        rt_val r = rt_set_empty(0);
        rt_iter it = rt_val_iter(other);
        rt_val k;
        while (rt_iter_next(&it, &k)) if (view_contains(rt_val_view_ptr(self), k)) rt_set_add(rt_val_set_ptr(r), k);
        return r;
    }
    if (op == '^' && rt_val_is_view(a) && rt_val_is_view(b) && rt_val_view_ptr(a)->kind == RT_VIEW_ITEMS && rt_val_view_ptr(b)->kind == RT_VIEW_ITEMS) {
        rt_val r = rt_set_empty(0);                             /* two items() views: what b lacks from a, after what a lacks from b, in that order */
        for (int pass = 0; pass < 2; pass++) {
            const rt_view *src = pass == 0 ? rt_val_view_ptr(b) : rt_val_view_ptr(a), *oth = pass == 0 ? rt_val_view_ptr(a) : rt_val_view_ptr(b);
            for (int64_t i = 0; i < src->d->nent; i++) {
                const rt_dict_entry *e = &src->d->ent[i];
                if (rt_val_is_dummy(e->key)) continue;
                rt_val item = view_item(src, e);
                if (!view_contains(oth, item)) rt_set_add(rt_val_set_ptr(r), item);
            }
        }
        return r;
    }
    rt_val r = rt_set_from(rt_val_is_view(a) && rt_val_view_ptr(a)->kind == RT_VIEW_KEYS ? rt_val_dict(rt_val_view_ptr(a)->d) : a, 0);     /* dictviews_to_set: a keys() view is copied from its dict */
    rt_val arg = b;
    rt_set_call_method(r, op == '|' ? "update" : op == '-' ? "difference_update" : "symmetric_difference_update", &arg, 1);
    return r;
}

#define VIEW_BINOP(op, first) do { if ((first) && (view_setlike(a) || view_setlike(b))) return view_binop(op, a, b); } while (0)

static _Noreturn void concat_error(const char *what, rt_val b)
{
    rt_fail_fmt("TypeError", "can only concatenate %s (not \"%s\") to %s", what, tag_name(b), what);
}

rt_val rt_val_add(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_num_add(a, b);
    PY_BINOP(RT_PYOP_ADD, RT_PYOP_IADD);
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_complex_ops->add(a, b);
    OBJ_BINOP(RT_WK_ADD, RT_WK_RADD);
    if (rt_val_is_str(a)) { if (!rt_unwrap_str(&b)) concat_error("str", b); return rt_val_str(rt_str_concat(*rt_val_str_ptr(a), *rt_val_str_ptr(b))); }
    if (rt_val_is_list(a)) { if (!rt_val_is_list(b)) concat_error("list", b); return rt_val_list(rt_list_concat(rt_val_list_ptr(a), rt_val_list_ptr(b))); }
    if (rt_val_is_tuple(a)) { if (!rt_val_is_tuple(b)) concat_error("tuple", b); return rt_val_tuple(rt_tuple_concat(rt_val_tuple_ptr(a), rt_val_tuple_ptr(b))); }
    if (RT_BYTES_P(a)) return rt_bytes_ops->add(a, b);
    unsupported_op("+", a, b);
}

/* rt_val_add for `x += y` and `x = x + y` (see rt_str_append): two strings append, anything else is rt_val_add. */
rt_val rt_val_append(rt_val a, rt_val b)
{
    if (rt_val_is_str(a) && rt_val_is_str(b)) return rt_val_str(rt_str_append(*rt_val_str_ptr(a), *rt_val_str_ptr(b)));
    if (rt_val_is_pyobj(a) && rt_pybridge_ops) return rt_pybridge_ops->binop(RT_PYOP_IADD, a, b);
    if (rt_val_is_obj(a)) {
        rt_val r = obj_iadd_val(a, b);
        if (!rt_val_is_dummy(r)) return r;
    }
    return rt_val_add(a, b);
}

rt_val rt_val_sub(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_num_sub(a, b);
    PY_BINOP(RT_PYOP_SUB, RT_PYOP_ISUB);
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_complex_ops->sub(a, b);
    if (rt_val_is_set(a) && rt_val_is_set(b)) return rt_set_ops->binop('-', a, b);
    OBJ_BINOP(RT_WK_SUB, RT_WK_RSUB);
    VIEW_BINOP('-', true);
    unsupported_op("-", a, b);
}

static rt_val repeat_seq(rt_val seq, rt_int n)
{
    if (rt_val_is_str(seq)) return rt_val_str(rt_str_repeat(*rt_val_str_ptr(seq), n));
    if (rt_val_is_list(seq)) return rt_val_list(rt_list_repeat(rt_val_list_ptr(seq), n));
    return rt_val_tuple(rt_tuple_repeat(rt_val_tuple_ptr(seq), n));
}

rt_val rt_val_mul(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_num_mul(a, b);
    PY_BINOP(RT_PYOP_MUL, RT_PYOP_IMUL);
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_complex_ops->mul(a, b);
    OBJ_BINOP(RT_WK_MUL, RT_WK_RMUL);
    if (RT_BYTES_P(a)) {
        return rt_bytes_ops->mul(a, rt_val_count(b));
    }
    if (IS_SEQ(a)) {
        return repeat_seq(a, rt_val_count(b));
    }
    if (IS_SEQ(b)) {
        return repeat_seq(b, rt_val_count(a));
    }
    if (RT_BYTES_P(b)) {
        return rt_bytes_ops->mul(b, rt_val_count(a));
    }
    unsupported_op("*", a, b);
}

rt_val rt_val_truediv(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_val_float(rt_num_truediv(a, b));
    PY_BINOP(RT_PYOP_TRUEDIV, RT_PYOP_ITRUEDIV);
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_complex_ops->truediv(a, b);
    OBJ_BINOP(RT_WK_TRUEDIV, RT_WK_RTRUEDIV);
    unsupported_op("/", a, b);
}

rt_val rt_val_floordiv(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_num_floordiv(a, b);
    PY_BINOP(RT_PYOP_FLOORDIV, RT_PYOP_IFLOORDIV);
    OBJ_BINOP(RT_WK_FLOORDIV, RT_WK_RFLOORDIV);
    unsupported_op("//", a, b);
}

rt_val rt_val_mod(rt_val a, rt_val b)
{
    if (IS_NUM(a) && IS_NUM(b)) return rt_num_mod(a, b);
    if (rt_val_is_str(a)) return rt_val_str(rt_str_format(*rt_val_str_ptr(a), b));
    if (RT_BYTES_P(a)) return rt_bytes_ops->format(a, b);
    PY_BINOP(RT_PYOP_MOD, RT_PYOP_IMOD);
    OBJ_BINOP(RT_WK_MOD, RT_WK_RMOD);
    unsupported_op("%", a, b);
}

rt_val rt_val_pow(rt_val a, rt_val b)
{
    PY_BINOP(RT_PYOP_POW, RT_PYOP_IPOW);
    if (IS_NUM(a) && IS_NUM(b)) {
        bool intpath = !(rt_val_is_float(a) || rt_val_is_float(b)) && (rt_val_is_big(b) ? !rt_val_big_ptr(b)->neg : rt_val_i48(b) >= 0);
        if (!intpath) {
            double x = rt_num_to_float(a), y = rt_num_to_float(b);
            if (x < 0 && isfinite(x) && isfinite(y) && y != floor(y)) {
                if (rt_complex_ops) return rt_complex_ops->pow(a, b);
                if (isinf(pow(fabs(x), y))) rt_fail("OverflowError", "complex exponentiation");
                rt_fail("NotImplementedError", "a complex result of ** is not supported");
            }
        }
        return rt_num_pow(a, b);
    }
    if ((rt_val_is_complex(a) || rt_val_is_complex(b)) && (rt_val_is_complex(a) || IS_NUM(a)) && (rt_val_is_complex(b) || IS_NUM(b)))
        return rt_complex_ops->pow(a, b);
    OBJ_BINOP(RT_WK_POW, RT_WK_RPOW);
    unsupported_op("** or pow()", a, b);
}

rt_val rt_val_shl(rt_val a, rt_val b)
{
    if (IS_INTLIKE(a) && IS_INTLIKE(b)) return rt_num_shl(a, b);
    PY_BINOP(RT_PYOP_LSHIFT, RT_PYOP_ILSHIFT);
    OBJ_BINOP(RT_WK_LSHIFT, RT_WK_RLSHIFT);
    unsupported_op("<<", a, b);
}

rt_val rt_val_shr(rt_val a, rt_val b)
{
    if (IS_INTLIKE(a) && IS_INTLIKE(b)) return rt_num_shr(a, b);
    PY_BINOP(RT_PYOP_RSHIFT, RT_PYOP_IRSHIFT);
    OBJ_BINOP(RT_WK_RSHIFT, RT_WK_RRSHIFT);
    unsupported_op(">>", a, b);
}

rt_val rt_val_and(rt_val a, rt_val b)
{
    if (IS_INTLIKE(a) && IS_INTLIKE(b)) return rt_num_and(a, b);
    PY_BINOP(RT_PYOP_AND, RT_PYOP_IAND);
    if (rt_val_is_set(a) && rt_val_is_set(b)) return rt_set_ops->binop('&', a, b);
    OBJ_BINOP(RT_WK_AND, RT_WK_RAND);
    VIEW_BINOP('&', true);
    unsupported_op("&", a, b);
}
/* a @ b: only instances answer (__matmul__, then the right operand's __rmatmul__); every other operand type is a TypeError, as in CPython. */
rt_val rt_val_matmul(rt_val a, rt_val b)
{
    PY_BINOP(RT_PYOP_MATMUL, RT_PYOP_IMATMUL);
    OBJ_BINOP(RT_WK_MATMUL, RT_WK_RMATMUL);
    unsupported_op("@", a, b);
}

/* a @= b: the instance's __imatmul__ first (PyNumber_InPlaceMatrixMultiply), then the plain operator; the error text says @= */
rt_val rt_val_imatmul(rt_val a, rt_val b)
{
    if ((rt_val_is_pyobj(a) || rt_val_is_pyobj(b)) && rt_pybridge_ops) return rt_pybridge_ops->binop(RT_PYOP_IMATMUL, a, b);
    if (rt_val_is_obj(a)) {
        rt_val r;
        if (rt_obj_special_nm(a, rt_wk(RT_WK_IMATMUL), &b, 1, &r) && !rt_is_not_impl_obj(r)) return r;
    }
    OBJ_BINOP(RT_WK_MATMUL, RT_WK_RMATMUL);
    unsupported_op("@=", a, b);
}

rt_val rt_val_xor(rt_val a, rt_val b)
{
    if (IS_INTLIKE(a) && IS_INTLIKE(b)) return rt_num_xor(a, b);
    PY_BINOP(RT_PYOP_XOR, RT_PYOP_IXOR);
    if (rt_val_is_set(a) && rt_val_is_set(b)) return rt_set_ops->binop('^', a, b);
    OBJ_BINOP(RT_WK_XOR, RT_WK_RXOR);
    VIEW_BINOP('^', true);
    unsupported_op("^", a, b);
}

static void union_plain_push(rt_list *dst, rt_val v)
{
    if (rt_val_is_none(v)) v = rt_val_class(&rt_type_NoneType);
    if (rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &rt_type_union) {
        rt_val args = rt_val_getattr_default(v, rt_name_c("__args__"), rt_val_none());
        if (rt_val_is_tuple(args)) {
            const rt_tuple *t = rt_val_tuple_ptr(args);
            for (int64_t i = 0; i < t->len; i++) union_plain_push(dst, t->items[i]);
            return;
        }
    }
    for (int64_t i = 0; i < dst->len; i++) {
        if (rt_val_eq(rt_list_get(dst, i), v)) return;
    }
    rt_list_append(dst, v);
}

static rt_val rt_union_make_plain(rt_val a, rt_val b)
{
    rt_list *acc = rt_list_new();
    union_plain_push(acc, a);
    union_plain_push(acc, b);
    if (acc->len == 1) return rt_list_get(acc, 0);
    rt_obj *u = rt_obj_new(&rt_type_union, sizeof(rt_obj));
    rt_tuple *tup = rt_tuple_new(acc->len);
    for (int64_t i = 0; i < acc->len; i++) tup->items[i] = rt_list_get(acc, i);
    rt_val_setattr(rt_val_obj(u), rt_name_c("__args__"), rt_val_tuple(tup));
    return rt_val_obj(u);
}

rt_val rt_val_or(rt_val a, rt_val b)
{
    if (IS_INTLIKE(a) && IS_INTLIKE(b)) return rt_num_or(a, b);
    if (rt_pybridge_ops && (rt_val_is_pyobj(a) != rt_val_is_pyobj(b))) {
        rt_val py_side = rt_val_is_pyobj(a) ? a : b;
        rt_val cn_side = rt_val_is_pyobj(a) ? b : a;
        if (rt_pybridge_ops->is_unionable(py_side)) {
            if (rt_typing_ops) {
                rt_val u = rt_typing_ops->union_make(a, b);
                if (!is_not_impl(u)) return u;
            } else if (rt_val_is_class(cn_side) || rt_val_is_none(cn_side) ||
                       (rt_val_is_obj(cn_side) && rt_val_obj_ptr(cn_side)->cls == &rt_type_union)) {
                return rt_union_make_plain(a, b);
            }
        }
    }
    PY_BINOP(RT_PYOP_OR, RT_PYOP_IOR);
    if (rt_val_is_set(a) && rt_val_is_set(b)) return rt_set_ops->binop('|', a, b);
    if (rt_val_is_dict(a) && rt_val_is_dict(b)) {                 /* dict | dict */
        rt_dict *r = rt_dict_new_cap(rt_val_dict_ptr(a)->len + rt_val_dict_ptr(b)->len);
        for (int pass = 0; pass < 2; pass++) {
            const rt_dict *src = pass == 0 ? rt_val_dict_ptr(a) : rt_val_dict_ptr(b);
            for (int64_t i = 0; i < src->nent; i++) if (!rt_val_is_dummy(src->ent[i].key)) rt_dict_set(r, src->ent[i].key, src->ent[i].value);
        }
        return rt_val_dict(r);
    }
    VIEW_BINOP('|', !rt_val_is_obj(a));
    if (rt_typing_ops && ((rt_val_is_class(a) || rt_val_is_none(a) || (rt_val_is_obj(a) && (rt_val_obj_ptr(a)->cls == &rt_type_union || rt_class_is_subclass(rt_val_obj_ptr(a)->cls, &rt_type_generic_alias)))) &&
                          (rt_val_is_class(b) || rt_val_is_none(b) || (rt_val_is_obj(b) && (rt_val_obj_ptr(b)->cls == &rt_type_union || rt_class_is_subclass(rt_val_obj_ptr(b)->cls, &rt_type_generic_alias)))) &&
                          !(rt_val_is_none(a) && rt_val_is_none(b)))) {
        rt_val u = rt_typing_ops->union_make(a, b);
        if (!is_not_impl(u)) return u;
    }
    if ((rt_val_is_class(a) || rt_val_is_none(a) || (rt_val_is_obj(a) && rt_val_obj_ptr(a)->cls == &rt_type_union)) &&
        (rt_val_is_class(b) || rt_val_is_none(b) || (rt_val_is_obj(b) && rt_val_obj_ptr(b)->cls == &rt_type_union)) &&
        !(rt_val_is_none(a) && rt_val_is_none(b))) {
        return rt_union_make_plain(a, b);
    }
    OBJ_BINOP(RT_WK_OR, RT_WK_ROR);
    VIEW_BINOP('|', true);
    unsupported_op("|", a, b);
}

static _Noreturn void bad_unary(const char *op, rt_val a)
{
    rt_fail_fmt("TypeError", "bad operand type for unary %s: '%s'", op, tag_name(a));
}

rt_val rt_val_neg(rt_val a) { if (IS_NUM(a)) return rt_num_neg(a); if (rt_val_is_pyobj(a) && rt_pybridge_ops) return rt_pybridge_ops->unary(RT_PYU_NEG, a); if (rt_val_is_complex(a)) return rt_complex_ops->neg(rt_val_complex_ptr(a)); OBJ_UNARY(RT_WK_NEG); bad_unary("-", a); }
rt_val rt_val_pos(rt_val a) { if (rt_val_is_bool(a)) return rt_val_int(rt_val_i48(a)); if (IS_NUM(a)) return a; if (rt_val_is_pyobj(a) && rt_pybridge_ops) return rt_pybridge_ops->unary(RT_PYU_POS, a); if (rt_val_is_complex(a)) return rt_complex_ops->pos(rt_val_complex_ptr(a)); OBJ_UNARY(RT_WK_POS); bad_unary("+", a); }
rt_val rt_val_invert(rt_val a) { if (IS_INTLIKE(a)) return rt_val_is_big(a) ? rt_big_invert(a) : rt_val_int(~rt_val_i48(a)); if (rt_val_is_pyobj(a) && rt_pybridge_ops) return rt_pybridge_ops->unary(RT_PYU_INVERT, a); OBJ_UNARY(RT_WK_INVERT); bad_unary("~", a); }

rt_val rt_val_abs(rt_val a)
{
    if (IS_NUM(a)) return rt_num_abs(a);
    if (rt_val_is_pyobj(a) && rt_pybridge_ops) return rt_pybridge_ops->unary(RT_PYU_ABS, a);
    if (rt_val_is_complex(a)) return rt_complex_ops->abs_val(rt_val_complex_ptr(a));
    OBJ_UNARY(RT_WK_ABS);
    rt_fail_fmt("TypeError", "bad operand type for abs(): '%s'", tag_name(a));
}

/* ---------- len, subscripts, slices, containment ---------- */

rt_int rt_val_len(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_STR: return str_ncp(*rt_val_str_ptr(a));
    case RT_T_LIST: return rt_val_list_ptr(a)->len;
    case RT_T_TUPLE: return rt_val_tuple_ptr(a)->len;
    case RT_T_DICT: return rt_val_dict_ptr(a)->len;
    case RT_T_VIEW: return rt_val_view_ptr(a)->d->len;
    case RT_T_SET: return rt_val_set_ptr(a)->used;
    case RT_T_RANGE:
        if (rt_val_range_ptr(a)->len > (uint64_t)INT64_MAX) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
        return (rt_int)rt_val_range_ptr(a)->len;
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: return rt_val_bytes_ptr(a)->len;
    case RT_T_OBJ: return rt_obj_len(a);
    case RT_T_CLASS: return rt_obj_len(a);
    case RT_T_PYOBJ: if (rt_pybridge_ops) return rt_pybridge_ops->len(a);
        /* fall through */
    default: rt_fail_fmt("TypeError", "object of type '%s' has no len()", tag_name(a));
    }
}

static rt_val index_coerce(const char *what, rt_val i)
{
    if (rt_val_is_pyobj(i) && rt_pybridge_ops) return rt_pybridge_ops->to_index(i);
    rt_val idx;
    if (rt_obj_try_index(i, &idx)) return idx;
    index_type_error(what, i);
}

static _Noreturn void index_type_error(const char *what, rt_val i)
{
    if (strcmp(what, "str") == 0) rt_fail_fmt("TypeError", "string indices must be integers, not '%s'", tag_name(i));
    rt_fail_fmt("TypeError", "%s indices must be integers or slices, not %s", what, tag_name(i));
}

rt_val rt_val_getitem(rt_val x, rt_val i)
{
    if (rt_val_is_dict(x)) return rt_dict_get(rt_val_dict_ptr(x), i);
    if (rt_val_is_int(i)) {
        int64_t k = rt_val_i48(i);
        if (rt_val_is_tuple(x)) {
            const rt_tuple *t = rt_val_tuple_ptr(x);
            if ((uint64_t)k < (uint64_t)t->len) return t->items[k];
            if (k < 0 && (uint64_t)(k + t->len) < (uint64_t)t->len) return t->items[k + t->len];
            rt_fail("IndexError", "tuple index out of range");
        }
        if (rt_val_is_list(x)) {
            const rt_list *l = rt_val_list_ptr(x);
            if (k < 0) k += l->len;
            if ((uint64_t)k < (uint64_t)l->len) return rt_list_item(l, k);
            rt_fail("IndexError", "list index out of range");
        }
    }
    rt_val sa, sb, sc;
    if (rt_val_is_obj(i) && !rt_val_is_dict(x) && !rt_val_is_obj(x) && !rt_val_is_class(x) && rt_slice_unpack(i, &sa, &sb, &sc))
        return rt_val_slice(x, sa, sb, sc);
    switch (rt_val_tag(x)) {
    case RT_T_LIST: if (!IS_INTLIKE(i)) i = index_coerce("list", i); return rt_list_get(rt_val_list_ptr(x), vidx(i));
    case RT_T_TUPLE: if (!IS_INTLIKE(i)) i = index_coerce("tuple", i); return rt_tuple_get(rt_val_tuple_ptr(x), vidx(i));
    case RT_T_STR: if (!IS_INTLIKE(i)) i = index_coerce("str", i); return rt_val_str(rt_str_index(*rt_val_str_ptr(x), vidx(i)));
    case RT_T_DICT: return rt_dict_get(rt_val_dict_ptr(x), i);
    case RT_T_RANGE: {
        if (!IS_INTLIKE(i)) i = index_coerce("range", i);
        if (rt_val_range_ptr(x)->big || rt_val_is_big(i)) return range_item_pint(rt_val_range_ptr(x), i);
        int64_t k = vidx(i);
        if (!index_ok(&k, (int64_t)rt_val_range_ptr(x)->len)) rt_fail("IndexError", "range object index out of range");
        return rt_val_int(rt_range_at(rt_val_range_ptr(x)->start, rt_val_range_ptr(x)->step, (uint64_t)k));
    }
    case RT_T_OBJ: return rt_obj_getitem(x, i);
    case RT_T_CLASS: {
        rt_val r;
        if (obj_dunder_nm(x, rt_wk(RT_WK_GETITEM), &i, 1, &r)) return r;
        return rt_class_getitem(x, i);
    }
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: return rt_bytes_ops->getitem(x, i);
    case RT_T_PYOBJ: if (rt_pybridge_ops) return rt_pybridge_ops->getitem(x, i);
        /* fall through */
    default: rt_fail_fmt("TypeError", "'%s' object is not subscriptable", tag_name(x));
    }
}

void rt_val_setitem(rt_val x, rt_val i, rt_val v)
{
    rt_val sa, sb, sc;
    if (rt_val_is_obj(i) && !rt_val_is_dict(x) && !rt_val_is_obj(x) && rt_slice_unpack(i, &sa, &sb, &sc)) {
        rt_val_setslice(x, sa, sb, sc, v);
        return;
    }
    switch (rt_val_tag(x)) {
    case RT_T_LIST: if (!IS_INTLIKE(i)) i = index_coerce("list", i); rt_list_set(rt_val_list_ptr(x), vidx(i), v); return;
    case RT_T_DICT: rt_dict_set(rt_val_dict_ptr(x), i, v); return;
    case RT_T_OBJ: rt_obj_setitem(x, i, v); return;
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: rt_bytes_ops->setitem(x, i, v); return;
    case RT_T_PYOBJ: if (rt_pybridge_ops) { rt_pybridge_ops->setitem(x, i, v); return; }
        /* fall through */
    default: rt_fail_fmt("TypeError", "'%s' object does not support item assignment", tag_name(x));
    }
}

void rt_val_delitem(rt_val x, rt_val i)
{
    rt_val sa, sb, sc;
    if (rt_val_is_obj(i) && !rt_val_is_dict(x) && !rt_val_is_obj(x) && rt_slice_unpack(i, &sa, &sb, &sc)) {
        rt_val_delslice(x, sa, sb, sc);
        return;
    }
    switch (rt_val_tag(x)) {
    case RT_T_LIST: if (!IS_INTLIKE(i)) i = index_coerce("list", i); rt_list_delete(rt_val_list_ptr(x), vidx(i)); return;
    case RT_T_DICT: rt_dict_delete(rt_val_dict_ptr(x), i); return;
    case RT_T_OBJ: rt_obj_delitem(x, i); return;
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: rt_bytes_ops->delitem(x, i); return;
    case RT_T_PYOBJ: if (rt_pybridge_ops) { rt_pybridge_ops->delitem(x, i); return; }
        /* fall through */
    case RT_T_STR: case RT_T_TUPLE: case RT_T_SET: case RT_T_RANGE:   /* CPython words it by whether the key is an index */
        if (IS_INTLIKE(i)) rt_fail_fmt("TypeError", "'%s' object doesn't support item deletion", tag_name(x));
        rt_fail_fmt("TypeError", "'%s' object does not support item deletion", tag_name(x));
    default: rt_fail_fmt("TypeError", "'%s' object does not support item deletion", tag_name(x));
    }
}

void slice_bound(rt_val v, bool *has, int64_t *out, bool is_range)
{
    if (rt_val_is_none(v)) { *has = false; *out = 0; return; }
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) v = idx;
    if (!IS_INTLIKE(v)) rt_fail("TypeError", is_range ? "slice indices must be integers or None or have an __index__ method" : "slice indices must be integers or have an __index__ method");
    *has = true;
    *out = rt_val_is_big(v) ? (rt_val_big_ptr(v)->neg ? -INT64_MAX : INT64_MAX) : rt_val_i48(v);      /* a big bound clamps, like CPython's PY_SSIZE_T limits */
}

rt_val rt_val_slice(rt_val x, rt_val a, rt_val b, rt_val c)
{
    if (rt_val_is_pyobj(x) && rt_pybridge_ops) return rt_pybridge_ops->slice(x, a, b, c);
    if (rt_val_is_dict(x)) {
        rt_str ra = rt_val_repr(a), rb = rt_val_repr(b), rc = rt_val_repr(c);
        size_t mark = g_sb.len;
        sb_puts("slice(");
        sb_put(ra.p, (size_t)ra.len);
        sb_puts(", ");
        sb_put(rb.p, (size_t)rb.len);
        sb_puts(", ");
        sb_put(rc.p, (size_t)rc.len);
        sb_putc(')');
        rt_fail_str("KeyError", sb_take(mark));
    }
    if (rt_val_is_obj(x)) {
        if (!(rt_cls_ops && rt_cls_ops->pl_slice_payload(&x))) {
            rt_val sl = rt_slice_new(a, b, c), r;
            if (obj_dunder_nm(x, rt_wk(RT_WK_GETITEM), &sl, 1, &r)) return r;
        }
    }
    if (!rt_val_is_list(x) && !rt_val_is_tuple(x) && !rt_val_is_str(x) && !rt_val_is_range(x) && !RT_BYTESLIKE_P(x)) {
        rt_fail_fmt("TypeError", "'%s' object is not subscriptable", tag_name(x));
    }
    bool ha, hb, hc;
    int64_t ia, ib, ic;
    bool isr = rt_val_is_range(x);
    if (isr && (rt_val_range_ptr(x)->big || rt_val_is_big(a) || rt_val_is_big(b) || rt_val_is_big(c))) return range_slice_pint(rt_val_range_ptr(x), a, b, c);
    slice_bound(c, &hc, &ic, isr);                     /* CPython unpacks the step first (and rejects 0), then start, then stop */
    if (hc && ic == 0) rt_fail("ValueError", "slice step cannot be zero");
    slice_bound(a, &ha, &ia, isr);
    slice_bound(b, &hb, &ib, isr);
    if (rt_val_is_range(x)) {
        const rt_range *r = rt_val_range_ptr(x);
        int64_t st, sp, so;
        slice_adjust3((int64_t)r->len, ha, ia, hb, ib, hc, ic, &st, &sp, &so);
        (void)sp;
        rt_wide ns = rt_wide_mul_i64(st, r->step), ne = rt_wide_mul_i64(so, r->step), nstep = rt_wide_mul_i64(hc ? ic : 1, r->step);   /* CPython multiplies the unclamped step */
        rt_int ns64, ne64, nstep64;
        rt_wide_add_i64(&ns, r->start);
        rt_wide_add_i64(&ne, r->start);
        if (!rt_wide_to_i64(ns, &ns64) || !rt_wide_to_i64(ne, &ne64) || !rt_wide_to_i64(nstep, &nstep64)) return range_slice_pint(r, a, b, c);
        return rt_val_range(ns64, ne64, nstep64);
    }
    if (rt_val_is_list(x)) return rt_val_list(rt_list_slice(rt_val_list_ptr(x), ha, ia, hb, ib, hc, ic));
    if (rt_val_is_tuple(x)) return rt_val_tuple(rt_tuple_slice(rt_val_tuple_ptr(x), ha, ia, hb, ib, hc, ic));
    if (RT_BYTESLIKE_P(x)) return rt_bytes_ops->slice(x, ha, ia, hb, ib, hc, ic);
    return rt_val_str(rt_str_slice(*rt_val_str_ptr(x), ha, ia, hb, ib, hc, ic));
}

/* ---------- slice assignment and deletion: lists only (CPython's list_ass_subscript) ---------- */

static _Noreturn void slice_change_fail(rt_val x, rt_val a, rt_val b, rt_val c, bool del)
{
    if (rt_val_is_dict(x)) {
        if (del) (void)rt_val_slice(x, a, b, c);   /* KeyError: slice(a, b, c), as a load of a dict does */
        rt_fail("NotImplementedError", "a slice as a dict key is not supported");
    }
    if (rt_val_is_obj(x)) rt_fail("NotImplementedError", "slice assignment or deletion on an instance is not supported");

    if (del) rt_fail_fmt("TypeError", "'%s' object does not support item deletion", tag_name(x));
    rt_fail_fmt("TypeError", "'%s' object does not support item assignment", tag_name(x));
}

/* the step first (0 is an error), then start and stop; returns the number of selected items */
static int64_t slice_unpack_list(rt_list *l, rt_val a, rt_val b, rt_val c, int64_t *start, int64_t *stop, int64_t *step)
{
    bool ha, hb, hc;
    int64_t ia, ib, ic;
    slice_bound(c, &hc, &ic, false);
    if (hc && ic == 0) rt_fail("ValueError", "slice step cannot be zero");
    slice_bound(a, &ha, &ia, false);
    slice_bound(b, &hb, &ib, false);
    return slice_adjust3(l->len, ha, ia, hb, ib, hc, ic, start, step, stop);
}

/* a private copy of the items of v (so that `x[a:b] = x` is safe) */
static rt_list *slice_source(rt_val v)
{
    if (rt_val_is_none(v) || rt_val_is_float(v) || rt_val_is_complex(v) || IS_INTLIKE(v))
        rt_fail("TypeError", "must assign iterable to extended slice");   /* CPython 3.15 words it so for every slice step */
    rt_list *tmp = rt_list_new();
    rt_list_extend(tmp, v);
    return tmp;
}

void rt_val_setslice(rt_val x, rt_val a, rt_val b, rt_val c, rt_val v)
{
    if (rt_val_is_pyobj(x) && rt_pybridge_ops) { rt_pybridge_ops->setslice(x, a, b, c, v, false); return; }
    if (rt_val_is_obj(x)) {
        rt_val args[2] = { rt_slice_new(a, b, c), v }, r;
        if (obj_dunder_nm(x, rt_wk(RT_WK_SETITEM), args, 2, &r)) return;
    }
    if (rt_val_is_bytearray(x) || rt_val_is_memview(x)) { rt_bytes_ops->setslice(x, a, b, c, v, false); return; }
    if (!rt_val_is_list(x)) slice_change_fail(x, a, b, c, false);
    int64_t start, stop, step;
    int64_t cnt = slice_unpack_list(rt_val_list_ptr(x), a, b, c, &start, &stop, &step);
    bool ext = step != 1;
    rt_list *src = slice_source(v);
    if (!ext) {
        if (stop < start) stop = start;
        rt_list_splice(rt_val_list_ptr(x), start, stop, src);
        return;
    }
    if (src->len != cnt)
        rt_fail_fmt("ValueError", "attempt to assign sequence of size %lld to extended slice of size %lld", (long long)src->len, (long long)cnt);
    for (int64_t k = 0; k < cnt; k++) rt_list_set(rt_val_list_ptr(x), start + k * step, rt_list_item(src, k));
}

void rt_val_delslice(rt_val x, rt_val a, rt_val b, rt_val c)
{
    if (rt_val_is_pyobj(x) && rt_pybridge_ops) { rt_pybridge_ops->setslice(x, a, b, c, rt_val_none(), true); return; }
    if (rt_val_is_obj(x)) {
        rt_val sl = rt_slice_new(a, b, c), r;
        if (obj_dunder_nm(x, rt_wk(RT_WK_DELITEM), &sl, 1, &r)) return;
    }
    if (rt_val_is_bytearray(x) || rt_val_is_memview(x)) { rt_bytes_ops->setslice(x, a, b, c, rt_val_none(), true); return; }
    if (!rt_val_is_list(x)) slice_change_fail(x, a, b, c, true);
    int64_t start, stop, step;
    int64_t cnt = slice_unpack_list(rt_val_list_ptr(x), a, b, c, &start, &stop, &step);
    rt_list_delslice(rt_val_list_ptr(x), start, step, cnt);
}

static rt_bool range_contains(const rt_range *r, rt_val x)
{
    if (r->big || rt_val_is_obj(x)) { rt_pint pos; return range_search(r, x, &pos); }
    int64_t v;
    if (IS_INTLIKE(x)) { if (!rt_big_to_i64(x, &v)) return false; }
    else if (rt_val_is_float(x)) {
        double f = rt_val_flt(x);
        if (!(f == floor(f)) || f < -9223372036854775808.0 || f >= 9223372036854775808.0) return false;
        v = (int64_t)f;
    } else return false;
    if (r->len == 0) return false;
    bool up = r->step > 0;
    if (up ? v < r->start : v > r->start) return false;                    /* before the first item */
    uint64_t off = up ? (uint64_t)v - (uint64_t)r->start : (uint64_t)r->start - (uint64_t)v;   /* |v - start| fits 64 bits, unsigned */
    uint64_t st = up ? (uint64_t)r->step : (uint64_t)0 - (uint64_t)r->step;
    return off % st == 0 && off / st < (uint64_t)r->len;
}

static rt_bool view_contains(const rt_view *w, rt_val item)
{
    if (w->kind == RT_VIEW_KEYS) return rt_dict_has(w->d, item);
    if (w->kind == RT_VIEW_VALUES) {
        for (int64_t i = 0; i < w->d->nent; i++)
            if (!rt_val_is_dummy(w->d->ent[i].key) && rt_val_eq(w->d->ent[i].value, item)) return true;
        return false;
    }
    if (!rt_val_is_tuple(item) || rt_val_tuple_ptr(item)->len != 2) return false;
    rt_val v;
    return rt_dict_lookup(w->d, rt_val_tuple_ptr(item)->items[0], &v) && rt_val_eq(v, rt_val_tuple_ptr(item)->items[1]);
}

rt_bool rt_val_contains(rt_val c, rt_val item)
{
    switch (rt_val_tag(c)) {
    case RT_T_LIST: return rt_list_contains(rt_val_list_ptr(c), item);
    case RT_T_TUPLE: return rt_tuple_contains(rt_val_tuple_ptr(c), item);
    case RT_T_DICT: return rt_dict_has(rt_val_dict_ptr(c), item);
    case RT_T_VIEW: return view_contains(rt_val_view_ptr(c), item);
    case RT_T_OBJ: return rt_obj_contains(c, item);
    case RT_T_CLASS: return rt_obj_contains(c, item);
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: return rt_bytes_ops->contains(c, item);
    case RT_T_SET: return rt_set_ops->has(rt_val_set_ptr(c), item);
    case RT_T_RANGE: return range_contains(rt_val_range_ptr(c), item);
    case RT_T_PYOBJ: if (rt_pybridge_ops) return rt_pybridge_ops->contains(c, item);
        rt_fail("RuntimeError", "pybridge not initialized");
    case RT_T_STR:
        if (!rt_unwrap_str(&item)) rt_fail_fmt("TypeError", "'in <string>' requires string as left operand, not %s", tag_name(item));
        return rt_str_in(*rt_val_str_ptr(item), *rt_val_str_ptr(c));
    default: rt_fail_fmt("TypeError", "argument of type '%s' is not a container or iterable", tag_name(c));
    }
}

/* ---------- repr / str / print ---------- */

static bool repr_enter(const void *p)
{
    rt_thread_state *ts = rt_tls_get();
    for (int i = 0; i < ts->repr_len; i++) if (ts->repr_stack[i] == p) return false;
    if (ts->repr_len >= ts->repr_cap) {
        int nc = ts->repr_cap ? ts->repr_cap * 2 : 32;
        if (nc > RT_NEST_LIMIT + 16) nc = RT_NEST_LIMIT + 16;
        if (ts->repr_len >= nc) rt_recursion_fail();
        const void **ns = realloc(ts->repr_stack, (size_t)nc * sizeof *ns);
        if (!ns) rt_fail("MemoryError", "");
        ts->repr_stack = ns;
        ts->repr_cap = nc;
    }
    ts->repr_stack[ts->repr_len++] = p;
    return true;
}

static void repr_val(rt_val v);
/* rt_enter() of a container walk of repr: running out of stack there reports CPython's text. */
static void repr_nest(void)
{
    rt_stack_what = " while getting the repr of an object";
    rt_enter();
    rt_stack_what = NULL;
}

static void repr_items(const rt_val *items, int64_t n)
{
    for (int64_t i = 0; i < n; i++) { if (i) sb_puts(", "); repr_val(items[i]); }
}

static void repr_val(rt_val v)
{
    char tmp[64];
    switch (rt_val_tag(v)) {
    case RT_T_INT: { char b[24]; sb_put(b, fmt_int(rt_val_i48(v), b)); return; }
    case RT_T_BIG: { rt_str s = rt_big_to_str(v); sb_put(s.p, (size_t)s.len); return; }
    case RT_T_FLOAT: sb_put(tmp, fmt_float(rt_val_flt(v), tmp)); return;
    case RT_T_BOOL: sb_puts(rt_val_i48(v) ? "True" : "False"); return;
    case RT_T_NONE: sb_puts("None"); return;
    case RT_T_STR: sb_repr_str(*rt_val_str_ptr(v)); return;
    case RT_T_LIST:
        if (!repr_enter(rt_val_list_ptr(v))) { sb_puts("[...]"); return; }
        repr_nest();
        sb_putc('[');
        if (rt_val_list_ptr(v)->kind == RT_LIST_INT) {
            for (int64_t i = 0; i < rt_val_list_ptr(v)->len; i++) {
                if (i) sb_puts(", ");
                char b[24];
                sb_put(b, fmt_int(rt_val_list_ptr(v)->u.i[i], b));
            }
        } else if (rt_val_list_ptr(v)->kind == RT_LIST_VAL) {
            repr_items(rt_val_list_ptr(v)->u.v, rt_val_list_ptr(v)->len);
        }
        sb_putc(']');
        rt_leave();
        repr_n--;
        return;
    case RT_T_TUPLE:
        if (!repr_enter(rt_val_tuple_ptr(v))) { sb_puts("(...)"); return; }
        repr_nest();
        sb_putc('(');
        repr_items(rt_val_tuple_ptr(v)->items, rt_val_tuple_ptr(v)->len);
        if (rt_val_tuple_ptr(v)->len == 1) sb_putc(',');
        sb_putc(')');
        rt_leave();
        repr_n--;
        return;
    case RT_T_DICT:
        if (!repr_enter(rt_val_dict_ptr(v))) { sb_puts("{...}"); return; }
        repr_nest();
        if (rt_val_dict_ptr(v)->proxy) sb_puts("mappingproxy(");
        sb_putc('{');
        for (int64_t i = 0, k = 0; i < rt_val_dict_ptr(v)->nent; i++) {
            const rt_dict_entry *e = &rt_val_dict_ptr(v)->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (k++) sb_puts(", ");
            repr_val(e->key);
            sb_puts(": ");
            repr_val(e->value);
        }
        sb_putc('}');
        if (rt_val_dict_ptr(v)->proxy) sb_putc(')');
        rt_leave();
        repr_n--;
        return;
    case RT_T_VIEW: {
        const rt_view *w = rt_val_view_ptr(v);
        sb_puts(tag_name(v));
        sb_puts("([");
        for (int64_t i = 0, k = 0; i < w->d->nent; i++) {
            const rt_dict_entry *e = &w->d->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            if (k++) sb_puts(", ");
            if (w->kind == RT_VIEW_KEYS) repr_val(e->key);
            else if (w->kind == RT_VIEW_VALUES) repr_val(e->value);
            else { sb_putc('('); repr_val(e->key); sb_puts(", "); repr_val(e->value); sb_putc(')'); }
        }
        sb_puts("])");
        return;
    }
    case RT_T_RANGE: {
        const rt_range *r = rt_val_range_ptr(v);
        if (r->big) {                                           /* a bound beyond int64: ints of any size */
            rt_pint st, sp, stp;
            range_bounds(r, &st, &sp, &stp);
            rt_str s0 = rt_pint_to_str(st);
            sb_puts("range(");
            sb_put(s0.p, (size_t)s0.len);
            sb_puts(", ");
            rt_str s1 = rt_pint_to_str(sp);
            sb_put(s1.p, (size_t)s1.len);
            if (rt_ine(stp, rt_pi(1))) {
                rt_str s2 = rt_pint_to_str(stp);
                sb_puts(", ");
                sb_put(s2.p, (size_t)s2.len);
            }
            sb_putc(')');
            return;
        }
        char b[24];
        sb_puts("range(");
        sb_put(b, fmt_int(r->start, b));
        sb_puts(", ");
        sb_put(b, fmt_int(r->stop, b));
        if (r->step != 1) { sb_puts(", "); sb_put(b, fmt_int(r->step, b)); }
        sb_putc(')');
        return;
    }
    case RT_T_OBJ: {
        rt_val r;
        if (rt_is_ellipsis(v)) {
            sb_puts("Ellipsis");
            return;
        }
        if (rt_val_obj_ptr(v) == rt_val_obj_ptr(rt_not_implemented())) {
            sb_puts("NotImplemented");
            return;
        }
        if (obj_dunder_nm(v, rt_wk(RT_WK_REPR), NULL, 0, &r)) {
            if (!rt_val_is_str(r)) rt_fail_fmt("TypeError", "__repr__ returned non-string (type %s)", tag_name(r));
            sb_put(rt_val_str_ptr(r)->p, (size_t)rt_val_str_ptr(r)->len);
            return;
        }
        snprintf(tmp, sizeof tmp, "%p", (void *)rt_val_obj_ptr(v));
        sb_puts("<__main__.");
        sb_puts(tag_name(v));
        sb_puts(" object at ");
        sb_puts(tmp);
        sb_putc('>');
        return;
    }
    case RT_T_CLASS: {
        rt_val r;
        if (obj_dunder_nm(v, rt_wk(RT_WK_REPR), NULL, 0, &r)) {
            if (!rt_val_is_str(r)) rt_fail_fmt("TypeError", "__repr__ returned non-string (type %s)", tag_name(r));
            sb_put(rt_val_str_ptr(r)->p, (size_t)rt_val_str_ptr(r)->len);
            return;
        }
        {
            extern int rt_class_is_builtin(rt_class *c);
            const ntab_ent *me = ntab_find((const ntab *)rt_val_class_ptr(v)->extra, rt_wk(RT_WK_MODULE));
            if (me && rt_val_is_str(me->v)) {
                sb_puts("<class '");
                if (!(rt_val_str_ptr(me->v)->len == 8 && memcmp(rt_val_str_ptr(me->v)->p, "builtins", 8) == 0)) {
                    sb_put(rt_val_str_ptr(me->v)->p, (size_t)rt_val_str_ptr(me->v)->len);
                    sb_putc('.');
                }
            } else {
                sb_puts(rt_class_is_builtin(rt_val_class_ptr(v)) ? "<class '" : "<class '__main__.");
            }
        }
        sb_puts(rt_val_class_ptr(v)->qual ? rt_val_class_ptr(v)->qual : rt_val_class_ptr(v)->name);
        sb_puts("'>");
        return;
    }
    case RT_T_FUNC:
        snprintf(tmp, sizeof tmp, "%p", (void *)rt_val_func_ptr(v));
        sb_puts("<function ");
        sb_puts(rt_val_func_ptr(v)->name ? rt_val_func_ptr(v)->name : "?");
        sb_puts(" at ");
        sb_puts(tmp);
        sb_putc('>');
        return;
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: rt_bytes_ops->repr_sb(v); return;
    case RT_T_COMPLEX: rt_complex_ops->repr_sb(rt_val_complex_ptr(v)); return;
    default: sb_puts("<?>"); return;
    case RT_T_SET: {
        const rt_set *so = rt_val_set_ptr(v);
        if (so->used == 0) { sb_puts(so->frozen ? "frozenset()" : "set()"); return; }
        if (!repr_enter(so)) { sb_puts(so->frozen ? "frozenset(...)" : "set(...)"); return; }
        rt_enter();
        if (so->frozen) sb_puts("frozenset(");
        sb_putc('{');
        for (int64_t i = 0, k = 0; i <= so->mask; i++) {
            const rt_set_entry *e = &so->table[i];
            if (rt_val_is_set_null(e->key) || rt_val_is_dummy(e->key)) continue;
            if (k++) sb_puts(", ");
            repr_val(e->key);
        }
        sb_putc('}');
        if (so->frozen) sb_putc(')');
        rt_leave();
        repr_n--;
        return;
    }
    case RT_T_BOUND:
        if (rt_val_is_func(rt_val_bound_ptr(v)->fn) && rt_val_func_ptr(rt_val_bound_ptr(v)->fn)->nparams < 0 && !rt_val_is_obj(rt_val_bound_ptr(v)->self)) {   /* a builtin method */
            char where[48];
            snprintf(where, sizeof where, " object at 0x%llx>", (unsigned long long)val_ident(rt_val_bound_ptr(v)->self));
            sb_puts("<built-in method ");
            sb_puts(rt_val_func_ptr(rt_val_bound_ptr(v)->fn)->name ? rt_val_func_ptr(rt_val_bound_ptr(v)->fn)->name : "?");
            sb_puts(" of ");
            sb_puts(tag_name(rt_val_bound_ptr(v)->self));
            sb_puts(where);
            return;
        }
        sb_puts("<bound method ");
        sb_puts(rt_val_is_func(rt_val_bound_ptr(v)->fn) && rt_val_func_ptr(rt_val_bound_ptr(v)->fn)->name ? rt_val_func_ptr(rt_val_bound_ptr(v)->fn)->name : "?");
        sb_puts(" of ");
        repr_val(rt_val_bound_ptr(v)->self);
        sb_putc('>');
        return;
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) {
            rt_str s = rt_pybridge_ops->to_repr(v);
            sb_put(s.p, (size_t)s.len);
        } else {
            sb_puts("<pyobj>");
        }
        return;
    }
}

rt_str rt_val_repr(rt_val a)
{
    size_t mark = g_sb.len;
    repr_n = 0;
    repr_val(a);
    return sb_take(mark);
}

rt_str rt_val_to_str(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_STR: return *rt_val_str_ptr(a);
    case RT_T_INT: return rt_int_to_str(rt_val_i48(a));
    case RT_T_BIG: return rt_big_to_str(a);
    case RT_T_FLOAT: return rt_float_to_str(rt_val_flt(a));
    case RT_T_BOOL: return rt_bool_to_str(rt_val_i48(a) != 0);
    case RT_T_NONE: return RT_STR("None");
    case RT_T_OBJ: case RT_T_CLASS: {
        rt_val r;
        if (obj_dunder_nm(a, rt_wk(RT_WK_STR), NULL, 0, &r)) {
            if (!rt_val_is_str(r)) rt_fail_fmt("TypeError", "__str__ returned non-string (type %s)", tag_name(r));
            return *rt_val_str_ptr(r);
        }
        return rt_val_repr(a);
    }
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->to_str(a);
        return RT_STR("<pyobj>");
    case RT_T_DICT:
        if (rt_val_dict_ptr(a)->proxy) {
            rt_val_dict_ptr(a)->proxy = false; /* str() of a mappingproxy is the repr of the mapping, without the wrapper */
            rt_str r = rt_val_repr(a);
            rt_val_dict_ptr(a)->proxy = true;
            return r;
        }
        return rt_val_repr(a);
    default: return rt_val_repr(a);
    }
}

void rt_write_val(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_STR: rt_write(*rt_val_str_ptr(a)); return;
    case RT_T_INT: rt_write_int(rt_val_i48(a)); return;
    case RT_T_BIG: rt_write(rt_big_to_str(a)); return;
    case RT_T_FLOAT: rt_write_float(rt_val_flt(a)); return;
    case RT_T_BOOL: rt_write_bool(rt_val_i48(a) != 0); return;
    case RT_T_NONE: rt_write(RT_STR("None")); return;
    case RT_T_OBJ: case RT_T_CLASS: case RT_T_PYOBJ: rt_write(rt_val_to_str(a)); return;
    case RT_T_DICT:
        if (rt_val_dict_ptr(a)->proxy) { rt_write(rt_val_to_str(a)); return; }
        /* fall through */
    default: {
        size_t mark = g_sb.len;
        repr_n = 0;
        repr_val(a);
        out_bytes(g_sb.p + mark, g_sb.len - mark);
        g_sb.len = mark;
    }
    }
}

/* ---------- builtins over iterables ---------- */

static rt_val to_list_impl(rt_val x, bool length_hint)           /* length_hint: list() asks the length of its argument first (a range of more than 2**63 - 1 items: OverflowError); tuple() does not */
{
    if (length_hint) list_hint_check(x);
    if (rt_val_is_list(x)) return rt_val_list(rt_list_copy(rt_val_list_ptr(x)));
    if (rt_val_is_range(x) && !rt_val_range_ptr(x)->big) {
        uint64_t n = rt_val_range_ptr(x)->len;
        if (n > (uint64_t)RT_MAX_ELEMS) rt_fail("MemoryError", "");
        rt_list *l = rt_list_new_int_cap((int64_t)n);
        for (uint64_t k = 0; k < n; k++) l->u.i[k] = rt_range_at(rt_val_range_ptr(x)->start, rt_val_range_ptr(x)->step, k);
        l->len = (int64_t)n;
        return rt_val_list(l);
    }
    rt_list *l = rt_list_new();
    if (rt_val_is_tuple(x)) { rt_list_extend(l, x); return rt_val_list(l); }
    rt_iter it = rt_val_iter(x);
    rt_val v;
    while (rt_iter_next(&it, &v)) rt_list_append(l, v);
    return rt_val_list(l);
}

rt_val rt_val_to_list(rt_val x) { return to_list_impl(x, true); }

rt_val rt_val_to_tuple(rt_val x)
{
    if (rt_val_is_tuple(x)) return x;
    rt_val l = to_list_impl(x, false);
    return rt_val_tuple(rt_tuple_from_list(rt_val_list_ptr(l)));
}

rt_val rt_val_sum(rt_val iterable)
{
    if (rt_val_is_list(iterable) && rt_val_list_ptr(iterable)->kind == RT_LIST_INT) {
        const rt_int *p = rt_val_list_ptr(iterable)->u.i;
        int64_t n = rt_val_list_ptr(iterable)->len;
        rt_wide acc = { 0, 0 };
        for (int64_t k = 0; k < n; k++) rt_wide_add_i64(&acc, p[k]);
        rt_int out;
        return rt_wide_to_i64(acc, &out) ? rt_val_int(out) : rt_big_from_wide(acc);
    }
    rt_iter it = rt_val_iter(iterable);
    rt_sum_acc a;
    rt_val x;
    rt_sum_init(&a);
    while (rt_iter_next(&it, &x)) rt_sum_step(&a, x);
    return rt_sum_done(&a);
}

/* sum() one item at a time (see rt.h): CPython's phases. Ints add up exactly; the first float starts a Neumaier compensated float sum;
 * any other value, or a float-phase item that is neither float nor int, leaves for ordinary adds. */
void rt_sum_init(rt_sum_acc *a)
{
    a->isum.lo = 0;
    a->isum.hi = 0;
    a->hi = 0.0;
    a->lo = 0.0;
    a->res = rt_val_none();
    a->phase = 0;
}

static void rt_sum_init_start(rt_sum_acc *a, rt_val start)
{
    if (rt_val_is_str(start)) rt_fail("TypeError", "sum() can't sum strings [use ''.join(seq) instead]");
    if (rt_val_is_bytes(start)) rt_fail("TypeError", "sum() can't sum bytes [use b''.join(seq) instead]");
    if (rt_val_is_bytearray(start)) rt_fail("TypeError", "sum() can't sum bytearray [use b''.join(seq) instead]");
    rt_sum_init(a);
    if (rt_val_is_int(start) || rt_val_is_bool(start)) {
        rt_wide_add_i64(&a->isum, rt_val_i48(start));
    } else if (rt_val_is_float(start)) {
        a->hi = rt_val_flt(start);
        a->lo = 0.0;
        a->phase = 1;
    } else {
        a->res = start;
        a->phase = 2;
    }
}

rt_val rt_val_sum_start(rt_val iterable, rt_val start)
{
    rt_sum_acc a;
    rt_sum_init_start(&a, start);
    rt_iter it = rt_val_iter(iterable);
    rt_val x;
    while (rt_iter_next(&it, &x)) rt_sum_step(&a, x);
    return rt_sum_done(&a);
}

static rt_val sum_float_value(const rt_sum_acc *a)
{
    return rt_val_float((a->lo != 0.0 && isfinite(a->lo)) ? a->hi + a->lo : a->hi);
}

void rt_sum_slow(rt_sum_acc *a, rt_val x)
{
    switch (a->phase) {
    case 0: {
        if (rt_val_is_big(x)) {                                        /* a big item: the ints so far are the left operand of generic adds, as in CPython */
            a->res = rt_val_add(rt_big_from_wide(a->isum), x);
            a->phase = 2;
            return;
        }
        if (IS_INTLIKE(x)) { rt_wide_add_i64(&a->isum, rt_val_i48(x)); return; }
        if (rt_val_is_float(x)) {
            a->hi = rt_wide_to_double(a->isum) + rt_val_flt(x);                 /* int + first float: a plain, uncompensated addition (CPython) */
            a->lo = 0.0;
            a->phase = 1;
            return;
        }
        /* int + something that is not a number: the ints so far are the left operand. Beyond 64 bits only an add that raises can follow
         * (an int never adds to a non-number, as CPython's big int would); an instance could answer __radd__, which needs the big int. */
        a->res = rt_val_add(rt_big_from_wide(a->isum), x);
        a->phase = 2;
        return;
    }
    case 1: {
        double v;
        if (rt_val_is_float(x)) v = rt_val_flt(x);
        else if (rt_val_is_int(x)) v = (double)rt_val_i48(x);
        else {                                                          /* any other tag leaves the fast path: generic adds from here */
            a->res = rt_val_add(sum_float_value(a), x);
            a->phase = 2;
            return;
        }
        double t = a->hi + v;
        if (fabs(a->hi) >= fabs(v)) a->lo += (a->hi - t) + v;
        else a->lo += (v - t) + a->hi;
        a->hi = t;
        return;
    }
    default:
        a->res = rt_val_add(a->res, x);
        return;
    }
}

rt_val rt_sum_done(rt_sum_acc *a)
{
    switch (a->phase) {
    case 0:
    {
        return rt_big_from_wide(a->isum);
    }
    case 1:
        return sum_float_value(a);
    default:
        return a->res;
    }
}

static rt_val minmax_iter(rt_val iterable, bool is_max)
{
    rt_iter it = rt_val_iter(iterable);
    rt_val best, x;
    if (!rt_iter_next(&it, &best)) rt_fail("ValueError", is_max ? "max() iterable argument is empty" : "min() iterable argument is empty");
    while (rt_iter_next(&it, &x)) if (is_max ? rt_val_gt(x, best) : rt_val_lt(x, best)) best = x;
    return best;
}

rt_val rt_val_min(rt_val iterable) { return minmax_iter(iterable, false); }
rt_val rt_val_max(rt_val iterable) { return minmax_iter(iterable, true); }
rt_val rt_val_min2(rt_val a, rt_val b) { return rt_val_lt(b, a) ? b : a; }
rt_val rt_val_max2(rt_val a, rt_val b) { return rt_val_gt(b, a) ? b : a; }

rt_val rt_val_to_int(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_INT: case RT_T_BIG: return a;
    case RT_T_BOOL: return rt_val_int(rt_val_i48(a));
    case RT_T_FLOAT: return rt_pint_to_val(rt_ifrom_float(rt_val_flt(a)));
    case RT_T_STR:
        return rt_pint_to_val(rt_str_to_pint(*rt_val_str_ptr(a)));
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: {
        rt_str bs = { (const char *)rt_val_bytes_ptr(a)->p, rt_val_bytes_ptr(a)->len };
        return rt_pint_to_val(rt_str_to_pint_base(bs, 10, 1));
    }
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->to_int(a);
        rt_fail("RuntimeError", "pybridge not initialized");
    case RT_T_OBJ: {
        rt_val r;
        if (obj_dunder_nm(a, rt_wk(RT_WK_INT), NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_big(r)) return r;
            if (rt_val_is_bool(r)) return rt_val_int(rt_val_i48(r));
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_INT)) return r;
            rt_fail_fmt("TypeError", "__int__ returned non-int (type %s)", tag_name(r));
        }
        if (obj_dunder_nm(a, rt_wk(RT_WK_INDEX), NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_big(r)) return r;
            if (rt_val_is_bool(r)) return rt_val_int(rt_val_i48(r));
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(r));
        }
        if (rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&a, RT_T_STR)) return rt_pint_to_val(rt_str_to_pint(*rt_val_str_ptr(a)));
        rt_fail_fmt("TypeError", "int() argument must be a string, a bytes-like object or a real number, not '%s'", tag_name(a));
    }
    default: rt_fail_fmt("TypeError", "int() argument must be a string, a bytes-like object or a real number, not '%s'", tag_name(a));
    }
}

rt_val rt_val_to_float(rt_val a)
{
    switch (rt_val_tag(a)) {
    case RT_T_FLOAT: return a;
    case RT_T_INT: case RT_T_BOOL: return rt_val_float((rt_float)rt_val_i48(a));
    case RT_T_BIG: return rt_val_float(rt_big_to_double(a));
    case RT_T_STR:
        return rt_val_float(rt_str_to_float(*rt_val_str_ptr(a)));
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->to_float(a);
        rt_fail("RuntimeError", "pybridge not initialized");
    case RT_T_OBJ: {
        rt_val r;
        if (obj_dunder_nm(a, rt_wk(RT_WK_FLOAT), NULL, 0, &r)) {
            if (rt_val_is_float(r)) return r;
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_FLOAT)) return r;
            rt_fail_fmt("TypeError", "__float__ returned non-float (type %s)", tag_name(r));
        }
        if (obj_dunder_nm(a, rt_wk(RT_WK_INDEX), NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_bool(r)) return rt_val_float((rt_float)rt_val_i48(r));
            if (rt_val_is_big(r)) return rt_val_float(rt_big_to_double(r));
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(r));
        }
        if (rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&a, RT_T_STR)) return rt_val_float(rt_str_to_float(*rt_val_str_ptr(a)));
        rt_fail_fmt("TypeError", "float() argument must be a string or a real number, not '%s'", tag_name(a));
    }
    default: rt_fail_fmt("TypeError", "float() argument must be a string or a real number, not '%s'", tag_name(a));
    }
}

/* ---------- calls ---------- */


bool name_in(const char *name, const char *const *list)
{
    unsigned char c0 = (unsigned char)name[0];
    for (; *list; list++) {
        if ((unsigned char)(*list)[0] == c0 && strcmp(name + 1, *list + 1) == 0) return true;
    }
    return false;
}

const char *const list_methods[] = { "append", "clear", "copy", "count", "extend", "index", "insert", "pop", "remove", "reverse", "sort", NULL };
const char *const dict_methods[] = { "clear", "copy", "fromkeys", "get", "items", "keys", "pop", "popitem", "setdefault", "update", "values", NULL };
const char *const tuple_methods[] = { "count", "index", NULL };
const char *const str_methods[] = {
    "capitalize", "casefold", "center", "count", "encode", "endswith", "expandtabs", "find", "format", "format_map", "index", "isalnum",
    "isalpha", "isascii", "isdecimal", "isdigit", "isidentifier", "islower", "isnumeric", "isprintable", "isspace", "istitle", "isupper",
    "join", "ljust", "lower", "lstrip", "maketrans", "partition", "removeprefix", "removesuffix", "replace", "rfind", "rindex", "rjust",
    "rpartition", "rsplit", "rstrip", "split", "splitlines", "startswith", "strip", "swapcase", "title", "translate", "upper", "zfill", NULL };

static void no_args(const char *type, const char *name, int64_t nargs)
{
    if (nargs != 0) rt_fail_fmt("TypeError", "%s.%s() takes no arguments (%lld given)", type, name, (long long)nargs);
}

rt_val rt_val_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs)
{
    return rt_val_call_method_nm(recv, rt_name_c(name), args, nargs);
}

rt_val rt_val_call_method_nm(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs)
{
    if (rt_val_is_pyobj(recv) && rt_pybridge_ops)
        return rt_pybridge_ops->call_method(recv, nm, args, nargs);
    if (rt_val_is_obj(recv) || rt_val_is_class(recv) || rt_val_is_func(recv) || rt_val_is_bound(recv))
        return rt_obj_call_method(recv, nm, args, nargs);
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = nm->bm;
    const char *name = nm->s.p;
    switch (rt_val_tag(recv)) {
    case RT_T_LIST:
        if (bid == RT_BM_append) {
            if (nargs != 1) rt_fail_fmt("TypeError", "list.append() takes exactly one argument (%lld given)", (long long)nargs);
            rt_list_append(rt_val_list_ptr(recv), args[0]);
            return rt_val_none();
        }
        if (bid == RT_BM_extend && nargs == 1) {
            rt_list_extend(rt_val_list_ptr(recv), args[0]);
            return rt_val_none();
        }
        break;
    case RT_T_DICT:
        if (bid == RT_BM_get && (nargs == 1 || nargs == 2)) {
            rt_val out;
            if (rt_dict_lookup(rt_val_dict_ptr(recv), args[0], &out)) return out;
            return nargs == 2 ? args[1] : rt_val_none();
        }
        if (bid == RT_BM_keys) { no_args("dict", name, nargs); return rt_dict_keys(rt_val_dict_ptr(recv)); }
        if (bid == RT_BM_values) { no_args("dict", name, nargs); return rt_dict_values(rt_val_dict_ptr(recv)); }
        if (bid == RT_BM_items) { no_args("dict", name, nargs); return rt_dict_items(rt_val_dict_ptr(recv)); }
        break;
    case RT_T_STR:
        if (bid == RT_BM_upper) { no_args("str", name, nargs); return rt_val_str(rt_str_upper(*rt_val_str_ptr(recv))); }
        if (bid == RT_BM_lower) { no_args("str", name, nargs); return rt_val_str(rt_str_lower(*rt_val_str_ptr(recv))); }
        break;
    case RT_T_TUPLE: break;
    case RT_T_SET:
        if (bid == RT_BM___iter__) break;
        if (bid == RT_BM_add && nargs == 1 && !rt_val_set_ptr(recv)->frozen) {
            rt_set_add(rt_val_set_ptr(recv), args[0]);
            return rt_val_none();
        }
        return rt_set_ops->call_method(recv, name, args, nargs);
    case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW:
        if (bid == RT_BM___iter__ && !rt_val_is_memview(recv)) break;
        return rt_bytes_ops->call_method(recv, name, args, nargs);
    case RT_T_COMPLEX: return rt_complex_ops->call_method(recv, name, args, nargs);
    default: break;
    }
    {
        rt_val r;
        if (builtin_method_call_nm(recv, nm, args, nargs, &r)) return r;
    }
    if (bid != 0 && builtin_is_known_bm(recv, bid))
        rt_fail_fmt("NotImplementedError", "method %s.%s is not supported", tag_name(recv), name);
    rt_attr_err_suffix_hook = sg_fallback_suffix;
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", tag_name(recv), name);
}
