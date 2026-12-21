/* canopy runtime: native module object for `math`, exposing rt_math_* through
 * rt_native_module("math") when `math` is used as a first-class module value
 * (e.g. `getattr(math, method)` in Jinja2). Decoupled via rt_reg_mod_math() so
 * programs that only call static `math.*` or never touch `math` pay zero bytes. */

#define MMOD_F1(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 1) rt_fail_fmt("TypeError", "math." #name "() takes exactly one argument (%lld given)", (long long)n); \
        return rt_val_float(rt_math_##name(a[0])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

#define MMOD_I1(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 1) rt_fail_fmt("TypeError", "math." #name "() takes exactly one argument (%lld given)", (long long)n); \
        return rt_pint_to_val(rt_math_##name(a[0])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

#define MMOD_B1(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 1) rt_fail_fmt("TypeError", "math." #name "() takes exactly one argument (%lld given)", (long long)n); \
        return rt_val_bool(rt_math_##name(a[0])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

#define MMOD_T1(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 1) rt_fail_fmt("TypeError", "math." #name "() takes exactly one argument (%lld given)", (long long)n); \
        return rt_val_tuple(rt_math_##name(a[0])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

#define MMOD_F2(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 2) rt_fail_fmt("TypeError", #name " expected 2 arguments, got %lld", (long long)n); \
        return rt_val_float(rt_math_##name(a[0], a[1])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

#define MMOD_I2(name) \
    static rt_val mmod_##name(rt_val *a, int64_t n) { \
        if (n != 2) rt_fail_fmt("TypeError", #name " expected 2 arguments, got %lld", (long long)n); \
        return rt_pint_to_val(rt_math_##name(a[0], a[1])); \
    } \
    SYS_FUNC(mmodf_##name, mmod_##name, "math." #name)

MMOD_F1(sqrt);
MMOD_F1(fabs);
MMOD_F1(lgamma);
MMOD_F1(ulp);
MMOD_F1(exp);
MMOD_F1(log2);
MMOD_F1(log10);
MMOD_F1(sin);
MMOD_F1(cos);
MMOD_F1(tan);
MMOD_F1(sinh);
MMOD_F1(cosh);
MMOD_F1(tanh);
MMOD_F1(asin);
MMOD_F1(acos);
MMOD_F1(atan);
MMOD_F1(degrees);
MMOD_F1(radians);
MMOD_F1(fsum);

MMOD_I1(floor);
MMOD_I1(ceil);
MMOD_I1(trunc);
MMOD_I1(isqrt);
MMOD_I1(factorial);

MMOD_B1(isnan);
MMOD_B1(isinf);
MMOD_B1(isfinite);

MMOD_T1(modf);
MMOD_T1(frexp);

MMOD_F2(atan2);
MMOD_F2(copysign);
MMOD_F2(fmod);
MMOD_F2(pow);
MMOD_F2(ldexp);
MMOD_F2(dist);

MMOD_I2(comb);

#undef MMOD_F1
#undef MMOD_I1
#undef MMOD_B1
#undef MMOD_T1
#undef MMOD_F2
#undef MMOD_I2

static rt_val mmod_log(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "log expected 1 or 2 arguments, got %lld", (long long)n);
    return rt_val_float(rt_math_log(a[0], n == 2, n == 2 ? a[1] : rt_val_none()));
}
SYS_FUNC(mmodf_log, mmod_log, "math.log");

static rt_val mmod_perm(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "perm expected 1 or 2 arguments, got %lld", (long long)n);
    return rt_pint_to_val(rt_math_perm(a[0], n == 2, n == 2 ? a[1] : rt_val_none()));
}
SYS_FUNC(mmodf_perm, mmod_perm, "math.perm");

static rt_val mmod_hypot(rt_val *a, int64_t n) { return rt_val_float(rt_math_hypot(n, a)); }
SYS_FUNC(mmodf_hypot, mmod_hypot, "math.hypot");

static rt_val mmod_gcd(rt_val *a, int64_t n) { return rt_pint_to_val(rt_math_gcd(n, a)); }
SYS_FUNC(mmodf_gcd, mmod_gcd, "math.gcd");

static rt_val mmod_lcm(rt_val *a, int64_t n) { return rt_pint_to_val(rt_math_lcm(n, a)); }
SYS_FUNC(mmodf_lcm, mmod_lcm, "math.lcm");

static const char *const mmod_isclose_names[4] = { "a", "b", "rel_tol", "abs_tol" };

static rt_val *mmod_isclose_bind(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    const char *name = fn->name;
    if (npos > 2) rt_fail_fmt("TypeError", "%s() takes exactly 2 positional arguments (%lld given)", name, (long long)npos);
    rt_val *full = rt_alloc(4 * sizeof(rt_val));
    int64_t used = 0;
    for (int i = 0; i < 4; i++) {
        full[i] = rt_val_dummy();
        if (i < npos) {
            full[i] = pos[i];
            continue;
        }
        for (int64_t j = 0; j < nkw; j++) {
            if (strcmp(kn[j], mmod_isclose_names[i]) == 0) {
                full[i] = kv[j];
                used++;
                break;
            }
        }
        if (i < 2 && rt_val_is_dummy(full[i])) {
            rt_fail_fmt("TypeError", "%s() missing required argument '%s' (pos %d)", name, mmod_isclose_names[i], i + 1);
        }
    }
    if (used < nkw) {
        for (int i = 0; i < npos; i++) {
            for (int64_t j = 0; j < nkw; j++) {
                if (strcmp(kn[j], mmod_isclose_names[i]) == 0) {
                    rt_fail_fmt("TypeError", "argument for %s() given by name ('%s') and position (%d)", name, kn[j], i + 1);
                }
            }
        }
        for (int64_t j = 0; j < nkw; j++) {
            bool known = false;
            for (int i = 0; i < 4; i++) if (strcmp(kn[j], mmod_isclose_names[i]) == 0) known = true;
            if (!known) rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'", name, kn[j]);
        }
    }
    *out_n = 4;
    return full;
}

static rt_val mmod_isclose(rt_val *a, int64_t n)
{
    (void)n;
    rt_val rel = rt_val_is_dummy(a[2]) ? rt_val_float(1e-9) : a[2];
    rt_val ab = rt_val_is_dummy(a[3]) ? rt_val_float(0.0) : a[3];
    return rt_val_bool(rt_math_isclose(a[0], a[1], rel, ab));
}

static const uint8_t mmod_isclose_kwdef[2] = { 1, 1 };
static const rt_sig mmod_isclose_sig = { .nposonly = 0, .nkwonly = 2, .varargs = 0, .varkw = 0, .kwhasdef = mmod_isclose_kwdef, .bind = mmod_isclose_bind };
static rt_func mmodf_isclose = { .fn = mmod_isclose, .name = "isclose", .nparams = -1, .sig = &mmod_isclose_sig };

static const char *const mmod_prod_names[2] = { "iterable", "start" };

static rt_val *mmod_prod_bind(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n)
{
    const char *name = fn->name;
    if (npos > 1) rt_fail_fmt("TypeError", "%s() takes exactly 1 positional argument (%lld given)", name, (long long)npos);
    rt_val *full = rt_alloc(2 * sizeof(rt_val));
    full[0] = npos >= 1 ? pos[0] : rt_val_dummy();
    full[1] = rt_val_dummy();
    for (int64_t j = 0; j < nkw; j++) {
        if (strcmp(kn[j], mmod_prod_names[1]) == 0) {
            full[1] = kv[j];
        } else {
            rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'", name, kn[j]);
        }
    }
    if (rt_val_is_dummy(full[0])) {
        rt_fail_fmt("TypeError", "%s() missing required argument 'iterable' (pos 1)", name);
    }
    *out_n = 2;
    return full;
}

static rt_val mmod_prod(rt_val *a, int64_t n)
{
    (void)n;
    rt_val start = rt_val_is_dummy(a[1]) ? rt_val_int(1) : a[1];
    return rt_math_prod(a[0], start);
}

static const uint8_t mmod_prod_kwdef[1] = { 1 };
static const rt_sig mmod_prod_sig = { .nposonly = 1, .nkwonly = 1, .varargs = 0, .varkw = 0, .kwhasdef = mmod_prod_kwdef, .bind = mmod_prod_bind };
static rt_func mmodf_prod = { .fn = mmod_prod, .name = "prod", .nparams = -1, .sig = &mmod_prod_sig };

static void nm_build_math(rt_obj *m)
{
    nm_set(m, "pi",        rt_val_float(rt_math_const(0)));
    nm_set(m, "e",         rt_val_float(rt_math_const(1)));
    nm_set(m, "tau",       rt_val_float(rt_math_const(2)));
    nm_set(m, "inf",       rt_val_float(rt_math_const(3)));
    nm_set(m, "nan",       rt_val_float(rt_math_const(4)));
    nm_set(m, "sqrt",      sys_func_val(&mmodf_sqrt));
    nm_set(m, "floor",     sys_func_val(&mmodf_floor));
    nm_set(m, "ceil",      sys_func_val(&mmodf_ceil));
    nm_set(m, "trunc",     sys_func_val(&mmodf_trunc));
    nm_set(m, "fabs",      sys_func_val(&mmodf_fabs));
    nm_set(m, "pow",       sys_func_val(&mmodf_pow));
    nm_set(m, "exp",       sys_func_val(&mmodf_exp));
    nm_set(m, "log",       sys_func_val(&mmodf_log));
    nm_set(m, "log2",      sys_func_val(&mmodf_log2));
    nm_set(m, "log10",     sys_func_val(&mmodf_log10));
    nm_set(m, "sin",       sys_func_val(&mmodf_sin));
    nm_set(m, "cos",       sys_func_val(&mmodf_cos));
    nm_set(m, "tan",       sys_func_val(&mmodf_tan));
    nm_set(m, "sinh",      sys_func_val(&mmodf_sinh));
    nm_set(m, "cosh",      sys_func_val(&mmodf_cosh));
    nm_set(m, "tanh",      sys_func_val(&mmodf_tanh));
    nm_set(m, "asin",      sys_func_val(&mmodf_asin));
    nm_set(m, "acos",      sys_func_val(&mmodf_acos));
    nm_set(m, "atan",      sys_func_val(&mmodf_atan));
    nm_set(m, "atan2",     sys_func_val(&mmodf_atan2));
    nm_set(m, "hypot",     sys_func_val(&mmodf_hypot));
    nm_set(m, "degrees",   sys_func_val(&mmodf_degrees));
    nm_set(m, "radians",   sys_func_val(&mmodf_radians));
    nm_set(m, "isnan",     sys_func_val(&mmodf_isnan));
    nm_set(m, "isinf",     sys_func_val(&mmodf_isinf));
    nm_set(m, "isfinite",  sys_func_val(&mmodf_isfinite));
    nm_set(m, "isclose",   sys_func_val(&mmodf_isclose));
    nm_set(m, "copysign",  sys_func_val(&mmodf_copysign));
    nm_set(m, "fmod",      sys_func_val(&mmodf_fmod));
    nm_set(m, "modf",      sys_func_val(&mmodf_modf));
    nm_set(m, "frexp",     sys_func_val(&mmodf_frexp));
    nm_set(m, "ldexp",     sys_func_val(&mmodf_ldexp));
    nm_set(m, "gcd",       sys_func_val(&mmodf_gcd));
    nm_set(m, "lcm",       sys_func_val(&mmodf_lcm));
    nm_set(m, "isqrt",     sys_func_val(&mmodf_isqrt));
    nm_set(m, "factorial", sys_func_val(&mmodf_factorial));
    nm_set(m, "comb",      sys_func_val(&mmodf_comb));
    nm_set(m, "perm",      sys_func_val(&mmodf_perm));
    nm_set(m, "prod",      sys_func_val(&mmodf_prod));
    nm_set(m, "fsum",      sys_func_val(&mmodf_fsum));
    nm_set(m, "dist",      sys_func_val(&mmodf_dist));
    nm_set(m, "lgamma",    sys_func_val(&mmodf_lgamma));
    nm_set(m, "ulp",       sys_func_val(&mmodf_ulp));
}

void rt_reg_mod_math(void) { rt_native_register("math", nm_build_math); }
