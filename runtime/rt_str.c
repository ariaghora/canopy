/* canopy runtime: UTF-8 strings, growable string buffers, string/number conversion. */
#include "rt_internal.h"

rt_str make_str(const void *src, size_t n)
{
    if (n == 0) return RT_STR("");
    char *p = arena_alloc(n);
    memcpy(p, src, n);
    return (rt_str){ p, (int64_t)n };
}

_Noreturn void fail_with_repr(const char *name, const char *what, rt_str s)
{
    rt_str r = rt_str_repr(s);
    size_t wl = strlen(what);
    char *buf = arena_alloc(wl + (size_t)r.len + 1);
    memcpy(buf, what, wl);
    if (r.len) memcpy(buf + wl, r.p, (size_t)r.len);
    buf[wl + (size_t)r.len] = 0;
    rt_fail(name, buf);
}

/* ---------- strings ---------- */

rt_str rt_str_concat(rt_str a, rt_str b)
{
    if (b.len == 0) return a;
    if (a.len == 0) return b;
    if (a.len > INT64_MAX - b.len) rt_fail("MemoryError", "");
    char *p = arena_alloc((size_t)(a.len + b.len));
    memcpy(p, a.p, (size_t)a.len);
    memcpy(p + a.len, b.p, (size_t)b.len);
    return (rt_str){ p, a.len + b.len };
}

#define SBUF_MIN 256

typedef struct { char *base; size_t used, cap; int64_t ncp; } sbuf;
static sbuf *sbuf_tab;
static size_t sbuf_mask, sbuf_count;

static size_t sbuf_hash(const char *p)
{
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 29;
    return (size_t)x;
}

static sbuf *sbuf_find(const char *p)
{
    if (!sbuf_tab) return NULL;
    for (size_t i = sbuf_hash(p) & sbuf_mask;; i = (i + 1) & sbuf_mask) {
        sbuf *e = &sbuf_tab[i];
        if (e->base == p) return e;
        if (!e->base) return NULL;
    }
}

static void rt_sbuf_sweep(void);
static void sbuf_add(char *base, size_t used, size_t cap, int64_t ncp)
{
    if (!sbuf_tab || (sbuf_count + 1) * 2 > sbuf_mask + 1) {
        if (!sbuf_tab) rt_gc_add_sweep_hook(rt_sbuf_sweep);
        size_t ncap = sbuf_tab ? (sbuf_mask + 1) * 2 : 64;
        sbuf *nt = calloc(ncap, sizeof *nt);
        if (!nt) rt_fail("MemoryError", "");
        for (size_t k = 0; sbuf_tab && k <= sbuf_mask; k++) {
            if (!sbuf_tab[k].base) continue;
            size_t i = sbuf_hash(sbuf_tab[k].base) & (ncap - 1);
            while (nt[i].base) i = (i + 1) & (ncap - 1);
            nt[i] = sbuf_tab[k];
        }
        free(sbuf_tab);
        sbuf_tab = nt;
        sbuf_mask = ncap - 1;
    }
    size_t i = sbuf_hash(base) & sbuf_mask;
    while (sbuf_tab[i].base) i = (i + 1) & sbuf_mask;
    sbuf_tab[i] = (sbuf){ base, used, cap, ncp };
    sbuf_count++;
}

static void rt_sbuf_sweep(void)
{
    if (!sbuf_tab || sbuf_count == 0) return;
    size_t cap = sbuf_mask + 1;
    size_t live = 0;
    for (size_t k = 0; k < cap; k++) {
        if (sbuf_tab[k].base && rt_gc_is_marked(sbuf_tab[k].base)) live++;
    }
    if (live == sbuf_count) return;
    if (live == 0) {
        if (cap > 256) {
            free(sbuf_tab);
            sbuf_tab = NULL;
            sbuf_mask = 0;
        } else {
            memset(sbuf_tab, 0, cap * sizeof *sbuf_tab);
        }
        sbuf_count = 0;
        return;
    }
    size_t ncap = 64;
    while (ncap < live * 2) ncap <<= 1;
    sbuf *nt = calloc(ncap, sizeof *nt);
    if (nt) {
        size_t nmask = ncap - 1;
        for (size_t k = 0; k < cap; k++) {
            if (!sbuf_tab[k].base || !rt_gc_is_marked(sbuf_tab[k].base)) continue;
            size_t i = sbuf_hash(sbuf_tab[k].base) & nmask;
            while (nt[i].base) i = (i + 1) & nmask;
            nt[i] = sbuf_tab[k];
        }
        free(sbuf_tab);
        sbuf_tab = nt;
        sbuf_mask = nmask;
        sbuf_count = live;
        return;
    }
    for (size_t k = 0; k < cap; ) {
        if (sbuf_tab[k].base && !rt_gc_is_marked(sbuf_tab[k].base)) {
            size_t hole = k, cur = (k + 1) & sbuf_mask;
            sbuf_tab[hole].base = NULL;
            sbuf_count--;
            while (sbuf_tab[cur].base) {
                size_t want = sbuf_hash(sbuf_tab[cur].base) & sbuf_mask;
                if (((cur - want) & sbuf_mask) >= ((cur - hole) & sbuf_mask)) {
                    sbuf_tab[hole] = sbuf_tab[cur];
                    sbuf_tab[cur].base = NULL;
                    hole = cur;
                }
                cur = (cur + 1) & sbuf_mask;
            }
        } else {
            k++;
        }
    }
}

static int64_t cp_count(const char *p, int64_t len)
{
    int64_t n = 0;
    for (int64_t i = 0; i < len; i++) n += ((unsigned char)p[i] & 0xC0) != 0x80;
    return n;
}

rt_str rt_str_append(rt_str a, rt_str b)
{
    if (b.len == 0) return a;
    if (a.len == 0) return b;
    if (a.len > INT64_MAX - b.len) rt_fail("MemoryError", "");
    int64_t n = a.len + b.len;
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_sbuf_lock);
    sbuf *e = sbuf_find(a.p);
    if (e && e->used == (size_t)a.len && e->cap - e->used >= (size_t)b.len) {
        memcpy(e->base + e->used, b.p, (size_t)b.len);
        e->used = (size_t)n;
        e->ncp += cp_count(b.p, b.len);
        if (mt) rt_lock_release(&rt_sbuf_lock);
        return (rt_str){ a.p, n };
    }
    if (mt) rt_lock_release(&rt_sbuf_lock);
    if (n < SBUF_MIN) return rt_str_concat(a, b);
    size_t extra = n < ((int64_t)64 << 20) ? (size_t)n : (size_t)n / 2;
    size_t cap = (size_t)n + extra;
    if (cap < (size_t)n) cap = (size_t)n;
    char *p = rt_alloc_atomic(cap);
    memcpy(p, a.p, (size_t)a.len);
    memcpy(p + a.len, b.p, (size_t)b.len);
    int64_t total_ncp = rt_str_len(a) + cp_count(b.p, b.len);
    if (mt) rt_lock_acquire(&rt_sbuf_lock);
    sbuf_add(p, (size_t)n, cap, total_ncp);
    if (mt) rt_lock_release(&rt_sbuf_lock);
    return (rt_str){ p, n };
}

rt_str rt_str_repeat(rt_str s, rt_int n)
{
    if (n <= 0 || s.len == 0) return RT_STR("");
    if (n == 1) return s;
    int64_t total;
    if ((uint64_t)n > (uint64_t)INT64_MAX / (uint64_t)s.len) rt_fail("OverflowError", "repeated string is too long");
    total = s.len * n;
    if (total > ((int64_t)1 << 34)) rt_fail("MemoryError", "");
    char *p = arena_alloc((size_t)total);
    memcpy(p, s.p, (size_t)s.len);
    size_t have = (size_t)s.len;
    while (have < (size_t)total) {
        size_t c = have < (size_t)total - have ? have : (size_t)total - have;
        memcpy(p + have, p, c);
        have += c;
    }
    return (rt_str){ p, total };
}

rt_int rt_str_len(rt_str s)
{
    if (s.len >= SBUF_MIN) {
        bool mt = rt_mt_is_active();
        if (mt) rt_lock_acquire(&rt_sbuf_lock);
        const sbuf *e = sbuf_find(s.p);
        if (e && e->used == (size_t)s.len) {
            int64_t ncp = e->ncp;
            if (mt) rt_lock_release(&rt_sbuf_lock);
            return ncp;
        }
        if (mt) rt_lock_release(&rt_sbuf_lock);
    }
    return cp_count(s.p, s.len);
}

int rt_str_cmp(rt_str a, rt_str b)
{
    int64_t m = a.len < b.len ? a.len : b.len;
    int c = m ? memcmp(a.p, b.p, (size_t)m) : 0;
    if (c) return c < 0 ? -1 : 1;
    return a.len < b.len ? -1 : a.len > b.len ? 1 : 0;
}

rt_bool rt_str_in(rt_str needle, rt_str hay)
{
    if (needle.len == 0) return true;
    for (int64_t i = 0; i + needle.len <= hay.len; i++)
        if (hay.p[i] == needle.p[0] && memcmp(hay.p + i, needle.p, (size_t)needle.len) == 0) return true;
    return false;
}

rt_bool rt_str_eq(rt_str a, rt_str b)
{
    return a.len == b.len && (a.len == 0 || memcmp(a.p, b.p, (size_t)a.len) == 0);
}

static const char rt_str_digit_pairs[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

rt_str rt_int_to_str(rt_int v)
{
    if (v >= 0 && v < 100) return (rt_str){ rt_str_digit_pairs + v * 2 + (v < 10), v < 10 ? 1 : 2 };
    char b[24];
    return make_str(b, fmt_int(v, b));
}
rt_str rt_float_to_str(rt_float v) { char b[48]; return make_str(b, fmt_float(v, b)); }
rt_str rt_pint_to_str(rt_pint a) { return a.big ? rt_big_to_str_hook(rt_val_big(a.big)) : rt_int_to_str(a.i); }

/* ---------- string -> number ---------- */

static int space_len(const unsigned char *p, const unsigned char *end, bool ascii)
{
    unsigned char c = p[0];
    if (c == ' ' || (c >= 9 && c <= 13)) return 1;
    if (ascii) return 0;
    if (c >= 0x1c && c <= 0x1f) return 1;
    if (c == 0xc2 && p + 1 < end && (p[1] == 0x85 || p[1] == 0xa0)) return 2;
    if (p + 2 < end) {
        if (c == 0xe1 && p[1] == 0x9a && p[2] == 0x80) return 3;
        if (c == 0xe2 && p[1] == 0x80 && ((p[2] >= 0x80 && p[2] <= 0x8a) || p[2] == 0xa8 || p[2] == 0xa9 || p[2] == 0xaf)) return 3;
        if (c == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) return 3;
        if (c == 0xe3 && p[1] == 0x80 && p[2] == 0x80) return 3;
    }
    return 0;
}

void trim_spaces(rt_str s, const unsigned char **pp, const unsigned char **ep)
{
    const unsigned char *p = (const unsigned char *)s.p, *e = p + s.len;
    bool ascii = true;
    for (const unsigned char *q = p; q < e; q++) ascii &= *q < 0x80;
    for (int n; p < e && (n = space_len(p, e, ascii)) != 0;) p += n;
    for (bool again = true; again && e > p;) {
        again = false;
        for (int n = 1; n <= 3 && e - n >= p; n++)
            if (space_len(e - n, e, ascii) == n) { e -= n; again = true; break; }
    }
    *pp = p; *ep = e;
}

rt_str ascii_for_number(rt_str s)
{
    int64_t i = 0;
    while (i < s.len && (unsigned char)s.p[i] < 0x80) i++;
    if (i == s.len) return s;
    char *out = arena_alloc((size_t)s.len + 1);
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s.p, *e = p + s.len;
    while (p < e) {
        if (*p < 0x7f) { out[n++] = (char)*p++; continue; }
        int sp = space_len(p, e, false);
        if (sp) { out[n++] = ' '; p += sp; continue; }
        size_t w = utf8_valid_len(p, (size_t)(e - p));
        uint32_t cp = 0;
        if (w == 2) cp = (uint32_t)(p[0] & 0x1f) << 6 | (uint32_t)(p[1] & 0x3f);
        else if (w == 3) cp = (uint32_t)(p[0] & 0x0f) << 12 | (uint32_t)(p[1] & 0x3f) << 6 | (uint32_t)(p[2] & 0x3f);
        else if (w == 4) cp = (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3f) << 12 | (uint32_t)(p[2] & 0x3f) << 6 | (uint32_t)(p[3] & 0x3f);
        int dv = w >= 2 ? uni_decimal_digit(cp) : -1;
        out[n++] = dv >= 0 ? (char)('0' + dv) : '?';
        p += w ? w : 1;
    }
    return (rt_str){ out, (int64_t)n };
}

size_t scan_digits(const unsigned char **pp, const unsigned char *end, char *out)
{
    const unsigned char *p = *pp;
    size_t n = 0;
    while (p < end) {
        if (*p >= '0' && *p <= '9') out[n++] = (char)*p++;
        else if (*p == '_' && n > 0 && p + 1 < end && p[1] >= '0' && p[1] <= '9') p++;
        else break;
    }
    *pp = p;
    return n;
}

rt_int rt_str_to_int(rt_str s)
{
    const unsigned char *p, *e;
    rt_str t = ascii_for_number(s);
    trim_spaces(t, &p, &e);
    bool neg = false;
    if (p < e && (*p == '+' || *p == '-')) neg = *p++ == '-';
    char *digits = arena_alloc((size_t)s.len + 1);
    size_t n = scan_digits(&p, e, digits);
    if (n == 0 || p != e) fail_with_repr("ValueError", "invalid literal for int() with base 10: ", s);
    uint64_t v = 0, limit = neg ? (uint64_t)1 << 63 : ((uint64_t)1 << 63) - 1;
    for (size_t i = 0; i < n; i++) {
        unsigned dgt = (unsigned)(digits[i] - '0');
        if (v > (limit - dgt) / 10) rt_overflow();
        v = v * 10 + dgt;
    }
    return neg ? (rt_int)(0 - v) : (rt_int)v;
}

static int digit_value(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

rt_int str_to_int_base(rt_str orig, int base)
{
    const int given = base;
    rt_str s = ascii_for_number(orig);
    const unsigned char *p, *e;
    trim_spaces(s, &p, &e);
    bool neg = false, old_octal = false, overflow = false;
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
    size_t n = 0;
    bool after_us = false;
    for (; p < e; p++) {
        if (*p == '_') {
            if (n == 0 || after_us) break;
            after_us = true;
            continue;
        }
        int dv = digit_value(*p);
        if (dv >= base) break;
        if (v > (limit - (uint64_t)dv) / (uint64_t)base) overflow = true;
        else v = v * (uint64_t)base + (uint64_t)dv;
        after_us = false;
        n++;
    }
    if (n == 0 || after_us || p != e || (old_octal && v != 0)) {
        char pre[64];
        snprintf(pre, sizeof pre, "invalid literal for int() with base %d: ", given);
        fail_with_repr("ValueError", pre, orig);
    }
    if (overflow) rt_overflow();
    return neg ? (rt_int)(0 - v) : (rt_int)v;
}

static bool ieq(const unsigned char *p, const unsigned char *e, const char *word)
{
    size_t n = strlen(word);
    if ((size_t)(e - p) != n) return false;
    for (size_t i = 0; i < n; i++) if ((p[i] | 0x20) != (unsigned char)word[i]) return false;
    return true;
}

rt_float rt_str_to_float(rt_str s)
{
    const unsigned char *p, *e;
    rt_str t = ascii_for_number(s);
    trim_spaces(t, &p, &e);
    bool neg = false;
    if (p < e && (*p == '+' || *p == '-')) neg = *p++ == '-';
    if (ieq(p, e, "inf") || ieq(p, e, "infinity")) return neg ? -HUGE_VAL : HUGE_VAL;
    if (ieq(p, e, "nan")) return neg ? -NAN : NAN;
    char *buf = arena_alloc((size_t)s.len + 3), *o = buf;
    if (neg) *o++ = '-';
    size_t ni = scan_digits(&p, e, o);
    o += ni;
    size_t nf = 0;
    if (p < e && *p == '.') {
        p++;
        *o++ = '.';
        nf = scan_digits(&p, e, o);
        o += nf;
    }
    bool ok = ni + nf > 0;
    if (ok && p < e && (*p == 'e' || *p == 'E')) {
        p++;
        *o++ = 'e';
        if (p < e && (*p == '+' || *p == '-')) *o++ = (char)*p++;
        size_t nx = scan_digits(&p, e, o);
        o += nx;
        ok = nx > 0;
    }
    if (!ok || p != e) fail_with_repr("ValueError", "could not convert string to float: ", s);
    *o = 0;
    return strtod(buf, NULL);
}

#include "rt_str.inc"
