/* canopy runtime: list, tuple, dict, range, iterators, hashing, lazy sys.argv. */
#include "rt_internal.h"

#define PYHASH_MOD (((uint64_t)1 << 61) - 1)

static inline uint64_t rotl64(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }

#define SIPROUND                                                                                        \
    do {                                                                                                \
        v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32);                                   \
        v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;                                                        \
        v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;                                                        \
        v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32);                                   \
    } while (0)

uint64_t siphash13(const unsigned char *src, size_t n)
{
    uint64_t v0 = 0x736f6d6570736575ULL, v1 = 0x646f72616e646f6dULL, v2 = 0x6c7967656e657261ULL, v3 = 0x7465646279746573ULL;
    uint64_t b = (uint64_t)n << 56;
    size_t i = 0;
    while (n - i >= 8) {
        uint64_t m = 0;
        for (int j = 7; j >= 0; j--) m = (m << 8) | src[i + (size_t)j];
        v3 ^= m;
        SIPROUND;
        v0 ^= m;
        i += 8;
    }
    uint64_t t = 0;
    for (size_t j = 0; j < n - i; j++) t |= (uint64_t)src[i + j] << (8 * j);
    b |= t;
    v3 ^= b;
    SIPROUND;
    v0 ^= b;
    v2 ^= 0xff;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    return (v0 ^ v1) ^ (v2 ^ v3);
}

size_t set_u8_decode(const unsigned char *p, size_t avail, uint32_t *out)
{
    unsigned c = p[0];
    size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (len > avail) len = 1;
    if (len == 1) { *out = c; return 1; }
    uint32_t cp = len == 2 ? (c & 0x1Fu) : len == 3 ? (c & 0x0Fu) : (c & 0x07u);
    for (size_t k = 1; k < len; k++) cp = (cp << 6) | (p[k] & 0x3Fu);
    *out = cp;
    return len;
}

static unsigned char *set_hbuf;
static size_t set_hcap;

int64_t str_py_hash(rt_str s)
{
    if (s.len == 0) return 0;
    const unsigned char *p = (const unsigned char *)s.p;
    size_t len = (size_t)s.len;
    bool ascii = true;
    for (size_t i = 0; i < len; i++) if (p[i] >= 0x80) { ascii = false; break; }
    uint64_t h;
    if (ascii) h = siphash13(p, len);
    else {
        size_t ncp = 0;
        uint32_t maxcp = 0, c;
        for (size_t k = 0; k < len;) { k += set_u8_decode(p + k, len - k, &c); ncp++; if (c > maxcp) maxcp = c; }
        size_t w = maxcp < 256 ? 1 : maxcp < 65536 ? 2 : 4;
        if (ncp * w > set_hcap) {
            set_hcap = ncp * w * 2;
            set_hbuf = realloc(set_hbuf, set_hcap);
            if (!set_hbuf) rt_fail("MemoryError", "");
        }
        size_t o = 0;
        for (size_t k = 0; k < len;) {
            k += set_u8_decode(p + k, len - k, &c);
            for (size_t j = 0; j < w; j++) set_hbuf[o++] = (unsigned char)(c >> (8 * j));
        }
        h = siphash13(set_hbuf, ncp * w);
    }
    int64_t r = (int64_t)h;
    return r == -1 ? -2 : r;
}

int64_t int_py_hash(int64_t v)
{
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    u = (u & PYHASH_MOD) + (u >> 61);
    if (u >= PYHASH_MOD) u -= PYHASH_MOD;
    int64_t r = v < 0 ? -(int64_t)u : (int64_t)u;
    return r == -1 ? -2 : r;
}

int64_t float_py_hash(double v)
{
    if (!isfinite(v)) { if (isinf(v)) return v > 0 ? 314159 : -314159; return 0; }
    int e;
    double m = frexp(v, &e);
    int sign = 1;
    if (m < 0) { sign = -1; m = -m; }
    uint64_t x = 0;
    while (m != 0.0) {
        x = ((x << 28) & PYHASH_MOD) | (x >> (61 - 28));
        m *= 268435456.0;
        e -= 28;
        uint64_t y = (uint64_t)m;
        m -= (double)y;
        x += y;
        if (x >= PYHASH_MOD) x -= PYHASH_MOD;
    }
    e = e >= 0 ? e % 61 : 60 - ((-1 - e) % 61);
    x = ((x << e) & PYHASH_MOD) | (x >> (61 - e));
    int64_t r = (int64_t)x * sign;
    return r == -1 ? -2 : r;
}

#define rt_enter() rt_nest_enter()
#define rt_leave() rt_nest_leave()
#include "rt_cont.inc"
#undef rt_enter
#undef rt_leave

int64_t py_hash(rt_val v, const char **bad)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT: return int_py_hash(rt_val_i48(v));
    case RT_T_BOOL: return rt_val_i48(v) ? 1 : 0;
    case RT_T_FLOAT: return float_py_hash(rt_val_flt(v));
    case RT_T_COMPLEX: return rt_complex_ops->py_hash(rt_val_complex_ptr(v));
    case RT_T_NONE: return 4238894112LL;
    case RT_T_BIG: return rt_big_hash(v);
    case RT_T_STR: {
        const rt_str_box *sb = (const rt_str_box *)rt_val_str_ptr(v);
        if (sb->py_hash != -1) return sb->py_hash;
        int64_t h = str_py_hash(sb->s);
        ((rt_str_box *)(uintptr_t)sb)->py_hash = h;
        return h;
    }
    case RT_T_TUPLE: {
        rt_tuple *t = rt_val_tuple_ptr(v);
        if (t->py_hash != -1) return t->py_hash;
        const uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL, P5 = 2870177450012600261ULL;
        uint64_t acc = P5;
        rt_nest_enter();
        for (int64_t i = 0; i < t->len; i++) {
            uint64_t lane = (uint64_t)py_hash(t->items[i], bad);
            if (*bad) { rt_nest_leave(); return 0; }
            acc += lane * P2;
            acc = (acc << 31) | (acc >> 33);
            acc *= P1;
        }
        rt_nest_leave();
        acc += (uint64_t)t->len ^ (P5 ^ 3527539ULL);
        int64_t r = (acc == (uint64_t)-1) ? 1546275796 : (int64_t)acc;
        t->py_hash = r;
        return r;
    }
    case RT_T_BYTES: return rt_bytes_ops->hash(v);
    case RT_T_MEMVIEW:
        if (!rt_val_bytes_ptr(v)->ro) { *bad = "memoryview"; return 0; }
        return rt_bytes_ops->hash(v);
    case RT_T_SET:
        if (!rt_val_set_ptr(v)->frozen) { *bad = "set"; return 0; }
        return rt_set_ops->frozen_hash(rt_val_set_ptr(v));
    case RT_T_OBJ: {
        int64_t ph;
        if (rt_cls_ops && rt_cls_ops->pl_obj_py_hash(v, bad, &ph)) return ph;
        return rt_obj_hash(v, bad);
    }
    case RT_T_PYOBJ: return rt_pybridge_ops ? rt_pybridge_ops->hash(v, bad) : 0;
    default: return val_hash(v, bad);
    }
}

rt_list *rt_get_argv(void)
{
    if (rt_argv) return rt_argv;
    int argc = rt_argc_raw;
    char **argv = rt_argv_raw;
    int count = argc > 0 ? argc : 1;
    rt_argv = rt_list_new_cap(count);
    rt_gc_add_root(&rt_argv, sizeof rt_argv);
    for (int i = 0; i < count; i++) {
        const char *a = (i < argc && argv[i]) ? argv[i] : "";
        size_t n = strlen(a), out = 0;
        char *buf = arena_alloc(3 * n + 1);
        for (size_t k = 0; k < n;) {
            size_t m = utf8_valid_len((const unsigned char *)a + k, n - k);
            if (m) {
                memcpy(buf + out, a + k, m);
                out += m;
                k += m;
            } else {
                unsigned b = (unsigned char)a[k++];
                buf[out++] = (char)0xED;
                buf[out++] = (char)(0x80 | (((0xDC00u + b) >> 6) & 0x3Fu));
                buf[out++] = (char)(0x80 | (b & 0x3Fu));
            }
        }
        rt_list_append(rt_argv, rt_val_str((rt_str){ buf, (int64_t)out }));
    }
    return rt_argv;
}
