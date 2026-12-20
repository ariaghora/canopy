/* canopy runtime: the builtin functions of milestone F3 that the compiler calls with their arguments boxed in an array (docs/DESIGN.md
 * "Builtins of the stdlib closure (F3)"): callable, hash, id, divmod, pow, round, bin, oct, hex, ascii. Each is rt_f3_<name>(args, nargs) and
 * has CPython's results and error texts. Included by rt.c after rt_core_builtins.inc.
 *
 * hash(x) is CPython's hash for every int, bool, float, None, str, bytes, tuple and frozenset (str and bytes as under PYTHONHASHSEED=0, the same
 * policy as the set code in rt_set.inc). For an instance, class or function it is derived from the address, as in CPython (unspecified value).
 * id(x) follows CPython's documented rule: an integer that is constant during the object's life and different for objects that exist at the same
 * time. For a heap object it is the address; for an int, float, bool and None (which are not heap objects here) it is built from the value, so
 * two equal ints have one id; two ints that differ only in their top three bits share one id (CPython gives them two). */

static bool f3_int(rt_val v) { return rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v); }
static rt_val f3_int_val(rt_val v) { return rt_val_is_bool(v) ? rt_val_int(rt_val_i48(v)) : v; }
static bool f3_zero(rt_val v) { return (rt_val_is_int(v) || rt_val_is_bool(v)) ? rt_val_i48(v) == 0 : (rt_val_is_float(v) && rt_val_flt(v) == 0.0); }
static double f3_float_of(rt_val v) { return rt_val_is_float(v) ? rt_val_flt(v) : rt_val_is_big(v) ? rt_big_to_double(v) : (double)rt_val_i48(v); }

rt_val rt_f3_callable(rt_val *a, int64_t n)
{
    (void)n;
    rt_val x = a[0], fn;
    switch (rt_val_tag(x)) {
    case RT_T_FUNC: case RT_T_BOUND: case RT_T_CLASS: return rt_val_bool(1);
    case RT_T_OBJ:
        if (descr_live && descr_kind(x) == 3) return rt_val_bool(1);          /* a staticmethod object is callable */
        return rt_val_bool(mro_method(rt_val_obj_ptr(x)->cls, rt_name_c("__call__"), &fn));
    case RT_T_PYOBJ:
        return rt_val_bool(rt_pybridge_ops ? rt_pybridge_ops->callable(x) : 0);
    default: return rt_val_bool(0);
    }
}

rt_val rt_f3_hash(rt_val *a, int64_t n)
{
    (void)n;
    const char *bad = NULL;
    int64_t h = rt_val_is_big(a[0]) ? rt_big_hash(a[0]) : py_hash(a[0], &bad);
    if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
    return rt_val_int(h == -1 ? -2 : h);
}

rt_val rt_f3_id(rt_val *a, int64_t n)
{
    (void)n;
    rt_val x = a[0];
    uint64_t u;
    switch (rt_val_tag(x)) {
    case RT_T_INT: u = 0x4000000000000000ULL | ((uint64_t)rt_val_i48(x) & 0x1FFFFFFFFFFFFFFFULL); break;
    case RT_T_FLOAT: { uint64_t b; double xf = rt_val_flt(x); memcpy(&b, &xf, sizeof b); u = 0x6000000000000000ULL | (b & 0x1FFFFFFFFFFFFFFFULL); break; }
    case RT_T_BOOL: u = 0x7000000000000000ULL | (rt_val_i48(x) ? 1u : 0u); break;
    case RT_T_NONE: u = 0x7000000000000002ULL; break;
    case RT_T_STR: u = (uint64_t)(uintptr_t)rt_val_str_ptr(x)->p; break;                 /* a boxed str is a fresh header over the same bytes */
    default: u = val_ident(x); break;
    }
    return rt_val_int((rt_int)(u & 0x7FFFFFFFFFFFFFFFULL));
}

rt_val rt_f3_divmod(rt_val *a, int64_t n)
{
    (void)n;
    rt_val x = a[0], y = a[1], out;
    if ((rt_val_is_pyobj(x) || rt_val_is_pyobj(y)) && rt_pybridge_ops) return rt_pybridge_ops->divmod(x, y);
    if (rt_val_is_obj(x) || rt_val_is_obj(y)) {
        if (rt_obj_binop_nm(rt_wk(RT_WK_DIVMOD), rt_wk(RT_WK_RDIVMOD), x, y, &out)) return out;
    } else if ((f3_int(x) || rt_val_is_float(x)) && (f3_int(y) || rt_val_is_float(y))) {
        if (f3_zero(y)) rt_fail("ZeroDivisionError", "division by zero");
        rt_val qr[2];
        if (f3_int(x) && f3_int(y)) {
            rt_val q, r;
            rt_big_divmod(f3_int_val(x), f3_int_val(y), &q, &r);
            qr[0] = q;
            qr[1] = r;
        } else {
            double vx = f3_float_of(x), wx = f3_float_of(y);                   /* CPython's float_divmod */
            double mod = fmod(vx, wx), div = (vx - mod) / wx, fl;
            if (mod != 0.0) {
                if ((wx < 0) != (mod < 0)) { mod += wx; div -= 1.0; }
            } else {
                mod = copysign(0.0, wx);
            }
            if (div != 0.0) {
                fl = floor(div);
                if (div - fl > 0.5) fl += 1.0;
            } else {
                fl = copysign(0.0, vx / wx);
            }
            qr[0] = rt_val_float(fl);
            qr[1] = rt_val_float(mod);
        }
        return rt_val_tuple(rt_tuple_from(2, qr));
    }
    rt_fail_fmt("TypeError", "unsupported operand type(s) for divmod(): '%s' and '%s'", tag_name(x), tag_name(y));
}

/* base ** e mod m for e >= 0 and m != 0, with the sign of m (Python's %) */
static rt_val f3_modpow(rt_val base, rt_val e, rt_val m)
{
    const rt_val zero = rt_val_int(0), one = rt_val_int(1), two = rt_val_int(2);
    rt_val result = rt_val_mod(one, m);
    base = rt_val_mod(base, m);
    while (rt_val_ne(e, zero)) {
        if (rt_val_ne(rt_val_mod(e, two), zero)) result = rt_val_mod(rt_val_mul(result, base), m);
        e = rt_val_floordiv(e, two);
        if (rt_val_ne(e, zero)) base = rt_val_mod(rt_val_mul(base, base), m);
    }
    return result;
}

/* the inverse of a modulo m > 0, ValueError when there is none */
static rt_val f3_invmod(rt_val a, rt_val m)
{
    const rt_val zero = rt_val_int(0), one = rt_val_int(1);
    rt_val r0 = m, r1 = rt_val_mod(a, m), t0 = zero, t1 = one;
    while (rt_val_ne(r1, zero)) {
        rt_val q = rt_val_floordiv(r0, r1), r2 = rt_val_sub(r0, rt_val_mul(q, r1)), t2 = rt_val_sub(t0, rt_val_mul(q, t1));
        r0 = r1; r1 = r2; t0 = t1; t1 = t2;
    }
    if (rt_val_ne(r0, one)) rt_fail("ValueError", "base is not invertible for the given modulus");
    return rt_val_mod(t0, m);
}

rt_val rt_f3_pow(rt_val *a, int64_t n)
{
    if (n == 2 || rt_val_is_none(a[2])) return rt_val_pow(a[0], a[1]);
    rt_val x = a[0], y = a[1], z = a[2];
    if ((rt_val_is_pyobj(x) || rt_val_is_pyobj(y) || rt_val_is_pyobj(z)) && rt_pybridge_ops)
        return rt_pybridge_ops->pow3(x, y, z);
    if (rt_val_is_obj(x)) {
        rt_val args[2], out;
        args[0] = y;
        args[1] = z;
        if (rt_obj_special_nm(x, rt_wk(RT_WK_POW), args, 2, &out) && !rt_is_not_impl_obj(out)) return out;
    }
    if (!(f3_int(x) && f3_int(y) && f3_int(z))) {
        if (rt_val_is_complex(x) || rt_val_is_complex(y) || rt_val_is_complex(z)) rt_fail("ValueError", "complex modulo");
        bool num_x = f3_int(x) || rt_val_is_float(x), num_y = f3_int(y) || rt_val_is_float(y), num_z = f3_int(z) || rt_val_is_float(z);
        if (num_x && num_y && num_z) rt_fail("TypeError", "pow() 3rd argument not allowed unless all arguments are integers");
        rt_fail_fmt("TypeError", "unsupported operand type(s) for ** or pow(): '%s', '%s', '%s'", tag_name(x), tag_name(y), tag_name(z));
    }
    x = f3_int_val(x); y = f3_int_val(y); z = f3_int_val(z);
    const rt_val zero = rt_val_int(0);
    if (rt_val_eq(z, zero)) rt_fail("ValueError", "pow() 3rd argument cannot be 0");
    if (rt_val_lt(y, zero)) {
        rt_val m = rt_val_lt(z, zero) ? rt_val_neg(z) : z;
        x = f3_invmod(x, m);
        y = rt_val_neg(y);
    }
    return f3_modpow(x, y, z);
}

/* round(x, -k) of a float, k >= 1: the digits of the integer part are exact (printf "%.0f" of an integral double), the discarded part is compared
 * with a half, a tie goes to the even neighbour; the same result as CPython's correctly rounded dtoa */
static double f3_round_neg(double x, int k)
{
    double ax = fabs(x), ip = floor(ax);
    bool frac = ax != ip;
    char dig[400], disc[400], out[800];
    int len = snprintf(dig, sizeof dig, "%.0f", ip);
    int keptn = len > k ? len - k : 0, take = len < k ? len : k;
    memset(disc, '0', (size_t)k);
    memcpy(disc + (k - take), dig + len - take, (size_t)take);
    int cmp = disc[0] - '5';
    if (cmp == 0) for (int i = 1; i < k; i++) if (disc[i] != '0') { cmp = 1; break; }
    bool up = cmp > 0 || (cmp == 0 && (frac || (keptn > 0 && ((dig[keptn - 1] - '0') & 1))));
    int o = 0;
    if (keptn == 0) out[o++] = '0';
    else { memcpy(out, dig, (size_t)keptn); o = keptn; }
    if (up) {
        int i = o - 1;
        while (i >= 0 && out[i] == '9') { out[i] = '0'; i--; }
        if (i >= 0) out[i]++;
        else { memmove(out + 1, out, (size_t)o); out[0] = '1'; o++; }
    }
    for (int i = 0; i < k; i++) out[o++] = '0';
    out[o] = 0;
    return copysign(strtod(out, NULL), x);
}

static rt_val f3_round_int(rt_val x, rt_val nd)
{
    if (!rt_val_lt(nd, rt_val_int(0))) return x;
    if (rt_val_is_big(nd)) return rt_val_int(0);
    int64_t k = -rt_val_i48(nd);
    int64_t bits = rt_big_bit_length(x);
    if (k > bits / 3 + 2) return rt_val_int(0);                                 /* 10**k is more than twice |x| */
    rt_val p = rt_big_pow(rt_val_int(10), rt_val_int(k)), q, r;
    rt_big_divmod(x, p, &q, &r);
    int c = rt_big_cmp(rt_val_mul(r, rt_val_int(2)), p);
    bool odd = rt_val_ne(rt_val_mod(q, rt_val_int(2)), rt_val_int(0));
    if (c > 0 || (c == 0 && odd)) q = rt_val_add(q, rt_val_int(1));
    return rt_val_mul(q, p);
}

rt_val rt_f3_round(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "round() missing required argument 'number' (pos 1)");
    if (n > 2) rt_fail_fmt("TypeError", "round() takes at most 2 arguments (%lld given)", (long long)n);
    rt_val x = a[0], out;
    bool has_nd = n >= 2 && !rt_val_is_none(a[1]);
    if ((rt_val_is_pyobj(x) || (has_nd && rt_val_is_pyobj(a[1]))) && rt_pybridge_ops)
        return rt_pybridge_ops->round_val(a, n);
    if (rt_val_is_obj(x)) {
        if (rt_obj_special(x, "__round__", a + 1, n - 1, &out)) return out;
        rt_val pv = rt_cls_ops ? rt_cls_ops->pl_self(x) : x;      /* an instance of a class deriving from int or float rounds as its value */
        if (rt_val_is_obj(pv)) rt_fail_fmt("TypeError", "type %s doesn't define __round__ method", tag_name(x));
        x = pv;
    }
    if (!f3_int(x) && !rt_val_is_float(x) && !rt_val_is_obj(x)) rt_fail_fmt("TypeError", "type %s doesn't define __round__ method", tag_name(x));
    rt_val nd_arg = has_nd ? a[1] : rt_val_int(0);
    if (has_nd) {
        rt_val idx;
        if (rt_obj_try_index(nd_arg, &idx)) nd_arg = idx;
        if (!f3_int(nd_arg)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[1]));
    }
    rt_val nd = has_nd ? f3_int_val(nd_arg) : rt_val_int(0);
    if (f3_int(x)) return has_nd ? f3_round_int(f3_int_val(x), nd) : f3_int_val(x);
    if (!rt_val_is_float(x)) rt_fail_fmt("TypeError", "type %s doesn't define __round__ method", tag_name(x));
    double v = rt_val_flt(x);
    if (!has_nd) return rt_pint_to_val(rt_ifrom_float(rint(v)));
    if (!isfinite(v) || v == 0.0) return x;
    if (rt_val_is_big(nd)) return rt_big_cmp(nd, rt_val_int(0)) > 0 ? x : rt_val_float(0.0 * v);
    int64_t d = rt_val_i48(nd);
    if (d > 323) return x;
    if (d < -308) return rt_val_float(0.0 * v);
    double r;
    if (d >= 0) {
        char buf[800];
        snprintf(buf, sizeof buf, "%.*f", (int)d, v);
        r = strtod(buf, NULL);
    } else {
        r = f3_round_neg(v, (int)-d);
    }
    if (!isfinite(r)) rt_fail("OverflowError", "rounded value too large to represent");
    return rt_val_float(r);
}

static rt_val f3_radix(rt_val x, const char *spec)
{
    rt_val out;
    if (rt_val_is_pyobj(x) && rt_pybridge_ops) x = rt_pybridge_ops->to_index(x);
    if (rt_val_is_obj(x) && rt_obj_special(x, "__index__", NULL, 0, &out)) {
        if (!f3_int(out)) rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(out));
        x = out;
    }
    if (!f3_int(x)) rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(x));
    return rt_val_str(rt_val_format(f3_int_val(x), (rt_str){ spec, 2 }));
}

rt_val rt_f3_bin(rt_val *a, int64_t n) { (void)n; return f3_radix(a[0], "#b"); }
rt_val rt_f3_oct(rt_val *a, int64_t n) { (void)n; return f3_radix(a[0], "#o"); }

static int f3_str_cmp(const void *x, const void *y)
{
    const rt_str *a = (const rt_str *)x, *b = (const rt_str *)y;
    int64_t m = a->len < b->len ? a->len : b->len;
    int c = m ? memcmp(a->p, b->p, (size_t)m) : 0;
    return c ? c : (a->len < b->len ? -1 : a->len > b->len ? 1 : 0);
}

rt_val rt_f3_dir_dict(rt_val d)
{
    rt_iter it = rt_val_iter(d);
    int64_t cap = 16, count = 0;
    rt_str *arr = rt_alloc((size_t)cap * sizeof *arr);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        if (!rt_val_is_str(k)) continue;
        if (count >= cap) {
            cap *= 2;
            rt_str *na = rt_alloc((size_t)cap * sizeof *na);
            memcpy(na, arr, (size_t)count * sizeof *arr);
            arr = na;
        }
        arr[count++] = *rt_val_str_ptr(k);
    }
    if (count > 1) qsort(arr, (size_t)count, sizeof *arr, f3_str_cmp);
    rt_list *l = rt_list_new();
    for (int64_t i = 0; i < count; i++) rt_list_append(l, rt_val_str(arr[i]));
    return rt_val_list(l);
}

/* dir(obj): sorted attribute names for modules, instances, classes, builtins, and __dir__ protocol. */
rt_val rt_f3_dir(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "dir expected at most 1 argument, got %lld", (long long)n);
    return rt_dir_val(a[0]);
}
rt_val rt_f3_hex(rt_val *a, int64_t n) { (void)n; return f3_radix(a[0], "#x"); }

rt_val rt_f3_ascii(rt_val *a, int64_t n)
{
    (void)n;
    rt_str r = rt_val_repr(a[0]);
    bool plain = true;
    for (int64_t i = 0; i < r.len; i++) if ((unsigned char)r.p[i] >= 0x80) { plain = false; break; }
    if (plain) return rt_val_str(r);
    size_t mark = g_sb.len;
    for (size_t k = 0; k < (size_t)r.len;) {
        uint32_t c;
        k += set_u8_decode((const unsigned char *)r.p + k, (size_t)r.len - k, &c);
        if (c < 0x80) {
            sb_putc((char)c);
        } else {
            char b[16];
            int w = c < 0x100 ? snprintf(b, sizeof b, "\\x%02x", (unsigned)c) : c < 0x10000 ? snprintf(b, sizeof b, "\\u%04x", (unsigned)c) : snprintf(b, sizeof b, "\\U%08x", (unsigned)c);
            sb_put(b, (size_t)w);
        }
    }
    return rt_val_str(sb_take(mark));
}

rt_bool rt_f3_isinstance(rt_val x, rt_val spec)
{
    if (rt_val_is_class(spec)) {
        if (rt_val_is_obj(x) && rt_val_obj_ptr(x)->cls == rt_val_class_ptr(spec)) return true;
        bool hooked;
        if (rt_cls_ops && rt_cls_ops->check_hook(rt_val_class_ptr(spec), "__instancecheck__", x, &hooked)) return hooked;
        return f3_isinstance_plain(x, rt_val_class_ptr(spec));
    }
    if (rt_val_is_tuple(spec)) {
        const rt_tuple *t = rt_val_tuple_ptr(spec);
        for (int64_t i = 0; i < t->len; i++) {
            rt_val it = t->items[i];
            if (rt_val_is_class(it) && rt_val_is_obj(x) && rt_val_obj_ptr(x)->cls == rt_val_class_ptr(it)) return true;
            if (rt_f3_isinstance(x, it)) return true;
        }
        return false;
    }
    if (rt_val_is_obj(spec) && rt_val_obj_ptr(spec)->cls == &rt_type_union) {
        rt_val args = rt_val_getattr(spec, rt_name_c("__args__"));
        if (rt_val_is_tuple(args)) {
            for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) {
                rt_val it = rt_val_tuple_ptr(args)->items[i];
                if (!rt_val_is_class(it) && !(rt_val_is_pyobj(it) && rt_pybridge_ops && rt_pybridge_ops->is_type(it)))
                    rt_fail("TypeError", "isinstance() arg 2 cannot be a parameterized generic");
            }
            for (int64_t i = 0; i < rt_val_tuple_ptr(args)->len; i++) if (rt_f3_isinstance(x, rt_val_tuple_ptr(args)->items[i])) return true;
            return false;
        }
    }
    if (rt_val_is_pyobj(spec) && rt_pybridge_ops) {
        return rt_pybridge_ops->isinstance(x, spec);
    }
    if (rt_val_is_obj(spec)) {
        rt_val miss = rt_val_dummy();
        rt_val chk = rt_val_getattr_default(rt_val_class(rt_val_obj_ptr(spec)->cls), rt_wk(RT_WK_INSTANCECHECK), miss);
        if (!rt_val_is_dummy(chk)) {
            rt_val args[2] = { spec, x };
            return rt_val_truthy(rt_val_call(chk, args, 2));
        }
    }
    rt_fail("TypeError", "isinstance() arg 2 must be a type, a tuple of types, or a union");
}
/* the test of a class whose metaclass does not define __instancecheck__ */
rt_bool f3_isinstance_plain(rt_val x, rt_class *c)
{
    if (rt_val_is_pyobj(x)) {
        if (c == &rt_type_object) return true;
        return rt_pybridge_ops ? rt_pybridge_ops->isinstance(x, rt_val_class(c)) : false;
    }
    rt_val t = rt_val_is_big(x) ? rt_val_class(&rt_type_int) : rt_val_type(x);        /* rt_val_type has no case for a big int */
    if (!rt_val_is_class(t)) return c == &rt_type_object;
    return rt_class_is_subclass(rt_val_class_ptr(t), c);
}
