/* math module runtime (milestone 4). Ported from CPython Modules/mathmodule.c and
 * Modules/mathintegermodule.c so accepted programs match python3. Included by rt.c after rt_val.inc. */
#include <float.h>

typedef struct { double hi; double lo; } rt_dl;

static rt_dl rt_dl_fast_sum(double a, double b)
{
    double x = a + b;
    double y = (a - x) + b;
    return (rt_dl){ x, y };
}

static rt_dl rt_dl_mul(double x, double y)
{
    double z = x * y;
    double zz = fma(x, y, -z);
    return (rt_dl){ z, zz };
}

/* Convert a Python number value for math: int, bool and float only. */
static double rt_math_double(rt_val v)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT: return (double)rt_val_i48(v);
    case RT_T_BIG: return rt_big_to_double(v);                          /* OverflowError: int too large to convert to float */
    case RT_T_FLOAT: return rt_val_flt(v);
    case RT_T_BOOL: return rt_val_i48(v) ? 1.0 : 0.0;
    default: {
        rt_str tn = rt_val_type_name(v);
        rt_fail_fmt("TypeError", "must be real number, not %.*s", (int)tn.len, tn.p);
    }
    }
}

static rt_pint rt_math_pindex(rt_val v)
{
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) v = idx;
    if (rt_val_is_int(v) || rt_val_is_big(v)) return rt_val_to_pint(v);
    if (rt_val_is_bool(v)) return rt_pi(rt_val_i48(v) ? 1 : 0);
    rt_str tn = rt_val_type_name(v);
    rt_fail_fmt("TypeError", "'%.*s' object cannot be interpreted as an integer", (int)tn.len, tn.p);
}

static _Noreturn void rt_math_domain_val(const char *what, double x)
{
    rt_str s = rt_float_to_str(x);
    rt_fail_fmt("ValueError", "%s, got %.*s", what, (int)s.len, s.p);
}

static void rt_math_is_error(double r, int raise_edom)
{
    if (errno == EDOM) {
        if (raise_edom) rt_fail("ValueError", "math domain error");
        return;
    }
    if (errno == ERANGE) {
        if (fabs(r) < 1.5) return;
        rt_fail("OverflowError", "math range error");
    }
    rt_fail("ValueError", strerror(errno));
}

static double rt_math_unary(rt_val v, double (*f)(double), int can_overflow, const char *err_prefix)
{
    double x = rt_math_double(v);
    errno = 0;
    double r = f(x);
    if (isnan(r) && !isnan(x)) {
        if (err_prefix) rt_math_domain_val(err_prefix, x);
        rt_fail("ValueError", "math domain error");
    }
    if (isinf(r) && isfinite(x)) {
        if (can_overflow) rt_fail("OverflowError", "math range error");
        if (err_prefix) rt_math_domain_val(err_prefix, x);
        rt_fail("ValueError", "math domain error");
    }
    if (isfinite(r) && errno) rt_math_is_error(r, 1);
    return r;
}

rt_float rt_math_const(int which)
{
    switch (which) {
    case 0: return 3.14159265358979323846264338327950288;
    case 1: return 2.71828182845904523536028747135266250;
    case 2: return 6.28318530717958647692528676655900577;
    case 3: return INFINITY;
    default: return NAN;
    }
}

rt_float rt_math_sqrt(rt_val x) { return rt_math_unary(x, sqrt, 0, "expected a nonnegative input"); }
rt_float rt_math_fabs(rt_val x) { return fabs(rt_math_double(x)); }

/* math.lgamma: CPython's own m_lgamma (Modules/mathmodule.c: Lanczos approximation, N = 13, g = 6.0246800407767295...), not libm's lgamma, so
 * the digits are python3's.  errno is set as there (EDOM for the integers <= 0, ERANGE on overflow); the errors are those of math_1a. */
#define RT_LANCZOS_N 13
static const double rt_lanczos_g = 6.024680040776729583740234375;
static const double rt_lanczos_num[RT_LANCZOS_N] = {
    23531376880.410759688572007674451636754734846804940,
    42919803642.649098768957899047001988850926355848959,
    35711959237.355668049440185451547166705960488635843,
    17921034426.037209699919755754458931112671403265390,
    6039542586.3520280050642916443072979210699388420708,
    1439720407.3117216736632230727949123939715485786772,
    248874557.86205415651146038641322942321632125127801,
    31426415.585400194380614231628318205362874684987640,
    2876370.6289353724412254090516208496135991145378768,
    186056.26539522349504029498971604569928220784236328,
    8071.6720023658162106380029022722506138218516325024,
    210.82427775157934587250973392071336271166969580291,
    2.5066282746310002701649081771338373386264310793408
};
static const double rt_lanczos_den[RT_LANCZOS_N] = {
    0.0, 39916800.0, 120543840.0, 150917976.0, 105258076.0, 45995730.0, 13339535.0, 2637558.0, 357423.0, 32670.0, 1925.0, 66.0, 1.0
};

static double rt_lanczos_sum(double x)
{
    double num = 0.0, den = 0.0;
    if (x < 5.0) {
        for (int i = RT_LANCZOS_N; --i >= 0; ) {
            num = num * x + rt_lanczos_num[i];
            den = den * x + rt_lanczos_den[i];
        }
    } else {
        for (int i = 0; i < RT_LANCZOS_N; i++) {
            num = num / x + rt_lanczos_num[i];
            den = den / x + rt_lanczos_den[i];
        }
    }
    return num / den;
}

static double rt_m_sinpi(double x)
{
    static const double pi = 3.141592653589793238462643383279502884197;
    double y = fmod(fabs(x), 2.0), r;
    int n = (int)round(2.0 * y);
    switch (n) {
    case 0: r = sin(pi * y); break;
    case 1: r = cos(pi * (y - 0.5)); break;
    case 2: r = sin(pi * (1.0 - y)); break;      /* not -sin(pi*(y-1.0)): that would give -0.0 for y == 1.0 */
    case 3: r = -cos(pi * (y - 1.5)); break;
    default: r = sin(pi * (y - 2.0)); break;
    }
    return copysign(1.0, x) * r;
}

static double rt_m_lgamma(double x)
{
    static const double logpi = 1.144729885849400174143427351353058711647;
    if (!isfinite(x)) return isnan(x) ? x : INFINITY;
    if (x == floor(x) && x <= 2.0) {
        if (x <= 0.0) {
            errno = EDOM;
            return INFINITY;
        }
        return 0.0;
    }
    double absx = fabs(x);
    if (absx < 1e-20) return -log(absx);
    double r = log(rt_lanczos_sum(absx)) - rt_lanczos_g;
    r += (absx - 0.5) * (log(absx + rt_lanczos_g - 0.5) - 1);
    if (x < 0.0) r = logpi - log(fabs(rt_m_sinpi(absx))) - log(absx) - r;
    if (isinf(r)) errno = ERANGE;
    return r;
}

rt_float rt_math_lgamma(rt_val v)
{
    double x = rt_math_double(v);
    errno = 0;
    double r = rt_m_lgamma(x);
    if (errno == EDOM) rt_math_domain_val("expected a noninteger or positive integer", x);
    if (errno) rt_math_is_error(r, 0);
    return r;
}

rt_pint rt_math_floor(rt_val x)
{
    if (rt_val_is_int(x) || rt_val_is_big(x)) return rt_val_to_pint(x);
    if (rt_val_is_bool(x)) return rt_pi(rt_val_i48(x) ? 1 : 0);
    double d = rt_math_double(x);
    return rt_ifrom_float(floor(d));
}

rt_pint rt_math_ceil(rt_val x)
{
    if (rt_val_is_int(x) || rt_val_is_big(x)) return rt_val_to_pint(x);
    if (rt_val_is_bool(x)) return rt_pi(rt_val_i48(x) ? 1 : 0);
    double d = rt_math_double(x);
    return rt_ifrom_float(ceil(d));
}

rt_pint rt_math_trunc(rt_val x)
{
    if (rt_val_is_int(x) || rt_val_is_big(x)) return rt_val_to_pint(x);
    if (rt_val_is_bool(x)) return rt_pi(rt_val_i48(x) ? 1 : 0);
    if (rt_val_is_float(x)) return rt_ifrom_float(rt_val_flt(x));
    rt_str tn = rt_val_type_name(x);
    rt_fail_fmt("TypeError", "type %.*s doesn't define __trunc__ method", (int)tn.len, tn.p);
}

rt_float rt_math_exp(rt_val x) { return rt_math_unary(x, exp, 1, NULL); }

/* m_log, m_log2, m_log10 from CPython mathmodule.c */
static double rt_m_log(double x)
{
    if (isfinite(x)) {
        if (x > 0.0) return log(x);
        errno = EDOM;
        if (x == 0.0) return -INFINITY;
        return NAN;
    }
    if (isnan(x)) return x;
    if (x > 0.0) return x;
    errno = EDOM;
    return NAN;
}

static double rt_m_log2(double x)
{
    if (!isfinite(x)) {
        if (isnan(x)) return x;
        if (x > 0.0) return x;
        errno = EDOM;
        return NAN;
    }
    if (x > 0.0) return log2(x);
    if (x == 0.0) { errno = EDOM; return -INFINITY; }
    errno = EDOM;
    return NAN;
}

static double rt_m_log10(double x)
{
    if (isfinite(x)) {
        if (x > 0.0) return log10(x);
        errno = EDOM;
        if (x == 0.0) return -INFINITY;
        return NAN;
    }
    if (isnan(x)) return x;
    if (x > 0.0) return x;
    errno = EDOM;
    return NAN;
}

static double rt_math_loghelper(rt_val v, double (*f)(double))
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        rt_int n = rt_val_is_int(v) ? rt_val_i48(v) : (rt_val_i48(v) ? 1 : 0);
        if (n <= 0) rt_fail("ValueError", "expected a positive input");
        return f((double)n);
    }
    if (rt_val_is_big(v)) {
        if (rt_val_big_ptr(v)->neg) rt_fail("ValueError", "expected a positive input");
        int64_t e;
        double m = rt_big_frexp(v, &e);
        if (e <= 1024) return f(ldexp(m, (int)e));                      /* the int converts to a double: CPython takes func(double) */
        return f(m) + f(2.0) * (double)e;                               /* too large for a double: log(m * 2**e) = log(m) + e * log(2) */
    }
    return rt_math_unary(v, f, 0, "expected a positive input");
}

rt_float rt_math_log(rt_val x, int has_base, rt_val base)
{
    double num = rt_math_loghelper(x, rt_m_log);
    if (!has_base) return num;
    double den = rt_math_loghelper(base, rt_m_log);
    if (den == 0.0) rt_fail("ZeroDivisionError", "division by zero");
    return num / den;
}

rt_float rt_math_log2(rt_val x) { return rt_math_loghelper(x, rt_m_log2); }
rt_float rt_math_log10(rt_val x) { return rt_math_loghelper(x, rt_m_log10); }

rt_float rt_math_ulp(rt_val v)
{
    double x = rt_math_double(v);
    if (isnan(x)) return x;
    x = fabs(x);
    if (isinf(x)) return x;
    if (x == DBL_MAX) return x - nextafter(x, 0.0);
    return nextafter(x, INFINITY) - x;
}

rt_float rt_math_sin(rt_val x) { return rt_math_unary(x, sin, 0, "expected a finite input"); }
rt_float rt_math_cos(rt_val x) { return rt_math_unary(x, cos, 0, "expected a finite input"); }
rt_float rt_math_tan(rt_val x) { return rt_math_unary(x, tan, 0, "expected a finite input"); }
rt_float rt_math_sinh(rt_val x) { return rt_math_unary(x, sinh, 1, NULL); }
rt_float rt_math_cosh(rt_val x) { return rt_math_unary(x, cosh, 1, NULL); }
rt_float rt_math_tanh(rt_val x) { return rt_math_unary(x, tanh, 0, NULL); }
rt_float rt_math_asin(rt_val x) { return rt_math_unary(x, asin, 0, "expected a number in range from -1 up to 1"); }
rt_float rt_math_acos(rt_val x) { return rt_math_unary(x, acos, 0, "expected a number in range from -1 up to 1"); }
rt_float rt_math_atan(rt_val x) { return rt_math_unary(x, atan, 0, NULL); }

rt_float rt_math_atan2(rt_val yv, rt_val xv)
{
    double y = rt_math_double(yv), x = rt_math_double(xv);
    errno = 0;
    double r = atan2(y, x);
    if (isnan(r)) {
        if (!isnan(y) && !isnan(x)) errno = EDOM; else errno = 0;
    } else if (isinf(r)) {
        if (isfinite(y) && isfinite(x)) errno = ERANGE; else errno = 0;
    }
    if (errno) rt_math_is_error(r, 1);
    return r;
}

rt_float rt_math_degrees(rt_val x)
{
    static const double radToDeg = 180.0 / 3.14159265358979323846264338327950288;
    return rt_math_double(x) * radToDeg;
}

rt_float rt_math_radians(rt_val x)
{
    static const double degToRad = 3.14159265358979323846264338327950288 / 180.0;
    return rt_math_double(x) * degToRad;
}

rt_bool rt_math_isnan(rt_val x) { return isnan(rt_math_double(x)); }
rt_bool rt_math_isinf(rt_val x) { return isinf(rt_math_double(x)); }
rt_bool rt_math_isfinite(rt_val x) { return isfinite(rt_math_double(x)); }

rt_bool rt_math_isclose(rt_val av, rt_val bv, rt_val relv, rt_val absv)
{
    double a = rt_math_double(av), b = rt_math_double(bv);
    double rel_tol = rt_math_double(relv), abs_tol = rt_math_double(absv);
    if (rel_tol < 0.0 || abs_tol < 0.0) rt_fail("ValueError", "tolerances must be non-negative");
    if (a == b) return 1;
    if (isinf(a) || isinf(b)) return 0;
    double diff = fabs(b - a);
    return (diff <= fabs(rel_tol * b)) || (diff <= fabs(rel_tol * a)) || (diff <= abs_tol);
}

rt_float rt_math_copysign(rt_val xv, rt_val yv)
{
    return copysign(rt_math_double(xv), rt_math_double(yv));
}

rt_float rt_math_fmod(rt_val xv, rt_val yv)
{
    double x = rt_math_double(xv), y = rt_math_double(yv);
    if (isinf(y) && isfinite(x)) return x;
    errno = 0;
    double r = fmod(x, y);
    if (isnan(r)) {
        if (!isnan(x) && !isnan(y)) errno = EDOM; else errno = 0;
    }
    if (errno) rt_math_is_error(r, 1);
    return r;
}

rt_float rt_math_pow(rt_val xv, rt_val yv)
{
    double x = rt_math_double(xv), y = rt_math_double(yv);
    double r;
    if (!isfinite(x) || !isfinite(y)) {
        errno = 0;
        if (isnan(x)) r = y == 0.0 ? 1.0 : x;
        else if (isnan(y)) r = x == 1.0 ? 1.0 : y;
        else if (isinf(x)) {
            int odd_y = isfinite(y) && fmod(fabs(y), 2.0) == 1.0;
            if (y > 0.0) r = odd_y ? x : fabs(x);
            else if (y == 0.0) r = 1.0;
            else r = odd_y ? copysign(0.0, x) : 0.0;
        } else {
            if (fabs(x) == 1.0) r = 1.0;
            else if (y > 0.0 && fabs(x) > 1.0) r = y;
            else if (y < 0.0 && fabs(x) < 1.0) r = -y;
            else r = 0.0;
        }
    } else {
        errno = 0;
        r = pow(x, y);
        if (!isfinite(r)) {
            if (isnan(r)) errno = EDOM;
            else if (isinf(r)) errno = (x == 0.0) ? EDOM : ERANGE;
        }
    }
    if (errno) rt_math_is_error(r, 1);
    return r;
}

rt_tuple *rt_math_modf(rt_val xv)
{
    double x = rt_math_double(xv);
    double frac, ip;
    if (isinf(x)) { frac = copysign(0.0, x); ip = x; }
    else if (isnan(x)) { frac = x; ip = x; }
    else frac = modf(x, &ip);
    rt_val items[2] = { rt_val_float(frac), rt_val_float(ip) };
    return rt_tuple_from(2, items);
}

rt_tuple *rt_math_frexp(rt_val xv)
{
    double x = rt_math_double(xv);
    int e = 0;
    double m;
    if (isnan(x) || isinf(x)) { m = x; e = 0; }
    else m = frexp(x, &e);
    rt_val items[2] = { rt_val_float(m), rt_val_int((int64_t)e) };
    return rt_tuple_from(2, items);
}

rt_float rt_math_ldexp(rt_val xv, rt_val iv)
{
    double x = rt_math_double(xv);
    rt_pint ev = rt_math_pindex(iv);
    if (x == 0.0 || isnan(x) || isinf(x)) return x;
    int exp_i;
    if (ev.big) {
        if (!ev.big->neg) rt_fail("OverflowError", "math range error");
        return copysign(0.0, x);
    }
    if (ev.i > 1000000LL) rt_fail("OverflowError", "math range error");
    if (ev.i < -1000000LL) return copysign(0.0, x);
    exp_i = (int)ev.i;
    errno = 0;
    double r = ldexp(x, exp_i);
    if (isinf(r)) rt_fail("OverflowError", "math range error");
    return r;
}

/* vector_norm, hypot, dist from CPython mathmodule.c */
static double rt_vector_norm(int64_t n, double *vec, double max, int found_nan)
{
    if (isinf(max)) return max;
    if (found_nan) return NAN;
    if (max == 0.0 || n <= 1) return max;
    int max_e;
    frexp(max, &max_e);
    if (max_e < -1023) {
        for (int64_t i = 0; i < n; i++) vec[i] /= DBL_MIN;
        return DBL_MIN * rt_vector_norm(n, vec, max / DBL_MIN, found_nan);
    }
    double scale = ldexp(1.0, -max_e);
    double csum = 1.0, frac1 = 0.0, frac2 = 0.0;
    for (int64_t i = 0; i < n; i++) {
        double x = vec[i] * scale;
        rt_dl pr = rt_dl_mul(x, x);
        rt_dl sm = rt_dl_fast_sum(csum, pr.hi);
        csum = sm.hi;
        frac1 += pr.lo;
        frac2 += sm.lo;
    }
    double h = sqrt(csum - 1.0 + (frac1 + frac2));
    rt_dl pr = rt_dl_mul(-h, h);
    rt_dl sm = rt_dl_fast_sum(csum, pr.hi);
    csum = sm.hi;
    frac1 += pr.lo;
    frac2 += sm.lo;
    double x = csum - 1.0 + (frac1 + frac2);
    h += x / (2.0 * h);
    return h / scale;
}

rt_float rt_math_hypot(int64_t n, const rt_val *args)
{
    if (n <= 0) return 0.0;
    double *coords = rt_alloc(sizeof(double) * (size_t)n);
    double max = 0.0;
    int found_nan = 0;
    for (int64_t i = 0; i < n; i++) {
        double x = fabs(rt_math_double(args[i]));
        coords[i] = x;
        found_nan |= isnan(x);
        if (x > max) max = x;
    }
    return rt_vector_norm(n, coords, max, found_nan);
}

rt_float rt_math_dist(rt_val pv, rt_val qv)
{
    rt_val pl = rt_val_to_list(pv);
    rt_val ql = rt_val_to_list(qv);
    rt_list *plist = rt_val_as_list(pl);
    rt_list *qlist = rt_val_as_list(ql);
    if (plist->len != qlist->len)
        rt_fail("ValueError", "both points must have the same number of dimensions");
    int64_t n = plist->len;
    if (n == 0) return 0.0;
    double *diffs = rt_alloc(sizeof(double) * (size_t)n);
    double max = 0.0;
    int found_nan = 0;
    for (int64_t i = 0; i < n; i++) {
        double px = rt_math_double(rt_list_item(plist, i));
        double qx = rt_math_double(rt_list_item(qlist, i));
        double x = fabs(px - qx);
        diffs[i] = x;
        found_nan |= isnan(x);
        if (x > max) max = x;
    }
    return rt_vector_norm(n, diffs, max, found_nan);
}

/* fsum from CPython mathmodule.c */
rt_float rt_math_fsum(rt_val iterable)
{
    enum { NUM_PARTIALS = 32 };
    double ps[NUM_PARTIALS];
    double *p = ps;
    int64_t n = 0, m = NUM_PARTIALS;
    double special_sum = 0.0, inf_sum = 0.0;
    rt_iter it = rt_val_iter(iterable);
    rt_val item;
    while (rt_iter_next(&it, &item)) {
        double x = rt_math_double(item);
        double xsave = x;
        int64_t i = 0;
        for (int64_t j = 0; j < n; j++) {
            double y = p[j];
            if (fabs(x) < fabs(y)) { double t = x; x = y; y = t; }
            double hi = x + y;
            double yr = hi - x;
            double lo = y - yr;
            if (lo != 0.0) p[i++] = lo;
            x = hi;
        }
        n = i;
        if (x != 0.0) {
            if (!isfinite(x)) {
                if (isfinite(xsave)) rt_fail("OverflowError", "intermediate overflow in fsum");
                if (isinf(xsave)) inf_sum += xsave;
                special_sum += xsave;
                n = 0;
            } else {
                if (n >= m) {
                    int64_t nm = m * 2;
                    double *np = malloc(sizeof(double) * (size_t)nm);
                    if (!np) rt_fail("MemoryError", "math.fsum partials");
                    for (int64_t k = 0; k < n; k++) np[k] = p[k];
                    if (p != ps) free(p);
                    p = np;
                    m = nm;
                }
                p[n++] = x;
            }
        }
    }
    if (special_sum != 0.0) {
        if (isnan(inf_sum)) {
            if (p != ps) free(p);
            rt_fail("ValueError", "-inf + inf in fsum");
        }
        double res = special_sum;
        if (p != ps) free(p);
        return res;
    }
    double hi = 0.0;
    if (n > 0) {
        hi = p[--n];
        double lo = 0.0;
        while (n > 0) {
            double x = hi;
            double y = p[--n];
            hi = x + y;
            double yr = hi - x;
            lo = y - yr;
            if (lo != 0.0) break;
        }
        if (n > 0 && ((lo < 0.0 && p[n - 1] < 0.0) || (lo > 0.0 && p[n - 1] > 0.0))) {
            double y = lo * 2.0;
            double x = hi + y;
            double yr = x - hi;
            if (y == yr) hi = x;
        }
    }
    if (p != ps) free(p);
    return hi;
}

rt_val rt_math_prod(rt_val iterable, rt_val start)
{
    rt_val result = start;
    rt_iter it = rt_val_iter(iterable);
    rt_val item;
    while (rt_iter_next(&it, &item)) result = rt_val_mul(result, item);
    return result;
}



rt_pint rt_math_gcd(int64_t n, const rt_val *args)
{
    rt_val res = rt_val_int(0);
    for (int64_t i = 0; i < n; i++) res = rt_big_gcd(res, rt_pint_to_val(rt_math_pindex(args[i])));
    return rt_val_to_pint(res);
}

rt_pint rt_math_lcm(int64_t n, const rt_val *args)
{
    if (n == 0) return rt_pi(1);
    rt_pint res = rt_iabs(rt_math_pindex(args[0]));
    for (int64_t i = 1; i < n; i++) {
        rt_pint x = rt_math_pindex(args[i]);
        if (!res.big && res.i == 0) continue;
        if (!x.big && x.i == 0) { res = x; continue; }
        rt_pint g = rt_val_to_pint(rt_big_gcd(rt_pint_to_val(res), rt_pint_to_val(x)));
        res = rt_iabs(rt_imul(rt_ifloordiv(res, g), x));                 /* lcm(a, b) = |a // gcd * b| */
    }
    return res;
}

rt_pint rt_math_isqrt(rt_val nv)
{
    rt_pint n = rt_math_pindex(nv);
    if (rt_ilt(n, rt_pi(0))) rt_fail("ValueError", "isqrt() argument must be nonnegative");
    return rt_val_to_pint(rt_big_isqrt(rt_pint_to_val(n)));
}

static rt_pint rt_math_factorial_val(rt_val nv)
{
    rt_pint n = rt_math_pindex(nv);
    if (rt_ilt(n, rt_pi(0))) rt_fail("ValueError", "factorial() not defined for negative values");
    if (n.big) rt_fail("OverflowError", "factorial() argument should not exceed 9223372036854775807");
    return rt_val_to_pint(rt_big_factorial(n.i));
}

rt_pint rt_math_factorial(rt_val nv) { return rt_math_factorial_val(nv); }


rt_pint rt_math_comb(rt_val nv, rt_val kv)
{
    rt_pint n = rt_math_pindex(nv);
    rt_pint k = rt_math_pindex(kv);
    rt_pint zero = rt_pi(0);
    if (rt_ilt(n, zero)) rt_fail("ValueError", "n must be a non-negative integer");
    if (rt_ilt(k, zero)) rt_fail("ValueError", "k must be a non-negative integer");
    if (rt_igt(k, n)) return zero;
    rt_pint nk = rt_isub(n, k);
    if (rt_igt(k, nk)) k = nk;
    if (k.big) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    rt_pint result = rt_pi(1);
    rt_pint base = rt_isub(n, k);
    for (rt_int i = 1; i <= k.i; i++) {                                  /* C(base + i, i) = C(base + i - 1, i - 1) * (base + i) / i, exact at every step */
        result = rt_ifloordiv(rt_imul(result, rt_iadd(base, rt_pi(i))), rt_pi(i));
    }
    return result;
}

rt_pint rt_math_perm(rt_val nv, int has_k, rt_val kv)
{
    if (!has_k || rt_val_is_none(kv)) return rt_math_factorial_val(nv);
    rt_pint n = rt_math_pindex(nv);
    rt_pint k = rt_math_pindex(kv);
    rt_pint zero = rt_pi(0);
    if (rt_ilt(n, zero)) rt_fail("ValueError", "n must be a non-negative integer");
    if (rt_ilt(k, zero)) rt_fail("ValueError", "k must be a non-negative integer");
    if (rt_igt(k, n)) return zero;
    if (k.big) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    rt_pint result = rt_pi(1);
    for (rt_int i = 0; i < k.i; i++) result = rt_imul(result, rt_isub(n, rt_pi(i)));
    return result;
}
