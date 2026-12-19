/* canopy runtime: core base (init/finish, buffered stdout, errors, int64/float arith, subsystem hooks). */
#include "rt_internal.h"

#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

int rt_depth = 1;                       /* the module body is frame 1 */
void (*rt_fail_hook)(const char *error_name, const char *message);

/* Plain C11 decoupling hooks for optional subsystems (NULL until that subsystem initializes). */
uintptr_t rt_gc_stack_base;
void rt_gc_set_stack_base(const void *p) { rt_gc_stack_base = (uintptr_t)p; }
void (*rt_throw_hook)(const char *name, const char *msg, int64_t len);
const char *(*rt_attr_err_suffix_hook)(const char *msg, char *buf, size_t cap);
void (*rt_io_flush_stdout_hook)(void);
void (*rt_io_flush_std_hook)(void);
rt_val (*rt_io_std_stream_hook)(int which);
rt_val (*rt_io_open_val_hook)(void);
rt_val (*rt_eval_val_hook)(void);
rt_val (*rt_exec_val_hook)(void);
rt_val (*rt_compile_val_hook)(void);
bool (*rt_dyn_import_hook)(rt_str full, rt_val *out);
void (*rt_atexit_run_hook)(void);
void (*rt_gc_shutdown_hook)(void);
rt_str (*rt_big_to_str_hook)(rt_val a);
void (*rt_abc_check_abstract_hook)(rt_class *c);
const rt_bytes_ops_t *rt_bytes_ops;
const rt_set_ops_t *rt_set_ops;
const rt_cls_ops_t *rt_cls_ops;
const rt_complex_ops_t *rt_complex_ops;
const rt_typing_ops_t *rt_typing_ops;
const rt_pybridge_ops_t *rt_pybridge_ops;
bool (*rt_ctypes_get_buf)(rt_val v, unsigned char **p, int64_t *len, int *ro);
rt_val rt_cls_ns_stack[64];
int rt_cls_ns_top;
int rt_finalizing;
rt_val rt_agen_firstiter = RT_VAL_NONE_INIT;
rt_val rt_agen_finalizer = RT_VAL_NONE_INIT;

int rt_class_is_builtin(rt_class *c) { return (c->ready & RT_CLS_BUILTIN) != 0; }

/* ---------- buffered stdout ---------- */

#define OUT_SIZE ((size_t)1 << 16)
static char out_buf[OUT_SIZE];
size_t out_len;
int io_stdout_dirty;

void out_flush(void)
{
    if (io_stdout_dirty && rt_io_flush_stdout_hook) rt_io_flush_stdout_hook();
    if (out_len) {
        fwrite(out_buf, 1, out_len, stdout);
        out_len = 0;
    }
    fflush(stdout);
}

void rt_flush_stdout(void) { out_flush(); }

void out_bytes(const char *p, size_t n)
{
    if (io_stdout_dirty && rt_io_flush_stdout_hook) rt_io_flush_stdout_hook();
    if (n > OUT_SIZE - out_len) {
        if (out_len) { fwrite(out_buf, 1, out_len, stdout); out_len = 0; }
        if (n >= OUT_SIZE) { fwrite(p, 1, n, stdout); return; }
    }
    memcpy(out_buf + out_len, p, n);
    out_len += n;
}

/* Stack guard: on macOS / Linux the default soft stack limit is 8 MB, enough for 1000 frames of an ordinary Python function,
 * and rt_stack_floor stops functions with huge frames cleanly with RecursionError before the C stack overflows. */
uintptr_t rt_stack_floor;
static uintptr_t rt_stack_top;

static void stack_setup(void)
{
#if defined(__unix__) || defined(__APPLE__)
    const uint64_t want = (uint64_t)64 << 20, margin = (uint64_t)1 << 20;
    uint64_t have = (uint64_t)8 << 20;
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0) {
        if (rl.rlim_cur == RLIM_INFINITY) have = want;
        else {
            have = (uint64_t)rl.rlim_cur;
            if (have < want) {
                uint64_t nw = want;
                if (rl.rlim_max != RLIM_INFINITY && nw > (uint64_t)rl.rlim_max) nw = (uint64_t)rl.rlim_max;
                if (nw > have) { rl.rlim_cur = (rlim_t)nw; if (setrlimit(RLIMIT_STACK, &rl) == 0) have = nw; }
            }
        }
    }
    if (have > want) have = want;
    char probe;
    uintptr_t top = (uintptr_t)&probe;
    rt_stack_top = top;
    uint64_t usable = have > margin + ((uint64_t)64 << 10) ? have - margin - ((uint64_t)64 << 10) : 0;
    rt_stack_floor = usable && top > usable ? top - (uintptr_t)usable : 0;
#endif
}

int rt_nest;

void rt_init(void)
{
    char probe = 0;
    rt_depth = 1;
    rt_nest = 0;
    out_len = 0;
    io_stdout_dirty = 0;
    stack_setup();
    rt_gc_set_stack_base(&probe);
}

void rt_run_main(void (*fn)(int, char **), int argc, char **argv)
{
    volatile uintptr_t stack_anchor = 0;
    void (*volatile entry)(int, char **) = fn;
    rt_init();
    rt_gc_set_stack_base((const void *)&stack_anchor);
    entry(argc, argv);
}

void rt_finish(void)
{
    if (rt_atexit_run_hook) rt_atexit_run_hook();
    rt_finalizing = 1;
    if (rt_io_flush_std_hook) rt_io_flush_std_hook();
    if (rt_gc_shutdown_hook) rt_gc_shutdown_hook();
    if (rt_pybridge_ops && rt_pybridge_ops->shutdown) rt_pybridge_ops->shutdown();
    out_flush();
}

rt_list *rt_argv;
int rt_argc_raw;
char **rt_argv_raw;

void rt_init_args(int argc, char **argv)
{
    rt_argc_raw = argc;
    rt_argv_raw = argv;
    rt_argv = NULL;
}

/* writing a lone surrogate (from chr) is an error, like CPython's utf-8 stdout */
static void check_surrogates(rt_str s)
{
    if (!memchr(s.p, 0xED, (size_t)s.len)) return;
    int64_t pos = 0;
    for (int64_t i = 0; i < s.len;) {
        unsigned char c = (unsigned char)s.p[i];
        if (c == 0xED && i + 2 < s.len && (unsigned char)s.p[i + 1] >= 0xA0) {
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((unsigned char)s.p[i + 1] & 0x3F) << 6) | ((unsigned char)s.p[i + 2] & 0x3Fu);
            rt_fail_fmt("UnicodeEncodeError", "'utf-8' codec can't encode character '\\u%04x' in position %lld: surrogates not allowed",
                        (unsigned)cp, (long long)pos);
        }
        i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        pos++;
    }
}
void rt_write(rt_str s) { if (s.len > 0) { check_surrogates(s); out_bytes(s.p, (size_t)s.len); } }

/* ---------- errors ---------- */

static _Noreturn void rt_throw_dispatch(const char *name, const char *msg, int64_t len)
{
    if (rt_throw_hook) rt_throw_hook(name, msg, len);
    if (rt_fail_hook) rt_fail_hook(name, msg);
    if (rt_io_flush_std_hook) rt_io_flush_std_hook();
    out_flush();
    if (len > 0) {
        char sufbuf[256];
        const char *suf = "";
        if (rt_attr_err_suffix_hook && strcmp(name, "AttributeError") == 0) {
            suf = rt_attr_err_suffix_hook(msg, sufbuf, sizeof sufbuf);
        }
        fprintf(stderr, "%s: %.*s%s\n", name, (int)len, msg, suf);
    } else {
        fprintf(stderr, "%s\n", name);
    }
    fflush(stderr);
    exit(1);
}

void rt_fail(const char *name, const char *message) { rt_throw_dispatch(name, message, (int64_t)strlen(message)); }
void rt_overflow(void) { rt_fail("OverflowError", "integer result does not fit in 64 bits"); }

void rt_fail_fmt(const char *name, const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    rt_fail(name, msg);
}

void rt_fail_str(const char *name, rt_str m)
{
    char *buf = arena_alloc((size_t)m.len + 1);
    if (m.len) memcpy(buf, m.p, (size_t)m.len);
    buf[m.len] = 0;
    rt_throw_dispatch(name, buf, m.len);
}

const char *rt_stack_what;

void rt_recursion_fail(void)
{
    const char *what = rt_stack_what;
    rt_stack_what = NULL;
    if (what) {
        char probe;
        uintptr_t here = (uintptr_t)&probe;
        long used = rt_stack_top > here ? (long)((rt_stack_top - here) >> 10) : 0;
        rt_fail_fmt("RecursionError", "Stack overflow (used %ld kB)%s", used, what);
    }
    rt_fail("RecursionError", "maximum recursion depth exceeded");
}

void rt_unreachable(void) { rt_fail("SystemError", "reached unreachable code"); }
void rt_assert_fail(void) { rt_fail("AssertionError", ""); }

void rt_unbound(const char *name)
{
    char msg[256];
    snprintf(msg, sizeof msg, "cannot access local variable '%s' where it is not associated with a value", name);
    rt_fail("UnboundLocalError", msg);
}

void rt_unbound_global(const char *name)
{
    char msg[256];
    snprintf(msg, sizeof msg, "name '%s' is not defined", name);
    rt_fail("NameError", msg);
}

void rt_assert_fail_msg(rt_str m)
{
    char *buf = arena_alloc((size_t)m.len + 1);
    if (m.len) memcpy(buf, m.p, (size_t)m.len);
    buf[m.len] = 0;
    rt_fail("AssertionError", buf);
}

/* ---------- integer arithmetic ---------- */

rt_wide rt_wide_mul_u64(uint64_t a, uint64_t b)
{
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    rt_wide w;
    w.lo = (p00 & 0xffffffffULL) | (mid << 32);
    w.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return w;
}

rt_wide rt_wide_mul_i64(rt_int a, rt_int b)
{
    rt_wide w = rt_wide_mul_u64((uint64_t)a, (uint64_t)b);
    if (a < 0) w.hi -= (uint64_t)b;
    if (b < 0) w.hi -= (uint64_t)a;
    return w;
}

rt_int rt_mul_slow(rt_int a, rt_int b)
{
    rt_int r;
    if (!rt_wide_to_i64(rt_wide_mul_i64(a, b), &r)) rt_overflow();
    return r;
}

int bit_length_u64(uint64_t x)
{
    if (!x) return 0;
    int n = 1;
    if (x >> 32) { n += 32; x >>= 32; }
    if (x >> 16) { n += 16; x >>= 16; }
    if (x >> 8) { n += 8; x >>= 8; }
    if (x >> 4) { n += 4; x >>= 4; }
    if (x >> 2) { n += 2; x >>= 2; }
    return n + (int)(x >> 1);
}

double rt_wide_to_double(rt_wide w)
{
    bool neg = (w.hi >> 63) != 0;
    uint64_t lo = w.lo, hi = w.hi;
    if (neg) { lo = 0 - lo; hi = ~hi + (uint64_t)(lo == 0); }
    if (hi == 0 && lo == 0) return 0.0;
    int bits = hi ? 64 + bit_length_u64(hi) : bit_length_u64(lo);
    if (bits <= 53) { double r = (double)lo; return neg ? -r : r; }
    int k = bits - 53;
    uint64_t q = k >= 64 ? (hi >> (k - 64)) : ((hi << (64 - k)) | (lo >> k));
    bool half, sticky;
    if (k <= 64) {
        half = ((lo >> (k - 1)) & 1) != 0;
        sticky = k > 1 && (lo & (((uint64_t)1 << (k - 1)) - 1)) != 0;
    } else {
        half = ((hi >> (k - 65)) & 1) != 0;
        sticky = lo != 0 || (k > 65 && (hi & (((uint64_t)1 << (k - 65)) - 1)) != 0);
    }
    if (half && (sticky || (q & 1))) q++;
    double r = ldexp((double)q, k);
    return neg ? -r : r;
}

rt_int rt_floordiv(rt_int a, rt_int b)
{
    if (b == 0) rt_fail("ZeroDivisionError", "integer division or modulo by zero");
    if (a == INT64_MIN && b == -1) rt_overflow();
    rt_int q = a / b, r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) q--;
    return q;
}

rt_int rt_mod(rt_int a, rt_int b)
{
    if (b == 0) rt_fail("ZeroDivisionError", "integer division or modulo by zero");
    if (a == INT64_MIN && b == -1) return 0;
    rt_int r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

rt_int rt_shl(rt_int a, rt_int n)
{
    if (n < 0) rt_fail("ValueError", "negative shift count");
    if (a == 0) return 0;
    if (n >= 64) rt_overflow();
    uint64_t mag = a < 0 ? ~(uint64_t)a : (uint64_t)a;
    if (mag > ((uint64_t)INT64_MAX >> n)) rt_overflow();
    return (rt_int)((uint64_t)a << n);
}

rt_int rt_shr(rt_int a, rt_int n)
{
    if (n < 0) rt_fail("ValueError", "negative shift count");
    if (n >= 64) return a < 0 ? -1 : 0;
    return a < 0 ? ~(~a >> n) : a >> n;
}

rt_int rt_pow(rt_int base, rt_int exp)
{
    rt_int result = 1;
    uint64_t e = (uint64_t)exp;
    while (e) {
        if (e & 1) result = rt_mul(result, base);
        e >>= 1;
        if (e) base = rt_mul(base, base);
    }
    return result;
}

rt_float rt_truediv_int(rt_int a, rt_int b)
{
    if (b == 0) rt_fail("ZeroDivisionError", "division by zero");
    const rt_int lim = (rt_int)1 << 53;
    if (a >= -lim && a <= lim && b >= -lim && b <= lim) return (rt_float)a / (rt_float)b;
    bool neg = (a < 0) != (b < 0);
    if (a == 0) return neg ? -0.0 : 0.0;
    uint64_t x = a < 0 ? 0 - (uint64_t)a : (uint64_t)a, y = b < 0 ? 0 - (uint64_t)b : (uint64_t)b;
    int bx = bit_length_u64(x), by = bit_length_u64(y);
    int k = 55 + by - bx;
    uint64_t q;
    bool sticky;
    if (k >= 0) {
        uint64_t r = x % y;
        q = x / y;
        for (int i = 0; i < k; i++) {
            uint64_t carry = r >> 63;
            r <<= 1;
            q <<= 1;
            if (carry || r >= y) { r -= y; q |= 1; }
        }
        sticky = r != 0;
    } else {
        int m = -k;
        uint64_t xs = x >> m;
        q = xs / y;
        sticky = xs % y != 0 || (x & (((uint64_t)1 << m) - 1)) != 0;
    }
    int drop = q >> 55 ? 3 : 2;
    uint64_t mant = (uint64_t)(q >> drop), low = (uint64_t)q & (((uint64_t)1 << drop) - 1), half = (uint64_t)1 << (drop - 1);
    if (low > half || (low == half && (sticky || (mant & 1)))) mant++;
    rt_float r = ldexp((rt_float)mant, drop - k);
    return neg ? -r : r;
}

/* ---------- float arithmetic ---------- */

rt_float rt_truediv(rt_float a, rt_float b)
{
    if (b == 0.0) rt_fail("ZeroDivisionError", "division by zero");
    return a / b;
}

static void float_div_mod(double vx, double wx, double *floordiv, double *mod)
{
    *mod = fmod(vx, wx);
    double div = (vx - *mod) / wx;
    if (*mod) {
        if ((wx < 0) != (*mod < 0)) { *mod += wx; div -= 1.0; }
    } else {
        *mod = copysign(0.0, wx);
    }
    if (div) {
        *floordiv = floor(div);
        if (div - *floordiv > 0.5) *floordiv += 1.0;
    } else {
        *floordiv = copysign(0.0, vx / wx);
    }
}

rt_float rt_floordiv_f(rt_float a, rt_float b)
{
    if (b == 0.0) rt_fail("ZeroDivisionError", "division by zero");
    double q, m;
    float_div_mod(a, b, &q, &m);
    return q;
}

rt_float rt_mod_f(rt_float a, rt_float b)
{
    if (b == 0.0) rt_fail("ZeroDivisionError", "division by zero");
    double m = fmod(a, b);
    if (m) {
        if ((b < 0) != (m < 0)) m += b;
    } else {
        m = copysign(0.0, b);
    }
    return m;
}

static bool is_odd_integer(double x) { return fmod(fabs(x), 2.0) == 1.0; }

rt_float rt_pow_f(rt_float iv, rt_float iw)
{
    bool negate = false;
    if (iw == 0) return 1.0;
    if (isnan(iv)) return iv;
    if (isnan(iw)) return iv == 1.0 ? 1.0 : iw;
    if (isinf(iw)) {
        double a = fabs(iv);
        if (a == 1.0) return 1.0;
        return (a > 1.0) == (iw > 0) ? HUGE_VAL : 0.0;
    }
    if (isinf(iv)) {
        bool odd = is_odd_integer(iw);
        if (iw > 0) return odd ? iv : fabs(iv);
        return odd ? copysign(0.0, iv) : 0.0;
    }
    if (iv == 0.0) {
        if (iw < 0.0) rt_fail("ZeroDivisionError", "zero to a negative power");
        return is_odd_integer(iw) ? iv : 0.0;
    }
    if (iv < 0.0) {
        if (iw != floor(iw)) rt_fail("ValueError", "negative number raised to a fractional power (complex result)");
        iv = -iv;
        negate = is_odd_integer(iw);
    }
    if (iv == 1.0) return negate ? -1.0 : 1.0;
    double r = pow(iv, iw);
    if (isinf(r)) {
        char msg[80];
        snprintf(msg, sizeof msg, "(%d, '%s')", ERANGE, strerror(ERANGE));
        rt_fail("OverflowError", msg);
    }
    return negate ? -r : r;
}

/* ---------- exact int/float comparison ---------- */

int rt_cmp_if(rt_int a, rt_float b)
{
    if (isnan(b)) return 2;
    if (b >= 9223372036854775808.0) return -1;
    if (b < -9223372036854775808.0) return 1;
    double t = trunc(b);
    rt_int ib = (rt_int)t;
    if (a != ib) return a < ib ? -1 : 1;
    double f = b - t;
    return f > 0 ? -1 : f < 0 ? 1 : 0;
}

int rt_cmp_fi(rt_float a, rt_int b)
{
    int c = rt_cmp_if(b, a);
    return c == 2 ? 2 : -c;
}

/* ---------- number formatting & writing ---------- */

static const char rt_digit_pairs[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

size_t fmt_int(rt_int v, char *out)
{
    char tmp[24];
    size_t n = 0;
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    while (u >= 100) {
        size_t r = (size_t)(u % 100);
        u /= 100;
        tmp[n++] = rt_digit_pairs[r * 2 + 1];
        tmp[n++] = rt_digit_pairs[r * 2];
    }
    if (u >= 10) {
        tmp[n++] = rt_digit_pairs[u * 2 + 1];
        tmp[n++] = rt_digit_pairs[u * 2];
    } else {
        tmp[n++] = (char)('0' + u);
    }
    size_t len = 0;
    if (v < 0) out[len++] = '-';
    while (n) out[len++] = tmp[--n];
    return len;
}

size_t fmt_float(double x, char *out)
{
    char *o = out;
    if (isnan(x)) { memcpy(o, "nan", 3); return 3; }
    if (signbit(x)) { *o++ = '-'; x = -x; }
    if (isinf(x)) { memcpy(o, "inf", 3); return (size_t)(o + 3 - out); }
    if (x == 0.0) { memcpy(o, "0.0", 3); return (size_t)(o + 3 - out); }
    char d[24];
    int nd = 0, decpt = 0;
    for (int n = 1;; n++) {
        char tmp[48];
        snprintf(tmp, sizeof tmp, "%.*e", n - 1, x);
        double back = strtod(tmp, NULL);
        const char *e = strchr(tmp, 'e');
        nd = 0;
        for (const char *s = tmp; s < e; s++) if (*s != '.') d[nd++] = *s;
        d[nd] = 0;
        decpt = atoi(e + 1) + 1;
        if (n == 17 || back == x) break;
        if (back < x) {
            char up[48];
            unsigned long long v = strtoull(d, NULL, 10) + 1;
            snprintf(up, sizeof up, "%llue%d", v, decpt - n);
            if (strtod(up, NULL) == x) {
                nd = snprintf(d, sizeof d, "%llu", v);
                if (nd > n) decpt++;
                break;
            }
        }
    }
    while (nd > 1 && d[nd - 1] == '0') nd--;
    if (decpt > 16 || decpt < -3) {
        *o++ = d[0];
        if (nd > 1) { *o++ = '.'; memcpy(o, d + 1, (size_t)nd - 1); o += nd - 1; }
        int ex = decpt - 1;
        *o++ = 'e';
        *o++ = ex < 0 ? '-' : '+';
        if (ex < 0) ex = -ex;
        if (ex >= 100) { *o++ = (char)('0' + ex / 100); ex %= 100; }
        *o++ = (char)('0' + ex / 10);
        *o++ = (char)('0' + ex % 10);
    } else if (decpt <= 0) {
        *o++ = '0'; *o++ = '.';
        for (int i = 0; i < -decpt; i++) *o++ = '0';
        memcpy(o, d, (size_t)nd); o += nd;
    } else if (decpt >= nd) {
        memcpy(o, d, (size_t)nd); o += nd;
        for (int i = nd; i < decpt; i++) *o++ = '0';
        *o++ = '.'; *o++ = '0';
    } else {
        memcpy(o, d, (size_t)decpt); o += decpt;
        *o++ = '.';
        memcpy(o, d + decpt, (size_t)(nd - decpt)); o += nd - decpt;
    }
    return (size_t)(o - out);
}

void rt_write_int(rt_int v) { char b[24]; out_bytes(b, fmt_int(v, b)); }
void rt_write_pint(rt_pint a) { if (a.big) rt_write(rt_big_to_str_hook(rt_val_big(a.big))); else rt_write_int(a.i); }
void rt_write_float(rt_float v) { char b[48]; out_bytes(b, fmt_float(v, b)); }

void rt_write_num(rt_num a)
{
    if (rt_val_tag(a) == RT_NUM_FLOAT) rt_write_float(rt_val_flt(a));
    else if (rt_val_tag(a) == RT_NUM_BOOL) rt_write_bool(rt_val_i48(a) != 0);
    else if (rt_val_is_big(a)) rt_write(rt_big_to_str_hook(a));
    else rt_write_int(rt_val_i48(a));
}

rt_int rt_float_to_int(rt_float x)
{
    if (isnan(x)) rt_fail("ValueError", "cannot convert float NaN to integer");
    if (isinf(x)) rt_fail("OverflowError", "cannot convert float infinity to integer");
    double t = trunc(x);
    if (t >= 9223372036854775808.0 || t < -9223372036854775808.0) rt_overflow();
    return (rt_int)t;
}

uint64_t rt_range_len(rt_int start, rt_int stop, rt_int step)
{
    if (step == 0) rt_fail("ValueError", "range() arg 3 must not be zero");
    if (step > 0) return start >= stop ? 0 : ((uint64_t)stop - (uint64_t)start - 1) / (uint64_t)step + 1;
    return start <= stop ? 0 : ((uint64_t)start - (uint64_t)stop - 1) / (0 - (uint64_t)step) + 1;
}
