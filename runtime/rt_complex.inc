/* canopy runtime: complex numbers (plain ISO C11, CPython 3.15.3 parity).
 * Modularized behind rt_complex_ops so programs that never construct a complex value dead-strip this entire TU. */

#define CX_HASH_IMAG UINT64_C(1000003)

static const rt_complex_ops_t cx_ops_table;

static inline rt_val cx_make(double re, double im)
{
    if (!rt_complex_ops) rt_complex_ops = &cx_ops_table;
    rt_complex *z = rt_alloc_atomic(sizeof *z);
    z->re = re;
    z->im = im;
    return rt_val_complex_val(z);
}

rt_val rt_val_complex(double re, double im) { return cx_make(re, im); }

static inline rt_complex cx_as(rt_val v)
{
    if (rt_val_is_complex(v)) return *rt_val_complex_ptr(v);
    if (rt_val_is_float(v)) return (rt_complex){ rt_val_flt(v), 0.0 };
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (rt_complex){ (double)rt_val_i48(v), 0.0 };
    return (rt_complex){ rt_big_to_double(v), 0.0 };
}

rt_float rt_complex_real(rt_val v)
{
    if (rt_val_is_complex(v)) return rt_val_complex_ptr(v)->re;
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (rt_float)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    if (rt_val_is_obj(v) && rt_cls_ops) {
        rt_val p = rt_cls_ops->pl_self(v);
        if (rt_val_is_complex(p)) return rt_val_complex_ptr(p)->re;
    }
    rt_fail_fmt("TypeError", "expected complex, got %s", tag_name(v));
}

rt_float rt_complex_imag(rt_val v)
{
    if (rt_val_is_complex(v)) return rt_val_complex_ptr(v)->im;
    if (rt_val_is_float(v) || rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v)) return 0.0;
    if (rt_val_is_obj(v) && rt_cls_ops) {
        rt_val p = rt_cls_ops->pl_self(v);
        if (rt_val_is_complex(p)) return rt_val_complex_ptr(p)->im;
    }
    rt_fail_fmt("TypeError", "expected complex, got %s", tag_name(v));
}

static double cx_abs_impl(const rt_complex *z)
{
    if (isinf(z->re) || isinf(z->im)) return HUGE_VAL;
    if (isnan(z->re) || isnan(z->im)) return NAN;
    double r = hypot(z->re, z->im);
    if (isinf(r)) rt_fail("OverflowError", "absolute value too large");
    return r;
}

rt_float rt_complex_abs(rt_val v)
{
    if (rt_val_is_complex(v)) return cx_abs_impl(rt_val_complex_ptr(v));
    if (rt_val_is_obj(v) && rt_cls_ops) {
        rt_val p = rt_cls_ops->pl_self(v);
        if (rt_val_is_complex(p)) return cx_abs_impl(rt_val_complex_ptr(p));
    }
    rt_val r = rt_val_abs(v);
    if (rt_val_is_float(r)) return rt_val_flt(r);
    if (rt_val_is_int(r) || rt_val_is_bool(r)) return (rt_float)rt_val_i48(r);
    if (rt_val_is_big(r)) return rt_big_to_double(r);
    rt_fail_fmt("TypeError", "expected number, got %s", tag_name(r));
}

/* ---------- arithmetic (CPython Objects/complexobject.c) ---------- */

static rt_complex cx_prod_impl(rt_complex a, rt_complex b)
{
    return (rt_complex){ a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re };
}

/* Smith's algorithm (_Py_c_quot): scales by the larger component to prevent spurious overflow/underflow. */
static rt_complex cx_quot_impl(rt_complex a, rt_complex b)
{
    double abs_bre = fabs(b.re);
    double abs_bim = fabs(b.im);
    if (abs_bre >= abs_bim) {
        if (abs_bre == 0.0) rt_fail("ZeroDivisionError", "division by zero");
        double ratio = b.im / b.re;
        double denom = b.re + b.im * ratio;
        return (rt_complex){ (a.re + a.im * ratio) / denom, (a.im - a.re * ratio) / denom };
    }
    if (abs_bim > abs_bre) {
        double ratio = b.re / b.im;
        double denom = b.re * ratio + b.im;
        return (rt_complex){ (a.re * ratio + a.im) / denom, (a.im * ratio - a.re) / denom };
    }
    /* NaN in b.re or b.im */
    return (rt_complex){ NAN, NAN };
}

static rt_complex cx_powu_impl(rt_complex base, int64_t n)
{
    rt_complex r = { 1.0, 0.0 };
    while (n > 0) {
        if (n & 1) {
            r = cx_prod_impl(r, base);
            if (isinf(r.re) || isinf(r.im)) rt_fail("OverflowError", "complex exponentiation");
        }
        n >>= 1;
        if (n > 0) {
            base = cx_prod_impl(base, base);
            if (isinf(base.re) || isinf(base.im)) rt_fail("OverflowError", "complex exponentiation");
        }
    }
    return r;
}

static rt_complex cx_pow_impl(rt_complex a, rt_complex b)
{
    rt_complex r = { 0.0, 0.0 };
    if (b.re == 0.0 && b.im == 0.0) {
        r.re = 1.0;
        r.im = 0.0;
        return r;
    }
    if (a.re == 0.0 && a.im == 0.0) {
        if (b.im != 0.0 || b.re < 0.0) rt_fail("ZeroDivisionError", "zero to a negative or complex power");
        return r;
    }
    if (b.im == 0.0 && isfinite(b.re) && b.re == floor(b.re) && fabs(b.re) <= 100.0) {
        int64_t n = (int64_t)b.re;
        if (n < 0) {
            r = cx_quot_impl((rt_complex){ 1.0, 0.0 }, cx_powu_impl(a, -n));
        } else {
            r = cx_powu_impl(a, n);
        }
        if (isinf(r.re) || isinf(r.im)) rt_fail("OverflowError", "complex exponentiation");
        return r;
    }
    double vabs = hypot(a.re, a.im);
    double len = pow(vabs, b.re);
    double at = atan2(a.im, a.re);
    double phase = at * b.re;
    if (b.im != 0.0) {
        len /= exp(at * b.im);
        phase += b.im * log(vabs);
    }
    r.re = len * cos(phase);
    r.im = len * sin(phase);
    if (isinf(len) || isinf(r.re) || isinf(r.im)) rt_fail("OverflowError", "complex exponentiation");
    return r;
}

static inline double cx_real_as_double(rt_val v)
{
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    return rt_big_to_double(v);
}

static rt_val cx_add(rt_val a, rt_val b)
{
    if (!rt_val_is_complex(a)) {
        double r = cx_real_as_double(a);
        return cx_make(r + rt_val_complex_ptr(b)->re, rt_val_complex_ptr(b)->im);
    }
    if (!rt_val_is_complex(b)) {
        double r = cx_real_as_double(b);
        return cx_make(rt_val_complex_ptr(a)->re + r, rt_val_complex_ptr(a)->im);
    }
    rt_complex x = cx_as(a), y = cx_as(b);
    return cx_make(x.re + y.re, x.im + y.im);
}

static rt_val cx_sub(rt_val a, rt_val b)
{
    if (!rt_val_is_complex(a)) {
        double r = cx_real_as_double(a);
        return cx_make(r - rt_val_complex_ptr(b)->re, -rt_val_complex_ptr(b)->im);
    }
    if (!rt_val_is_complex(b)) {
        double r = cx_real_as_double(b);
        return cx_make(rt_val_complex_ptr(a)->re - r, rt_val_complex_ptr(a)->im);
    }
    rt_complex x = cx_as(a), y = cx_as(b);
    return cx_make(x.re - y.re, x.im - y.im);
}

static rt_val cx_mul(rt_val a, rt_val b)
{
    if (!rt_val_is_complex(a)) {
        double r = cx_real_as_double(a);
        return cx_make(r * rt_val_complex_ptr(b)->re, r * rt_val_complex_ptr(b)->im);
    }
    if (!rt_val_is_complex(b)) {
        double r = cx_real_as_double(b);
        return cx_make(rt_val_complex_ptr(a)->re * r, rt_val_complex_ptr(a)->im * r);
    }
    rt_complex r = cx_prod_impl(cx_as(a), cx_as(b));
    return cx_make(r.re, r.im);
}

static rt_val cx_truediv(rt_val a, rt_val b)
{
    if (!rt_val_is_complex(b)) {
        double r = cx_real_as_double(b);
        if (r == 0.0) rt_fail("ZeroDivisionError", "division by zero");
        return cx_make(rt_val_complex_ptr(a)->re / r, rt_val_complex_ptr(a)->im / r);
    }
    rt_complex r = cx_quot_impl(cx_as(a), cx_as(b));
    return cx_make(r.re, r.im);
}

static rt_val cx_pow(rt_val a, rt_val b)
{
    rt_complex r = cx_pow_impl(cx_as(a), cx_as(b));
    return cx_make(r.re, r.im);
}

static rt_val cx_neg(const rt_complex *z) { return cx_make(-z->re, -z->im); }
static rt_val cx_pos(const rt_complex *z) { return cx_make(z->re, z->im); }
static rt_val cx_abs_val(const rt_complex *z) { return rt_val_float(cx_abs_impl(z)); }

/* ---------- equality, hash, repr ---------- */

static rt_bool cx_eq(rt_val a, rt_val b)
{
    if (rt_val_is_complex(a) && rt_val_is_complex(b)) {
        return rt_val_complex_ptr(a)->re == rt_val_complex_ptr(b)->re && rt_val_complex_ptr(a)->im == rt_val_complex_ptr(b)->im;
    }
    const rt_complex *z = rt_val_is_complex(a) ? rt_val_complex_ptr(a) : rt_val_complex_ptr(b);
    rt_val other = rt_val_is_complex(a) ? b : a;
    if (!(z->im == 0.0)) return false;
    return rt_num_cmp(rt_val_float(z->re), other) == 0;
}

static int64_t cx_py_hash(const rt_complex *z)
{
    int64_t hr = float_py_hash(z->re);
    int64_t hi = float_py_hash(z->im);
    uint64_t combined = (uint64_t)hr + CX_HASH_IMAG * (uint64_t)hi;
    int64_t r = (int64_t)combined;
    return r == -1 ? -2 : r;
}

/* Format one double component of complex repr: same as float repr without trailing ".0". */
static size_t cx_fmt_part(double x, char *out)
{
    size_t n = fmt_float(x, out);
    if (n >= 2 && out[n - 2] == '.' && out[n - 1] == '0') {
        bool has_exp = false;
        for (size_t i = 0; i < n; i++) if (out[i] == 'e' || out[i] == 'E') { has_exp = true; break; }
        if (!has_exp) n -= 2;
    }
    return n;
}

static void cx_repr_sb(const rt_complex *z)
{
    char re_buf[48], im_buf[48];
    size_t im_len = cx_fmt_part(z->im, im_buf);
    if (z->re == 0.0 && !signbit(z->re)) {
        sb_put(im_buf, im_len);
        sb_putc('j');
        return;
    }
    size_t re_len = cx_fmt_part(z->re, re_buf);
    sb_putc('(');
    sb_put(re_buf, re_len);
    if (im_len > 0 && im_buf[0] != '-') sb_putc('+');
    sb_put(im_buf, im_len);
    sb_puts("j)");
}

/* ---------- methods ---------- */

static rt_val cx_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs)
{
    (void)args;
    if (strcmp(name, "conjugate") == 0) {
        if (nargs != 0) rt_fail_fmt("TypeError", "complex.conjugate() takes no arguments (%lld given)", (long long)nargs);
        return cx_make(rt_val_complex_ptr(recv)->re, -rt_val_complex_ptr(recv)->im);
    }
    rt_fail_fmt("AttributeError", "'complex' object has no attribute '%s'", name);
}

/* ---------- string parsing (CPython complex_subtype_from_string) ---------- */

static bool cx_match_word_ci(const unsigned char *p, const unsigned char *e, const char *w, size_t *consumed)
{
    size_t n = strlen(w);
    if ((size_t)(e - p) < n) return false;
    for (size_t i = 0; i < n; i++) {
        if ((p[i] | 0x20u) != (unsigned char)w[i]) return false;
    }
    *consumed = n;
    return true;
}

/* Parse one float token starting at *pp (optionally prefixed with sign if allow_sign).
 * Returns: 1 = parsed float into *out, 2 = bare j/J after sign (sets *out to +-1.0), 0 = malformed, -1 = bad underscore. */
static int cx_scan_component(const unsigned char **pp, const unsigned char *e, double *out, bool require_sign, bool allow_bare_j)
{
    const unsigned char *p = *pp;
    bool neg = false;
    bool has_sign = false;
    if (p < e && (*p == '+' || *p == '-')) {
        neg = *p == '-';
        has_sign = true;
        p++;
    }
    if (require_sign && !has_sign) return 0;
    if (allow_bare_j && p < e && (*p == 'j' || *p == 'J')) {
        *out = neg ? -1.0 : 1.0;
        *pp = p;
        return 2;
    }
    size_t wlen = 0;
    if (cx_match_word_ci(p, e, "infinity", &wlen) || cx_match_word_ci(p, e, "inf", &wlen)) {
        *out = neg ? -HUGE_VAL : HUGE_VAL;
        *pp = p + wlen;
        return 1;
    }
    if (cx_match_word_ci(p, e, "nan", &wlen)) {
        *out = neg ? -NAN : NAN;
        *pp = p + wlen;
        return 1;
    }
    const unsigned char *start = p;
    bool bad_us = false;
    size_t ni = 0, nf = 0;
    bool prev_us = false;
    if (p < e && *p == '_') return -1;
    while (p < e) {
        if (*p >= '0' && *p <= '9') { ni++; prev_us = false; p++; }
        else if (*p == '_') {
            if (prev_us || ni == 0) bad_us = true;
            prev_us = true;
            p++;
        } else break;
    }
    if (prev_us) bad_us = true;
    if (p < e && *p == '.') {
        p++;
        prev_us = false;
        if (p < e && *p == '_') bad_us = true;
        while (p < e) {
            if (*p >= '0' && *p <= '9') { nf++; prev_us = false; p++; }
            else if (*p == '_') {
                if (prev_us || nf == 0) bad_us = true;
                prev_us = true;
                p++;
            } else break;
        }
        if (prev_us) bad_us = true;
    }
    if (ni + nf == 0) return 0;
    if (p < e && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < e && (*p == '+' || *p == '-')) p++;
        size_t nx = 0;
        prev_us = false;
        if (p < e && *p == '_') bad_us = true;
        while (p < e) {
            if (*p >= '0' && *p <= '9') { nx++; prev_us = false; p++; }
            else if (*p == '_') {
                if (prev_us || nx == 0) bad_us = true;
                prev_us = true;
                p++;
            } else break;
        }
        if (nx == 0) return 0;
        if (prev_us) bad_us = true;
    }
    if (bad_us) return -1;
    size_t raw_len = (size_t)(p - start);
    char stack_buf[128];
    char *buf = raw_len + 3 <= sizeof stack_buf ? stack_buf : arena_alloc(raw_len + 3);
    char *o = buf;
    if (neg) *o++ = '-';
    for (const unsigned char *q = start; q < p; q++) {
        if (*q != '_') *o++ = (char)*q;
    }
    *o = 0;
    *out = strtod(buf, NULL);
    *pp = p;
    return 1;
}

static rt_val cx_parse_str(rt_str orig)
{
    for (int64_t i = 0; i < orig.len; i++) {
        if (orig.p[i] == 0) rt_fail("ValueError", "complex() arg is a malformed string");
    }
    const unsigned char *p, *e;
    trim_spaces(orig, &p, &e);
    if (p < e && *p == '(') {
        if (e - p < 2 || e[-1] != ')') rt_fail("ValueError", "complex() arg is a malformed string");
        p++;
        e--;
        trim_spaces((rt_str){ (const char *)p, (int64_t)(e - p) }, &p, &e);
    }
    if (p == e) rt_fail("ValueError", "complex() arg is a malformed string");

    double v1 = 0.0, v2 = 0.0;
    int r1 = cx_scan_component(&p, e, &v1, false, true);
    if (r1 == -1) {
        rt_str rep = rt_val_repr(rt_val_str(orig));
        rt_fail_fmt("ValueError", "could not convert string to complex: %.*s", (int)rep.len, rep.p);
    }
    if (r1 == 0) rt_fail("ValueError", "complex() arg is a malformed string");
    if (p == e) {
        if (r1 == 2) rt_fail("ValueError", "complex() arg is a malformed string");
        return cx_make(v1, 0.0);
    }
    if (*p == 'j' || *p == 'J') {
        p++;
        if (p != e) rt_fail("ValueError", "complex() arg is a malformed string");
        return cx_make(0.0, v1);
    }
    if (*p == '+' || *p == '-') {
        int r2 = cx_scan_component(&p, e, &v2, true, true);
        if (r2 == -1) {
            rt_str rep = rt_val_repr(rt_val_str(orig));
            rt_fail_fmt("ValueError", "could not convert string to complex: %.*s", (int)rep.len, rep.p);
        }
        if (r2 == 0) rt_fail("ValueError", "complex() arg is a malformed string");
        if (p < e && (*p == 'j' || *p == 'J')) {
            p++;
            if (p == e) return cx_make(v1, v2);
        }
    }
    rt_fail("ValueError", "complex() arg is a malformed string");
}

/* ---------- constructor: complex(real=0, imag=0) ---------- */

static bool cx_unwrap_complex_val(rt_val v, rt_complex *out)
{
    if (rt_val_is_complex(v)) { *out = *rt_val_complex_ptr(v); return true; }
    if (rt_val_is_obj(v) && rt_cls_ops) {
        rt_val p = rt_cls_ops->pl_self(v);
        if (rt_val_is_complex(p)) { *out = *rt_val_complex_ptr(p); return true; }
    }
    return false;
}

static bool cx_to_double_dunder(rt_val v, double *out)
{
    if (rt_val_is_float(v)) { *out = rt_val_flt(v); return true; }
    if (rt_val_is_int(v) || rt_val_is_bool(v)) { *out = (double)rt_val_i48(v); return true; }
    if (rt_val_is_big(v)) { *out = rt_big_to_double(v); return true; }
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special_nm(v, rt_wk(RT_WK_FLOAT), NULL, 0, &r)) {
            if (rt_val_is_float(r)) { *out = rt_val_flt(r); return true; }
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_FLOAT)) { *out = rt_val_flt(r); return true; }
            rt_fail_fmt("TypeError", "%s.__float__() must return a float, not %s", tag_name(v), tag_name(r));
        }
        if (rt_obj_special_nm(v, rt_wk(RT_WK_INDEX), NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_bool(r)) { *out = (double)rt_val_i48(r); return true; }
            if (rt_val_is_big(r)) { *out = rt_big_to_double(r); return true; }
            if (rt_val_is_obj(r) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&r, RT_T_INT)) {
                *out = rt_val_is_big(r) ? rt_big_to_double(r) : (double)rt_val_i48(r);
                return true;
            }
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(r));
        }
    }
    return false;
}

static rt_val cx_construct_impl(rt_val real_v, bool has_real, bool real_by_kw, rt_val imag_v, bool has_imag)
{
    if (!has_real && !has_imag) return cx_make(0.0, 0.0);

    if (has_real) {
        rt_val rs = real_v;
        bool is_str = rt_val_is_str(rs) || (rt_val_is_obj(rs) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&rs, RT_T_STR));
        if (is_str) {
            if (has_imag || real_by_kw) {
                rt_fail_fmt("TypeError", "complex() argument 'real' must be a real number, not %s", tag_name(real_v));
            }
            return cx_parse_str(*rt_val_str_ptr(rs));
        }
    }
    if (has_imag) {
        rt_val is = imag_v;
        if (rt_val_is_str(is) || (rt_val_is_obj(is) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(&is, RT_T_STR))) {
            rt_fail_fmt("TypeError", "complex() argument 'imag' must be a real number, not %s", tag_name(imag_v));
        }
    }

    rt_complex r = { 0.0, 0.0 };
    bool r_was_complex = false;
    if (has_real) {
        rt_complex rc;
        rt_val cr;
        double rd;
        if (cx_unwrap_complex_val(real_v, &rc)) {
            r = rc;
            r_was_complex = true;
        } else if (rt_val_is_obj(real_v) && rt_obj_special(real_v, "__complex__", NULL, 0, &cr)) {
            if (!cx_unwrap_complex_val(cr, &rc)) {
                rt_fail_fmt("TypeError", "%s.__complex__() must return a complex, not %s", tag_name(real_v), tag_name(cr));
            }
            r = rc;
            r_was_complex = true;
        } else if (cx_to_double_dunder(real_v, &rd)) {
            r.re = rd;
        } else {
            rt_fail_fmt("TypeError", "complex() argument 'real' must be a real number, not %s", tag_name(real_v));
        }
    }
    if (has_imag) {
        rt_complex ic;
        double id;
        if (cx_unwrap_complex_val(imag_v, &ic)) {
            r.re -= ic.im;
            if (r_was_complex) r.im += ic.re;
            else r.im = ic.re;
        } else if (cx_to_double_dunder(imag_v, &id)) {
            if (r_was_complex) r.im += id;
            else r.im = id;
        } else {
            rt_fail_fmt("TypeError", "complex() argument 'imag' must be a real number, not %s", tag_name(imag_v));
        }
    }
    return cx_make(r.re, r.im);
}

rt_val rt_complex_construct(rt_val *a, int64_t n)
{
    if (n > 2) rt_fail_fmt("TypeError", "complex() takes at most 2 arguments (%lld given)", (long long)n);
    rt_val z0 = rt_val_none();
    return cx_construct_impl(n >= 1 ? a[0] : z0, n >= 1, false, n >= 2 ? a[1] : z0, n >= 2);
}

rt_val rt_complex_construct_kw(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (n > 2) rt_fail_fmt("TypeError", "complex() takes at most 2 arguments (%lld given)", (long long)n);
    rt_val real_v = n >= 1 ? a[0] : rt_val_none();
    rt_val imag_v = n >= 2 ? a[1] : rt_val_none();
    bool has_real = n >= 1;
    bool has_imag = n >= 2;
    bool real_by_kw = false;
    for (int64_t i = 0; i < nkw; i++) {
        if (strcmp(kn[i], "real") == 0) {
            if (has_real) rt_fail("TypeError", "argument for complex() given by name ('real') and position (1)");
            real_v = kv[i];
            has_real = true;
            real_by_kw = true;
        } else if (strcmp(kn[i], "imag") == 0) {
            if (has_imag) rt_fail("TypeError", "argument for complex() given by name ('imag') and position (2)");
            imag_v = kv[i];
            has_imag = true;
        } else {
            rt_fail_fmt("TypeError", "complex() got an unexpected keyword argument '%s'", kn[i]);
        }
    }
    return cx_construct_impl(real_v, has_real, real_by_kw, imag_v, has_imag);
}

static const rt_complex_ops_t cx_ops_table = {
    cx_py_hash,
    cx_eq,
    cx_add,
    cx_sub,
    cx_mul,
    cx_truediv,
    cx_pow,
    cx_neg,
    cx_pos,
    cx_abs_val,
    cx_repr_sb,
    cx_call_method,
};

rt_val rt_val_pow_cx(rt_val a, rt_val b)
{
    if (!rt_complex_ops) rt_complex_ops = &cx_ops_table;
    return rt_val_pow(a, b);
}

rt_val rt_f3_pow_cx(rt_val *a, int64_t n)
{
    if (!rt_complex_ops) rt_complex_ops = &cx_ops_table;
    return rt_f3_pow(a, n);
}
