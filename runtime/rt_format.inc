/* canopy runtime, part 7: format(value, spec), the format-spec mini-language of f-strings, format() and str.format. Included at the
 * end of rt_fmt.inc (one translation unit; uses the string builder of rt_str.inc, the value operations of rt_val.inc and the
 * instance calls of rt_obj.inc).
 *
 * This is a port of CPython's Python/formatter_unicode.c (3.15, the version that has the `z` option and the grouping option in the
 * fractional part): the same parse order of the spec, the same checks in the same order (so the same ValueError text), the same width
 * arithmetic (calc_number_widths / fill_number / _PyUnicode_InsertThousandsGrouping, including the zero padding that is spread over
 * the separators). Differences, all listed in docs/DESIGN.md:
 *   - a decimal digit of width or precision must be ASCII (CPython accepts any Unicode decimal digit);
 *   - a width above 2**31 is a MemoryError (CPython tries to allocate it);
 *   - ints are 64 bit.
 * Float digits: `e f g` (and capitals) with no type omitted come from the C library's printf, which is exact (round half even on the
 * binary value, like CPython's dtoa) and lays the result out like Python; the omitted type (repr rules, `.N` rules with at least one
 * digit after the point) is laid out here from the digits. */

#define FS_NOGROUP ((int64_t)1 << 40)

typedef struct {
    uint32_t fill, align, sign, type;
    int64_t width, precision;            /* -1: not given */
    bool alternate, no_neg_0, four, zero_pad, no_dot0;   /* four: `_` in b o x X groups by four digits; zero_pad: leading '0' flag; no_dot0: omit .0 (complex) */
    char thousands, frac;                /* 0, ',' or '_': grouping of the integer part, of the fractional part */
} fs_spec;

static bool fs_is_align(uint32_t c) { return c == '<' || c == '>' || c == '=' || c == '^'; }

static _Noreturn void fs_fail_text(const char *err, const char *a, rt_str mid, const char *b)
{
    size_t mark = g_sb.len;
    sb_puts(a);
    sb_put(mid.p, (size_t)mid.len);
    sb_puts(b);
    rt_fail_str(err, sb_take(mark));
}

static _Noreturn void fs_unknown_type(uint32_t type, const char *tname)
{
    if (type > 32 && type < 128) rt_fail_fmt("ValueError", "Unknown format code '%c' for object of type '%.200s'", (char)type, tname);
    rt_fail_fmt("ValueError", "Unknown format code '\\x%x' for object of type '%.200s'", (unsigned)type, tname);
}

static _Noreturn void fs_bad_sep(char sep, uint32_t type)
{
    if (type > 32 && type < 128) rt_fail_fmt("ValueError", "Cannot specify '%c' with '%c'.", sep, (char)type);
    rt_fail_fmt("ValueError", "Cannot specify '%c' with '\\x%x'.", sep, (unsigned)type);
}

static _Noreturn void fs_invalid(rt_str spec, const char *tname)
{
    char tail[260];
    snprintf(tail, sizeof tail, "' for object of type '%.200s'", tname);
    fs_fail_text("ValueError", "Invalid format specifier '", spec, tail);
}

static int64_t fs_get_int(const unsigned char *s, int64_t *pos, int64_t n, int64_t *out)
{
    int64_t acc = 0, digits = 0;
    while (*pos < n && s[*pos] >= '0' && s[*pos] <= '9') {
        int d = s[*pos] - '0';
        if (acc > (INT64_MAX - d) / 10) rt_fail("ValueError", "Too many decimal digits in format string");
        acc = acc * 10 + d;
        (*pos)++;
        digits++;
    }
    *out = acc;
    return digits;
}

/* parse_internal_render_format_spec: [[fill]align][sign][z][#][0][width][grouping][.precision[grouping]][type] */
static void fs_parse(rt_str spec, uint32_t def_type, uint32_t def_align, const char *tname, fs_spec *f)
{
    const unsigned char *s = (const unsigned char *)spec.p;
    int64_t n = spec.len, pos = 0;
    memset(f, 0, sizeof *f);
    f->fill = ' ';
    f->align = def_align;
    f->type = def_type;
    f->width = -1;
    f->precision = -1;
    bool fill_given = false, align_given = false;
    int l0 = 0, l1 = 0;
    uint32_t c0 = 0, c1 = 0;
    if (n > 0) c0 = u8_decode(s, &l0);
    if (n > l0) c1 = u8_decode(s + l0, &l1);
    if (n > l0 && fs_is_align(c1)) {
        f->align = c1;
        f->fill = c0;
        fill_given = align_given = true;
        pos = l0 + l1;
    } else if (n > 0 && fs_is_align(c0)) {
        f->align = c0;
        align_given = true;
        pos = l0;
    }
    if (pos < n && (s[pos] == '+' || s[pos] == '-' || s[pos] == ' ')) f->sign = s[pos++];
    if (pos < n && s[pos] == 'z') { f->no_neg_0 = true; pos++; }
    if (pos < n && s[pos] == '#') { f->alternate = true; pos++; }
    if (!fill_given && pos < n && s[pos] == '0') {
        f->fill = '0';
        f->zero_pad = true;
        if (!align_given && def_align == '>') f->align = '=';
        pos++;
    }
    if (fs_get_int(s, &pos, n, &f->width) == 0) f->width = -1;
    if (pos < n && s[pos] == ',') { f->thousands = ','; pos++; }
    if (pos < n && s[pos] == '_') {
        if (f->thousands) rt_fail("ValueError", "Cannot specify both ',' and '_'.");
        f->thousands = '_';
        pos++;
    }
    if (pos < n && s[pos] == ',' && f->thousands == '_') rt_fail("ValueError", "Cannot specify both ',' and '_'.");
    if (pos < n && s[pos] == '.') {
        pos++;
        if (fs_get_int(s, &pos, n, &f->precision) == 0) {
            if (!(pos < n && (s[pos] == ',' || s[pos] == '_'))) rt_fail("ValueError", "Format specifier missing precision");
            f->precision = -1;
        }
        if (pos < n && (s[pos] == ',' || s[pos] == '_')) f->frac = (char)s[pos++];
    }
    if (pos < n) {                                             /* the type: exactly one character may remain */
        int l;
        uint32_t c = u8_decode(s + pos, &l);
        if (pos + l < n) fs_invalid(spec, tname);
        f->type = c;
    }
    if (f->thousands) {
        switch (f->type) {
        case 'd': case 'e': case 'f': case 'g': case 'E': case 'G': case '%': case 'F': case 0:
            break;
        case 'b': case 'o': case 'x': case 'X':
            if (f->thousands == '_') { f->four = true; break; }
            fs_bad_sep(f->thousands, f->type);
        default:
            fs_bad_sep(f->thousands, f->type);
        }
    }
    if (f->frac && f->type == 'n') fs_bad_sep(f->frac, f->type);
}

/* ---------- grouping and the number layout (calc_number_widths, fill_number) ---------- */

static char *fs_xmalloc(size_t n)
{
    char *p = malloc(n ? n : 1);
    if (!p) rt_fail("MemoryError", "");
    return p;
}

/* _PyUnicode_InsertThousandsGrouping: the digits grouped from the right in groups of gsz, with at least min_width characters in all
 * (zeros are added in front, and never a separator first). Returns the length; with endp != NULL also writes it, ending at endp. */
static int64_t fs_group(char *endp, const char *digits, int64_t nd, int64_t min_width, int64_t gsz, char sep)
{
    int64_t count = 0, remaining = nd;
    bool use_sep = false;
    for (;;) {
        int64_t need = remaining > min_width ? remaining : min_width;
        if (need < 1) need = 1;
        int64_t l = gsz < need ? gsz : need;
        int64_t n_zeros = l > remaining ? l - remaining : 0;
        int64_t n_chars = remaining < l ? remaining : l;
        if (n_chars < 0) n_chars = 0;
        if (endp) {
            char *w = endp - count;
            if (use_sep) *--w = sep;
            for (int64_t i = 0; i < n_chars; i++) *--w = digits[remaining - 1 - i];
            for (int64_t i = 0; i < n_zeros; i++) *--w = '0';
        }
        count += (use_sep ? 1 : 0) + n_zeros + n_chars;
        remaining -= n_chars;
        min_width -= l;
        if (remaining <= 0 && min_width <= 0) break;
        min_width -= 1;
        use_sep = true;
    }
    return count;
}

static void fs_put_fill(uint32_t cp, int64_t n)
{
    if (n <= 0) return;
    if (cp < 0x80) { fmt_fill((char)cp, n); return; }
    if (n > FMT_MAX_FILL) rt_fail("MemoryError", "");
    for (int64_t i = 0; i < n; i++) sb_cp(cp);
}

/* |lpadding|sign|prefix|spadding|digits|decimal|remainder|rpadding|; widths count characters (n_remainder), bytes are rem_bytes. */
static void fs_write_number(const fs_spec *f, char sign_char, const char *prefix, int64_t n_prefix, const char *digits, int64_t n_digits,
                            bool has_decimal, const char *rem, int64_t rem_bytes, int64_t n_remainder)
{
    if (f->width > FMT_MAX_FILL) rt_fail("MemoryError", "");
    int64_t n_sign = 0;
    char sign = 0;
    if (sign_char == '-') { n_sign = 1; sign = '-'; }
    else if (f->sign == '+') { n_sign = 1; sign = '+'; }
    else if (f->sign == ' ') { n_sign = 1; sign = ' '; }
    int64_t n_decimal = has_decimal ? 1 : 0;
    int64_t non_digit = n_sign + n_prefix + n_decimal + n_remainder;
    int64_t min_width = (f->fill == '0' && f->align == '=') ? f->width - non_digit : 0;
    int64_t gsz = f->thousands ? (f->four ? 4 : 3) : FS_NOGROUP;
    int64_t n_grouped = n_digits ? fs_group(NULL, digits, n_digits, min_width, gsz, f->thousands) : 0;
    int64_t total = non_digit + n_grouped, lp = 0, sp = 0, rp = 0;
    if (f->width > total) {
        int64_t pad = f->width - total;
        switch (f->align) {
        case '<': rp = pad; break;
        case '^': lp = pad / 2; rp = pad - lp; break;
        case '=': sp = pad; break;
        default: lp = pad; break;
        }
    }
    fs_put_fill(f->fill, lp);
    if (n_sign) sb_putc(sign);
    if (n_prefix) sb_put(prefix, (size_t)n_prefix);
    fs_put_fill(f->fill, sp);
    if (n_grouped) {
        char *tmp = fs_xmalloc((size_t)n_grouped);
        fs_group(tmp + n_grouped, digits, n_digits, min_width, gsz, f->thousands);
        sb_put(tmp, (size_t)n_grouped);
        free(tmp);
    }
    if (has_decimal) sb_putc('.');
    if (rem_bytes) sb_put(rem, (size_t)rem_bytes);
    fs_put_fill(f->fill, rp);
}

/* ---------- float digits ---------- */

/* The shortest digits that read back as x (> 0): d without trailing zeros, value = 0.d1d2... * 10^decpt. Same search as fmt_float. */
static int fs_shortest(double x, char *d, int *decpt)
{
    int nd = 0;
    *decpt = 0;
    for (int n = 1;; n++) {
        char tmp[48];
        snprintf(tmp, sizeof tmp, "%.*e", n - 1, x);
        double back = strtod(tmp, NULL);
        const char *e = strchr(tmp, 'e');
        nd = 0;
        for (const char *s = tmp; s < e; s++) if (*s != '.') d[nd++] = *s;
        d[nd] = 0;
        *decpt = atoi(e + 1) + 1;
        if (n == 17 || back == x) break;
        if (back < x) {
            char up[48];
            unsigned long long v = strtoull(d, NULL, 10) + 1;
            snprintf(up, sizeof up, "%llue%d", v, *decpt - n);
            if (strtod(up, NULL) == x) {
                nd = snprintf(d, 24, "%llu", v);
                if (nd > n) (*decpt)++;
                break;
            }
        }
    }
    while (nd > 1 && d[nd - 1] == '0') nd--;
    d[nd] = 0;
    return nd;
}

/* PyOS_double_to_string for the codes e E f F g G (printf lays these out like Python) and, with add_dot_0, for the omitted type
 * ('r': repr digits) and the omitted type with a precision ('g' that keeps one digit after the point and leaves fixed notation one
 * digit earlier). The text has its '-' and is malloc'd. */
static char *fs_double(double x, int type, int64_t prec, bool alt, bool add_dot_0, bool no_neg_0, size_t *outlen)
{
    bool upper = type == 'E' || type == 'F' || type == 'G';
    char *res;
    size_t len;
    if (isnan(x)) {
        res = fs_xmalloc(4);
        memcpy(res, upper ? "NAN" : "nan", 4);
        *outlen = 3;
        return res;
    }
    bool neg = signbit(x) != 0;
    if (isinf(x)) {
        const char *t = neg ? (upper ? "-INF" : "-inf") : (upper ? "INF" : "inf");
        len = strlen(t);
        res = fs_xmalloc(len + 1);
        memcpy(res, t, len + 1);
        *outlen = len;
        return res;
    }
    bool is_g = type == 'g' || type == 'G';
    if (!add_dot_0 && !is_g && type != 'r') {
        char sp[8];
        int k = 0;
        sp[k++] = '%';
        if (alt) sp[k++] = '#';
        sp[k++] = '.';
        sp[k++] = '*';
        sp[k++] = (char)type;
        sp[k] = 0;
        int n = snprintf(NULL, 0, sp, (int)prec, x);
        if (n < 0) rt_fail("MemoryError", "");   /* snprintf returns an int: it cannot exceed FMT_MAX_FILL, and fails (n < 0) when the result would overflow it */
        res = fs_xmalloc((size_t)n + 1);
        snprintf(res, (size_t)n + 1, sp, (int)prec, x);
        len = (size_t)n;
    } else {
        double ax = fabs(x);
        char dg[832];
        int nd, decpt;
        int64_t peff = prec == 0 ? 1 : prec;
        if (ax == 0) {
            dg[0] = '0'; dg[1] = 0;
            nd = 1;
            decpt = 1;
        } else if (type == 'r') {
            nd = fs_shortest(ax, dg, &decpt);
        } else {
            int gen = (int)(peff < 800 ? peff : 800);
            char tmp[832 + 32];
            snprintf(tmp, sizeof tmp, "%.*e", gen - 1, ax);
            const char *e = strchr(tmp, 'e');
            nd = 0;
            for (const char *s = tmp; s < e; s++) if (*s != '.') dg[nd++] = *s;
            decpt = atoi(e + 1) + 1;
            while (nd > 1 && dg[nd - 1] == '0') nd--;
            dg[nd] = 0;
        }
        bool use_exp = decpt <= -4 || decpt > (type == 'r' ? 16 : add_dot_0 ? peff - 1 : peff);
        int64_t padto = (alt && is_g) ? peff : 0;
        int64_t nm = nd > padto ? nd : padto;
        int64_t need = nm + (decpt < 0 ? -(int64_t)decpt : (int64_t)decpt) + 40;
        if (need > FMT_MAX_FILL) rt_fail("MemoryError", "");
        res = fs_xmalloc((size_t)need);
        char *o = res;
#define FS_DIGIT(i) ((i) < nd ? dg[i] : '0')
        if (neg) *o++ = '-';
        if (use_exp) {
            *o++ = FS_DIGIT(0);
            if (nm > 1 || alt) *o++ = '.';
            for (int64_t i = 1; i < nm; i++) *o++ = FS_DIGIT(i);
            int ex = decpt - 1;
            o += sprintf(o, "%c%c%02d", type == 'G' ? 'E' : 'e', ex < 0 ? '-' : '+', ex < 0 ? -ex : ex);
        } else if (decpt <= 0) {
            *o++ = '0';
            *o++ = '.';
            for (int i = 0; i < -decpt; i++) *o++ = '0';
            for (int64_t i = 0; i < nm; i++) *o++ = FS_DIGIT(i);
        } else {
            for (int64_t i = 0; i < decpt; i++) *o++ = FS_DIGIT(i);
            if (nm > decpt) {
                *o++ = '.';
                for (int64_t i = decpt; i < nm; i++) *o++ = FS_DIGIT(i);
            } else if (alt || add_dot_0) {
                *o++ = '.';
                if (add_dot_0) *o++ = '0';
            }
        }
#undef FS_DIGIT
        *o = 0;
        len = (size_t)(o - res);
    }
    if (no_neg_0 && res[0] == '-') {
        bool zero = true;
        for (size_t i = 1; i < len && res[i] != 'e' && res[i] != 'E'; i++) {
            if (res[i] >= '1' && res[i] <= '9') { zero = false; break; }
        }
        if (zero) { memmove(res, res + 1, len); len--; }
    }
    *outlen = len;
    return res;
}

static void fs_format_float(double x, const fs_spec *f)
{
    if (f->precision > INT32_MAX) rt_fail("ValueError", "precision too big");
    int type = (int)f->type;
    bool add0 = false, pct = false;
    int64_t dprec = 6;
    if (type == 0) { add0 = !f->no_dot0; type = 'r'; dprec = 0; }
    if (type == 'n') type = 'g';
    if (type == '%') { type = 'f'; x *= 100; pct = true; }
    int64_t prec = f->precision;
    if (prec < 0) prec = dprec;
    else if (type == 'r') type = 'g';
    size_t n;
    char *buf = fs_double(x, type, prec, f->alternate, add0, f->no_neg_0, &n);
    if (pct) {
        buf = realloc(buf, n + 2);
        if (!buf) rt_fail("MemoryError", "");
        buf[n++] = '%';
        buf[n] = 0;
    }
    const char *t = buf;
    int64_t tl = (int64_t)n;
    char sign_char = 0;
    if (t[0] == '-') { sign_char = '-'; t++; tl--; }
    int64_t i = 0;
    while (i < tl && t[i] >= '0' && t[i] <= '9') i++;
    bool has_dec = i < tl && t[i] == '.';
    int64_t rs = i + (has_dec ? 1 : 0);
    const char *rp = t + rs;
    int64_t rem_len = tl - rs;
    char *rem2 = NULL;
    if (f->frac && has_dec) {
        int64_t fd = 0;
        while (fd < rem_len && rp[fd] >= '0' && rp[fd] <= '9') fd++;
        if (fd > 3) {
            int64_t extra = (fd - 1) / 3;
            rem2 = fs_xmalloc((size_t)(rem_len + extra + 1));
            int64_t o = 0;
            for (int64_t k = 0; k < fd; k++) {
                if (k && k % 3 == 0) rem2[o++] = f->frac;
                rem2[o++] = rp[k];
            }
            memcpy(rem2 + o, rp + fd, (size_t)(rem_len - fd));
            rp = rem2;
            rem_len += extra;
        }
    }
    fs_write_number(f, sign_char, NULL, 0, t, i, has_dec, rp, rem_len, rem_len);
    free(rem2);
    free(buf);
}

static rt_str fs_format_complex(const rt_complex *z, rt_str spec)
{
    fs_spec f;
    fs_parse(spec, 0, '>', "complex", &f);
    switch (f.type) {
    case 0: case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'n':
        break;
    default:
        fs_unknown_type(f.type, "complex");
    }
    if (f.zero_pad) rt_fail("ValueError", "Zero padding is not allowed in complex format specifier");
    if (f.align == '=') rt_fail("ValueError", "'=' alignment flag is not allowed in complex format specifier");

    bool skip_re = false, add_parens = false;
    if (f.type == 0) {
        if (z->re == 0.0 && !signbit(z->re)) skip_re = true;
        else add_parens = true;
    }
    fs_spec fre = f;
    fre.width = -1;
    fre.align = '>';
    fre.no_dot0 = true;
    fs_spec fim = fre;
    if (!skip_re) fim.sign = '+';

    size_t body_mark = g_sb.len;
    if (add_parens) sb_putc('(');
    if (!skip_re) fs_format_float(z->re, &fre);
    fs_format_float(z->im, &fim);
    sb_putc('j');
    if (add_parens) sb_putc(')');
    rt_str body = sb_take(body_mark);

    int64_t blen = body.len;
    if (f.width <= blen) return body;
    if (f.width > FMT_MAX_FILL) rt_fail("MemoryError", "");
    int64_t pad = f.width - blen, lp = 0;
    if (f.align == '>') lp = pad;
    else if (f.align == '^') lp = pad / 2;
    int64_t rp = pad - lp;
    size_t out_mark = g_sb.len;
    fs_put_fill(f.fill, lp);
    sb_put(body.p, (size_t)body.len);
    fs_put_fill(f.fill, rp);
    return sb_take(out_mark);
}

static void fs_format_int(rt_val val, const fs_spec *f)
{
    bool big = rt_val_is_big(val);
    rt_int v = big ? 0 : rt_val_i48(val);
    if (f->precision != -1) rt_fail("ValueError", "Precision not allowed in integer format specifier");
    if (f->no_neg_0) rt_fail("ValueError", "Negative zero coercion (z) not allowed in integer format specifier");
    if (f->type == 'c') {
        if (f->sign) rt_fail("ValueError", "Sign not allowed with integer format specifier 'c'");
        if (f->alternate) rt_fail("ValueError", "Alternate form (#) not allowed with integer format specifier 'c'");
        if (big || v < 0 || v > 0x10FFFF) rt_fail("OverflowError", "%c arg not in range(0x110000)");
        char cb[4];
        int64_t nb = (int64_t)u8_encode((uint32_t)v, cb);
        fs_write_number(f, 0, NULL, 0, NULL, 0, false, cb, nb, 1);
        return;
    }
    unsigned base = 10;
    const char *digs = "0123456789abcdef", *prefix = "";
    switch (f->type) {
    case 'b': base = 2; prefix = "0b"; break;
    case 'o': base = 8; prefix = "0o"; break;
    case 'x': base = 16; prefix = "0x"; break;
    case 'X': base = 16; prefix = "0X"; digs = "0123456789ABCDEF"; break;
    default: break;
    }
    if (big) {                                                          /* digits of |v| from the big-int runtime (decimal: the 4300 digit limit applies, as in CPython) */
        rt_str bs = base == 10 ? rt_big_to_str(val) : rt_big_to_pow2(val, base == 2 ? 1 : (base == 8 ? 3 : 4), f->type == 'X');
        const char *bp = bs.p;
        int64_t bn = bs.len;
        bool bneg = rt_val_big_ptr(val)->neg != 0;                                 /* rt_big_to_pow2 gives no sign, rt_big_to_str gives one */
        if (bn > 0 && bp[0] == '-') { bp++; bn--; }
        fs_write_number(f, bneg ? '-' : 0, prefix, (f->alternate && base != 10) ? 2 : 0, bp, bn, false, NULL, 0, 0);
        return;
    }
    uint64_t mag = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    char tmp[72], dg[72];
    int nd = 0;
    do { tmp[nd++] = digs[mag % base]; mag /= base; } while (mag);
    for (int k = 0; k < nd; k++) dg[k] = tmp[nd - 1 - k];
    fs_write_number(f, v < 0 ? '-' : 0, prefix, (f->alternate && base != 10) ? 2 : 0, dg, nd, false, NULL, 0, 0);
}

static rt_str fs_int_dispatch(rt_val v, rt_str spec, const char *tname)
{
    fs_spec f;
    fs_parse(spec, 'd', '>', tname, &f);
    size_t mark = g_sb.len;
    switch (f.type) {
    case 'b': case 'c': case 'd': case 'o': case 'x': case 'X': case 'n':
        fs_format_int(v, &f);
        break;
    case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case '%':
        fs_format_float(rt_val_is_big(v) ? rt_big_to_double(v) : (double)rt_val_i48(v), &f);
        break;
    default:
        fs_unknown_type(f.type, tname);
    }
    return sb_take(mark);
}

rt_str rt_fmt_int(rt_pint v, rt_str spec)
{
    if (spec.len == 0) return rt_pint_to_str(v);
    return fs_int_dispatch(rt_pint_to_val(v), spec, "int");
}

rt_str rt_fmt_float(rt_float x, rt_str spec)
{
    if (spec.len == 0) return rt_float_to_str(x);
    fs_spec f;
    fs_parse(spec, 0, '>', "float", &f);
    switch (f.type) {
    case 0: case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'n': case '%':
        break;
    default:
        fs_unknown_type(f.type, "float");
    }
    size_t mark = g_sb.len;
    fs_format_float(x, &f);
    return sb_take(mark);
}

rt_str rt_fmt_str(rt_str s, rt_str spec)
{
    if (spec.len == 0) return s;
    fs_spec f;
    fs_parse(spec, 's', '<', "str", &f);
    if (f.type != 's') fs_unknown_type(f.type, "str");
    if (f.sign) rt_fail("ValueError", f.sign == ' ' ? "Space not allowed in string format specifier" : "Sign not allowed in string format specifier");
    if (f.no_neg_0) rt_fail("ValueError", "Negative zero coercion (z) not allowed in string format specifier");
    if (f.alternate) rt_fail("ValueError", "Alternate form (#) not allowed in string format specifier");
    if (f.align == '=') rt_fail("ValueError", "'=' alignment not allowed in string format specifier");
    int64_t len = rt_str_len(s), bytes = s.len;
    if (f.precision >= 0 && len >= f.precision) {
        len = f.precision;
        bytes = cp_to_off(s, f.precision);
    }
    if (f.width <= len && bytes == s.len) return s;
    if (f.width > FMT_MAX_FILL) rt_fail("MemoryError", "");
    int64_t total = f.width > len ? f.width : len, lp = 0;
    if (f.align == '>') lp = total - len;
    else if (f.align == '^') lp = (total - len) / 2;
    int64_t rp = total - len - lp;
    size_t mark = g_sb.len;
    fs_put_fill(f.fill, lp);
    sb_put(s.p, (size_t)bytes);
    fs_put_fill(f.fill, rp);
    return sb_take(mark);
}

/* str.format(*args, **kwargs): a port of CPython's Objects/stringlib/unicode_format.h (3.15): MarkupIterator_next, parse_field,
 * field_name_split, FieldNameIterator_next, get_field_object, do_conversion, and a nested replacement field in the format spec
 * (expanded with the same recursion limit, 2). The same checks in the same order, so the same ValueError / IndexError / KeyError text.
 * Differences, listed in docs/GAPS.md: an index in a field name is ASCII decimal digits only (CPython accepts any Unicode decimal
 * digit); the keyword arguments arrive as parallel name / value arrays (a `**d` argument is the star-args group's). */
typedef struct {
    rt_val *args;
    int64_t nargs;
    const char *const *kn;
    rt_val *kv;
    int64_t nkw;
    int state;                     /* 0 not decided yet, 1 automatic numbering, 2 manual numbering */
    int64_t next_auto;
} sf_ctx;

static int64_t sf_integer(const unsigned char *s, int64_t start, int64_t end)
{
    if (start >= end) return -1;
    int64_t acc = 0;
    for (int64_t i = start; i < end; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        int d = s[i] - '0';
        if (acc > (INT64_MAX - d) / 10) rt_fail("ValueError", "Too many decimal digits in format string");
        acc = acc * 10 + d;
    }
    return acc;
}

static rt_val sf_convert(rt_val v, uint32_t c)
{
    switch (c) {
    case 'r': return rt_val_str(rt_val_repr(v));
    case 's': return rt_val_str(rt_val_to_str(v));
    case 'a': return rt_val_str(rt_val_ascii(v));
    default: break;
    }
    if (c > 32 && c < 127) rt_fail_fmt("ValueError", "Unknown conversion specifier %c", (char)c);
    rt_fail_fmt("ValueError", "Unknown conversion specifier \\x%x", (unsigned)c);
}

/* the object a field name `first(.attr|[key])*` (s[start..end)) stands for */
static rt_val sf_field(sf_ctx *x, const unsigned char *s, int64_t start, int64_t end)
{
    int64_t i = start;
    while (i < end && s[i] != '[' && s[i] != '.') i++;
    int64_t fe = i;
    int64_t idx = sf_integer(s, start, fe);
    bool empty = start >= fe;
    bool numeric = empty || idx != -1;
    if (x->state == 0 && numeric) x->state = empty ? 1 : 2;
    if (numeric) {
        if (x->state == 2 && empty) rt_fail("ValueError", "cannot switch from manual field specification to automatic field numbering");
        if (x->state == 1 && !empty) rt_fail("ValueError", "cannot switch from automatic field numbering to manual field specification");
    }
    if (empty) idx = x->next_auto++;
    rt_val obj = rt_val_none();
    if (idx == -1) {
        bool found = false;
        for (int64_t k = 0; k < x->nkw; k++) {
            if (strlen(x->kn[k]) == (size_t)(fe - start) && memcmp(x->kn[k], s + start, (size_t)(fe - start)) == 0) {
                obj = x->kv[k];
                found = true;
                break;
            }
        }
        if (!found) rt_fail_key(rt_val_str(make_str((const char *)s + start, fe - start)));
    } else {
        if (idx >= x->nargs) rt_fail_fmt("IndexError", "Replacement index %lld out of range for positional args tuple", (long long)idx);
        obj = x->args[idx];
    }
    while (i < end) {
        unsigned char c = s[i++];
        int64_t ns = i, ne;
        bool attr = c == '.';
        if (attr) {
            while (i < end && s[i] != '[' && s[i] != '.') i++;
            ne = i;
        } else if (c == '[') {
            bool seen = false;
            while (i < end) {
                if (s[i++] == ']') { seen = true; break; }
            }
            if (!seen) rt_fail("ValueError", "Missing ']' in format string");
            ne = i - 1;
        } else {
            rt_fail("ValueError", "Only '.' or '[' may follow ']' in format field specifier");
        }
        int64_t k = attr ? -1 : sf_integer(s, ns, ne);
        if (ns == ne) rt_fail("ValueError", "Empty attribute in format string");
        rt_str name = make_str((const char *)s + ns, ne - ns);
        if (attr) obj = rt_val_getattr(obj, rt_name_intern(name));
        else if (k == -1) obj = rt_val_getitem(obj, rt_val_str(name));
        else obj = rt_val_getitem(obj, rt_val_int(k));
    }
    return obj;
}

/* appends the expansion of the template s[0..n) to the string builder */
static void sf_markup(sf_ctx *x, const unsigned char *s, int64_t n, int depth)
{
    if (depth <= 0) rt_fail("ValueError", "Max string recursion exceeded");
    int64_t i = 0;
    while (i < n) {
        int64_t lit = i;
        unsigned char c = 0;
        bool markup = false;
        while (i < n) {
            c = s[i++];
            if (c == '{' || c == '}') { markup = true; break; }
        }
        bool at_end = i >= n;
        int64_t len = i - lit;
        if (markup && c == '}' && (at_end || s[i] != '}')) rt_fail("ValueError", "Single '}' encountered in format string");
        if (markup && at_end && c == '{') rt_fail("ValueError", "Single '{' encountered in format string");
        if (markup && !at_end) {
            if (c == s[i]) { i++; markup = false; }
            else len--;
        }
        sb_put((const char *)s + lit, (size_t)len);
        if (!markup) continue;
        /* the replacement field: name, then an optional !conversion and :spec, up to the matching } */
        int64_t fs = i;
        c = 0;
        while (i < n) {
            c = s[i++];
            if (c == '{') rt_fail("ValueError", "unexpected '{' in field name");
            if (c == '[') {
                while (i < n && s[i] != ']') i++;
                continue;
            }
            if (c == '}' || c == ':' || c == '!') break;
        }
        int64_t fe = i - 1, ss = 0, se = 0;
        uint32_t conv = 0;
        bool expand = false;
        if (c == '!' || c == ':') {
            bool done = false;
            if (c == '!') {
                if (i >= n) rt_fail("ValueError", "end of string while looking for conversion specifier");
                int w = 1;
                conv = u8_decode(s + i, &w);
                i += w;
                if (i < n) {
                    c = s[i++];
                    if (c == '}') done = true;
                    else if (c != ':') rt_fail("ValueError", "expected ':' after conversion specifier");
                }
            }
            if (!done) {
                ss = i;
                int count = 1;
                bool closed = false;
                while (i < n) {
                    c = s[i++];
                    if (c == '{') { expand = true; count++; }
                    else if (c == '}' && --count == 0) { se = i - 1; closed = true; break; }
                }
                if (!closed) rt_fail("ValueError", "unmatched '{' in format spec");
            }
        } else if (c != '}') {
            rt_fail("ValueError", "expected '}' before end of string");
        }
        rt_val v = sf_field(x, s, fs, fe);
        if (conv) v = sf_convert(v, conv);
        rt_str spec;
        if (expand) {
            size_t mark = g_sb.len;
            sf_markup(x, s + ss, se - ss, depth - 1);
            spec = sb_take(mark);
        } else {
            spec = make_str((const char *)s + ss, se - ss);
        }
        rt_str out = rt_val_format(v, spec);
        sb_put(out.p, (size_t)out.len);
    }
}

rt_str rt_str_fmt_method(rt_str tmpl, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    sf_ctx x = {args, nargs, kn, kv, nkw, 0, 0};
    size_t mark = g_sb.len;
    sf_markup(&x, (const unsigned char *)tmpl.p, tmpl.len, 2);
    return sb_take(mark);
}

/* format(v, spec) for every tag: int and bool are ints (a bool with no spec is "True"), float, str; an instance may define
 * __format__; everything else takes the empty spec only (object.__format__ is str(v)). */
rt_str rt_val_format(rt_val v, rt_str spec)
{
    switch (rt_val_tag(v)) {
    case RT_T_INT:
    case RT_T_BIG:
        return rt_fmt_int(rt_val_to_pint(v), spec);
    case RT_T_BOOL:
        if (spec.len == 0) return rt_bool_to_str(rt_val_i48(v) != 0);
        return fs_int_dispatch(v, spec, "bool");
    case RT_T_FLOAT:
        return rt_fmt_float(rt_val_flt(v), spec);
    case RT_T_COMPLEX:
        if (spec.len == 0) return rt_val_to_str(v);
        return fs_format_complex(rt_val_complex_ptr(v), spec);
    case RT_T_STR:
        return rt_fmt_str(*rt_val_str_ptr(v), spec);
    case RT_T_PYOBJ:
        if (rt_pybridge_ops) return rt_pybridge_ops->format(v, spec);
        break;
    case RT_T_OBJ: {
        rt_val arg = rt_val_str(spec);
        rt_val r;
        if (rt_obj_special_nm(v, rt_wk(RT_WK_FORMAT), &arg, 1, &r)) {
            if (!rt_unwrap_str(&r)) {
                rt_str tn = rt_val_type_name(r);
                rt_fail_fmt("TypeError", "__format__ must return a str, not %.*s", (int)tn.len, tn.p);
            }
            return *rt_val_str_ptr(r);
        }
        break;
    }
    default:
        break;
    }
    if (spec.len == 0) return rt_val_to_str(v);
    if (rt_val_is_obj(v) && rt_cls_ops) { rt_val pv = rt_cls_ops->pl_self(v); if (!rt_val_is_obj(pv)) return rt_val_format(pv, spec); }      /* an instance of a class deriving from int, float, str ... formats as its value */
    rt_str tn = rt_val_type_name(v);
    fs_fail_text("TypeError", "unsupported format string passed to ", tn, ".__format__");
}
