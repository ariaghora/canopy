/* canopy runtime, part 2: UTF-8 strings by code point, case mapping, repr. Included by rt_str.c. */

/* ---------- UTF-8 ---------- */

uint32_t u8_decode(const unsigned char *p, int *n)       /* valid UTF-8 (surrogates stored as 3 bytes are tolerated) */
{
    unsigned char c = p[0];
    if (c < 0x80) { *n = 1; return c; }
    if (c < 0xE0) { *n = 2; return ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3Fu); }
    if (c < 0xF0) { *n = 3; return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3Fu); }
    *n = 4;
    return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3Fu);
}

size_t u8_encode(uint32_t cp, char *o)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---------- per-thread scratch buffer (g_sb is macro on rt_tls_get()->sb) ---------- */

void sb_grow(size_t extra)
{
    if (g_sb.len + extra <= g_sb.cap) return;
    size_t nc = g_sb.cap ? g_sb.cap : 256;
    while (nc < g_sb.len + extra) nc *= 2;
    char *np = realloc(g_sb.p, nc);
    if (!np) rt_fail("MemoryError", "");
    g_sb.p = np;
    g_sb.cap = nc;
}

void sb_put(const char *s, size_t n) { sb_grow(n); if (n) memcpy(g_sb.p + g_sb.len, s, n); g_sb.len += n; }
void sb_puts(const char *s) { sb_put(s, strlen(s)); }
void sb_putc(char c) { sb_grow(1); g_sb.p[g_sb.len++] = c; }
void sb_cp(uint32_t cp) { char b[4]; sb_put(b, u8_encode(cp, b)); }
rt_str sb_take(size_t mark) { rt_str r = make_str(g_sb.p + mark, g_sb.len - mark); g_sb.len = mark; return r; }

/* ---------- code point positions ---------- */

static rt_atomic_int sc_hook_registered;

static void rt_str_ncp_clear(void)
{
    if (rt_threads_head) {
        for (rt_thread_state *t = rt_threads_head; t; t = t->next) {
            t->sc_p = NULL; t->sc_len = 0; t->sc_ncp = 0;
        }
    } else {
        rt_main_tls.sc_p = NULL; rt_main_tls.sc_len = 0; rt_main_tls.sc_ncp = 0;
    }
}

int64_t str_ncp(rt_str s)
{
    if (s.len < 64) return rt_str_len(s);
    rt_thread_state *ts = rt_tls_get();
    if (s.p == ts->sc_p && s.len == ts->sc_len) return ts->sc_ncp;
    int64_t n = rt_str_len(s);
    if (!RT_ATOMIC_LOAD_RELAXED(&sc_hook_registered)) {
        rt_gc_add_sweep_hook(rt_str_ncp_clear);
        RT_ATOMIC_STORE_REL(&sc_hook_registered, 1);
    }
    ts->sc_p = s.p; ts->sc_len = s.len; ts->sc_ncp = n;
    return n;
}

static int64_t cp_walk(rt_str s, int64_t off, int64_t k)         /* byte offset after k more code points */
{
    while (k-- > 0 && off < s.len) off += u8_lead_len((unsigned char)s.p[off]);
    return off;
}

int64_t cp_to_off(rt_str s, int64_t k) { return cp_walk(s, 0, k); }

static void cp_move(rt_str s, int64_t *k, int64_t *off, int64_t target)   /* move a (code point, byte offset) cursor */
{
    while (*k < target) { *off += u8_lead_len((unsigned char)s.p[*off]); (*k)++; }
    while (*k > target) {
        (*off)--;
        while (((unsigned char)s.p[*off] & 0xC0) == 0x80) (*off)--;
        (*k)--;
    }
}

/* PySlice_AdjustIndices: returns the number of selected items; *pstart, *pstep are the adjusted start and step. */
int64_t slice_adjust3(int64_t len, bool ha, int64_t a, bool hb, int64_t b, bool hc, int64_t c, int64_t *pstart, int64_t *pstep, int64_t *pstop)
{
    int64_t step = hc ? c : 1, start, stop;
    if (step == 0) rt_fail("ValueError", "slice step cannot be zero");
    if (step < -INT64_MAX) step = -INT64_MAX;
    if (!ha) start = step < 0 ? len - 1 : 0;
    else {
        start = a;
        if (start < 0) { start += len; if (start < 0) start = step < 0 ? -1 : 0; }
        else if (start >= len) start = step < 0 ? len - 1 : len;
    }
    if (!hb) stop = step < 0 ? -1 : len;
    else {
        stop = b;
        if (stop < 0) { stop += len; if (stop < 0) stop = step < 0 ? -1 : 0; }
        else if (stop >= len) stop = step < 0 ? len - 1 : len;
    }
    int64_t count;
    if (step < 0) count = stop < start ? (start - stop - 1) / (-step) + 1 : 0;
    else count = start < stop ? (stop - start - 1) / step + 1 : 0;
    *pstart = start;
    *pstep = step;
    *pstop = stop;
    return count;
}

int64_t slice_adjust(int64_t len, bool ha, int64_t a, bool hb, int64_t b, bool hc, int64_t c, int64_t *pstart, int64_t *pstep)
{
    int64_t stop;
    return slice_adjust3(len, ha, a, hb, b, hc, c, pstart, pstep, &stop);
}

/* ---------- ord / chr / index / slice ---------- */

static char ascii_bytes[128];
static bool ascii_ready;
static rt_str chr_ascii(int c)
{
    if (!ascii_ready) { for (int i = 0; i < 128; i++) ascii_bytes[i] = (char)i; ascii_ready = true; }
    return (rt_str){ &ascii_bytes[c], 1 };
}

rt_int rt_ord(rt_str s)
{
    int64_t n = rt_str_len(s);
    if (n != 1) rt_fail_fmt("TypeError", "ord() expected a character, but string of length %lld found", (long long)n);
    int k;
    return (rt_int)u8_decode((const unsigned char *)s.p, &k);
}

rt_str rt_chr(rt_int c)
{
    if (c < 0 || c > 0x10FFFF) rt_fail("ValueError", "chr() arg not in range(0x110000)");
    if (c < 0x80) return chr_ascii((int)c);
    char b[4];
    return make_str(b, u8_encode((uint32_t)c, b));
}

rt_str rt_str_index(rt_str s, rt_int i)
{
    int64_t n = str_ncp(s);
    if (i < 0) i += n;
    if (i < 0 || i >= n) rt_fail("IndexError", "string index out of range");
    if (n == s.len) return (rt_str){ s.p + i, 1 };
    int64_t off = cp_to_off(s, i);
    return (rt_str){ s.p + off, u8_lead_len((unsigned char)s.p[off]) };
}

rt_str rt_str_slice(rt_str s, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c)
{
    int64_t n = str_ncp(s), start, step;
    int64_t cnt = slice_adjust(n, ha, a, hb, b, hc, c, &start, &step);
    if (cnt <= 0) return RT_STR("");
    bool ascii = n == s.len;
    if (step == 1) {
        if (ascii) return (rt_str){ s.p + start, cnt };
        int64_t off = cp_to_off(s, start), end = cp_walk(s, off, cnt);
        return (rt_str){ s.p + off, end - off };
    }
    if (ascii) {
        char *o = arena_alloc((size_t)cnt);
        for (int64_t k = 0; k < cnt; k++) o[k] = s.p[start + k * step];
        return (rt_str){ o, cnt };
    }
    int64_t cap = cnt * 4 < s.len ? cnt * 4 : s.len;
    char *o = arena_alloc((size_t)cap);
    int64_t ol = 0, k = 0, off = 0;
    for (int64_t j = 0; j < cnt; j++) {
        cp_move(s, &k, &off, start + j * step);
        int cl = u8_lead_len((unsigned char)s.p[off]);
        memcpy(o + ol, s.p + off, (size_t)cl);
        ol += cl;
    }
    return (rt_str){ o, ol };
}

rt_bool rt_str_next(rt_str s, int64_t *pos, rt_str *ch)
{
    if (*pos >= s.len) return false;
    int n = u8_lead_len((unsigned char)s.p[*pos]);
    *ch = (rt_str){ s.p + *pos, n };
    *pos += n;
    return true;
}

bool cp_printable(uint32_t cp)
{
    if (cp < 0x80) return cp >= 0x20 && cp < 0x7F;
    return !rt_uni_is_nonprintable(cp);
}

/* ---------- repr of str ---------- */

void sb_hex(uint32_t v, int digits)
{
    for (int i = digits - 1; i >= 0; i--) sb_putc("0123456789abcdef"[(v >> (4 * i)) & 15]);
}

void sb_repr_str(rt_str s)
{
    bool sq = false, dq = false;
    for (int64_t i = 0; i < s.len; i++) { sq |= s.p[i] == '\''; dq |= s.p[i] == '"'; }
    char q = sq && !dq ? '"' : '\'';
    sb_putc(q);
    for (int64_t i = 0; i < s.len;) {
        unsigned char c = (unsigned char)s.p[i];
        if (c < 0x80) {
            i++;
            if (c == (unsigned char)q || c == '\\') { sb_putc('\\'); sb_putc((char)c); }
            else if (c == '\t') sb_puts("\\t");
            else if (c == '\n') sb_puts("\\n");
            else if (c == '\r') sb_puts("\\r");
            else if (c < 0x20 || c == 0x7F) { sb_puts("\\x"); sb_hex(c, 2); }
            else sb_putc((char)c);
            continue;
        }
        int n;
        uint32_t cp = u8_decode((const unsigned char *)s.p + i, &n);
        if (cp_printable(cp)) sb_put(s.p + i, (size_t)n);
        else if (cp < 0x100) { sb_puts("\\x"); sb_hex(cp, 2); }
        else if (cp < 0x10000) { sb_puts("\\u"); sb_hex(cp, 4); }
        else { sb_puts("\\U"); sb_hex(cp, 8); }
        i += n;
    }
    sb_putc(q);
}

rt_str rt_str_repr(rt_str s)
{
    size_t mark = g_sb.len;
    sb_repr_str(s);
    return sb_take(mark);
}

/* ---------- upper / lower (CPython full case mapping; final sigma) ---------- */

bool sigma_is_final(rt_str s, int64_t i, int n)
{
    bool before = false;
    for (int64_t j = i; j > 0;) {
        int64_t k = j - 1;
        while (k > 0 && ((unsigned char)s.p[k] & 0xC0) == 0x80) k--;
        int m;
        uint32_t c = u8_decode((const unsigned char *)s.p + k, &m);
        j = k;
        if (!rt_uni_is_case_ignorable(c)) { before = rt_uni_is_cased(c); break; }
    }
    if (!before) return false;
    for (int64_t q = i + n; q < s.len;) {
        int m;
        uint32_t c = u8_decode((const unsigned char *)s.p + q, &m);
        if (!rt_uni_is_case_ignorable(c)) return !rt_uni_is_cased(c);
        q += m;
    }
    return true;
}

static rt_str case_map(rt_str s, bool upper)
{
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < s.len;) {
        unsigned char c = (unsigned char)s.p[i];
        if (c < 0x80) {
            i++;
            if (upper) sb_putc(c >= 'a' && c <= 'z' ? (char)(c - 32) : (char)c);
            else sb_putc(c >= 'A' && c <= 'Z' ? (char)(c + 32) : (char)c);
            continue;
        }
        int n;
        uint32_t cp = u8_decode((const unsigned char *)s.p + i, &n);
        if (!upper && cp == 0x3A3) sb_cp(sigma_is_final(s, i, n) ? 0x3C2 : 0x3C3);
        else {
            uint32_t mapped[3];
            int mn = upper ? rt_uni_case_upper(cp, mapped) : rt_uni_case_lower(cp, mapped);
            if (mn) for (int k = 0; k < mn; k++) sb_cp(mapped[k]);
            else sb_put(s.p + i, (size_t)n);
        }
        i += n;
    }
    return sb_take(mark);
}

rt_str rt_str_upper(rt_str s) { return case_map(s, true); }
rt_str rt_str_lower(rt_str s) { return case_map(s, false); }
