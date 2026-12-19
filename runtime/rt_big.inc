/* canopy runtime, part: arbitrary precision integers (F13). Included by rt.c after rt_val.inc; the API is declared in rt.h ("big ints").
 *
 * Representation: an int outside the int64 range is an rt_big (tag RT_T_BIG): sign and magnitude, 32-bit limbs, least significant first, no zero
 * limb at the top, n >= 1. Every operation returns the smallest form: a result that fits int64 is a plain RT_T_INT, so a big is never in the
 * range of a small and two equal ints always have the same tag. Limbs are 32 bits so that a limb product with its carries fits uint64_t (plain
 * C11 has no 128-bit type). The operands of every function here are RT_T_INT, RT_T_BOOL or RT_T_BIG values. Memory comes from rt_alloc (never
 * freed, like every runtime object). Multiplication is schoolbook (O(n*m)), division is Knuth's algorithm D, str() and int(str) are O(n*n). */

#define BIG_MASK 0xFFFFFFFFu
#define BIG_MAX_LIMBS ((int64_t)1 << 28)                /* 1 GiB of limbs: beyond that a result is a MemoryError */
#define BIG_MAX_STR_DIGITS 4300                        /* CPython's default sys.get_int_max_str_digits() */

void bv_set(bview *v, rt_val x)
{
    if (rt_val_is_big(x)) { v->d = rt_val_big_ptr(x)->d; v->n = rt_val_big_ptr(x)->n; v->neg = rt_val_big_ptr(x)->neg; return; }
    rt_int i = rt_val_i48(x);
    uint64_t m = i < 0 ? (uint64_t)0 - (uint64_t)i : (uint64_t)i;
    v->neg = i < 0;
    v->buf[0] = (uint32_t)(m & BIG_MASK);
    v->buf[1] = (uint32_t)(m >> 32);
    v->n = v->buf[1] ? 2 : (v->buf[0] ? 1 : 0);
    v->d = v->buf;
}

static rt_big *big_new(int64_t cap)
{
    if (cap < 0 || cap > BIG_MAX_LIMBS) rt_fail("MemoryError", "");
    if (!rt_big_to_str_hook) rt_big_to_str_hook = rt_big_to_str;
    rt_big *b = rt_alloc_atomic(sizeof(rt_big) + (size_t)(cap > 0 ? cap : 1) * sizeof(uint32_t));
    b->n = 0;
    b->neg = 0;
    return b;
}

/* b->d[0..n) holds a magnitude: strip zero limbs and return inline RT_T_INT when it fits 48-bit signed int, else RT_T_BIG. */
static rt_val big_norm(rt_big *b, int64_t n, int neg)
{
    while (n > 0 && b->d[n - 1] == 0) n--;
    if (n == 0) return rt_val_int_inline(0);
    if (n <= 2) {
        uint64_t m = (uint64_t)b->d[0] | (n == 2 ? (uint64_t)b->d[1] << 32 : 0);
        if (!neg && m <= (uint64_t)RT_INT48_MAX) return rt_val_int_inline((rt_int)m);
        if (neg && m <= (uint64_t)RT_INT48_SIGN) return rt_val_int_inline(rt_wrap((uint64_t)0 - m));
    }
    b->n = n;
    b->neg = neg;
    return rt_val_big(b);
}

rt_val rt_big_from_i64(rt_int i)
{
    if (rt_int_fits_i48(i)) return rt_val_int_inline(i);
    int neg = i < 0;
    uint64_t m = neg ? (uint64_t)0 - (uint64_t)i : (uint64_t)i;
    rt_big *b = big_new(2);
    b->d[0] = (uint32_t)(m & BIG_MASK);
    b->d[1] = (uint32_t)(m >> 32);
    b->n = b->d[1] ? 2 : 1;
    b->neg = neg;
    return rt_val_big(b);
}

bool rt_big_to_i64(rt_val v, rt_int *out)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) { *out = rt_val_i48(v); return true; }
    if (!rt_val_is_big(v)) return false;
    const rt_big *b = rt_val_big_ptr(v);
    if (b->n > 2) return false;
    uint64_t m = (uint64_t)b->d[0] | (b->n == 2 ? (uint64_t)b->d[1] << 32 : 0);
    if (!b->neg) {
        if (m > (uint64_t)INT64_MAX) return false;
        *out = (rt_int)m;
        return true;
    }
    if (m > (uint64_t)INT64_MAX + 1u) return false;
    *out = m == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(rt_int)m;
    return true;
}

rt_int rt_big_to_i64_unchecked(rt_val v)
{
    rt_int i = 0;
    rt_big_to_i64(v, &i);
    return i;
}

rt_val big_from_mag(const uint32_t *d, int64_t n, int neg)      /* copies */
{
    while (n > 0 && d[n - 1] == 0) n--;
    if (n == 0) return rt_val_int(0);
    rt_big *b = big_new(n);
    memcpy(b->d, d, (size_t)n * sizeof(uint32_t));
    return big_norm(b, n, neg);
}

rt_val rt_big_from_u64(uint64_t m, int neg)
{
    uint32_t d[2];
    d[0] = (uint32_t)(m & BIG_MASK);
    d[1] = (uint32_t)(m >> 32);
    return big_from_mag(d, 2, neg);
}

rt_val rt_big_from_wide(rt_wide w)                                      /* the 128-bit two's complement value hi:lo */
{
    int neg = (w.hi >> 63) != 0;
    uint64_t lo = w.lo, hi = w.hi;
    if (neg) { lo = ~lo + 1; hi = ~hi + (uint64_t)(lo == 0); }
    uint32_t d[4];
    d[0] = (uint32_t)(lo & BIG_MASK);
    d[1] = (uint32_t)(lo >> 32);
    d[2] = (uint32_t)(hi & BIG_MASK);
    d[3] = (uint32_t)(hi >> 32);
    return big_from_mag(d, 4, neg);
}

static int64_t bv_bits(const bview *x)                                 /* bit length of the magnitude */
{
    return x->n == 0 ? 0 : (x->n - 1) * 32 + bit_length_u64(x->d[x->n - 1]);
}

/* ---------- magnitudes ---------- */

static int mag_cmp(const uint32_t *a, int64_t an, const uint32_t *b, int64_t bn)
{
    if (an != bn) return an < bn ? -1 : 1;
    for (int64_t i = an - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

/* r = a + b; r has room for max(an, bn) + 1 limbs; returns the length used (the top limb may be zero) */
static int64_t mag_add(uint32_t *r, const uint32_t *a, int64_t an, const uint32_t *b, int64_t bn)
{
    if (an < bn) { const uint32_t *t = a; int64_t tn = an; a = b; an = bn; b = t; bn = tn; }
    uint64_t c = 0;
    int64_t i = 0;
    for (; i < bn; i++) { c += (uint64_t)a[i] + b[i]; r[i] = (uint32_t)c; c >>= 32; }
    for (; i < an; i++) { c += a[i]; r[i] = (uint32_t)c; c >>= 32; }
    r[an] = (uint32_t)c;
    return an + 1;
}

/* r = a - b for a >= b; r has room for an limbs */
static void mag_sub(uint32_t *r, const uint32_t *a, int64_t an, const uint32_t *b, int64_t bn)
{
    uint64_t borrow = 0;
    for (int64_t i = 0; i < an; i++) {
        uint64_t s = (i < bn ? (uint64_t)b[i] : 0) + borrow, cur = a[i];
        r[i] = (uint32_t)(cur - s);
        borrow = cur < s ? 1 : 0;
    }
}

/* r = a * b for an, bn >= 1; r has room for an + bn limbs */
static void mag_mul(uint32_t *r, const uint32_t *a, int64_t an, const uint32_t *b, int64_t bn)
{
    memset(r, 0, (size_t)(an + bn) * sizeof *r);
    for (int64_t i = 0; i < an; i++) {
        uint64_t c = 0, ai = a[i];
        if (ai == 0) continue;
        for (int64_t j = 0; j < bn; j++) {
            c += ai * b[j] + r[i + j];                  /* at most (2**32-1)**2 + 2 * (2**32-1) = 2**64 - 1 */
            r[i + j] = (uint32_t)c;
            c >>= 32;
        }
        r[i + bn] = (uint32_t)c;
    }
}

/* q = a / d in place of nothing: q may be a itself; returns a % d */
static uint32_t mag_divrem1(uint32_t *q, const uint32_t *a, int64_t n, uint32_t d)
{
    uint64_t r = 0;
    for (int64_t i = n - 1; i >= 0; i--) {
        uint64_t cur = (r << 32) | a[i];
        q[i] = (uint32_t)(cur / d);
        r = cur % d;
    }
    return (uint32_t)r;
}

/* a / b and a % b of magnitudes, bn >= 1: fresh arrays with the lengths (not stripped) in *qn and *rn (Knuth, TAOCP 4.3.1 algorithm D) */
static void mag_divmod(const uint32_t *a, int64_t an, const uint32_t *b, int64_t bn, uint32_t **qo, int64_t *qn, uint32_t **ro, int64_t *rn)
{
    if (mag_cmp(a, an, b, bn) < 0) {
        uint32_t *r = rt_alloc_atomic((size_t)(an > 0 ? an : 1) * sizeof *r);
        if (an > 0) memcpy(r, a, (size_t)an * sizeof *r);
        *qo = NULL; *qn = 0; *ro = r; *rn = an;
        return;
    }
    int64_t ql = an - bn + 1;
    uint32_t *q = rt_alloc_atomic((size_t)ql * sizeof *q), *r = rt_alloc_atomic((size_t)bn * sizeof *r);
    *qo = q; *qn = ql; *ro = r; *rn = bn;
    if (bn == 1) {
        r[0] = mag_divrem1(q, a, an, b[0]);
        return;
    }
    int s = 31 - (bit_length_u64(b[bn - 1]) - 1);                       /* leading zero bits of the top divisor limb */
    uint32_t *vn = rt_alloc_atomic((size_t)bn * sizeof *vn), *un = rt_alloc_atomic((size_t)(an + 1) * sizeof *un);
    for (int64_t i = bn - 1; i > 0; i--) vn[i] = (b[i] << s) | (s ? b[i - 1] >> (32 - s) : 0);
    vn[0] = b[0] << s;
    un[an] = s ? a[an - 1] >> (32 - s) : 0;
    for (int64_t i = an - 1; i > 0; i--) un[i] = (a[i] << s) | (s ? a[i - 1] >> (32 - s) : 0);
    un[0] = a[0] << s;
    for (int64_t j = an - bn; j >= 0; j--) {
        uint64_t num = ((uint64_t)un[j + bn] << 32) | un[j + bn - 1];
        uint64_t qhat = num / vn[bn - 1], rhat = num % vn[bn - 1];
        while (qhat > BIG_MASK || qhat * vn[bn - 2] > ((rhat << 32) | un[j + bn - 2])) {
            qhat--;
            rhat += vn[bn - 1];
            if (rhat > BIG_MASK) break;
        }
        uint64_t carry = 0, borrow = 0;                                 /* un[j .. j + bn] -= qhat * vn */
        for (int64_t i = 0; i < bn; i++) {
            uint64_t p = qhat * vn[i] + carry, sub = (p & BIG_MASK) + borrow, cur = un[i + j];
            carry = p >> 32;
            un[i + j] = (uint32_t)(cur - sub);
            borrow = cur < sub ? 1 : 0;
        }
        uint64_t sub = carry + borrow, cur = un[j + bn];
        un[j + bn] = (uint32_t)(cur - sub);
        q[j] = (uint32_t)qhat;
        if (cur < sub) {                                                /* qhat was one too large: add the divisor back */
            q[j]--;
            uint64_t c = 0;
            for (int64_t i = 0; i < bn; i++) { c += (uint64_t)un[i + j] + vn[i]; un[i + j] = (uint32_t)c; c >>= 32; }
            un[j + bn] = (uint32_t)((uint64_t)un[j + bn] + c);
        }
    }
    for (int64_t i = 0; i < bn; i++) r[i] = (un[i] >> s) | (s ? un[i + 1] << (32 - s) : 0);
}

/* r = a << s (s >= 0); r has room for an + s / 32 + 1 limbs; returns the length used */
static int64_t mag_shl(uint32_t *r, const uint32_t *a, int64_t an, int64_t s)
{
    int64_t w = s / 32;
    int b = (int)(s % 32);
    for (int64_t i = 0; i < w; i++) r[i] = 0;
    uint32_t carry = 0;
    for (int64_t i = 0; i < an; i++) {
        r[w + i] = b ? (a[i] << b) | carry : a[i];
        carry = b ? a[i] >> (32 - b) : 0;
    }
    r[w + an] = carry;
    return an + w + 1;
}

/* r = a >> s; r has room for an limbs; returns the length used; *lost tells whether a 1 bit was shifted out */
static int64_t mag_shr(uint32_t *r, const uint32_t *a, int64_t an, int64_t s, bool *lost)
{
    int64_t w = s / 32;
    int b = (int)(s % 32);
    *lost = false;
    for (int64_t i = 0; i < w && i < an; i++) if (a[i]) *lost = true;
    if (w >= an) return 0;
    if (b && (a[w] & (((uint32_t)1 << b) - 1))) *lost = true;
    int64_t n = an - w;
    for (int64_t i = 0; i < n; i++) {
        uint32_t lo = a[w + i] >> b;
        uint32_t hi = (b && w + i + 1 < an) ? a[w + i + 1] << (32 - b) : 0;
        r[i] = lo | hi;
    }
    return n;
}

static bool mag_low_nonzero(const bview *x, int64_t bits)               /* a 1 bit among the lowest `bits` bits of the magnitude */
{
    int64_t w = bits / 32;
    int b = (int)(bits % 32);
    for (int64_t i = 0; i < w && i < x->n; i++) if (x->d[i]) return true;
    return w < x->n && b && (x->d[w] & (((uint32_t)1 << b) - 1)) != 0;
}

static uint64_t mag_top64(const bview *x, int64_t shift)               /* bits [shift, shift + 64) of the magnitude */
{
    int64_t w = shift / 32;
    int b = (int)(shift % 32);
    uint64_t l0 = w < x->n ? x->d[w] : 0, l1 = w + 1 < x->n ? x->d[w + 1] : 0, l2 = w + 2 < x->n ? x->d[w + 2] : 0;
    uint64_t v = l0 | (l1 << 32);
    return b == 0 ? v : (v >> b) | (l2 << (64 - b));
}

/* ---------- signed arithmetic ---------- */

static rt_val big_addsub(const bview *x, const bview *y, int yneg)       /* x + y, or x - y when yneg */
{
    int ys = y->neg ^ yneg;
    if (x->neg == ys) {
        rt_big *r = big_new((x->n > y->n ? x->n : y->n) + 1);
        int64_t n = mag_add(r->d, x->d, x->n, y->d, y->n);
        return big_norm(r, n, x->neg);
    }
    int c = mag_cmp(x->d, x->n, y->d, y->n);
    if (c == 0) return rt_val_int(0);
    const bview *hi = c > 0 ? x : y, *lo = c > 0 ? y : x;
    rt_big *r = big_new(hi->n);
    mag_sub(r->d, hi->d, hi->n, lo->d, lo->n);
    return big_norm(r, hi->n, c > 0 ? x->neg : ys);
}

rt_val rt_big_add(rt_val a, rt_val b) { bview x, y; bv_set(&x, a); bv_set(&y, b); return big_addsub(&x, &y, 0); }
static rt_val rt_big_sub(rt_val a, rt_val b) { bview x, y; bv_set(&x, a); bv_set(&y, b); return big_addsub(&x, &y, 1); }

rt_val rt_big_mul(rt_val a, rt_val b)
{
    bview x, y;
    bv_set(&x, a);
    bv_set(&y, b);
    if (x.n == 0 || y.n == 0) return rt_val_int(0);
    rt_big *r = big_new(x.n + y.n);
    mag_mul(r->d, x.d, x.n, y.d, y.n);
    return big_norm(r, x.n + y.n, x.neg != y.neg);
}

rt_val rt_big_neg(rt_val a)
{
    bview x;
    bv_set(&x, a);
    if (x.n == 0) return rt_val_int(0);
    return big_from_mag(x.d, x.n, !x.neg);
}

static rt_val rt_big_abs(rt_val a)
{
    bview x;
    bv_set(&x, a);
    return x.neg ? big_from_mag(x.d, x.n, 0) : (rt_val_is_bool(a) ? rt_val_int(rt_val_i48(a)) : a);
}

void rt_big_divmod(rt_val a, rt_val b, rt_val *qo, rt_val *ro)             /* floor division, ZeroDivisionError */
{
    bview x, y;
    bv_set(&x, a);
    bv_set(&y, b);
    if (y.n == 0) rt_fail("ZeroDivisionError", "division by zero");
    uint32_t *q, *r;
    int64_t qn, rn;
    mag_divmod(x.d, x.n, y.d, y.n, &q, &qn, &r, &rn);
    while (qn > 0 && q[qn - 1] == 0) qn--;
    while (rn > 0 && r[rn - 1] == 0) rn--;
    if (x.neg != y.neg && rn > 0) {                                      /* floor: q = -(|q| + 1), r = |y| - |r| with the sign of y */
        uint32_t *q1 = rt_alloc_atomic((size_t)(qn + 1) * sizeof *q1);
        uint64_t c = 1;
        for (int64_t i = 0; i < qn; i++) { c += q[i]; q1[i] = (uint32_t)c; c >>= 32; }
        q1[qn] = (uint32_t)c;
        *qo = big_from_mag(q1, qn + 1, 1);
        rt_big *rb = big_new(y.n);
        uint32_t *rpad = rt_alloc_atomic((size_t)y.n * sizeof *rpad);
        memset(rpad, 0, (size_t)y.n * sizeof *rpad);
        memcpy(rpad, r, (size_t)rn * sizeof *r);
        mag_sub(rb->d, y.d, y.n, rpad, y.n);
        *ro = big_norm(rb, y.n, y.neg);
        return;
    }
    *qo = big_from_mag(q ? q : (uint32_t *)&qn, qn, x.neg != y.neg);
    *ro = big_from_mag(r, rn, x.neg);
}

static rt_val rt_big_floordiv(rt_val a, rt_val b) { rt_val q, r; rt_big_divmod(a, b, &q, &r); return q; }
static rt_val rt_big_mod(rt_val a, rt_val b) { rt_val q, r; rt_big_divmod(a, b, &q, &r); return r; }

/* base ** exp for exp >= 0 (the checker or the caller sends negative exponents to the float path) */
rt_val rt_big_pow(rt_val base, rt_val exp)
{
    bview bv;
    bv_set(&bv, base);
    if (rt_val_is_big(exp)) {                                           /* only 0, 1 and -1 have a result that fits in memory */
        if (bv.n == 0) return rt_val_int(0);
        if (bv.n == 1 && bv.d[0] == 1) return bv.neg ? rt_val_int((rt_val_big_ptr(exp)->d[0] & 1) ? -1 : 1) : rt_val_int(1);
        rt_fail("MemoryError", "");
    }
    uint64_t e = (uint64_t)rt_val_i48(exp);
    if (e == 0) return rt_val_int(1);
    if (bv.n == 0) return rt_val_int(0);
    if (bv.n == 1 && bv.d[0] == 1) return bv.neg ? rt_val_int((e & 1) ? -1 : 1) : rt_val_int(1);
    if ((uint64_t)bv_bits(&bv) > (uint64_t)BIG_MAX_LIMBS * 32 / e) rt_fail("MemoryError", "");
    int top = bit_length_u64(e);
    rt_val r = rt_val_is_bool(base) ? rt_val_int(rt_val_i48(base)) : base;
    base = r;
    for (int i = top - 2; i >= 0; i--) {
        r = rt_big_mul(r, r);
        if ((e >> i) & 1) r = rt_big_mul(r, base);
    }
    return r;
}

/* ---------- shifts and bitwise operators (two's complement semantics) ---------- */

rt_val rt_big_shl(rt_val a, rt_val n)
{
    bview x;
    bv_set(&x, a);
    if (!rt_val_is_big(n) && rt_val_i48(n) < 0) rt_fail("ValueError", "negative shift count");
    if (rt_val_is_big(n) && rt_val_big_ptr(n)->neg) rt_fail("ValueError", "negative shift count");
    if (x.n == 0) return rt_val_int(0);
    if (rt_val_is_big(n) || rt_val_i48(n) / 32 + x.n + 1 > BIG_MAX_LIMBS) rt_fail("OverflowError", "too many digits in integer");
    int64_t s = rt_val_i48(n);
    rt_big *r = big_new(x.n + s / 32 + 1);
    int64_t len = mag_shl(r->d, x.d, x.n, s);
    return big_norm(r, len, x.neg);
}

static rt_val rt_big_shr(rt_val a, rt_val n)
{
    bview x;
    bv_set(&x, a);
    if (!rt_val_is_big(n) && rt_val_i48(n) < 0) rt_fail("ValueError", "negative shift count");
    if (rt_val_is_big(n) && rt_val_big_ptr(n)->neg) rt_fail("ValueError", "negative shift count");
    if (x.n == 0) return rt_val_int(0);
    if (rt_val_is_big(n) || rt_val_i48(n) / 32 >= x.n) return rt_val_int(x.neg ? -1 : 0);
    rt_big *r = big_new(x.n);
    bool lost;
    int64_t len = mag_shr(r->d, x.d, x.n, rt_val_i48(n), &lost);
    if (x.neg && lost) {                                                  /* floor: -(|a| >> n) - 1 more when bits were lost */
        uint64_t c = 1;
        for (int64_t i = 0; i < len; i++) { c += r->d[i]; r->d[i] = (uint32_t)c; c >>= 32; }
        if (c) { rt_big *r2 = big_new(len + 1); memcpy(r2->d, r->d, (size_t)len * sizeof(uint32_t)); r2->d[len] = 1; return big_norm(r2, len + 1, 1); }
    }
    return big_norm(r, len, x.neg);
}

static void twos(uint32_t *out, int64_t len, const bview *x)             /* x as a len-limb two's complement number, len > x->n */
{
    for (int64_t i = 0; i < len; i++) out[i] = i < x->n ? x->d[i] : 0;
    if (x->neg) {
        uint64_t c = 1;
        for (int64_t i = 0; i < len; i++) { c += (uint32_t)~out[i]; out[i] = (uint32_t)c; c >>= 32; }
    }
}

static rt_val rt_big_bitop(int op, rt_val a, rt_val b)                   /* op is '&', '|' or '^' */
{
    bview x, y;
    bv_set(&x, a);
    bv_set(&y, b);
    int64_t len = (x.n > y.n ? x.n : y.n) + 1;
    uint32_t *p = rt_alloc_atomic((size_t)len * 3 * sizeof *p), *u = p, *v = p + len, *r = p + 2 * len;
    twos(u, len, &x);
    twos(v, len, &y);
    for (int64_t i = 0; i < len; i++) r[i] = op == '&' ? (u[i] & v[i]) : op == '|' ? (u[i] | v[i]) : (u[i] ^ v[i]);
    int neg = (r[len - 1] >> 31) != 0;
    if (neg) {
        uint64_t c = 1;
        for (int64_t i = 0; i < len; i++) { c += (uint32_t)~r[i]; r[i] = (uint32_t)c; c >>= 32; }
    }
    return big_from_mag(r, len, neg);
}

rt_val rt_big_invert(rt_val a) { return rt_big_sub(rt_big_neg(a), rt_val_int(1)); }
volatile int rt_blk;
rt_pint rt_iadd_o(rt_pint a, rt_pint b) { return rt_iadd(a, b); }
rt_pint rt_isub_o(rt_pint a, rt_pint b) { return rt_isub(a, b); }
rt_pint rt_imul_o(rt_pint a, rt_pint b) { return rt_imul(a, b); }
rt_pint rt_ifloordiv_o(rt_pint a, rt_pint b) { return rt_ifloordiv(a, b); }
rt_pint rt_imod_o(rt_pint a, rt_pint b) { return rt_imod(a, b); }
rt_pint rt_ishl_o(rt_pint a, rt_pint b) { return rt_ishl(a, b); }
rt_pint rt_ishr_o(rt_pint a, rt_pint b) { return rt_ishr(a, b); }
rt_pint rt_iand_o(rt_pint a, rt_pint b) { return rt_iand(a, b); }
rt_pint rt_ior_o(rt_pint a, rt_pint b) { return rt_ior(a, b); }
rt_pint rt_ixor_o(rt_pint a, rt_pint b) { return rt_ixor(a, b); }
rt_bool rt_ieq_o(rt_pint a, rt_pint b) { return rt_ieq(a, b); }
rt_bool rt_ine_o(rt_pint a, rt_pint b) { return rt_ine(a, b); }
rt_bool rt_ilt_o(rt_pint a, rt_pint b) { return rt_ilt(a, b); }
rt_bool rt_ile_o(rt_pint a, rt_pint b) { return rt_ile(a, b); }
rt_bool rt_igt_o(rt_pint a, rt_pint b) { return rt_igt(a, b); }
rt_bool rt_ige_o(rt_pint a, rt_pint b) { return rt_ige(a, b); }                         /* ~a == -a - 1 */

int64_t rt_big_bit_length(rt_val a) { bview x; bv_set(&x, a); return bv_bits(&x); }

int64_t rt_big_bit_count(rt_val a)
{
    bview x;
    bv_set(&x, a);
    int64_t c = 0;
    for (int64_t i = 0; i < x.n; i++)
        for (uint32_t w = x.d[i]; w != 0; w &= w - 1) c++;
    return c;
}

/* ---------- comparison ---------- */

int rt_big_cmp(rt_val a, rt_val b)                                        /* -1, 0, 1 */
{
    if (!rt_val_is_big(a) && !rt_val_is_big(b)) return rt_val_i48(a) < rt_val_i48(b) ? -1 : rt_val_i48(a) > rt_val_i48(b) ? 1 : 0;
    bview x, y;
    bv_set(&x, a);
    bv_set(&y, b);
    if (x.neg != y.neg) return x.neg ? -1 : 1;
    int c = mag_cmp(x.d, x.n, y.d, y.n);
    return x.neg ? -c : c;
}

/* ---------- int <-> float ---------- */

double rt_big_to_double(rt_val a)                                         /* round half to even; OverflowError when the value is too large */
{
    bview x;
    bv_set(&x, a);
    if (x.n == 0) return 0.0;
    int64_t nb = bv_bits(&x);
    if (nb > 1024) rt_fail("OverflowError", "int too large to convert to float");
    int64_t shift = nb > 64 ? nb - 64 : 0;
    uint64_t top = mag_top64(&x, shift);
    if (shift > 0 && mag_low_nonzero(&x, shift)) top |= 1;                /* sticky bit, far below the rounding position */
    double r = ldexp((double)top, (int)shift);
    if (isinf(r)) rt_fail("OverflowError", "int too large to convert to float");
    return x.neg ? -r : r;
}

double rt_big_frexp(rt_val a, int64_t *e)                                 /* a == m * 2**e with 0.5 <= |m| < 1 (CPython's _PyLong_Frexp) */
{
    bview x;
    bv_set(&x, a);
    if (x.n == 0) { *e = 0; return 0.0; }
    int64_t nb = bv_bits(&x);
    int64_t shift = nb > 64 ? nb - 64 : 0;
    uint64_t top = mag_top64(&x, shift);
    if (shift > 0 && mag_low_nonzero(&x, shift)) top |= 1;
    int ex;
    double m = frexp((double)top, &ex);                                   /* top < 2**64: ex is nb - shift, or one more when rounding carried */
    *e = shift + ex;
    return x.neg ? -m : m;
}

rt_val rt_big_from_double(double x)                                       /* the integer part of a finite double */
{
    x = trunc(x);
    if (x >= -9223372036854775808.0 && x < 9223372036854775808.0) return rt_val_int((rt_int)x);
    int e;
    double m = frexp(fabs(x), &e);                                        /* |x| = m * 2**e, m in [0.5, 1) */
    uint64_t mant = (uint64_t)ldexp(m, 53);                               /* exact: 53 bits */
    int64_t sh = e - 53;                                                  /* >= 11 here */
    int64_t w = sh / 32;
    int b = (int)(sh % 32);
    rt_big *r = big_new(w + 3);
    for (int64_t i = 0; i < w; i++) r->d[i] = 0;
    uint64_t lo = mant << b, hi = b ? mant >> (64 - b) : 0;
    r->d[w] = (uint32_t)(lo & BIG_MASK);
    r->d[w + 1] = (uint32_t)(lo >> 32);
    r->d[w + 2] = (uint32_t)hi;
    return big_norm(r, w + 3, x < 0);
}

static int rt_big_cmp_f(rt_val a, double f)                              /* exact: -1, 0, 1, or 2 when f is NaN */
{
    if (isnan(f)) return 2;
    rt_int ai;
    if (rt_big_to_i64(a, &ai)) return rt_cmp_if(ai, f);
    if (isinf(f)) return f > 0 ? -1 : 1;
    if (f > -9223372036854775808.0 && f < 9223372036854775808.0) return rt_val_big_ptr(a)->neg ? -1 : 1;     /* |a| >= 2**63 > |f| */
    double t = trunc(f);
    int c = rt_big_cmp(a, rt_big_from_double(t));
    if (c != 0) return c;
    double fr = f - t;
    return fr > 0 ? -1 : fr < 0 ? 1 : 0;
}

/* a / b for ints with a big operand, correctly rounded (CPython's long_true_divide) */
static double rt_big_truediv(rt_val a, rt_val b)
{
    bview x, y;
    bv_set(&x, a);
    bv_set(&y, b);
    if (y.n == 0) rt_fail("ZeroDivisionError", "division by zero");
    int neg = x.neg != y.neg;
    if (x.n == 0) return neg ? -0.0 : 0.0;
    int64_t diff = bv_bits(&x) - bv_bits(&y);                             /* a_bits - b_bits */
    if (diff > 1024) rt_fail("OverflowError", "integer division result too large for a float");
    if (diff < -1021 - 53 - 1) return neg ? -0.0 : 0.0;
    int64_t shift = (diff > -1021 ? diff : -1021) - 53 - 2;               /* x = |a| * 2**-shift, quotient has 55 or 56 bits */
    bool inexact = false;
    uint32_t *num;
    int64_t nn;
    if (shift <= 0) {
        num = rt_alloc_atomic((size_t)(x.n + (-shift) / 32 + 1) * sizeof *num);
        nn = mag_shl(num, x.d, x.n, -shift);
    } else {
        num = rt_alloc_atomic((size_t)x.n * sizeof *num);
        bool lost;
        nn = mag_shr(num, x.d, x.n, shift, &lost);
        inexact = lost;
    }
    while (nn > 0 && num[nn - 1] == 0) nn--;
    uint32_t *q, *r;
    int64_t qn, rn;
    mag_divmod(num, nn, y.d, y.n, &q, &qn, &r, &rn);
    for (int64_t i = 0; i < rn; i++) if (r[i]) inexact = true;
    uint64_t xq = 0;
    for (int64_t i = qn - 1; i >= 0; i--) xq = (xq << 32) | q[i];         /* below 2**57 */
    int x_bits = bit_length_u64(xq);
    int64_t extra = (x_bits > -1021 - shift ? (int64_t)x_bits : -1021 - shift) - 53;
    uint64_t mask = (uint64_t)1 << (extra - 1), low = xq | (inexact ? 1u : 0u);
    if ((low & mask) && (low & (3 * mask - 1))) low += mask;
    xq = low & ~(2 * mask - 1);
    double dx = (double)xq;
    if (shift + x_bits >= 1024 && (shift + x_bits > 1024 || dx == ldexp(1.0, x_bits))) rt_fail("OverflowError", "integer division result too large for a float");
    double res = ldexp(dx, (int)shift);
    return neg ? -res : res;
}

/* ---------- text ---------- */

static _Noreturn void big_digits_limit(int64_t digits)                     /* digits < 0: the text of str(), which does not count them */
{
    if (digits < 0) rt_fail_fmt("ValueError", "Exceeds the limit (%d digits) for integer string conversion; use sys.set_int_max_str_digits() to increase the limit", BIG_MAX_STR_DIGITS);
    rt_fail_fmt("ValueError", "Exceeds the limit (%d digits) for integer string conversion: value has %lld digits; use sys.set_int_max_str_digits() to increase the limit", BIG_MAX_STR_DIGITS, (long long)digits);
}

rt_str rt_big_to_str(rt_val a)                                            /* decimal; ValueError beyond 4300 digits */
{
    bview x;
    bv_set(&x, a);
    if (x.n == 0) return RT_STR("0");
    if (bv_bits(&x) > 14285) big_digits_limit(-1);                        /* >= 2**14285 > 10**4300 */
    int64_t n = x.n, groups_cap = n + n / 8 + 2, g = 0;
    uint32_t *t = rt_alloc_atomic((size_t)n * sizeof *t), *groups = rt_alloc_atomic((size_t)groups_cap * sizeof *groups);
    memcpy(t, x.d, (size_t)n * sizeof *t);
    while (n > 0) {
        groups[g++] = mag_divrem1(t, t, n, 1000000000u);
        while (n > 0 && t[n - 1] == 0) n--;
    }
    char top[16];
    size_t tl = 0;
    uint32_t tg = groups[g - 1];
    do { top[tl++] = (char)('0' + tg % 10); tg /= 10; } while (tg);
    int64_t digits = (g - 1) * 9 + (int64_t)tl;
    if (digits > BIG_MAX_STR_DIGITS) big_digits_limit(-1);
    char *out = rt_alloc_atomic((size_t)digits + 2), *o = out;
    if (x.neg) *o++ = '-';
    while (tl) *o++ = top[--tl];
    for (int64_t i = g - 2; i >= 0; i--) {
        uint32_t v = groups[i];
        for (int k = 8; k >= 0; k--) { o[k] = (char)('0' + v % 10); v /= 10; }
        o += 9;
    }
    return (rt_str){ out, (int64_t)(o - out) };
}

rt_str rt_big_to_pow2(rt_val a, int bits, bool upper)                      /* the digits of |a| in base 2**bits (1, 3 or 4), no sign and no prefix */
{
    bview x;
    bv_set(&x, a);
    if (x.n == 0) return RT_STR("0");
    int64_t nb = bv_bits(&x), nd = (nb + bits - 1) / bits;
    char *out = rt_alloc_atomic((size_t)nd + 1);
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (int64_t k = 0; k < nd; k++) {
        int64_t pos = k * bits;
        uint32_t v = (uint32_t)(mag_top64(&x, pos) & (((uint64_t)1 << bits) - 1));
        out[nd - 1 - k] = digs[v];
    }
    return (rt_str){ out, nd };
}

/* The int with the digits digs[0..n) (digit VALUES, not characters), most significant first, in base 2..36. The caller has checked the digits and, for a
 * base that is not a power of two, the limit of 4300 digits (rt_big_check_digits). */
rt_val rt_big_from_digits(const unsigned char *digs, int64_t n, int base, int neg)
{
    int k = 0;
    uint64_t unit = 1;
    while (unit * (uint64_t)base <= BIG_MASK) { unit *= (uint64_t)base; k++; }      /* base**k < 2**32 */
    int64_t cap = (n * 6) / 32 + 3, dn = 0;
    uint32_t *d = rt_alloc_atomic((size_t)cap * sizeof *d);
    int64_t i = 0, first = n % k ? n % k : k;
    while (i < n) {
        int64_t len = i == 0 ? first : k;
        uint64_t mul = 1, val = 0;
        for (int64_t j = 0; j < len; j++) { val = val * (uint64_t)base + digs[i + j]; mul *= (uint64_t)base; }
        uint64_t carry = val;
        for (int64_t j = 0; j < dn; j++) { carry += (uint64_t)d[j] * mul; d[j] = (uint32_t)carry; carry >>= 32; }
        if (carry) d[dn++] = (uint32_t)carry;
        i += len;
    }
    return big_from_mag(d, dn, neg);
}

static void rt_big_check_digits(int64_t digits, int base)                /* int(str) of more than 4300 digits in a base that is not a power of two */
{
    if ((base & (base - 1)) != 0 && digits > BIG_MAX_STR_DIGITS) big_digits_limit(digits);
}

/* ---------- hash, index, helpers for the math module ---------- */

int64_t rt_big_hash(rt_val a)                                             /* CPython's hash of an int: |a| mod (2**61 - 1) with the sign of a, -1 is -2 */
{
    bview x;
    bv_set(&x, a);
    const uint64_t M = ((uint64_t)1 << 61) - 1;
    uint64_t r = 0;
    for (int64_t i = x.n - 1; i >= 0; i--) {
        uint64_t hi = r >> 29, lo = (r & (((uint64_t)1 << 29) - 1)) << 32;   /* r * 2**32 = hi * 2**61 + lo, and 2**61 == 1 */
        r = hi + lo + x.d[i];
        r = (r & M) + (r >> 61);
        if (r >= M) r -= M;
    }
    int64_t h = (int64_t)r;
    if (x.neg) h = -h;
    return h == -1 ? -2 : h;
}

_Noreturn void rt_big_index_fail(int ctx)                                  /* a big int where an index or count is needed */
{
    if (ctx == 0) rt_fail("IndexError", "cannot fit 'int' into an index-sized integer");
    if (ctx == 1) rt_fail("OverflowError", "cannot fit 'int' into an index-sized integer");
    rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
}

rt_val rt_big_gcd(rt_val a, rt_val b)
{
    a = rt_big_abs(a);
    b = rt_big_abs(b);
    while (!(rt_val_is_int(b) && rt_val_i48(b) == 0)) {
        rt_val t = rt_big_mod(a, b);
        a = b;
        b = t;
    }
    return a;
}

rt_val rt_big_isqrt(rt_val n)                                              /* n >= 0; floor(sqrt(n)) by Newton's method */
{
    if (!rt_val_is_big(n)) {
        rt_int v = rt_val_i48(n);
        if (v < 2) return n;
        uint64_t s = (uint64_t)sqrt((double)v);
        while (s * s > (uint64_t)v) s--;
        while ((s + 1) * (s + 1) <= (uint64_t)v && s < 3037000499u) s++;
        return rt_val_int((rt_int)s);
    }
    rt_val x = rt_big_shl(rt_val_int(1), rt_val_int((rt_big_bit_length(n) + 1) / 2));      /* 2**ceil(bits / 2) >= sqrt(n) */
    for (;;) {
        rt_val y = rt_big_shr(rt_big_add(x, rt_big_floordiv(n, x)), rt_val_int(1));
        if (rt_big_cmp(y, x) >= 0) return x;
        x = y;
    }
}

rt_val rt_big_factorial(rt_int n)                                          /* n >= 0 */
{
    if (n < 2) return rt_val_int(1);
    if ((uint64_t)n > 0xFFFFFFFFu) rt_fail("MemoryError", "");
    int64_t cap = (int64_t)(lgamma((double)n + 1.0) / 0.6931471805599453 / 32.0) + 4;
    rt_big *r = big_new(cap);
    int64_t len = 1;
    r->d[0] = 1;
    for (uint64_t i = 2; i <= (uint64_t)n; i++) {
        uint64_t c = 0;
        for (int64_t j = 0; j < len; j++) { c += (uint64_t)r->d[j] * i; r->d[j] = (uint32_t)c; c >>= 32; }
        if (c) r->d[len++] = (uint32_t)c;
    }
    return big_norm(r, len, 0);
}

/* ---------- the slow paths of the inline rt_pint operations (rt.h) ---------- */

rt_pint rt_iadd_s(rt_pint a, rt_pint b) { return rt_val_to_pint(rt_big_add(rt_pint_to_val(a), rt_pint_to_val(b))); }
rt_pint rt_isub_s(rt_pint a, rt_pint b) { return rt_val_to_pint(rt_big_sub(rt_pint_to_val(a), rt_pint_to_val(b))); }
rt_pint rt_imul_s(rt_pint a, rt_pint b) { return rt_val_to_pint(rt_big_mul(rt_pint_to_val(a), rt_pint_to_val(b))); }
rt_pint rt_ineg_s(rt_pint a) { return rt_val_to_pint(rt_big_neg(rt_pint_to_val(a))); }
rt_pint rt_iabs_s(rt_pint a) { return rt_val_to_pint(rt_big_abs(rt_pint_to_val(a))); }
rt_pint rt_iinvert_s(rt_pint a) { return rt_val_to_pint(rt_big_invert(rt_pint_to_val(a))); }
rt_pint rt_ishl_s(rt_pint a, rt_pint n) { return rt_val_to_pint(rt_big_shl(rt_pint_to_val(a), rt_pint_to_val(n))); }
rt_pint rt_ishr_s(rt_pint a, rt_pint n) { return rt_val_to_pint(rt_big_shr(rt_pint_to_val(a), rt_pint_to_val(n))); }
rt_pint rt_ibitop_s(int op, rt_pint a, rt_pint b) { return rt_val_to_pint(rt_big_bitop(op, rt_pint_to_val(a), rt_pint_to_val(b))); }

int rt_icmp_s(rt_pint a, rt_pint b)
{
    if (!a.big && !b.big) return a.i < b.i ? -1 : a.i > b.i ? 1 : 0;
    if (!a.big) return b.big->neg ? 1 : -1;
    if (!b.big) return a.big->neg ? -1 : 1;
    if (a.big->neg != b.big->neg) return a.big->neg ? -1 : 1;
    int c = mag_cmp(a.big->d, a.big->n, b.big->d, b.big->n);
    return a.big->neg ? -c : c;
}

rt_pint rt_ifloordiv_s(rt_pint a, rt_pint b)
{
    if (!b.big && b.i == -1) return rt_ineg(a);                           /* INT64_MIN // -1 is a big */
    return rt_val_to_pint(rt_big_floordiv(rt_pint_to_val(a), rt_pint_to_val(b)));   /* also the ZeroDivisionError */
}

rt_pint rt_imod_s(rt_pint a, rt_pint b)
{
    if (!b.big && b.i == -1) return rt_pi(0);
    return rt_val_to_pint(rt_big_mod(rt_pint_to_val(a), rt_pint_to_val(b)));
}

static bool pow_mul_fits(rt_int a, rt_int b, rt_int *out) { return rt_wide_to_i64(rt_wide_mul_i64(a, b), out); }

rt_pint rt_ipow(rt_pint base, rt_pint exp)
{
    if (!base.big && !exp.big) {
        rt_int result = 1, b = base.i;
        uint64_t e = (uint64_t)exp.i;
        bool ok = true;
        while (e && ok) {
            if ((e & 1) && !pow_mul_fits(result, b, &result)) ok = false;
            e >>= 1;
            if (ok && e && !pow_mul_fits(b, b, &b)) ok = false;
        }
        if (ok) return rt_pi(result);
    }
    return rt_val_to_pint(rt_big_pow(rt_pint_to_val(base), rt_pint_to_val(exp)));
}


rt_float rt_itruediv(rt_pint a, rt_pint b)
{
    if (!a.big && !b.big) return rt_truediv_int(a.i, b.i);
    return rt_big_truediv(rt_pint_to_val(a), rt_pint_to_val(b));
}

rt_int rt_cmp_pf(rt_pint a, rt_float f) { return !a.big ? rt_cmp_if(a.i, f) : rt_big_cmp_f(rt_val_big(a.big), f); }

rt_pint rt_ifrom_float(rt_float x)
{
    if (isnan(x)) rt_fail("ValueError", "cannot convert float NaN to integer");
    if (isinf(x)) rt_fail("OverflowError", "cannot convert float infinity to integer");
    return rt_val_to_pint(rt_big_from_double(x));
}

/* ---------- range with ints of any size ---------- */

rt_pint rt_range_len_big(rt_pint start, rt_pint stop, rt_pint step)       /* (|stop - start| - 1) // |step| + 1 in the direction of step, else 0 */
{
    rt_pint zero = rt_pi(0), one = rt_pi(1), diff, st = step;
    if (rt_ieq_o(step, zero)) rt_fail("ValueError", "range() arg 3 must not be zero");
    if (rt_igt_o(step, zero)) {
        if (rt_ige_o(start, stop)) return zero;
        diff = rt_isub_o(stop, start);
    } else {
        if (rt_ile_o(start, stop)) return zero;
        diff = rt_isub_o(start, stop);
        st = rt_ineg(step);
    }
    return rt_iadd_o(rt_ifloordiv_o(rt_isub_o(diff, one), st), one);
}

uint64_t rt_pint_sat_u64(rt_pint n)                                       /* n >= 0 */
{
    if (!n.big) return (uint64_t)n.i;
    if (n.big->n > 2) return UINT64_MAX;
    uint64_t m = n.big->d[0];                                             /* a big int is at least 2**63, so 1 or 2 limbs hold it exactly when it is below 2**64 */
    if (n.big->n == 2) m |= (uint64_t)n.big->d[1] << 32;
    return m;
}

rt_pint rt_rng_big_at(rt_pint start, rt_pint step, uint64_t k)
{
    rt_pint kk = k <= (uint64_t)INT64_MAX ? rt_pi((rt_int)k) : rt_val_to_pint(rt_big_from_u64(k, 0));
    return rt_iadd(start, rt_imul(kk, step));
}
rt_pint rt_big_lit(rt_str s)                                              /* a source literal beyond int64: decimal text, '-' first when negative (the parser enforced the 4300 digit limit) */
{
    const unsigned char *p = (const unsigned char *)s.p;
    bool neg = s.len > 0 && p[0] == '-';
    size_t n = (size_t)s.len - (neg ? 1u : 0u);
    unsigned char *vals = arena_alloc(n ? n : 1);
    for (size_t i = 0; i < n; i++) vals[i] = (unsigned char)(p[i + (neg ? 1u : 0u)] - '0');
    return rt_val_to_pint(rt_big_from_digits(vals, (int64_t)n, 10, neg));
}

rt_pint rt_str_to_pint(rt_str s)                                           /* int(s), the same grammar as rt_str_to_int, any size */
{
    const unsigned char *p, *e;
    rt_str t = ascii_for_number(s);
    trim_spaces(t, &p, &e);
    bool neg = false;
    if (p < e && (*p == '+' || *p == '-')) neg = *p++ == '-';
    char *digits = arena_alloc((size_t)s.len + 1);
    size_t n = scan_digits(&p, e, digits);
    if (n == 0 || p != e) fail_with_repr("ValueError", "invalid literal for int() with base 10: ", s);
    if (n <= 18) {
        int64_t v = 0;
        for (size_t i = 0; i < n; i++) v = v * 10 + (digits[i] - '0');
        return rt_pi(neg ? -v : v);
    }
    rt_big_check_digits((int64_t)n, 10);
    unsigned char *vals = arena_alloc(n);
    for (size_t i = 0; i < n; i++) vals[i] = (unsigned char)(digits[i] - '0');
    return rt_val_to_pint(rt_big_from_digits(vals, (int64_t)n, 10, neg));
}

static int pint_digit_val(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

rt_pint rt_str_to_pint_base(rt_str orig, int base, int is_bytes)
{
    const int given = base;
    const unsigned char *p, *e;
    if (is_bytes) {
        p = (const unsigned char *)orig.p;
        e = p + orig.len;
        while (p < e && (*p == ' ' || (*p >= 9 && *p <= 13))) p++;
        while (e > p && (e[-1] == ' ' || (e[-1] >= 9 && e[-1] <= 13))) e--;
    } else {
        rt_str s = ascii_for_number(orig);
        trim_spaces(s, &p, &e);
    }
    bool neg = false, old_octal = false, overflow = false, any_nonzero = false;
    if (p < e && (*p == '+' || *p == '-')) neg = *p++ == '-';
    if (base == 0) {
        base = 10;
        if (p < e && *p == '0') {
            if (p + 1 < e && (p[1] | 0x20) == 'x') base = 16;
            else if (p + 1 < e && (p[1] | 0x20) == 'o') base = 8;
            else if (p + 1 < e && (p[1] | 0x20) == 'b') base = 2;
            else old_octal = true;
        }
    }
    if (p + 1 < e && p[0] == '0' && ((base == 16 && (p[1] | 0x20) == 'x') || (base == 8 && (p[1] | 0x20) == 'o') || (base == 2 && (p[1] | 0x20) == 'b'))) {
        p += 2;
        if (p < e && *p == '_') p++;
    }
    uint64_t v = 0, limit = neg ? (uint64_t)1 << 63 : ((uint64_t)1 << 63) - 1;
    unsigned char *vals = arena_alloc((size_t)(e - p) + 1);
    size_t n = 0;
    bool after_us = false;
    for (; p < e; p++) {
        if (*p == '_') {
            if (n == 0 || after_us) break;
            after_us = true;
            continue;
        }
        int dv = pint_digit_val(*p);
        if (dv >= base) break;
        if (dv != 0) any_nonzero = true;
        if (!overflow) {
            if (v > (limit - (uint64_t)dv) / (uint64_t)base) overflow = true;
            else v = v * (uint64_t)base + (uint64_t)dv;
        }
        vals[n++] = (unsigned char)dv;
        after_us = false;
    }
    if (n == 0 || after_us || p != e || (old_octal && any_nonzero)) {
        char pre[64];
        snprintf(pre, sizeof pre, "invalid literal for int() with base %d: ", given);
        fail_with_repr("ValueError", pre, orig);
    }
    rt_big_check_digits((int64_t)n, base);
    if (!overflow) return rt_pi(neg ? (rt_int)(0 - v) : (rt_int)v);
    return rt_val_to_pint(rt_big_from_digits(vals, (int64_t)n, base, neg ? 1 : 0));
}
