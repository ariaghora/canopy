/* canopy runtime: native core `binascii` (CPython 3.15.3 Modules/binascii.c).
 * Included by rt_core_binascii.c (and rt.c amalgamation). Decoupled via rt_reg_mod_binascii() so
 * programs that never import binascii link zero bytes of this translation unit.
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>

/* ---------- exceptions ---------- */

static rt_class *ba_error_bases[1] = { &rt_exc_ValueError };
static rt_class ba_error_class = {
    .name = "Error",
    .size = sizeof(struct rt_exc),
    .bases = ba_error_bases,
    .nbases = 1,
};

static rt_class *ba_incomplete_bases[1] = { &rt_exc_Exception };
static rt_class ba_incomplete_class = {
    .name = "Incomplete",
    .size = sizeof(struct rt_exc),
    .bases = ba_incomplete_bases,
    .nbases = 1,
};

static int ba_classes_ready;

static void ba_init_classes(void)
{
    if (ba_classes_ready) return;
    ba_classes_ready = 1;
    rt_class_init(&ba_error_class);
    rt_class_init(&ba_incomplete_class);
    ntab_put((ntab **)&ba_error_class.extra, rt_name_c("__module__"), sys_cstr("binascii"));
    ntab_put((ntab **)&ba_incomplete_class.extra, rt_name_c("__module__"), sys_cstr("binascii"));
}

static _Noreturn void ba_error(const char *msg)
{
    ba_init_classes();
    rt_val arg = sys_cstr(msg);
    rt_raise_val(exc_new_instance(&ba_error_class, &arg, 1));
}

static _Noreturn void ba_error_fmt(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) buf[0] = '\0';
    ba_error(buf);
}

/* ---------- alphabet constants ---------- */

static const unsigned char ba_alpha_base64[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const unsigned char ba_alpha_urlsafe_base64[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const unsigned char ba_alpha_uu[65] =
    " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_";
static const unsigned char ba_alpha_binhex[65] =
    "!\"#$%&'()*+,-012345689@ABCDEFGHIJKLMNPQRSTUVXYZ[`abcdefhijklmpqr";
static const unsigned char ba_alpha_crypt[65] =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
static const unsigned char ba_alpha_base32[33] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
static const unsigned char ba_alpha_base32hex[33] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUV";
static const unsigned char ba_alpha_base85[86] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&()*+-;<=>?@^_`{|}~";
static const unsigned char ba_alpha_ascii85[86] =
    "!\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstu";
static const unsigned char ba_alpha_z85[86] =
    "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+=^!/*?&<>()[]{}@%$#";

/* ---------- GC-safe output buffer ---------- */

typedef struct {
    unsigned char *p;
    int64_t len;
    int64_t cap;
} ba_buf;

static void ba_buf_init(ba_buf *b, int64_t cap)
{
    if (cap < 16) cap = 16;
    b->p = (unsigned char *)rt_alloc_atomic((size_t)cap);
    b->len = 0;
    b->cap = cap;
}

static void ba_buf_grow(ba_buf *b, int64_t need)
{
    if (b->len + need <= b->cap) return;
    int64_t ncap = b->cap;
    while (ncap < b->len + need) {
        if (ncap > INT64_MAX / 2) rt_fail("MemoryError", "");
        ncap *= 2;
    }
    unsigned char *np = (unsigned char *)rt_alloc_atomic((size_t)ncap);
    if (b->len > 0) memcpy(np, b->p, (size_t)b->len);
    b->p = np;
    b->cap = ncap;
}

static void ba_buf_putc(ba_buf *b, unsigned char c)
{
    if (b->len >= b->cap) ba_buf_grow(b, 1);
    b->p[b->len++] = c;
}

static void ba_buf_put(ba_buf *b, const void *src, int64_t n)
{
    if (n <= 0) return;
    if (b->len + n > b->cap) ba_buf_grow(b, n);
    memcpy(b->p + b->len, src, (size_t)n);
    b->len += n;
}

static rt_val ba_buf_finish(const ba_buf *b)
{
    return rt_bytes_from(b->p, b->len);
}

/* ---------- argument extraction helpers ---------- */

static void ba_need_bytes(rt_val v, const unsigned char **p, int64_t *n)
{
    if (by_flat(v, p, n)) return;
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
            *p = cp;
            *n = clen;
            return;
        }
    }
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(v));
}

static void ba_need_ascii_buf(rt_val v, const unsigned char **p, int64_t *n)
{
    if (rt_val_is_str(v)) {
        const unsigned char *sp = (const unsigned char *)rt_val_str_ptr(v)->p;
        int64_t sl = rt_val_str_ptr(v)->len;
        for (int64_t i = 0; i < sl; i++) {
            if (sp[i] >= 0x80U) {
                rt_fail("ValueError", "string argument should contain only ASCII characters");
            }
        }
        *p = sp;
        *n = sl;
        return;
    }
    if (by_flat(v, p, n)) return;
    if (rt_ctypes_get_buf) {
        unsigned char *cp = NULL;
        int64_t clen = 0;
        int cro = 0;
        if (rt_ctypes_get_buf(v, &cp, &clen, &cro)) {
            *p = cp;
            *n = clen;
            return;
        }
    }
    rt_fail_fmt("TypeError", "argument should be bytes, buffer or ASCII string, not '%s'", tag_name(v));
}

static int ba_bool_arg(rt_val v, int def)
{
    if (rt_val_is_dummy(v)) return def;
    return rt_val_truthy(v) ? 1 : 0;
}

static int64_t ba_int_arg(rt_val v)
{
    if (rt_val_is_int(v)) return rt_val_i48(v);
    if (rt_val_is_bool(v)) return rt_val_bval(v) ? 1 : 0;
    { rt_int _i; if (rt_big_to_i64(v, &_i)) return _i; }
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            return ba_int_arg(idx);
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static int64_t ba_wrapcol_arg(rt_val v)
{
    if (rt_val_is_dummy(v)) return 0;
    int64_t w = ba_int_arg(v);
    if (w < 0) rt_fail("ValueError", "Cannot convert negative int");
    return w;
}

static uint32_t ba_u32_mask_arg(rt_val v)
{
    if (rt_val_is_int(v)) return (uint32_t)(uint64_t)rt_val_i48(v);
    if (rt_val_is_bool(v)) return rt_val_bval(v) ? 1U : 0U;
    if (rt_val_is_big(v)) {
        bview bv;
        bv_set(&bv, v);
        uint32_t lo = bv.n > 0 ? bv.d[0] : 0U;
        if (bv.neg) lo = (uint32_t)(0U - lo);
        return lo;
    }
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            return ba_u32_mask_arg(idx);
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static int ba_build_ignore(rt_val v, unsigned char ign[256])
{
    memset(ign, 0, 256);
    if (rt_val_is_dummy(v)) return 0;
    const unsigned char *p = NULL;
    int64_t n = 0;
    ba_need_bytes(v, &p, &n);
    for (int64_t i = 0; i < n; i++) ign[p[i]] = 1;
    return 1;
}

static const unsigned char *ba_get_alphabet(rt_val v, const unsigned char *def_alpha, int64_t expected_len)
{
    if (rt_val_is_dummy(v)) return def_alpha;
    const unsigned char *p = NULL;
    int64_t n = 0;
    ba_need_bytes(v, &p, &n);
    if (n != expected_len) {
        rt_fail_fmt("ValueError", "alphabet must have length %lld", (long long)expected_len);
    }
    return p;
}

/* ---------- base64 ---------- */

static rt_val ba_b2a_base64(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int padded = ba_bool_arg(a[1], 1);
    int64_t wrapcol = ba_wrapcol_arg(a[2]);
    int newline = ba_bool_arg(a[3], 1);
    const unsigned char *alpha = ba_get_alphabet(a[4], ba_alpha_base64, 64);

    if (wrapcol > 0) {
        wrapcol = (wrapcol / 4) * 4;
        if (wrapcol < 4) wrapcol = 4;
    }

    int64_t out_est = ((slen + 2) / 3) * 4 + 2;
    if (wrapcol > 0 && out_est > wrapcol) out_est += out_est / wrapcol + 2;
    ba_buf out;
    ba_buf_init(&out, out_est);

    int64_t col = 0;
    int64_t i = 0;
    while (i + 3 <= slen) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | (uint32_t)src[i + 2];
        ba_buf_putc(&out, alpha[(v >> 18) & 63U]);
        ba_buf_putc(&out, alpha[(v >> 12) & 63U]);
        ba_buf_putc(&out, alpha[(v >> 6) & 63U]);
        ba_buf_putc(&out, alpha[v & 63U]);
        col += 4;
        i += 3;
    }

    int64_t rem = slen - i;
    if (rem > 0) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        if (rem == 1) {
            uint32_t v = (uint32_t)src[i];
            ba_buf_putc(&out, alpha[(v >> 2) & 63U]);
            ba_buf_putc(&out, alpha[(v << 4) & 63U]);
            if (padded) {
                ba_buf_putc(&out, '=');
                ba_buf_putc(&out, '=');
            }
        } else {
            uint32_t v = ((uint32_t)src[i] << 8) | (uint32_t)src[i + 1];
            ba_buf_putc(&out, alpha[(v >> 10) & 63U]);
            ba_buf_putc(&out, alpha[(v >> 4) & 63U]);
            ba_buf_putc(&out, alpha[(v << 2) & 63U]);
            if (padded) ba_buf_putc(&out, '=');
        }
    }

    if (newline) ba_buf_putc(&out, '\n');
    return ba_buf_finish(&out);
}

static rt_val ba_a2b_base64(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);

    unsigned char ign[256];
    int has_ign = ba_build_ignore(a[4], ign);
    int strict = ba_bool_arg(a[1], has_ign ? 1 : 0);
    int padded = ba_bool_arg(a[2], 1);
    const unsigned char *alpha = ba_get_alphabet(a[3], ba_alpha_base64, 64);
    int canonical = ba_bool_arg(a[5], 0);

    unsigned char rev[256];
    memset(rev, 255, sizeof rev);
    for (unsigned int k = 0; k < 64; k++) rev[alpha[k]] = (unsigned char)k;

    ba_buf out;
    ba_buf_init(&out, (slen / 4) * 3 + 4);

    uint32_t acc = 0;
    int quad_pos = 0;
    int pads = 0;
    int64_t data_chars = 0;

    for (int64_t i = 0; i < slen; i++) {
        unsigned char c = src[i];
        unsigned char val = rev[c];
        if (val != 255U) {
            if (strict && pads > 0) ba_error("Excess data after padding");
            pads = 0;
            acc = (acc << 6) | (uint32_t)val;
            quad_pos++;
            data_chars++;
            if (quad_pos == 4) {
                ba_buf_putc(&out, (unsigned char)((acc >> 16) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((acc >> 8) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)(acc & 0xFFU));
                acc = 0;
                quad_pos = 0;
            }
            continue;
        }
        if (c == '=') {
            if (strict) {
                if (!padded) ba_error("Padding not allowed");
                if (data_chars == 0) ba_error("Leading padding not allowed");
                if (quad_pos == 0 || quad_pos + pads >= 4) ba_error("Excess padding not allowed");
                pads++;
            } else {
                pads++;
            }
            continue;
        }
        if (strict) {
            if (ign[c]) continue;
            ba_error("Only base64 data is allowed");
        }
    }

    if (quad_pos == 1) {
        ba_error_fmt("Invalid base64-encoded string: number of data characters (%lld) cannot be 1 more than a multiple of 4",
                     (long long)data_chars);
    } else if (quad_pos == 2) {
        if (padded && pads < 2) ba_error("Incorrect padding");
        if (canonical && (acc & 0x0FU) != 0U) ba_error("Non-zero padding bits");
        ba_buf_putc(&out, (unsigned char)((acc >> 4) & 0xFFU));
    } else if (quad_pos == 3) {
        if (padded && pads < 1) ba_error("Incorrect padding");
        if (canonical && (acc & 0x03U) != 0U) ba_error("Non-zero padding bits");
        ba_buf_putc(&out, (unsigned char)((acc >> 10) & 0xFFU));
        ba_buf_putc(&out, (unsigned char)((acc >> 2) & 0xFFU));
    }

    return ba_buf_finish(&out);
}

/* ---------- base32 ---------- */

static rt_val ba_b2a_base32(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int padded = ba_bool_arg(a[1], 1);
    int64_t wrapcol = ba_wrapcol_arg(a[2]);
    const unsigned char *alpha = ba_get_alphabet(a[3], ba_alpha_base32, 32);

    if (wrapcol > 0) {
        wrapcol = (wrapcol / 8) * 8;
        if (wrapcol < 8) wrapcol = 8;
    }

    int64_t out_est = ((slen + 4) / 5) * 8 + 2;
    if (wrapcol > 0 && out_est > wrapcol) out_est += out_est / wrapcol + 2;
    ba_buf out;
    ba_buf_init(&out, out_est);

    int64_t col = 0;
    int64_t i = 0;
    while (i + 5 <= slen) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        uint64_t v = ((uint64_t)src[i] << 32) | ((uint64_t)src[i + 1] << 24) |
                     ((uint64_t)src[i + 2] << 16) | ((uint64_t)src[i + 3] << 8) | (uint64_t)src[i + 4];
        for (int s = 35; s >= 0; s -= 5) ba_buf_putc(&out, alpha[(v >> s) & 31U]);
        col += 8;
        i += 5;
    }

    int64_t rem = slen - i;
    if (rem > 0) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        uint64_t v = 0;
        for (int64_t k = 0; k < rem; k++) v |= ((uint64_t)src[i + k]) << (32 - 8 * k);
        static const int digits_for_rem[5] = { 0, 2, 4, 5, 7 };
        int nd = digits_for_rem[rem];
        for (int k = 0; k < nd; k++) {
            ba_buf_putc(&out, alpha[(v >> (35 - 5 * k)) & 31U]);
        }
        if (padded) {
            for (int k = nd; k < 8; k++) ba_buf_putc(&out, '=');
        }
    }

    return ba_buf_finish(&out);
}

static rt_val ba_a2b_base32(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);
    int padded = ba_bool_arg(a[1], 1);
    const unsigned char *alpha = ba_get_alphabet(a[2], ba_alpha_base32, 32);
    unsigned char ign[256];
    ba_build_ignore(a[3], ign);
    int canonical = ba_bool_arg(a[4], 0);

    unsigned char rev[256];
    memset(rev, 255, sizeof rev);
    for (unsigned int k = 0; k < 32; k++) rev[alpha[k]] = (unsigned char)k;

    ba_buf out;
    ba_buf_init(&out, (slen / 8) * 5 + 8);

    uint64_t acc = 0;
    int pos = 0;
    int pads = 0;
    int64_t data_chars = 0;

    for (int64_t i = 0; i < slen; i++) {
        unsigned char c = src[i];
        unsigned char val = rev[c];
        if (val != 255U) {
            if (pads > 0) ba_error("Excess data after padding");
            acc = (acc << 5) | (uint64_t)val;
            pos++;
            data_chars++;
            if (pos == 8) {
                ba_buf_putc(&out, (unsigned char)((acc >> 32) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((acc >> 24) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((acc >> 16) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((acc >> 8) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)(acc & 0xFFU));
                acc = 0;
                pos = 0;
            }
            continue;
        }
        if (c == '=') {
            if (!padded) ba_error("Padding not allowed");
            if (data_chars == 0) ba_error("Leading padding not allowed");
            if (pos == 0 || pos + pads >= 8) ba_error("Excess padding not allowed");
            pads++;
            continue;
        }
        if (ign[c]) continue;
        ba_error("Only base32 data is allowed");
    }

    if (pos == 1 || pos == 3 || pos == 6) {
        ba_error_fmt("Invalid base32-encoded string: number of data characters (%lld) cannot be 1, 3, or 6 more than a multiple of 8",
                     (long long)data_chars);
    } else if (pos > 0) {
        int need_pads = 8 - pos;
        if (padded && pads != need_pads) ba_error("Incorrect padding");
        if (pos == 2) {
            if (canonical && (acc & 0x03U) != 0U) ba_error("Non-zero padding bits");
            ba_buf_putc(&out, (unsigned char)((acc >> 2) & 0xFFU));
        } else if (pos == 4) {
            if (canonical && (acc & 0x0FU) != 0U) ba_error("Non-zero padding bits");
            ba_buf_putc(&out, (unsigned char)((acc >> 12) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 4) & 0xFFU));
        } else if (pos == 5) {
            if (canonical && (acc & 0x01U) != 0U) ba_error("Non-zero padding bits");
            ba_buf_putc(&out, (unsigned char)((acc >> 17) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 9) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 1) & 0xFFU));
        } else if (pos == 7) {
            if (canonical && (acc & 0x07U) != 0U) ba_error("Non-zero padding bits");
            ba_buf_putc(&out, (unsigned char)((acc >> 27) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 19) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 11) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((acc >> 3) & 0xFFU));
        }
    }

    return ba_buf_finish(&out);
}

/* ---------- base85 & ascii85 ---------- */

static void ba_encode_u32_base85(uint32_t w, const unsigned char *alpha, unsigned char out5[5])
{
    out5[4] = alpha[w % 85U]; w /= 85U;
    out5[3] = alpha[w % 85U]; w /= 85U;
    out5[2] = alpha[w % 85U]; w /= 85U;
    out5[1] = alpha[w % 85U]; w /= 85U;
    out5[0] = alpha[w];
}

static rt_val ba_b2a_base85(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int pad = ba_bool_arg(a[1], 0);
    int64_t wrapcol = ba_wrapcol_arg(a[2]);
    const unsigned char *alpha = ba_get_alphabet(a[3], ba_alpha_base85, 85);

    if (wrapcol > 0) {
        wrapcol = (wrapcol / 5) * 5;
        if (wrapcol < 5) wrapcol = 5;
    }

    int64_t out_est = ((slen + 3) / 4) * 5 + 2;
    if (wrapcol > 0 && out_est > wrapcol) out_est += out_est / wrapcol + 2;
    ba_buf out;
    ba_buf_init(&out, out_est);

    int64_t col = 0;
    int64_t i = 0;
    unsigned char grp[5];
    while (i + 4 <= slen) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        uint32_t w = ((uint32_t)src[i] << 24) | ((uint32_t)src[i + 1] << 16) |
                     ((uint32_t)src[i + 2] << 8) | (uint32_t)src[i + 3];
        ba_encode_u32_base85(w, alpha, grp);
        ba_buf_put(&out, grp, 5);
        col += 5;
        i += 4;
    }

    int64_t rem = slen - i;
    if (rem > 0) {
        if (wrapcol > 0 && col >= wrapcol) {
            ba_buf_putc(&out, '\n');
            col = 0;
        }
        uint32_t w = 0;
        for (int64_t k = 0; k < rem; k++) w |= ((uint32_t)src[i + k]) << (24 - 8 * k);
        ba_encode_u32_base85(w, alpha, grp);
        ba_buf_put(&out, grp, pad ? 5 : rem + 1);
    }

    return ba_buf_finish(&out);
}

static rt_val ba_a2b_base85(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);
    const unsigned char *alpha = ba_get_alphabet(a[1], ba_alpha_base85, 85);
    unsigned char ign[256];
    ba_build_ignore(a[2], ign);
    int canonical = ba_bool_arg(a[3], 0);

    unsigned char rev[256];
    memset(rev, 255, sizeof rev);
    for (unsigned int k = 0; k < 85; k++) rev[alpha[k]] = (unsigned char)k;

    ba_buf out;
    ba_buf_init(&out, (slen / 5) * 4 + 4);

    uint64_t acc = 0;
    int gpos = 0;
    int64_t hunk_start = 0;
    unsigned char gdigits[5];

    for (int64_t i = 0; i < slen; i++) {
        unsigned char c = src[i];
        unsigned char val = rev[c];
        if (val == 255U) {
            if (ign[c]) continue;
            ba_error_fmt("bad Base85 character at position %lld", (long long)i);
        }
        if (gpos == 0) hunk_start = i;
        gdigits[gpos] = val;
        acc = acc * 85U + (uint64_t)val;
        gpos++;
        if (gpos == 5) {
            if (acc > UINT64_C(0xFFFFFFFF)) {
                ba_error_fmt("Base85 overflow in hunk starting at byte %lld", (long long)hunk_start);
            }
            uint32_t w = (uint32_t)acc;
            ba_buf_putc(&out, (unsigned char)((w >> 24) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((w >> 16) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)((w >> 8) & 0xFFU));
            ba_buf_putc(&out, (unsigned char)(w & 0xFFU));
            acc = 0;
            gpos = 0;
        }
    }

    if (gpos == 1) {
        ba_error("Incomplete Base85 group");
    } else if (gpos > 1) {
        for (int k = gpos; k < 5; k++) acc = acc * 85U + 84U;
        if (acc > UINT64_C(0xFFFFFFFF)) {
            ba_error_fmt("Base85 overflow in hunk starting at byte %lld", (long long)hunk_start);
        }
        uint32_t w = (uint32_t)acc;
        int nbytes = gpos - 1;
        if (canonical) {
            uint32_t mask = (nbytes == 1) ? 0xFF000000U : (nbytes == 2) ? 0xFFFF0000U : 0xFFFFFF00U;
            uint32_t cw = w & mask;
            unsigned char c5[5];
            c5[4] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[3] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[2] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[1] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[0] = (unsigned char)cw;
            for (int k = 0; k < gpos; k++) {
                if (c5[k] != gdigits[k]) ba_error("Non-zero padding bits");
            }
        }
        for (int k = 0; k < nbytes; k++) {
            ba_buf_putc(&out, (unsigned char)((w >> (24 - 8 * k)) & 0xFFU));
        }
    }

    return ba_buf_finish(&out);
}

static void ba_a85_emit_byte(ba_buf *out, int64_t wrapcol, int64_t *col, unsigned char c)
{
    if (wrapcol > 0 && *col >= wrapcol) {
        ba_buf_putc(out, '\n');
        *col = 0;
    }
    ba_buf_putc(out, c);
    (*col)++;
}

static rt_val ba_b2a_ascii85(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int foldspaces = ba_bool_arg(a[1], 0);
    int64_t wrapcol = ba_wrapcol_arg(a[2]);
    int pad = ba_bool_arg(a[3], 0);
    int adobe = ba_bool_arg(a[4], 0);

    if (adobe && wrapcol > 0 && wrapcol < 2) wrapcol = 2;

    int64_t out_est = ((slen + 3) / 4) * 5 + 8;
    if (wrapcol > 0 && out_est > wrapcol) out_est += out_est / wrapcol + 4;
    ba_buf out;
    ba_buf_init(&out, out_est);

    int64_t col = 0;
    if (adobe) {
        ba_buf_putc(&out, '<');
        ba_buf_putc(&out, '~');
        col = 2;
    }

    int64_t i = 0;
    unsigned char grp[5];
    while (i + 4 <= slen) {
        uint32_t w = ((uint32_t)src[i] << 24) | ((uint32_t)src[i + 1] << 16) |
                     ((uint32_t)src[i + 2] << 8) | (uint32_t)src[i + 3];
        if (w == 0U) {
            ba_a85_emit_byte(&out, wrapcol, &col, 'z');
        } else if (foldspaces && w == 0x20202020U) {
            ba_a85_emit_byte(&out, wrapcol, &col, 'y');
        } else {
            ba_encode_u32_base85(w, ba_alpha_ascii85, grp);
            for (int k = 0; k < 5; k++) ba_a85_emit_byte(&out, wrapcol, &col, grp[k]);
        }
        i += 4;
    }

    int64_t rem = slen - i;
    if (rem > 0) {
        uint32_t w = 0;
        for (int64_t k = 0; k < rem; k++) w |= ((uint32_t)src[i + k]) << (24 - 8 * k);
        if (pad && w == 0U) {
            ba_a85_emit_byte(&out, wrapcol, &col, 'z');
        } else {
            ba_encode_u32_base85(w, ba_alpha_ascii85, grp);
            int emit_n = pad ? 5 : (int)(rem + 1);
            for (int k = 0; k < emit_n; k++) ba_a85_emit_byte(&out, wrapcol, &col, grp[k]);
        }
    }

    if (adobe) {
        if (wrapcol > 0 && col + 2 > wrapcol) ba_buf_putc(&out, '\n');
        ba_buf_putc(&out, '~');
        ba_buf_putc(&out, '>');
    }

    return ba_buf_finish(&out);
}

static rt_val ba_a2b_ascii85(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);
    int foldspaces = ba_bool_arg(a[1], 0);
    int adobe = ba_bool_arg(a[2], 0);
    unsigned char ign[256];
    ba_build_ignore(a[3], ign);
    int canonical = ba_bool_arg(a[4], 0);

    if (adobe) {
        if (slen < 2 || src[slen - 2] != '~' || src[slen - 1] != '>') {
            ba_error("Ascii85 encoded byte sequences must end with b'~>'");
        }
        slen -= 2;
        if (slen >= 2 && src[0] == '<' && src[1] == '~') {
            src += 2;
            slen -= 2;
        }
    }

    ba_buf out;
    ba_buf_init(&out, (slen / 5) * 4 + 16);

    uint64_t acc = 0;
    int gpos = 0;
    unsigned char gdigits[5];

    for (int64_t i = 0; i < slen; i++) {
        unsigned char c = src[i];
        if (c >= '!' && c <= 'u') {
            unsigned char val = (unsigned char)(c - '!');
            gdigits[gpos] = val;
            acc = acc * 85U + (uint64_t)val;
            gpos++;
            if (gpos == 5) {
                if (acc > UINT64_C(0xFFFFFFFF)) ba_error("Ascii85 overflow");
                if (canonical && acc == 0U) {
                    ba_error("Non-canonical encoding, use 'z' for all-zero groups");
                }
                uint32_t w = (uint32_t)acc;
                ba_buf_putc(&out, (unsigned char)((w >> 24) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((w >> 16) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)((w >> 8) & 0xFFU));
                ba_buf_putc(&out, (unsigned char)(w & 0xFFU));
                acc = 0;
                gpos = 0;
            }
        } else if (c == 'z') {
            if (gpos != 0) ba_error("'z' inside Ascii85 5-tuple");
            ba_buf_put(&out, "\0\0\0\0", 4);
        } else if (foldspaces && c == 'y') {
            if (gpos != 0) ba_error("'y' inside Ascii85 5-tuple");
            ba_buf_put(&out, "    ", 4);
        } else if (ign[c]) {
            continue;
        } else {
            char msg[64];
            if (c < 0x80U) {
                snprintf(msg, sizeof msg, "Non-Ascii85 digit found: %c", (char)c);
            } else {
                /* Encode codepoint c (Latin-1 byte) as UTF-8 for error message */
                unsigned char u8[3];
                u8[0] = (unsigned char)(0xC0U | (c >> 6));
                u8[1] = (unsigned char)(0x80U | (c & 0x3FU));
                u8[2] = '\0';
                snprintf(msg, sizeof msg, "Non-Ascii85 digit found: %s", (const char *)u8);
            }
            ba_error(msg);
        }
    }

    if (gpos == 1) {
        ba_error("Incomplete Ascii85 group");
    } else if (gpos > 1) {
        for (int k = gpos; k < 5; k++) acc = acc * 85U + 84U;
        if (acc > UINT64_C(0xFFFFFFFF)) ba_error("Ascii85 overflow");
        uint32_t w = (uint32_t)acc;
        int nbytes = gpos - 1;
        if (canonical) {
            uint32_t mask = (nbytes == 1) ? 0xFF000000U : (nbytes == 2) ? 0xFFFF0000U : 0xFFFFFF00U;
            uint32_t cw = w & mask;
            unsigned char c5[5];
            c5[4] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[3] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[2] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[1] = (unsigned char)(cw % 85U); cw /= 85U;
            c5[0] = (unsigned char)cw;
            for (int k = 0; k < gpos; k++) {
                if (c5[k] != gdigits[k]) ba_error("Non-zero padding bits");
            }
        }
        for (int k = 0; k < nbytes; k++) {
            ba_buf_putc(&out, (unsigned char)((w >> (24 - 8 * k)) & 0xFFU));
        }
    }

    return ba_buf_finish(&out);
}

/* ---------- hex (b2a_hex / hexlify, a2b_hex / unhexlify) ---------- */

static rt_val ba_b2a_hex(rt_val *a, int64_t n)
{
    (void)n;
    static const unsigned char hex[17] = "0123456789abcdef";
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);

    int has_sep = 0;
    unsigned char sepc = 0;
    int64_t bps = 1;

    if (!rt_val_is_dummy(a[1])) {
        if (rt_val_is_bytes(a[1])) {
            if (rt_val_bytes_ptr(a[1])->len != 1) rt_fail("ValueError", "sep must be length 1.");
            sepc = rt_val_bytes_ptr(a[1])->p[0];
            has_sep = 1;
        } else if (rt_val_is_str(a[1])) {
            /* Check UTF-8 codepoint count == 1 and codepoint <= 255 */
            const unsigned char *sp = (const unsigned char *)rt_val_str_ptr(a[1])->p;
            int64_t sl = rt_val_str_ptr(a[1])->len;
            if (sl == 0) rt_fail("ValueError", "sep must be length 1.");
            int clen = u8_lead_len(sp[0]);
            if (clen != sl) rt_fail("ValueError", "sep must be length 1.");
            uint32_t cp = 0;
            if (clen == 1) cp = sp[0];
            else if (clen == 2) cp = (((uint32_t)sp[0] & 0x1FU) << 6) | ((uint32_t)sp[1] & 0x3FU);
            else cp = 0x100U;
            if (cp > 0xFFU) rt_fail("ValueError", "sep must be ASCII.");
            sepc = (unsigned char)cp;
            has_sep = 1;
        } else if (rt_val_is_bytearray(a[1]) || rt_val_is_memview(a[1]) ||
                   rt_val_is_list(a[1]) || rt_val_is_tuple(a[1]) || rt_val_is_dict(a[1]) || rt_val_is_set(a[1])) {
            rt_fail("TypeError", "sep must be str or bytes.");
        } else {
            rt_fail_fmt("TypeError", "object of type '%s' has no len()", tag_name(a[1]));
        }
        bps = ba_int_arg(a[2]);
    } else if (!rt_val_is_dummy(a[2])) {
        (void)ba_int_arg(a[2]);
    }

    int64_t nseps = 0;
    int64_t abs_bps = 0;
    if (has_sep && bps != 0 && slen > 0) {
        abs_bps = bps < 0 ? (bps == INT64_MIN ? INT64_MAX : -bps) : bps;
        nseps = (slen - 1) / abs_bps;
    }

    ba_buf out;
    ba_buf_init(&out, slen * 2 + nseps);
    for (int64_t i = 0; i < slen; i++) {
        if (has_sep && i > 0 && bps != 0) {
            int emit = (bps > 0) ? ((slen - i) % abs_bps == 0) : (i % abs_bps == 0);
            if (emit) ba_buf_putc(&out, sepc);
        }
        unsigned char c = src[i];
        ba_buf_putc(&out, hex[c >> 4]);
        ba_buf_putc(&out, hex[c & 0x0FU]);
    }

    return ba_buf_finish(&out);
}

static int ba_hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static rt_val ba_a2b_hex(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);
    unsigned char ign[256];
    int has_ign = ba_build_ignore(a[1], ign);

    if (!has_ign) {
        if ((slen & 1) != 0) ba_error("Odd number of hexadecimal digits");
        ba_buf out;
        ba_buf_init(&out, slen / 2);
        for (int64_t i = 0; i < slen; i += 2) {
            int hi = ba_hex_digit(src[i]);
            int lo = ba_hex_digit(src[i + 1]);
            if (hi < 0 || lo < 0) ba_error("Non-hexadecimal digit found");
            ba_buf_putc(&out, (unsigned char)((hi << 4) | lo));
        }
        return ba_buf_finish(&out);
    }

    ba_buf out;
    ba_buf_init(&out, slen / 2 + 1);
    int hi = -1;
    for (int64_t i = 0; i < slen; i++) {
        int d = ba_hex_digit(src[i]);
        if (d < 0) {
            if (ign[src[i]]) continue;
            ba_error("Non-hexadecimal digit found");
        }
        if (hi < 0) {
            hi = d;
        } else {
            ba_buf_putc(&out, (unsigned char)((hi << 4) | d));
            hi = -1;
        }
    }
    if (hi >= 0) ba_error("Odd number of hexadecimal digits");
    return ba_buf_finish(&out);
}

/* ---------- uu ---------- */

static rt_val ba_b2a_uu(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int backtick = ba_bool_arg(a[1], 0);

    if (slen > 45) ba_error("At most 45 bytes at once");

    ba_buf out;
    ba_buf_init(&out, 2 + ((slen + 2) / 3) * 4);
    unsigned char lc = (unsigned char)(((unsigned int)slen + 32U) & 0x7FU);
    if (backtick && lc == ' ') lc = '`';
    ba_buf_putc(&out, lc);

    int64_t i = 0;
    while (i < slen) {
        unsigned int b0 = src[i];
        unsigned int b1 = (i + 1 < slen) ? src[i + 1] : 0U;
        unsigned int b2 = (i + 2 < slen) ? src[i + 2] : 0U;
        unsigned int vals[4];
        vals[0] = (b0 >> 2) & 63U;
        vals[1] = ((b0 << 4) | (b1 >> 4)) & 63U;
        vals[2] = ((b1 << 2) | (b2 >> 6)) & 63U;
        vals[3] = b2 & 63U;
        for (int k = 0; k < 4; k++) {
            unsigned char ch = (unsigned char)(vals[k] + 32U);
            if (backtick && ch == ' ') ch = '`';
            ba_buf_putc(&out, ch);
        }
        i += 3;
    }
    ba_buf_putc(&out, '\n');
    return ba_buf_finish(&out);
}

static rt_val ba_a2b_uu(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);

    if (slen == 0) ba_error("Missing length byte");

    int64_t bin_len = ((int64_t)src[0] - 32) & 63;
    ba_buf out;
    ba_buf_init(&out, bin_len);

    int64_t idx = 1;
    int leftbits = 0;
    unsigned int leftchar = 0;
    int64_t rem = bin_len;

    while (rem > 0) {
        unsigned char c;
        if (idx >= slen || src[idx] == '\n' || src[idx] == '\r') {
            c = 0;
        } else {
            unsigned char raw = src[idx++];
            if (raw < 32U || raw > 96U) ba_error("Illegal char");
            c = (unsigned char)((raw - 32U) & 63U);
        }
        leftchar = (leftchar << 6) | (unsigned int)c;
        leftbits += 6;
        if (leftbits >= 8) {
            leftbits -= 8;
            ba_buf_putc(&out, (unsigned char)((leftchar >> leftbits) & 0xFFU));
            rem--;
        }
    }

    /* Check trailing bytes: only spaces, backticks/spaces up to quad boundary, and CR/LF allowed. */
    int quad_rem = (int)((4 - ((idx - 1) % 4)) % 4);
    while (idx < slen) {
        unsigned char raw = src[idx++];
        if (raw == '\n' || raw == '\r') break;
        if (raw == ' ') continue;
        if (raw == '`' && quad_rem > 0) {
            quad_rem--;
            continue;
        }
        ba_error("Trailing garbage");
    }

    return ba_buf_finish(&out);
}

/* ---------- quoted-printable (a2b_qp / b2a_qp) ---------- */

static rt_val ba_a2b_qp(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_ascii_buf(a[0], &src, &slen);
    int header = ba_bool_arg(a[1], 0);

    ba_buf out;
    ba_buf_init(&out, slen);

    int64_t i = 0;
    while (i < slen) {
        unsigned char c = src[i];
        if (c == '=') {
            i++;
            if (i >= slen) break;
            if (src[i] == '\n' || src[i] == '\r') {
                while (i < slen && src[i] != '\n') i++;
                if (i < slen && src[i] == '\n') i++;
                continue;
            }
            if (i + 1 < slen) {
                int hi = ba_hex_digit(src[i]);
                int lo = ba_hex_digit(src[i + 1]);
                if (hi >= 0 && lo >= 0) {
                    ba_buf_putc(&out, (unsigned char)((hi << 4) | lo));
                    i += 2;
                    continue;
                }
            }
            ba_buf_putc(&out, '=');
        } else if (header && c == '_') {
            ba_buf_putc(&out, ' ');
            i++;
        } else {
            ba_buf_putc(&out, c);
            i++;
        }
    }

    return ba_buf_finish(&out);
}

static void ba_qp_emit_hex(ba_buf *out, unsigned char c)
{
    static const unsigned char uhex[17] = "0123456789ABCDEF";
    ba_buf_putc(out, '=');
    ba_buf_putc(out, uhex[c >> 4]);
    ba_buf_putc(out, uhex[c & 0x0FU]);
}

static void ba_qp_emit_nl(ba_buf *out, int crlf)
{
    if (crlf) ba_buf_putc(out, '\r');
    ba_buf_putc(out, '\n');
}

static rt_val ba_b2a_qp(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    int quotetabs = ba_bool_arg(a[1], 0);
    int istext = ba_bool_arg(a[2], 1);
    int header = ba_bool_arg(a[3], 0);

    /* Determine line-ending convention from first '\n' in input (CPython binascii.c) */
    int crlf = 0;
    for (int64_t i = 0; i < slen; i++) {
        if (src[i] == '\n') {
            if (i > 0 && src[i - 1] == '\r') crlf = 1;
            break;
        }
    }

    ba_buf out;
    ba_buf_init(&out, slen + slen / 16 + 16);

    int linelen = 0;
    int64_t i = 0;
    while (i < slen) {
        unsigned char c = src[i];

        /* Handle newlines when istext is true */
        if (istext && ((c == '\r' && i + 1 < slen && src[i + 1] == '\n') || c == '\n')) {
            if (c == '\r') i++;
            i++;
            ba_qp_emit_nl(&out, crlf);
            linelen = 0;
            continue;
        }

        /* Is this character followed by end-of-line (or EOF)? */
        int at_eol = 0;
        if (i + 1 >= slen) {
            at_eol = 1;
        } else if (istext) {
            if (src[i + 1] == '\n' || (src[i + 1] == '\r' && i + 2 < slen && src[i + 2] == '\n')) {
                at_eol = 1;
            }
        }

        /* Decide whether c must be =XX encoded */
        int encode = 0;
        if (c > 126U || c == '=' || (header && c == '_')) {
            encode = 1;
        } else if (c == ' ' || c == '\t') {
            if (quotetabs || at_eol) encode = 1;
        } else if (c == '\r') {
            if (!istext) encode = 1;
        } else if (c < 33U) {
            encode = 1;
        } else if (c == '.' && linelen == 0 && at_eol) {
            encode = 1;
        }

        if (encode) {
            /* Need 3 chars; soft wrap if line would exceed 76 (or 75 when more chars follow on this line) */
            if (linelen + 3 > 76 || (!at_eol && linelen + 3 >= 76)) {
                ba_buf_putc(&out, '=');
                ba_qp_emit_nl(&out, crlf);
                linelen = 0;
            }
            ba_qp_emit_hex(&out, c);
            linelen += 3;
        } else {
            unsigned char emit_c = (header && c == ' ') ? (unsigned char)'_' : c;
            if (linelen + 1 > 76 || (!at_eol && linelen + 1 >= 76)) {
                ba_buf_putc(&out, '=');
                ba_qp_emit_nl(&out, crlf);
                linelen = 0;
            }
            ba_buf_putc(&out, emit_c);
            linelen++;
        }
        i++;
    }

    return ba_buf_finish(&out);
}

/* ---------- crc32 & crc_hqx ---------- */

static uint32_t ba_crc32_tab[256];
static int ba_crc32_ready;

static void ba_init_crc32(void)
{
    if (ba_crc32_ready) return;
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        ba_crc32_tab[i] = c;
    }
    ba_crc32_ready = 1;
}

static rt_val ba_crc32(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    uint32_t crc = ba_u32_mask_arg(a[1]);

    ba_init_crc32();
    uint32_t c = ~crc;
    for (int64_t i = 0; i < slen; i++) {
        c = ba_crc32_tab[(c ^ (uint32_t)src[i]) & 0xFFU] ^ (c >> 8);
    }
    return rt_val_int((int64_t)(~c));
}

static uint16_t ba_crchqx_tab[256];
static int ba_crchqx_ready;

static void ba_init_crchqx(void)
{
    if (ba_crchqx_ready) return;
    for (uint32_t i = 0; i < 256U; i++) {
        uint16_t c = (uint16_t)(i << 8);
        for (int k = 0; k < 8; k++) {
            c = (uint16_t)((c & 0x8000U) ? (((unsigned)c << 1) ^ 0x1021U) : ((unsigned)c << 1));
        }
        ba_crchqx_tab[i] = c;
    }
    ba_crchqx_ready = 1;
}

static rt_val ba_crc_hqx(rt_val *a, int64_t n)
{
    (void)n;
    const unsigned char *src = NULL;
    int64_t slen = 0;
    ba_need_bytes(a[0], &src, &slen);
    uint16_t crc = (uint16_t)(ba_u32_mask_arg(a[1]) & 0xFFFFU);

    ba_init_crchqx();
    for (int64_t i = 0; i < slen; i++) {
        crc = (uint16_t)((crc << 8) ^ ba_crchqx_tab[((crc >> 8) ^ (uint32_t)src[i]) & 0xFFU]);
    }
    return rt_val_int((int64_t)crc);
}

/* ---------- signatures & module registration ---------- */

static const uint8_t ba_kw1[1] = { 1 };
static const uint8_t ba_kw3[3] = { 1, 1, 1 };
static const uint8_t ba_kw4[4] = { 1, 1, 1, 1 };
static const uint8_t ba_kw5[5] = { 1, 1, 1, 1, 1 };

static const rt_sig ba_sig_pos1 = { .nposonly = 1 };
static const rt_sig ba_sig_pos2 = { .nposonly = 2 };
static const rt_sig ba_sig_pos1_kw1 = { .nposonly = 1, .nkwonly = 1, .kwhasdef = ba_kw1 };
static const rt_sig ba_sig_pos1_kw3 = { .nposonly = 1, .nkwonly = 3, .kwhasdef = ba_kw3 };
static const rt_sig ba_sig_pos1_kw4 = { .nposonly = 1, .nkwonly = 4, .kwhasdef = ba_kw4 };
static const rt_sig ba_sig_pos1_kw5 = { .nposonly = 1, .nkwonly = 5, .kwhasdef = ba_kw5 };
static const rt_sig ba_sig_regular = { .nposonly = 0 };

static rt_val ba_def_crc32[1] = { RT_VAL_INT_INIT(0) };
static rt_val ba_def_hex[2] = { RT_VAL_DUMMY_INIT, RT_VAL_INT_INIT(1) };
static rt_val ba_def_a2b_qp[1] = { RT_VAL_BOOL_INIT(false) };
static rt_val ba_def_b2a_qp[3] = {
    RT_VAL_BOOL_INIT(false),
    RT_VAL_BOOL_INIT(true),
    RT_VAL_BOOL_INIT(false),
};

static const char *const ba_pn_a2b_uu[] = { "data" };
static const char *const ba_pn_b2a_uu[] = { "data", "backtick" };
static const char *const ba_pn_a2b_b64[] = { "data", "strict_mode", "padded", "alphabet", "ignorechars", "canonical" };
static const char *const ba_pn_b2a_b64[] = { "data", "padded", "wrapcol", "newline", "alphabet" };
static const char *const ba_pn_a2b_b32[] = { "data", "padded", "alphabet", "ignorechars", "canonical" };
static const char *const ba_pn_b2a_b32[] = { "data", "padded", "wrapcol", "alphabet" };
static const char *const ba_pn_a2b_b85[] = { "data", "alphabet", "ignorechars", "canonical" };
static const char *const ba_pn_b2a_b85[] = { "data", "pad", "wrapcol", "alphabet" };
static const char *const ba_pn_a2b_a85[] = { "data", "foldspaces", "adobe", "ignorechars", "canonical" };
static const char *const ba_pn_b2a_a85[] = { "data", "foldspaces", "wrapcol", "pad", "adobe" };
static const char *const ba_pn_a2b_hex[] = { "hexstr", "ignorechars" };
static const char *const ba_pn_b2a_hex[] = { "data", "sep", "bytes_per_sep" };
static const char *const ba_pn_a2b_qp[] = { "data", "header" };
static const char *const ba_pn_b2a_qp[] = { "data", "quotetabs", "istext", "header" };
static const char *const ba_pn_crc[] = { "data", "crc" };

static rt_func baf_a2b_uu = { .fn = ba_a2b_uu, .name = "a2b_uu", .nparams = 1, .pnames = ba_pn_a2b_uu, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1 };
static rt_func baf_b2a_uu = { .fn = ba_b2a_uu, .name = "b2a_uu", .nparams = 1, .pnames = ba_pn_b2a_uu, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw1 };
static rt_func baf_a2b_b64 = { .fn = ba_a2b_base64, .name = "a2b_base64", .nparams = 1, .pnames = ba_pn_a2b_b64, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw5 };
static rt_func baf_b2a_b64 = { .fn = ba_b2a_base64, .name = "b2a_base64", .nparams = 1, .pnames = ba_pn_b2a_b64, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw4 };
static rt_func baf_a2b_b32 = { .fn = ba_a2b_base32, .name = "a2b_base32", .nparams = 1, .pnames = ba_pn_a2b_b32, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw4 };
static rt_func baf_b2a_b32 = { .fn = ba_b2a_base32, .name = "b2a_base32", .nparams = 1, .pnames = ba_pn_b2a_b32, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw3 };
static rt_func baf_a2b_b85 = { .fn = ba_a2b_base85, .name = "a2b_base85", .nparams = 1, .pnames = ba_pn_a2b_b85, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw3 };
static rt_func baf_b2a_b85 = { .fn = ba_b2a_base85, .name = "b2a_base85", .nparams = 1, .pnames = ba_pn_b2a_b85, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw3 };
static rt_func baf_a2b_a85 = { .fn = ba_a2b_ascii85, .name = "a2b_ascii85", .nparams = 1, .pnames = ba_pn_a2b_a85, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw4 };
static rt_func baf_b2a_a85 = { .fn = ba_b2a_ascii85, .name = "b2a_ascii85", .nparams = 1, .pnames = ba_pn_b2a_a85, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw4 };
static rt_func baf_a2b_hex = { .fn = ba_a2b_hex, .name = "a2b_hex", .nparams = 1, .pnames = ba_pn_a2b_hex, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw1 };
static rt_func baf_unhexlify = { .fn = ba_a2b_hex, .name = "unhexlify", .nparams = 1, .pnames = ba_pn_a2b_hex, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos1_kw1 };
static rt_func baf_b2a_hex = { .fn = ba_b2a_hex, .name = "b2a_hex", .nparams = 3, .ndefaults = 2, .defaults = ba_def_hex, .pnames = ba_pn_b2a_hex, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_regular };
static rt_func baf_hexlify = { .fn = ba_b2a_hex, .name = "hexlify", .nparams = 3, .ndefaults = 2, .defaults = ba_def_hex, .pnames = ba_pn_b2a_hex, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_regular };
static rt_func baf_a2b_qp = { .fn = ba_a2b_qp, .name = "a2b_qp", .nparams = 2, .ndefaults = 1, .defaults = ba_def_a2b_qp, .pnames = ba_pn_a2b_qp, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_regular };
static rt_func baf_b2a_qp = { .fn = ba_b2a_qp, .name = "b2a_qp", .nparams = 4, .ndefaults = 3, .defaults = ba_def_b2a_qp, .pnames = ba_pn_b2a_qp, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_regular };
static rt_func baf_crc32 = { .fn = ba_crc32, .name = "crc32", .nparams = 2, .ndefaults = 1, .defaults = ba_def_crc32, .pnames = ba_pn_crc, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos2 };
static rt_func baf_crc_hqx = { .fn = ba_crc_hqx, .name = "crc_hqx", .nparams = 2, .pnames = ba_pn_crc, .has_env = RT_FUNC_NOBIND, .sig = &ba_sig_pos2 };

static void nm_build_binascii(rt_obj *m)
{
    ba_init_classes();
    nm_set(m, "__doc__", sys_cstr("Conversion between binary data and ASCII"));
    nm_set(m, "Error", rt_val_class(&ba_error_class));
    nm_set(m, "Incomplete", rt_val_class(&ba_incomplete_class));

    nm_set(m, "BASE64_ALPHABET", rt_bytes_from(ba_alpha_base64, 64));
    nm_set(m, "URLSAFE_BASE64_ALPHABET", rt_bytes_from(ba_alpha_urlsafe_base64, 64));
    nm_set(m, "UU_ALPHABET", rt_bytes_from(ba_alpha_uu, 64));
    nm_set(m, "BINHEX_ALPHABET", rt_bytes_from(ba_alpha_binhex, 64));
    nm_set(m, "CRYPT_ALPHABET", rt_bytes_from(ba_alpha_crypt, 64));
    nm_set(m, "BASE32_ALPHABET", rt_bytes_from(ba_alpha_base32, 32));
    nm_set(m, "BASE32HEX_ALPHABET", rt_bytes_from(ba_alpha_base32hex, 32));
    nm_set(m, "BASE85_ALPHABET", rt_bytes_from(ba_alpha_base85, 85));
    nm_set(m, "ASCII85_ALPHABET", rt_bytes_from(ba_alpha_ascii85, 85));
    nm_set(m, "Z85_ALPHABET", rt_bytes_from(ba_alpha_z85, 85));

    nm_set(m, "a2b_uu", sys_func_val(&baf_a2b_uu));
    nm_set(m, "b2a_uu", sys_func_val(&baf_b2a_uu));
    nm_set(m, "a2b_base64", sys_func_val(&baf_a2b_b64));
    nm_set(m, "b2a_base64", sys_func_val(&baf_b2a_b64));
    nm_set(m, "a2b_base32", sys_func_val(&baf_a2b_b32));
    nm_set(m, "b2a_base32", sys_func_val(&baf_b2a_b32));
    nm_set(m, "a2b_base85", sys_func_val(&baf_a2b_b85));
    nm_set(m, "b2a_base85", sys_func_val(&baf_b2a_b85));
    nm_set(m, "a2b_ascii85", sys_func_val(&baf_a2b_a85));
    nm_set(m, "b2a_ascii85", sys_func_val(&baf_b2a_a85));
    nm_set(m, "a2b_hex", sys_func_val(&baf_a2b_hex));
    nm_set(m, "b2a_hex", sys_func_val(&baf_b2a_hex));
    nm_set(m, "hexlify", sys_func_val(&baf_hexlify));
    nm_set(m, "unhexlify", sys_func_val(&baf_unhexlify));
    nm_set(m, "a2b_qp", sys_func_val(&baf_a2b_qp));
    nm_set(m, "b2a_qp", sys_func_val(&baf_b2a_qp));
    nm_set(m, "crc32", sys_func_val(&baf_crc32));
    nm_set(m, "crc_hqx", sys_func_val(&baf_crc_hqx));
}

void rt_reg_mod_binascii(void)
{
    rt_native_register("binascii", nm_build_binascii);
}
